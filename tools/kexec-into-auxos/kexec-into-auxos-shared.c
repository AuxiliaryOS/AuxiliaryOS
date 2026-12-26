// SPDX-License-Identifier: GPL-2.0
/*
 * kexec-into-auxos: the memory another owner may write after the jump while
 * AuxOS can reach it too. The secure world keeps the buffers drivers
 * registered with it, and writes to them on a later call, whoever makes it.
 * No page flag tells, and AuxOS cannot find out by an access: the drivers'
 * own records are the only source, read at the jump and written over the
 * placeholder of /chosen auxiliaryos,shared-memory:
 *   u32 version (2), u32 count, u32 checksum, u32 zero, then per entry u64 base and u64 length,
 *   0 where only an address in the buffer is known. Big-endian.
 *
 * The list is complete or it is not given: without the driver every buffer
 * is registered through, with a record that cannot be found or read, or
 * with memory still lent to or borrowed from another VM, the placeholder's
 * version stays 0, and AuxOS leaves alone what the list would have allowed.
 * The count then says why, for the log: the record, from 1, in the upper
 * half and a shared_why in the lower one.
 *
 * Each record is read by the fields the drivers have had it in since they
 * were published, and those must look like what they are: a layout changed by
 * a build gives no list, not a wrong one. A bridge counts for as long as it is
 * there. A buffer only a driver's variable names does not once its page is
 * free: tz_log keeps the address of one the secure world refused. Should the
 * old system have given that page to another use since, it is listed for nothing.
 */
#include <linux/crc32.h>
#include <linux/kallsyms.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/uaccess.h>
#include "kexec-into-auxos-internal.h"

enum shared_kind {
	SHARED_WORD,	/* a variable that holds an address, or 0 */
	SHARED_BUFFER,	/* a struct buffer_record */
	SHARED_BRIDGES,	/* the head of a list of struct bridge_record */
	SHARED_EMPTY,	/* a list head that must have no entry */
};

/* qcom_scm's bridge_list_entry */
struct bridge_record {
	struct list_head list;
	u64 paddr;
	u64 handle;
	int refs;
};

/* tz_log's encrypted_log_info, up to what is needed */
struct buffer_record {
	u64 paddr;
	u64 vaddr;
	u64 size;
};

static const struct {
	const char *module, *symbol;
	enum shared_kind kind;
	bool needed;	/* no list without this driver */
} shared_from[] = {
	/* every buffer registered with the secure world */
	{ "qcom_scm", "bridge_list_head", SHARED_BRIDGES, true },
	/* its log; what tz_log shows it from (disp_buf_paddr) is the driver's own */
	{ "tz_log_dlkm", "coh_pmem", SHARED_WORD },
	{ "tz_log_dlkm", "enc_qseelog_info", SHARED_BUFFER },
	{ "tz_log_dlkm", "enc_tzlog_info", SHARED_BUFFER },
	/* memory given to or taken from another VM */
	{ "mem_buf", "mem_buf_list", SHARED_EMPTY },
	{ "mem_buf", "mem_buf_xfer_mem_list", SHARED_EMPTY },
};

#define SHARED_ENTRIES ((KEXEC_INTO_AUXOS_SHARED_BYTES - KEXEC_INTO_AUXOS_SHARED_HEADER) / 16)
#define SHARED_LIST_MAX 4096
#define SHARED_REFS_MAX 65536
#define SHARED_BUFFER_MAX (64ULL << 20)

bool shared_wanted;
s64 shared_offset;
static unsigned long shared_at[ARRAY_SIZE(shared_from)];
static enum shared_why {
	SHARED_FINE,
	SHARED_NOT_LOADED,
	SHARED_NO_SYMBOL,
	SHARED_ODD,	/* a field does not hold what it should */
	SHARED_UNREADABLE,
	SHARED_BROKEN_LIST,
	SHARED_NOT_EMPTY,
	SHARED_NO_ROOM,
} shared_why;
/* whole regions another owner takes its buffers from (kexec-into-auxos-remotes.c) */
static struct kexec_into_auxos_run shared_region[4];
static unsigned int shared_regions;
static u32 shared_missing;	/* the reason shared_find() already knows */
static __be64 shared_data[KEXEC_INTO_AUXOS_SHARED_BYTES / 8];
#define SHARED_FIRST (KEXEC_INTO_AUXOS_SHARED_HEADER / 8)
static unsigned int shared_count;

