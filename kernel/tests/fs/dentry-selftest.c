// SPDX-License-Identifier: LGPL-3.0-or-later
#include <ctype.h>
#include <errno.h>
#include <string.h>
#include <kernel/core/log.h>
#include <kernel/fs/dcache.h>
#include <kernel/fs/dentry.h>
#include <kernel/fs/filesystem.h>
#include <kernel/mm/writeback.h>
#include <kernel/task/fs.h>
#include <kernel/task/task-api.h>
#include <kernel/tests/selftest.h>
#include "../../fs/core/fs.h"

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

/* Handles opened before their folder moved, and before the file was renamed. */
static void tree_moved(file *root)
{
	file *mv = NULL, *in = NULL, *out = NULL, *f = NULL, *again = NULL, *up = NULL, *g = NULL;
	char path[64];

	if (!check(!file_mkdir(root, &mv, "mv", 0700) && !file_mkdir(mv, &in, "in", 0700) &&
			   !file_mkdir(root, &out, "out", 0700) &&
			   !file_create(in, &f, "f", FILE_RW, 0600) &&
			   !file_lookup(mv, &again, "in", FILE_READ) && !file_rename(again, out, "in"),
		   "move a folder above open handles"))
		goto done;
	check(file_get_path(f, path, sizeof(path)) && !strcmp(path, "/out/in/f") &&
		      file_get_path(in, path, sizeof(path)) && !strcmp(path, "/out/in"),
	      "their paths follow it");
	check(!file_lookup(in, &up, "..", FILE_READ) && up->dentry == out->dentry,
	      "and so does \"..\"");
	if (!check(!file_lookup(in, &g, "f", FILE_RW) && !file_rename(g, out, "g"),
		   "rename the file through another handle"))
		goto done;
	check(!file_chmod(f, 0400) && !file_truncate(f, 3) && !file_pwrite(f, 0, "abc", 3),
	      "the open file is still changed through the old handle");
	check(file_remove(f) == ENOENT && file_rename(f, root, "x") == ENOENT,
	      "which no longer names it");
	check(!file_rename(g, root, "g") && !file_remove(g),
	      "the handle which renamed it still does");
done:
	file_unref(g);
	file_unref(up);
	file_unref(again);
	file_unref(f);
	file_unref(out);
	file_unref(in);
	file_unref(mv);
}

/* A removal and a rename are of the name they are given, not of the one the handle was opened by. */
static void tree_given_name(file *root)
{
	file *f = NULL, *other = NULL, *fresh = NULL, *dir = NULL, *now = NULL;

	if (!check(!file_mkdir(root, &dir, "given", 0700) && !file_create(root, &f, "a", FILE_RW, 0600) &&
			   !file_lookup(root, &other, "a", FILE_RW) && !file_rename(other, root, "b") &&
			   !file_create(root, &fresh, "a", FILE_RW, 0600),
		   "rename a file through another handle, and make one under its old name"))
		goto out;
	check(file_remove_at(f, root, "a") == ENOENT && file_remove_kernel(f, root, "a") == ENOENT &&
		      file_rename_at(f, root, "a", root, "c", 0) == ENOENT,
	      "the old name is not the file's any more");
	check(file_remove_at(f, dir, "b") == ENOENT && file_rename_at(f, dir, "b", root, "c", 0) == ENOENT &&
		      file_remove_at(f, NULL, "b") == ENOENT,
	      "nor is the new one in another folder, or in none");
	check(found(root, "a", fresh->dentry) && found(root, "b", other->dentry),
	      "and both files keep their names");
	check(!file_rename_at(f, root, "b", dir, "c", 0) && !file_lookup(dir, &now, "c", FILE_READ) &&
		      now->dentry == other->dentry,
	      "the old handle renames the file by the name it has");
	check(!file_remove_at(f, dir, "c") && found(root, "a", fresh->dentry), "and removes it by that");
out:
	if (fresh)
		(void)file_remove(fresh);
	if (dir)
		(void)file_remove(dir);
	file_unref(now);
	file_unref(fresh);
	file_unref(other);
	file_unref(f);
	file_unref(dir);
}

