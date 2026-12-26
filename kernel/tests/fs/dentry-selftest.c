// SPDX-License-Identifier: LGPL-3.0-or-later
#include <errno.h>
#include <string.h>
#include <kernel/core/log.h>
#include <kernel/fs/dentry.h>
#include <kernel/fs/filesystem.h>
#include <kernel/mm/writeback.h>
#include <kernel/tests/selftest.h>

static unsigned int passed, failed;

static bool check(bool success, const char *description)
{
	if (success)
		passed++;
	else
		failed++, log_error("FAIL: %s", description);
	return success;
}

/* d is what a lookup of name in dir finds, and the old fields of that handle say the same. */
static bool found(file *dir, const char *name, struct fs_dentry *d)
{
	file *f = NULL;
	bool ok = d && !file_lookup(dir, &f, name, FILE_READ) && f->dentry == d && d->hashed &&
		  !d->deleted && d->parent == dir->dentry && f->parent->dentry == d->parent &&
		  !strcmp(d->name, name) && !strcmp(f->name, name) && d->inode == f->f_inode;

	file_unref(f);
	return ok;
}

static void tree_names(file *root)
{
	file *a = NULL, *b = NULL, *dir = NULL;

	if (!check(!file_create(root, &a, "a", FILE_RW, 0600) &&
			   !file_lookup(root, &b, "a", FILE_RW) && a->dentry == b->dentry &&
			   found(root, "a", a->dentry),
		   "handles of one name share its dentry"))
		goto out;
	check(!file_mkdir(root, &dir, "dir", 0700) && !file_rename(a, dir, "c") &&
		      found(dir, "c", a->dentry) && b->dentry == a->dentry,
	      "a rename moves the dentry, for every handle of the old name");
	check(!file_link(a, root, "h") && !found(root, "h", a->dentry),
	      "a second name of a file has a dentry of its own");
	file_unref(b), b = NULL;
	check(!file_lookup(root, &b, "h", FILE_RW) && found(root, "h", b->dentry) &&
		      b->f_inode == a->f_inode,
	      "which finds the same inode");
	check(!file_remove(b) && b->dentry->deleted && !b->dentry->hashed &&
		      !strcmp(b->dentry->name, "h") && found(dir, "c", a->dentry),
	      "a removed name leaves the dentry open handles hold, and the other names");
	file_unref(a), a = NULL;
	check(!file_create(root, &a, "h", FILE_RW, 0600) && a->dentry != b->dentry &&
		      found(root, "h", a->dentry),
	      "a new file of a removed name gets a new dentry");
	check(!file_remove(a), "remove the new file");
out:
	file_unref(a);
	file_unref(b);
	file_unref(dir);
}

static void tree_replace(file *root)
{
	file *d = NULL, *e = NULL, *x = NULL, *y = NULL, *dir = NULL, *full = NULL, *in = NULL;

	if (!check(!file_create(root, &d, "d", FILE_RW, 0600) &&
			   !file_create(root, &e, "e", FILE_RW, 0600) && !file_rename(d, root, "e") &&
			   found(root, "e", d->dentry) && e->dentry->deleted && !e->dentry->hashed,
		   "a rename takes the replaced name out of the tree"))
		goto out;
	check(!file_mkdir(root, &dir, "xdir", 0700) && !file_create(root, &x, "x", FILE_RW, 0600) &&
		      !file_create(dir, &y, "y", FILE_RW, 0600) &&
		      !file_rename_flags(x, dir, "y", FILE_RENAME_EXCHANGE) &&
		      found(dir, "y", x->dentry) && found(root, "x", y->dentry),
	      "an exchange swaps the two dentries");
	check(!file_mkdir(root, &full, "full", 0700) &&
		      !file_create(full, &in, "in", FILE_RW, 0600) &&
		      file_rename(dir, root, "full") == ENOTEMPTY && found(root, "xdir", dir->dentry) &&
		      found(root, "full", full->dentry),
	      "a rename which fails leaves the tree alone");
out:
	file_unref(d);
	file_unref(e);
	file_unref(x);
	file_unref(y);
	file_unref(in);
	file_unref(full);
	file_unref(dir);
}

static void tree_bind(file *root)
{
	file *dir = NULL, *alias = NULL, *child = NULL, *in = NULL;

	if (check(!file_mkdir(root, &dir, "bdir", 0700) &&
			  !file_create(dir, &in, "in", FILE_RW, 0600) &&
			  (alias = file_new_alias(dir, root, "bound")) && alias->dentry == dir->dentry &&
			  (child = file_new_child(alias, "in", FILE_NORMAL)) &&
			  child->dentry == in->dentry,
		  "a bind root has the dentry of its source, and the names below it"))
		check(child->dentry->parent == dir->dentry, "which are children of the source");
	file_unref(child);
	file_unref(alias);
	file_unref(in);
	file_unref(dir);
}

/* Found by the lookup and removed are never both true. */
static void tree_flags(filesystem *fs, file *root)
{
	struct fs_dentry *up = dentry_of(root), *a = NULL, *b = NULL, *old = NULL;

	if (up)
		a = dentry_get(fs, up, "flag-a"), b = dentry_get(fs, up, "flag-b");
	if (!check(a && b, "make two names"))
		goto out;
	dentry_unlink(a);
	dentry_exchange(a, b);
	check(a->hashed && !a->deleted && !b->hashed && b->deleted,
	      "an exchange with a removed name takes its removal along");
	old = dentry_move(b, up, "flag-c");
	check(b->hashed && !b->deleted, "a moved dentry has a name again");
out:
	dentry_put(old);
	dentry_put(a);
	dentry_put(b);
}

static void tree_nomem(filesystem *fs, file *root)
{
	size_t count = dentry_count(fs);
	file *f;

	dentry_set_test_fail(true);
	f = file_new_child(root, "nomem", FILE_NORMAL);
	dentry_set_test_fail(false);
	check(!f && dentry_count(fs) == count, "no memory for a dentry fails the file, and leaves none");
	file_unref(f);
}

static int dentry_selftest(void)
{
	filesystem *fs = filesystem_new();
	file *root = file_new();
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
	tree_names(root);
	tree_replace(root);
	tree_bind(root);
	tree_flags(fs, root);
	tree_nomem(fs, root);
	(void)writeback_global_sync_scope(fs);
	filesystem_ref(fs);
	/* The root alone is left, and it goes with its handle. */
	check(dentry_count(fs) == 1, "closing the files releases their dentries");
	file_unref(root), root = NULL;
	check(!dentry_count(fs), "none is left without a handle");
	filesystem_unref(fs);
out:
	if (r)
		failed++;
	file_unref(root);
	log_info("dentry self test done: %u passed, %u failed", passed, failed);
	return failed ? EIO : 0;
}

REGISTER_DRIVER_SELFTEST(dentry, "dentry",
			 "dentry tree",
			 dentry_selftest, SELFTEST_DEFAULT);
