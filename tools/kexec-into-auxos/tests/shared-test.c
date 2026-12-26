// SPDX-License-Identifier: GPL-2.0
/*
 * Host checks for the list of memory the secure world may write: when it is
 * given, what is on it, and that anything missing leaves it out.
 */
#include <stdio.h>
#include <stdlib.h>
#include "kernel-shim/kia_shim.h"

#define RAM_START 0x80000000ULL
#define RAM_END 0x90000000ULL
#define KSYM_NAME_LEN 512
#define scnprintf snprintf
#define be64_to_cpu(x) ((u64)(x))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define rcu_read_lock_sched() do { } while (0)
#define rcu_read_unlock_sched() do { } while (0)
#define pfn_valid(pfn) ((pfn) >= PHYS_PFN(RAM_START) && (pfn) < PHYS_PFN(RAM_END))

struct module;
static const char *unloaded, *hidden;
static unsigned long bad_address;
static struct page ram[PHYS_PFN(RAM_END - RAM_START)];
#define pfn_to_page(pfn) (&ram[(pfn) - PHYS_PFN(RAM_START)])
/* what the tail pages of a larger allocation say, though it is in use */
#define page_ref_count(page) ((void)(page), 0)

/* What the drivers hold, as they lay it out, with neighbours that are no part of it. */
struct bridge { u64 before; struct list_head list; u64 paddr, handle; int refs; u64 after[4]; };
static struct list_head bridge_list_head, mem_buf_list, mem_buf_xfer_mem_list;
static u64 coh_pmem;
static struct { u64 paddr; void *vaddr; u64 size, shmb_handle; } enc_qseelog_info, enc_tzlog_info;
static const struct { const char *module, *name; void *at; } known[] = {
	{ "qcom_scm", "bridge_list_head", &bridge_list_head },
	{ "tz_log_dlkm", "coh_pmem", &coh_pmem },
	{ "tz_log_dlkm", "enc_qseelog_info", &enc_qseelog_info },
	{ "tz_log_dlkm", "enc_tzlog_info", &enc_tzlog_info },
	{ "mem_buf", "mem_buf_list", &mem_buf_list },
	{ "mem_buf", "mem_buf_xfer_mem_list", &mem_buf_xfer_mem_list },
};

static struct module *find_module(const char *name)
{
	return unloaded && !strcmp(unloaded, name) ? NULL : (struct module *)known;
}

static unsigned long kallsyms_lookup_name(const char *name)
{
	char full[128];

	for (unsigned int i = 0; i < ARRAY_SIZE(known); i++) {
		snprintf(full, sizeof(full), "%s:%s", known[i].module, known[i].name);
		if (!strcmp(full, name) && (!hidden || strcmp(hidden, known[i].name)))
			return (unsigned long)known[i].at;
	}
	return 0;
}

static long copy_from_kernel_nofault(void *dst, const void *src, size_t size)
{
	if (bad_address && (unsigned long)src == bad_address)
		return -EFAULT;
	memcpy(dst, src, size);
	return 0;
}

#include "../kexec-into-auxos-shared.c"

u64 full_mem_bitmap_reg = 0x1000;
static u8 written[KEXEC_INTO_AUXOS_SHARED_BYTES];
static u64 written_at;
static unsigned int passed, failed;

int buddy_head_order(struct page *page)
{
	return page_private(page) <= MAX_ORDER ? (int)page_private(page) : -1;
}

/* The one free block of RAM, or none. */
static void free_block(u64 base, unsigned int order)
{
	memset(ram, 0, sizeof(ram));
	if (base) {
		pfn_to_page(PHYS_PFN(base))->flags = 2;
		pfn_to_page(PHYS_PFN(base))->private = order;
	}
}

bool staged_write(u64 dst, const void *buf, size_t len)
{
	written_at = dst;
	memcpy(written, buf, len);
	return true;
}

static void check(bool ok, const char *what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	ok ? passed++ : failed++;
}