/* ".." from a folder which was moved out of the root it was opened in. */
static void tree_jail(file *root)
{
	task *current = task_current();
	fs_context *own = current->fs, *jailed = fs_context_clone(own);
	file *jail = NULL, *d = NULL, *again = NULL, *up = NULL;

	/* A context of its own: the root of this thread may be none, which cannot be set again. */
	if (!check(jailed && !file_mkdir(root, &jail, "jail", 0700) &&
			   !file_mkdir(jail, &d, "d", 0700) && !fs_context_set_root(jailed, jail),
		   "enter a jail"))
		goto done;
	current->fs = jailed;
	check(!file_open(d, &up, "..", FILE_PATH) && up->dentry == jail->dentry,
	      "\"..\" leads to the root of the jail");
	file_unref(up), up = NULL;
	if (check(!file_lookup(jail, &again, "d", FILE_READ) && !file_rename(again, root, "gone"),
		  "move the folder out of the jail"))
		check(file_open(d, &up, "..", FILE_PATH) == ENOENT && !up,
		      "\"..\" does not lead out of the jail");
done:
	current->fs = own;
	fs_context_put(jailed);
	if (again)
		check(!file_remove(again), "remove the folder moved out");
	if (jail)
		(void)file_remove(jail);
	file_unref(up);
	file_unref(again);
	file_unref(d);
	file_unref(jail);
}

/*
 * A driver which acts on whatever has the name it is given, as fuse and 9p do;
 * the one of tmpfs would notice another file there by itself.
 */
static fs_driver *raced_driver;

static int remove_by_name(file *fo, file *folder, const char *name)
{
	file *now = NULL;
	int r = raced_driver->fs_open(folder, &now, name, FILE_PATH);

	(void)fo;
	if (!r)
		r = raced_driver->fs_remove(now, folder, name);
	file_unref(now);
	return r;
}

static int rename_by_name(file *fo, file *from, const char *from_name, file *folder,
			  const char *name, file *target, unsigned flags)
{
	file *now = NULL;
	int r = raced_driver->fs_open(from, &now, from_name, FILE_PATH);

	(void)fo;
	if (!r)
		r = raced_driver->fs_rename(now, from, from_name, folder, name, target, flags);
	file_unref(now);
	return r;
}

struct name_race {
	file *dir, *other, *fresh;
	bool done;
};

/* The name goes away through another handle and another file takes it. */
static void take_name(void *context)
{
	struct name_race *race = context;

	if (race->done)
		return;
	race->done = true;
	check(!file_remove_kernel(race->other, race->dir, "n") &&
		      !file_create(race->dir, &race->fresh, "n", FILE_RW, 0600),
	      "replace the file under the name");
}

static void tree_race(filesystem *fs, file *root)
{
	fs_driver *driver = fs->drv, named = *fs->drv;
	file *f = NULL, *now = NULL;

	raced_driver = driver;
	named.fs_remove = remove_by_name;
	named.fs_rename = rename_by_name;
	fs->drv = &named;
	for (unsigned op = 0; op < 3; op++) {
		struct name_race race = {.dir = root};

		if (!check(!file_create(root, &f, "n", FILE_RW, 0600) &&
				   !file_lookup(root, &race.other, "n", FILE_RW),
			   "make a file with two handles"))
			break;
		if (op == 2)
			file_rename_target_set_test_hook(take_name, &race);
		else
			file_remove_set_test_hook(take_name, &race);
		int r = op == 0 ? file_remove_at(f, root, "n") :
			op == 1 ? file_remove_kernel(f, root, "n") :
				  file_rename_at(f, root, "n", root, "z", 0);

		file_remove_set_test_hook(NULL, NULL);
		file_rename_target_set_test_hook(NULL, NULL);
		check(race.done && r == ENOENT &&
			      !file_lookup(root, &now, "n", FILE_READ) && now->dentry == race.fresh->dentry,
		      "an operation on a name leaves the file which took it");
		if (race.fresh)
			(void)file_remove(race.fresh);
		file_unref(now), now = NULL;
		file_unref(race.fresh);
		file_unref(race.other);
		file_unref(f), f = NULL;
	}
	file_unref(f);
	fs->drv = driver;
}