/* The checksum in a list's third word, over all of it with that word as zero. */
void list_seal(void *list, size_t size)
{
	__be32 *head = list;

	head[2] = 0;
	head[2] = cpu_to_be32(crc32_le(~0U, list, size) ^ ~0U);
}

/* When the plan is armed, while symbols may still be looked up. */
void shared_find(void)
{
	char name[KSYM_NAME_LEN];

	shared_missing = 0;
	shared_regions = 0;
	for (unsigned int i = 0; i < ARRAY_SIZE(shared_from); i++) {
		enum shared_why why = SHARED_FINE;
		bool loaded;

		rcu_read_lock_sched();
		loaded = find_module(shared_from[i].module) != NULL;
		rcu_read_unlock_sched();
		shared_at[i] = 0;
		if (loaded) {
			scnprintf(name, sizeof(name), "%s:%s", shared_from[i].module, shared_from[i].symbol);
			shared_at[i] = kallsyms_lookup_name(name);
			if (!shared_at[i])
				why = SHARED_NO_SYMBOL;
		} else if (shared_from[i].needed) {
			why = SHARED_NOT_LOADED;
		}
		if (why && !shared_missing)
			shared_missing = (i + 1) << 16 | why;
	}
}

/* Regions do not overlap, so one is either here already or apart from the others. */
bool shared_region_add(u64 base, u64 size)
{
	for (unsigned int i = 0; i < shared_regions; i++)
		if (shared_region[i].start == base && shared_region[i].end == base + size)
			return true;
	if (shared_regions == ARRAY_SIZE(shared_region) || (base | size) & ~PAGE_MASK)
		return false;
	shared_region[shared_regions++] = (struct kexec_into_auxos_run){ base, base + size };
	return true;
}

/* The one of number i, for the bitmap: its owner may take buffers anywhere in it, now free or not. */
bool shared_region_get(unsigned int i, struct kexec_into_auxos_run *region)
{
	if (i >= shared_regions)
		return false;
	*region = shared_region[i];
	return true;
}

static bool shared_no(enum shared_why why)
{
	shared_why = why;
	return false;
}

/* A buffer from pa on, size bytes long or 0 where no record tells. */
static bool shared_add(u64 pa, u64 size)
{
	__be64 *entry = shared_data + SHARED_FIRST;

	if (pa & ~PAGE_MASK || pa >> 48 || size > SHARED_BUFFER_MAX)
		return shared_no(SHARED_ODD);
	/* memory this kernel has no page of is no free page of it either */
	if (!pfn_valid(PHYS_PFN(pa)))
		return true;
	/* no entry may lie in another */
	for (unsigned int i = 0; i < shared_regions; i++)
		if (pa >= shared_region[i].start && pa < shared_region[i].end)
			return true;
	/* a buffer tz_log has the length of is behind a bridge too, which has none */
	for (unsigned int i = 0; i < shared_count; i++)
		if (entry[i * 2] == cpu_to_be64(pa)) {
			if (be64_to_cpu(entry[i * 2 + 1]) < size)
				entry[i * 2 + 1] = cpu_to_be64(PAGE_ALIGN(size));
			return true;
		}
	if (shared_count == SHARED_ENTRIES)
		return shared_no(SHARED_NO_ROOM);
	entry[shared_count * 2] = cpu_to_be64(pa);
	entry[shared_count * 2 + 1] = cpu_to_be64(PAGE_ALIGN(size));
	shared_count++;
	return true;
}

/*
 * What a driver remembers though it gave the buffer back: a page inside a free
 * block. A page without a reference may be the tail of a larger allocation, and
 * one on a CPU's own free list says nothing: both count as in use.
 */
