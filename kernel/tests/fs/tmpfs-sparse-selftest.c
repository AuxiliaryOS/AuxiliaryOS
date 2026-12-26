// SPDX-License-Identifier: LGPL-3.0-or-later
#include "../../fs/tmpfs/tmpfs/tmpfs-private.h"
#include <kernel/task/cgroup.h>
#include <kernel/task/task-api.h>
#include <kernel/tests/selftest.h>
#include <kernel/mm/writeback.h>

#define SPARSE_SIZE (UINT64_C(1) << 40)

static unsigned int passed, failed;

static bool check(bool success, const char *description)
{
	if (success)
		passed++;
	else
		failed++, log_error("FAIL: %s", description);
	return success;
}

static bool holds(file *fo, uint64_t offset, char expected)
{
	char value = 'x';

	return !file_pread(fo, (off_t)offset, &value, 1) && value == expected;
}

/* The room the filesystem counts, and what the file says it takes. */
static bool takes(file *fo, size_t pages)
{
	tmpfs_super *sb = tmpfs_file_super(fo);
	file_metadata metadata;

	return sb->bytes == pages * PAGE_SIZE && !file_get_metadata(fo, &metadata) &&
	       metadata.allocated_size == pages * PAGE_SIZE;
}

/* A limit of two pages, under a file with a size far above it. */
static void sparse_limit(file *root, file *fo)
{
	size_t size = 0;

	check(!file_truncate(fo, SPARSE_SIZE) && !file_get_size(fo, &size) &&
		      size == SPARSE_SIZE && takes(fo, 0),
	      "a hole of any size takes no room");
	check(!file_pwrite(fo, SPARSE_SIZE - 1, "e", 1) && takes(fo, 1),
	      "a byte at its end takes one page");
	check(holds(fo, 0, 0) && holds(fo, SPARSE_SIZE / 2, 0) &&
		      holds(fo, SPARSE_SIZE - 1, 'e') && takes(fo, 1),
	      "reading a hole takes nothing");
	check(!file_pwrite(fo, 0, "a", 1) && !file_pwrite(fo, 1, "b", 1) && takes(fo, 2),
	      "a page is counted once");
	check(file_pwrite(fo, PAGE_SIZE, "c", 1) == ENOSPC && holds(fo, PAGE_SIZE, 0) && takes(fo, 2),
	      "a hole is not filled without room");

	file *other = NULL;

	check(!file_create(root, &other, "other", FILE_RW, 0600) &&
		      file_pwrite(other, 0, "c", 1) == ENOSPC && !file_get_size(other, &size) && !size,
	      "nor does another file grow");
	check(!file_truncate(fo, 1) && takes(fo, 1) && !file_truncate(fo, PAGE_SIZE) &&
		      holds(fo, 0, 'a') && holds(fo, 1, 0),
	      "a truncation gives back the pages past the end");
	check(other && !file_pwrite(other, 0, "c", 1), "which another file can take");
	check(other && !file_truncate(other, 0) && !file_remove(other), "remove the other file");
	file_unref(other);
	check(!file_truncate(fo, 0) && takes(fo, 0), "an empty file takes nothing");
}

/* Reclaim puts the page away and it comes back, with its room kept all along. */
static void sparse_reclaim(file *fo)
{
	tmpfs_node *n = tmpfs_file_node(fo);
	const uint64_t offset = SPARSE_SIZE - PAGE_SIZE;

	for (unsigned int round = 0; round < 2; round++) {
		if (!check(!file_pwrite(fo, (off_t)offset, "r", 1) && takes(fo, 1), "write a page"))
			return;
		(void)writeback_global_sync_scope(fo->fs);
		page *p = xa_load(&n->pages, offset / PAGE_SIZE);

		page_ref_inc(p);
		bool dropped = cgroup_memory_drop_file_cache(p, true);

		(void)page_ref_dec(p);
		if (dropped && page_ref_dec(p) == 0)
			free_page(p);
		if (!check(dropped && tmpfs_node_page_away(n, offset) && takes(fo, 1),
			   "a page put away keeps its room"))
			return;
		if (!round)
			check(holds(fo, offset, 'r') && !tmpfs_node_page_away(n, offset) && takes(fo, 1),
			      "and has it still when it is back");
		else
			check(!file_truncate(fo, 0) && !xa_load(&n->pages, offset / PAGE_SIZE) &&
				      takes(fo, 0),
			      "a truncation gives back a page put away");
	}
}

/*
 * Only pages charged to a group are kept track of for reclaim, and tasks of the root group have none:
 * write the pages to be put away as a task of a group of this test's own. A kernel task cannot be moved
 * by cgroup.procs, so it takes the group itself, only while it writes them.
 */
static void sparse_reclaim_grouped(file *fo)
{
	task *self = task_current();
	cgroup *cg = NULL, *previous;
	char text[32] = "";
	bool memory = !cgroup_cpuset_text(&cgroup_root, CGROUP_CPUSET_SUBTREE, text, sizeof(text)) &&
		      strstr(text, "memory");

	if (check((memory || !cgroup_cpuset_set(&cgroup_root, CGROUP_CPUSET_SUBTREE, "+memory", 7, NULL)) &&
			  !cgroup_mkdir(&cgroup_root, "tmpfs-sparse", &cg, NULL),
		  "make a group for the pages to be reclaimed")) {
		previous = self->cgroup;
		self->cgroup = cg;
		sparse_reclaim(fo);
		self->cgroup = previous;
		check(!cgroup_rmdir(cg, NULL), "remove the group");
	}
	cgroup_put(cg);
}