/* The entries of the list a jump gives, or -1 when it gives none. */
static int jump(void)
{
	memset(written, 0, sizeof(written));
	shared_wanted = true;
	shared_offset = 0x40;
	shared_find();
	if (!shared_write())
		return -2;
	return ((__be32 *)written)[0] == KEXEC_INTO_AUXOS_SHARED_VERSION ? (int)((__be32 *)written)[1] : -1;
}

/* A jump gives no list, nothing of one, and says that this record (from 1) is why. */
static bool refused(u32 record, enum shared_why why)
{
	if (jump() != -1 || ((__be32 *)written)[1] != (record << 16 | why))
		return false;
	for (unsigned int i = 1; i < sizeof(written) / 8; i++)
		if (((__be64 *)written)[i])
			return false;
	return true;
}

#define FIRST (KEXEC_INTO_AUXOS_SHARED_HEADER / 8)

/* Whether the third word is the CRC-32 of the rest, and the fourth zero. */
static bool sealed(void)
{
	__be32 copy[sizeof(written) / 4];
	u32 crc;

	memcpy(copy, written, sizeof(copy));
	crc = copy[2];
	copy[2] = 0;
	return crc == (crc32_le(~0U, copy, sizeof(copy)) ^ ~0U) && !copy[3];
}

static bool listed_size(u64 pa, u64 size)
{
	for (unsigned int i = 0; i < ((__be32 *)written)[1]; i++)
		if (((__be64 *)written)[FIRST + i * 2] == pa && ((__be64 *)written)[FIRST + 1 + i * 2] == size)
			return true;
	return false;
}

static bool listed(u64 pa)
{
	return listed_size(pa, 0);
}

static struct bridge *bridge_add(u64 paddr)
{
	struct bridge *b = calloc(1, sizeof(*b));

	/* addresses in RAM all around it, as an entry freed before leaves them */
	b->before = 0x8a000000;
	for (unsigned int i = 0; i < ARRAY_SIZE(b->after); i++)
		b->after[i] = 0x8b000000 + i * PAGE_SIZE;
	b->paddr = paddr;
	b->handle = 0x8c000000;
	b->refs = 1;
	b->list.prev = bridge_list_head.prev;
	b->list.next = &bridge_list_head;
	bridge_list_head.prev->next = &b->list;
	bridge_list_head.prev = &b->list;
	return b;
}