static fs_driver *closing_driver;
static unsigned int closes, locked_closes;

/* A server may want either lock before it answers a close or a forget. */
static int watched_close(file *fo)
{
	closes++;
	if (mutex_is_locked(&fo->fs->rename_mutex) || mutex_is_locked(&fo->fs->namespace_lock))
		locked_closes++;
	return closing_driver->fs_close(fo);
}

/* What a move or a rename replaces, and looks at, is closed after its locks. */
static void tree_release(filesystem *fs, file *root)
{
	fs_driver *driver = fs->drv, watched = *fs->drv;
	file *dir = NULL, *moved = NULL, *renamed = NULL, *taken = NULL;

	if (!check(!file_mkdir(root, &dir, "release", 0700) &&
			   !file_create(root, &moved, "m", FILE_RW, 0600) &&
			   !file_create(dir, &taken, "m", FILE_RW, 0600) &&
			   !file_create(root, &renamed, "r", FILE_RW, 0600),
		   "make files to replace"))
		goto out;
	file_unref(taken), taken = NULL;
	if (!check(!file_create(root, &taken, "s", FILE_RW, 0600), "make a rename target"))
		goto out;
	file_unref(taken), taken = NULL;
	closing_driver = driver;
	watched.fs_close = watched_close;
	closes = locked_closes = 0;
	fs->drv = &watched;
	check(!file_rename(moved, dir, "m"), "move over a file");
	check(!file_rename(renamed, root, "s"), "rename over a file");
	fs->drv = driver;
	check(closes && !locked_closes, "no file is closed under a rename lock");
	(void)file_remove(moved);
	(void)file_remove(renamed);
out:
	if (dir)
		(void)file_remove(dir);
	file_unref(taken);
	file_unref(moved);
	file_unref(renamed);
	file_unref(dir);
}

/* "victim" is there only for one who holds the names still. */
static int hidden_open(file *parent, file **out, const char *name, file_flag flags)
{
	if (!strcmp(name, "victim") && !mutex_is_locked(&parent->fs->namespace_lock)) {
		*out = NULL;
		return ENOENT;
	}
	return closing_driver->fs_open(parent, out, name, flags);
}

/* The name a move takes over is judged by what has it while names hold still. */
static void tree_move_over(filesystem *fs, file *root)
{
	fs_driver *driver = fs->drv, hidden = *fs->drv;
	file *from = NULL, *sticky = NULL, *moving = NULL, *victim = NULL;
	task *t = task_current();
	const uid_t uid = t->euid;
	const uint64_t caps = t->cap_effective;

	if (!check(!file_mkdir(root, &from, "from", 0700) && !file_chmod(from, 0777) &&
			   !file_mkdir(root, &sticky, "sticky", 0700) && !file_chmod(sticky, 01777) &&
			   !file_create(from, &moving, "victim", FILE_RW, 0600) &&
			   !file_create(sticky, &victim, "victim", FILE_RW, 0600),
		   "make a move over another user's file"))
		goto out;
	closing_driver = driver;
	hidden.fs_open_inode = NULL;
	hidden.fs_open = hidden_open;
	fs->drv = &hidden;
	t->euid = 1234, t->cap_effective = 0;
	int r = file_rename(moving, sticky, "victim");
	t->euid = uid, t->cap_effective = caps;
	fs->drv = driver;
	check(r == EPERM, "a sticky folder keeps another user's file from a move over it");
out:
	if (moving)
		(void)file_remove(moving);
	if (victim)
		(void)file_remove(victim);
	if (from)
		(void)file_remove(from);
	if (sticky)
		(void)file_remove(sticky);
	file_unref(victim);
	file_unref(moving);
	file_unref(from);
	file_unref(sticky);
}