static bool zeroed(const volatile uint8_t *data)
{
	for (size_t i = 0; i < PAGE_SIZE; i++)
		if (data[i])
			return false;
	return true;
}

static void map_put(page *held)
{
	if (held && page_ref_dec(held) == 0)
		free_page(held);
}

/* What a fault of a shared read-only mapping gets for a hole. */
static void sparse_map(file *fo)
{
	const uint64_t offset = SPARSE_SIZE / 2;
	uintptr_t address = 0, again = 0, full = 0;
	page *held = NULL, *second = NULL, *none = NULL;

	check(!file_truncate(fo, SPARSE_SIZE) && takes(fo, 0), "a file that is all hole");
	if (check(!file_map_ref(fo, &address, (off_t)offset, PAGE_SIZE, FILE_READ, &held) &&
			  held && address,
		  "map a hole to read it")) {
		const volatile uint8_t *data = (const volatile uint8_t *)address;

		check(zeroed(data) && takes(fo, 1), "it reads as zeroes and takes a page");
		check(!file_pwrite(fo, (off_t)offset, "m", 1) && data[0] == 'm' && takes(fo, 1),
		      "a later write shows in it");
		check(!file_map_ref(fo, &again, (off_t)offset, PAGE_SIZE, FILE_READ, &second) &&
			      again == address && takes(fo, 1),
		      "mapping it again takes nothing more");
	}
	check(!file_pwrite(fo, 0, "f", 1) && takes(fo, 2), "fill the filesystem");
	check(file_map_ref(fo, &full, PAGE_SIZE, PAGE_SIZE, FILE_READ, &none) == ENOSPC && !none &&
		      takes(fo, 2),
	      "a hole is not mapped without room");
	map_put(second);
	map_put(held);
	check(!file_truncate(fo, 0) && takes(fo, 0), "empty the mapped file");
}

static void sparse_links(file *root)
{
	static char target[TMPFS_LINK_PAGED + 1];
	tmpfs_super *sb = tmpfs_file_super(root);
	file *link = NULL;

	memset(target, 'l', TMPFS_LINK_PAGED);
	target[TMPFS_LINK_PAGED - 1] = 0;
	check(!file_symlink(root, &link, "short", target) && takes(link, 0),
	      "a short link takes no room");
	check(link && !file_remove(link), "remove the short link");
	file_unref(link);
	link = NULL;
	target[TMPFS_LINK_PAGED - 1] = 'l';
	check(!file_symlink(root, &link, "long", target) && takes(link, 1), "a long one takes a page");
	size_t limit = sb->size_limit;
	file *full = NULL;

	sb->size_limit = PAGE_SIZE;
	check(file_symlink(root, &full, "full", target) == ENOSPC, "which there has to be room for");
	sb->size_limit = limit;
	file_unref(full);
	check(link && !file_remove(link), "remove the long link");
	file_unref(link);
}

static int tmpfs_sparse_selftest(void)
{
	filesystem *fs = filesystem_new();
	file *root = file_new(), *fo = NULL;
	tmpfs_super *sb = NULL;
	int r = ENOMEM;

	passed = failed = 0;
	if (!fs || !root) {
		filesystem_unref(fs);
		goto out;
	}
	root->fs = fs;
	root->type = FILE_FOLDER;
	root->flags = FILE_READ;
	fs->anonymous = true;
	fs->drv = fs_driver_lookup("tmpfs");
	r = fs->drv ? fs->drv->fs_mount(fs, root) : ENODEV;
	if (r)
		goto out;
	sb = tmpfs_file_super(root);
	tmpfs_super_ref(sb);
	sb->size_limit = 2 * PAGE_SIZE;
	r = file_create(root, &fo, "sparse", FILE_RW, 0600);
	if (r)
		goto out;
	sparse_limit(root, fo);
	sparse_reclaim_grouped(fo);
	sparse_map(fo);
	check(!file_truncate(fo, 0), "empty the file");
	sparse_links(root);
	check(!file_pwrite(fo, (off_t)SPARSE_SIZE, "z", 1), "leave a page behind");
	(void)writeback_global_sync_scope(fs);
out:
	if (r)
		failed++;
	file_unref(fo);
	file_unref(root);
	if (sb) {
		selftest_wait_while(__atomic_load_n(&sb->refs, __ATOMIC_ACQUIRE) > 1)
			task_yield();
		check(!sb->bytes, "a filesystem that goes away has all its room back");
		tmpfs_super_unref(sb);
	}
	log_info("tmpfs sparse self test done: %u passed, %u failed", passed, failed);
	return failed ? EIO : 0;
}

REGISTER_DRIVER_SELFTEST(tmpfs_sparse, "tmpfs-sparse",
			 "tmpfs room by the page",
			 tmpfs_sparse_selftest, SELFTEST_DEFAULT);