static bool shared_freed(u64 pa)
{
	unsigned long pfn = PHYS_PFN(pa);

	for (unsigned int order = 0; order <= MAX_ORDER; order++) {
		unsigned long head = pfn & ~((1UL << order) - 1);

		if (!pfn_valid(head))
			return false;
		if (PageBuddy(pfn_to_page(head)))
			return buddy_head_order(pfn_to_page(head)) >= (int)order;
	}
	return false;
}

static bool shared_word(unsigned long at)
{
	u64 pa;

	if (copy_from_kernel_nofault(&pa, (const void *)at, sizeof(pa)))
		return shared_no(SHARED_UNREADABLE);
	return !pa || shared_freed(pa) || shared_add(pa, 0);
}

static bool shared_buffer(unsigned long at)
{
	struct buffer_record buffer;

	if (copy_from_kernel_nofault(&buffer, (const void *)at, sizeof(buffer)))
		return shared_no(SHARED_UNREADABLE);
	if (!buffer.paddr || shared_freed(buffer.paddr))
		return true;
	return buffer.size ? shared_add(buffer.paddr, buffer.size) : shared_no(SHARED_ODD);
}

static bool shared_list(unsigned long head, bool empty)
{
	struct bridge_record at;
	unsigned long node, last, prev = head;
	unsigned int count = 0;

	if (copy_from_kernel_nofault(&at.list, (const void *)head, sizeof(at.list)))
		return shared_no(SHARED_UNREADABLE);
	last = (unsigned long)at.list.prev;
	for (node = (unsigned long)at.list.next; node != head; node = (unsigned long)at.list.next) {
		if (empty)
			return shared_no(SHARED_NOT_EMPTY);
		if (copy_from_kernel_nofault(&at, (const void *)node, sizeof(at)))
			return shared_no(SHARED_UNREADABLE);
		if (++count > SHARED_LIST_MAX || (unsigned long)at.list.prev != prev)
			return shared_no(SHARED_BROKEN_LIST);
		if (!at.paddr || at.refs < 1 || at.refs > SHARED_REFS_MAX)
			return shared_no(SHARED_ODD);
		if (!shared_add(at.paddr, 0))
			return false;
		prev = node;
	}
	return last == prev || shared_no(SHARED_BROKEN_LIST);
}

/*
 * With only this CPU left and IRQs off: fills the placeholder, or leaves its
 * version 0. Gives false only when the staged tree cannot be written.
 */
bool shared_write(void)
{
	__be32 *head = (__be32 *)shared_data;
	u32 missing = shared_missing;

	if (!shared_wanted)
		return true;
	memset(shared_data, 0, sizeof(shared_data));
	for (shared_count = 0; shared_count < shared_regions; shared_count++) {
		shared_data[SHARED_FIRST + shared_count * 2] = cpu_to_be64(shared_region[shared_count].start);
		shared_data[SHARED_FIRST + 1 + shared_count * 2] =
			cpu_to_be64(shared_region[shared_count].end - shared_region[shared_count].start);
	}
	for (unsigned int i = 0; !missing && i < ARRAY_SIZE(shared_from); i++) {
		bool good = true;

		if (!shared_at[i])
			continue;
		switch (shared_from[i].kind) {
		case SHARED_WORD:
			good = shared_word(shared_at[i]);
			break;
		case SHARED_BUFFER:
			good = shared_buffer(shared_at[i]);
			break;
		case SHARED_BRIDGES:
			good = shared_list(shared_at[i], false);
			break;
		case SHARED_EMPTY:
			good = shared_list(shared_at[i], true);
			break;
		}
		if (!good)
			missing = (i + 1) << 16 | shared_why;
	}
	/* not a part of a list */
	if (missing)
		memset(shared_data, 0, sizeof(shared_data));
	head[0] = cpu_to_be32(missing ? 0 : KEXEC_INTO_AUXOS_SHARED_VERSION);
	head[1] = cpu_to_be32(missing ?: shared_count);
	if (!missing)
		list_seal(shared_data, sizeof(shared_data));
	/* a late placement moves the bitmap's address, and the list lies in the same tree */
	return staged_write(full_mem_bitmap_reg + shared_offset, shared_data, sizeof(shared_data));
}