/* A move onto another name of the same file, as a rename onto one, does nothing. */
static void tree_move_same(filesystem *fs, file *root)
{
	file *into = NULL, *moving = NULL;

	if (!check(!file_mkdir(root, &into, "same", 0700) &&
			   !file_create(root, &moving, "twice", FILE_RW, 0600) &&
			   !file_link(moving, into, "twice"),
		   "make two names of one file"))
		goto out;
	dcache_invalidate(fs);
	const size_t count = dentry_count(fs);
	check(!file_rename(moving, into, "twice"), "move a name onto another of its file");
	check(!mutex_is_locked(&fs->namespace_lock) && !mutex_is_locked(&fs->rename_mutex),
	      "and no lock is left held");
	dcache_invalidate(fs);
	check(dentry_count(fs) == count, "nor any dentry");
	file *other = NULL;
	check(found(root, "twice", moving->dentry) && !file_lookup(into, &other, "twice", FILE_READ) &&
		      file_same_inode(moving, other),
	      "both names are still there");
	if (other)
		(void)file_remove(other);
	file_unref(other);
out:
	if (moving)
		(void)file_remove(moving);
	if (into)
		(void)file_remove(into);
	file_unref(moving);
	file_unref(into);
}

struct lookup_race {
	file *root, *moving;
	const char *name;
	task *renamer;
	bool renamed, during;
};

static struct lookup_race *racing;

static int rename_meanwhile(void *data)
{
	struct lookup_race *race = data;
	int r = file_rename(race->moving, race->root, "after");

	__atomic_store_n(&race->renamed, true, __ATOMIC_RELEASE);
	return r;
}

/* Handles the driver gave which it has not been asked to close, as f2fs counts its opens. */
static file *unclosed[8];
static unsigned int handles_given;

static int counted_close(file *fo)
{
	for (unsigned i = 0; i < 8; i++)
		if (unclosed[i] == fo)
			unclosed[i] = NULL;
	return closing_driver->fs_close(fo);
}

static void count_open(file *fo)
{
	handles_given++;
	for (unsigned i = 0; i < 8; i++)
		if (!unclosed[i]) {
			unclosed[i] = fo;
			return;
		}
}

/* The driver has its answer, and the file is renamed before the lookup returns. */
static int raced_open(file *parent, file **out, const char *name, file_flag flags)
{
	int r = closing_driver->fs_open(parent, out, name, flags);
	struct lookup_race *race = racing;

	if (!r && race)
		count_open(*out);
	if (!race || race->renamer || strcmp(name, race->name))
		return r;
	task *renamer = task_create_kernel_ex("dentry-renamer", rename_meanwhile, race,
					      TASK_PRIORITY_DEFAULT, false);
	if (!renamer)
		return r;
	race->renamer = renamer;
	if (task_start(renamer)) {
		task_free(renamer), race->renamer = NULL, racing = NULL;
		return r;
	}
	for (unsigned i = 0; i < 1000 && !__atomic_load_n(&race->renamed, __ATOMIC_ACQUIRE); i++)
		task_yield();
	race->during = __atomic_load_n(&race->renamed, __ATOMIC_ACQUIRE);
	return r;
}

/* Looks up name, the old one, the new one or neither, while "before" is renamed to "after". */
static void lookup_during_rename(filesystem *fs, file *root, const char *name)
{
	fs_driver *driver = fs->drv, raced = *fs->drv;
	struct lookup_race race = {.root = root, .name = name};
	file *found_file = NULL;
	int code = -1;

	if (!check(!file_create(root, &race.moving, "before", FILE_RW, 0600), "make a file to rename"))
		return;
	dcache_invalidate(fs);
	const size_t count = dentry_count(fs);
	closing_driver = driver;
	raced.fs_open_inode = NULL;
	raced.fs_open = raced_open;
	raced.fs_close = counted_close;
	memset(unclosed, 0, sizeof(unclosed));
	handles_given = 0;
	fs->drv = &raced;
	racing = &race;
	int r = file_lookup(root, &found_file, name, FILE_READ);
	bool joined = race.renamer && !task_join(race.renamer, &code);
	racing = NULL;
	check(joined && !code && race.during, "a rename does not wait for the driver of a lookup");
	if (!strcmp(name, "after"))
		check(!r && found_file->dentry == race.moving->dentry &&
			      !strcmp(found_file->dentry->name, "after"),
		      "a name renamed to meanwhile is not reported missing");
	else
		check(r == ENOENT && !found_file, "a name which is not there after the rename is not found");
	file_unref(found_file);
	unsigned left = 0;
	for (unsigned i = 0; i < 8; i++)
		left += !!unclosed[i];
	/* none is given for a name which never was there */
	check(!left && (handles_given || !strcmp(name, "gone")), "every handle of a retried lookup is closed");
	fs->drv = driver;
	dcache_invalidate(fs);
	check(dentry_count(fs) == count, "the answer thrown away leaves no dentry");
	(void)file_remove(race.moving);
	file_unref(race.moving);
}