int main(void)
{
	static const char *const drivers[] = { "bridge_list_head", "coh_pmem", "mem_buf_list" };
	static const u32 records[] = { 1, 2, 5 };
	struct list_head lent, *next;
	struct bridge *b;

	INIT_LIST_HEAD(&bridge_list_head);
	INIT_LIST_HEAD(&mem_buf_list);
	INIT_LIST_HEAD(&mem_buf_xfer_mem_list);
	check((crc32_le(~0U, "123456789", 9) ^ ~0U) == 0xcbf43926U, "the checksum is the usual one");
	check(jump() == 0 && written_at == 0x1040, "nothing registered: an empty list, written where the tree has room");
	check(sealed(), "with its checksum");
	bridge_add(0x80400000);
	b = bridge_add(0x80500000);
	bridge_add(0x80400000);
	coh_pmem = 0x81000000;
	enc_tzlog_info.paddr = 0x82000000;
	enc_tzlog_info.size = 0x8010;
	enc_tzlog_info.shmb_handle = 0x8d000000;
	check(jump() == 4 && listed(0x80400000) && listed(0x80500000) && listed(0x81000000) && listed_size(0x82000000, 0x9000),
	      "each buffer once, with its length where the record has it, and nothing beside the records");
	b->paddr = 0x82000000;
	check(jump() == 3 && listed_size(0x82000000, 0x9000), "nor does the bridge of such a buffer take its length away");
	b->paddr = 0x80500000;
	b->handle = 0;
	check(jump() == 4 && listed(0x80500000), "whatever number the firmware gave a bridge");
	free_block(0x81000000, 5);
	check(jump() == 3 && !listed(0x81000000), "one tz_log remembers though it was refused and freed is not listed");
	coh_pmem = 0x8101f000;
	check(jump() == 3 && !listed(0x8101f000), "wherever in the free block it lies");
	coh_pmem = 0x81020000;
	check(jump() == 4 && listed(0x81020000), "right behind that block, within a larger allocation, it is");
	coh_pmem = 0x81000000;
	pfn_to_page(PHYS_PFN(0x81000000))->private = MAX_ORDER + 1;
	check(jump() == 4 && listed(0x81000000), "as is one whose block does not say how large it is");
	free_block(0x82000000, 10);
	check(jump() == 3 && !listed_size(0x82000000, 0x9000), "a free buffer of its others is not listed either");
	free_block(0x80400000, 10);
	check(jump() == 4 && listed(0x80500000), "but a bridge that is there counts, whatever became of its page");
	free_block(0, 0);
	b->refs = 0;
	check(refused(1, SHARED_ODD), "an entry nobody refers to is none: another layout, no list");
	b->refs = 1;
	b->paddr += 0x40;
	check(refused(1, SHARED_ODD), "nor is an address inside a page one of a bridge");
	b->paddr -= 0x40;
	enc_tzlog_info.size = 0;
	check(refused(4, SHARED_ODD), "nor a buffer without a length one of tz_log's");
	enc_tzlog_info.size = 0x8010;
	shared_find();
	check(shared_region_add(0x80400000, 0x100000) && shared_region_add(0x80400000, 0x100000) &&
	      !shared_region_add(0x90000000, 0x800), "a region is taken once, and whole pages only");
	shared_wanted = true;
	check(shared_write() && ((__be32 *)written)[1] == 4 && ((__be64 *)written)[FIRST] == 0x80400000 &&
	      ((__be64 *)written)[FIRST + 1] == 0x100000 && !listed(0x80400000) && listed(0x80500000),
	      "it comes first, with its length, and no buffer in it is listed again");
	check(jump() == 4 && listed(0x80400000), "until the list is looked for anew");
	unloaded = "tz_log_dlkm";
	check(jump() == 2 && !listed(0x81000000), "a driver that is not loaded has registered nothing");
	unloaded = "qcom_scm";
	check(refused(1, SHARED_NOT_LOADED), "without the driver every buffer goes through there is no list");
	unloaded = NULL;
	for (unsigned int i = 0; i < ARRAY_SIZE(drivers); i++) {
		hidden = drivers[i];
		check(refused(records[i], SHARED_NO_SYMBOL), "a loaded driver whose record is not found: no list, and which one");
	}
	hidden = NULL;
	bad_address = (unsigned long)&b->list;
	check(refused(1, SHARED_UNREADABLE), "an entry that cannot be read: no list");
	bad_address = (unsigned long)&enc_tzlog_info;
	check(refused(4, SHARED_UNREADABLE), "nor can one be given without a driver's own object");
	bad_address = 0;
	next = b->list.prev;
	b->list.prev = &b->list;
	check(refused(1, SHARED_BROKEN_LIST), "a list that does not hold together: no list");
	b->list.prev = next;
	check(jump() == 4, "and there is one again once it does");
	next = bridge_list_head.next;
	bridge_list_head.next = &bridge_list_head;
	check(refused(1, SHARED_BROKEN_LIST), "one that looks empty from the front alone does not either");
	bridge_list_head.next = next;
	lent.next = lent.prev = &mem_buf_list;
	mem_buf_list.next = mem_buf_list.prev = &lent;
	check(refused(5, SHARED_NOT_EMPTY), "memory still lent to another VM: no list");
	INIT_LIST_HEAD(&mem_buf_list);
	for (unsigned int i = 0; i < SHARED_ENTRIES; i++)
		bridge_add(0x84000000 + i * PAGE_SIZE);
	check(refused(1, SHARED_NO_ROOM), "more buffers than the room holds: no list, not a part of it");
	shared_wanted = false;
	written_at = 0;
	check(shared_write() && !written_at, "a tree without the room is left alone");
	printf("%u passed, %u failed\n", passed, failed);
	return failed != 0;
}