static unsigned int unlocked_opens, locked_opens;

/* Every lookup which holds no lock finds that names changed. */
static int churned_open(file *parent, file **out, const char *name, file_flag flags)
{
	if (mutex_is_locked(&parent->fs->namespace_lock)) {
		locked_opens++;
	} else {
		unlocked_opens++;
		if (!dcache_mutation_begin(parent->fs))
			dcache_mutation_end(parent->fs);
	}
	return closing_driver->fs_open(parent, out, name, flags);
}

/* A driver which finds no inodes by itself, as f2fs, and where names move. */
static void tree_lookup_race(filesystem *fs, file *root)
{
	fs_driver *driver = fs->drv, churned = *fs->drv;
	file *made = NULL, *found_file = NULL;

	lookup_during_rename(fs, root, "before");
	lookup_during_rename(fs, root, "after");
	lookup_during_rename(fs, root, "gone");
	if (!check(!file_create(root, &made, "busy", FILE_RW, 0600), "make a file to look up"))
		return;
	closing_driver = driver;
	churned.fs_open_inode = NULL;
	churned.fs_open = churned_open;
	unlocked_opens = locked_opens = 0;
	fs->drv = &churned;
	int r = file_lookup(root, &found_file, "busy", FILE_READ);
	fs->drv = driver;
	check(!r && found_file->dentry == made->dentry && unlocked_opens == 4 && locked_opens == 1,
	      "a lookup which keeps losing holds the names still in the end");
	(void)file_remove(made);
	file_unref(found_file);
	file_unref(made);
}

/* The driver of a folder where case does not count, though it does for the core, as with f2fs. */
static int spelled_open(file *parent, file **out, const char *name, file_flag flags)
{
	char other[FILE_NAME_MAX];
	int r = closing_driver->fs_open(parent, out, name, flags);

	for (unsigned upper = 0; r == ENOENT && upper < 2; upper++) {
		size_t i = 0;

		for (; name[i]; i++)
			other[i] = (char)(upper ? toupper((unsigned char)name[i]) : tolower((unsigned char)name[i]));
		other[i] = 0;
		r = closing_driver->fs_open(parent, out, other, flags);
	}
	return r;
}

static bool spelled_same(file *folder, const char *a, const char *b)
{
	(void)folder;
	return !strcasecmp(a, b);
}

/* tmpfs knows the name as it is stored only, which the dentry has. */
static int spelled_remove(file *fo, file *folder, const char *name)
{
	char stored[FILE_NAME_MAX];

	dentry_name(fo->dentry, stored);
	return strcasecmp(stored, name) ? ENOENT : closing_driver->fs_remove(fo, folder, stored);
}

static int spelled_rename(file *fo, file *from, const char *from_name, file *folder, const char *name,
			  file *target, unsigned int flags)
{
	char stored[FILE_NAME_MAX];
	int r = target ? spelled_remove(target, folder, name) : 0;

	dentry_name(fo->dentry, stored);
	if (r || strcasecmp(stored, from_name))
		return r ?: ENOENT;
	return closing_driver->fs_rename(fo, from, stored, folder, name, NULL, flags);
}

/* One name has one dentry whatever the spelling it is asked for by, and is renamed and removed by any. */
static void tree_spelling(filesystem *fs, file *root)
{
	fs_driver *driver = fs->drv, spelled = *fs->drv;
	file *big = NULL, *small = NULL, *again = NULL, *now = NULL;

	if (!check(!file_create(root, &big, "BIG", FILE_RW, 0600) &&
			   !file_create(root, &small, "small", FILE_RW, 0600),
		   "make files of two spellings"))
		goto out;
	closing_driver = driver;
	spelled.fs_open = spelled_open;
	spelled.fs_remove = spelled_remove;
	spelled.fs_rename = spelled_rename;
	spelled.fs_same_name = spelled_same;
	dcache_invalidate(fs);
	fs->drv = &spelled;
	check(!file_lookup(root, &again, "big", FILE_RW) && again->dentry == big->dentry &&
		      !strcmp(again->name, "BIG"),
	      "another spelling finds the dentry of the name");
	check(file_remove_at(small, root, "big") == ENOENT && file_rename_at(small, root, "Big", root, "x", 0) == ENOENT,
	      "it does not stand for another file");
	check(!file_rename_at(big, root, "Big", root, "big", 0) && !strcmp(big->dentry->name, "BIG"),
	      "a rename to another spelling of the name does nothing");
	check(!file_rename_at(big, root, "big", root, "moved", 0) && found(root, "moved", big->dentry),
	      "the file is renamed by any spelling");
	check(!file_rename_at(small, root, "SMALL", root, "MOVED", 0) && found(root, "MOVED", small->dentry) &&
		      !big->dentry->hashed && big->dentry->deleted,
	      "the name renamed over is gone though it was spelled another way");
	check(file_remove_at(big, root, "moved") == ENOENT, "and its file does not remove the new one");
	check(!file_remove_at(small, root, "moved") && file_lookup(root, &now, "MOVED", FILE_READ) == ENOENT,
	      "the file is removed by any spelling");
	dcache_invalidate(fs);
	fs->drv = driver;
out:
	file_unref(now);
	file_unref(again);
	file_unref(small);
	file_unref(big);
}

/* The longest path there is room for, and one which is longer. */
static void tree_deep(file *root)
{
	enum { levels = 9, part = 100, last = FILE_PATH_MAX - 2 - levels * (part + 1) - 1 };
	file *dirs[levels] = {0}, *fits = NULL, *over = NULL;
	char name[FILE_NAME_MAX], path[FILE_PATH_MAX];
	bool made = true;

	memset(name, 'd', part), name[part] = 0;
	for (unsigned i = 0; i < levels && made; i++)
		made = !file_mkdir(i ? dirs[i - 1] : root, &dirs[i], name, 0700);
	if (!check(made, "make deep folders"))
		goto out;
	memset(name, 'f', last), name[last] = 0;
	if (check(!file_create(dirs[levels - 1], &fits, name, FILE_RW, 0600), "make the deepest file that fits"))
		check(file_get_path(fits, path, sizeof(path)) && strlen(path) == FILE_PATH_MAX - 2,
		      "the longest path is written whole");
	/* Only a component is limited as it is made, unless something then needs the whole path. */
	memset(name, 'g', last + 2), name[last + 2] = 0;
	const int r = file_create(dirs[levels - 1], &over, name, FILE_RW, 0600);
	if (check(!r || r == ENAMETOOLONG, "a file past the limit is made, or refused for its length") && !r) {
		errno = 0;
		check(!file_get_path(over, path, sizeof(path)) && errno == ENAMETOOLONG,
		      "a longer path is refused, not cut");
	}
out:
	/* file_remove() goes by the path, which this one has none of */
	if (over)
		(void)file_remove_kernel(over, dirs[levels - 1], name);
	if (fits)
		(void)file_remove(fits);
	file_unref(over);
	file_unref(fits);
	for (unsigned i = levels; i--;) {
		if (dirs[i])
			(void)file_remove(dirs[i]);
		file_unref(dirs[i]);
	}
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
	tree_moved(root);
	tree_given_name(root);
	tree_jail(root);
	tree_race(fs, root);
	tree_release(fs, root);
	tree_move_over(fs, root);
	tree_move_same(fs, root);
	tree_lookup_race(fs, root);
	tree_spelling(fs, root);
	tree_deep(root);
	tree_nomem(fs, root);
	(void)writeback_global_sync_scope(fs);
	/* Cache entries keep the names they stand for. */
	dcache_invalidate(fs);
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
