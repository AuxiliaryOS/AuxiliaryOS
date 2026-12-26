/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * The names files are known by
 *
 * One dentry stands for a name in a folder, shared by every file reached by
 * it. A rename moves it and a removal takes it out of the lookup, so that each
 * of those files finds the name as it is now. Paths and ".." are read from it.
 * Drivers still use file->parent and file->name, which a rename through another
 * handle leaves behind; such a handle renames and removes no name.
 *
 * The inode of a dentry is released with its last reference, which may evict
 * it: no spinlock may be held then, and no namespace_lock unless said here.
 */

#ifndef KERNEL_FS_DENTRY_H
#define KERNEL_FS_DENTRY_H
#include<kernel/fs/inode.h>

struct fs_dentry{
	filesystem*sb;
	/* Holds a reference, NULL for the root of its file system. */
	struct fs_dentry*parent;
	/* Holds a reference, from the first file of the name which had one. */
	struct inode*inode;
	struct fs_dentry*hash_next;
	uint64_t hash;
	unsigned refs;
	/* Whether a lookup finds it, and whether its name was removed. */
	bool hashed,deleted;
	char name[FILE_NAME_MAX];
};

/* The dentry of name in parent, NULL parent for the root; NULL if out of memory. */
extern struct fs_dentry*dentry_get(filesystem*sb,struct fs_dentry*parent,const char*name);
extern struct fs_dentry*dentry_ref(struct fs_dentry*d);
extern void dentry_put(struct fs_dentry*d);
/* The dentry of fo, made if it has none yet; fo keeps the reference. */
extern struct fs_dentry*dentry_of(file*fo);
/*
 * Under the namespace_lock of the file system, once its driver did the same.
 * None of the three allocates, and none releases a reference.
 */
extern void dentry_unlink(struct fs_dentry*d);
/* Returns the folder d was in, whose reference the caller puts once unlocked. */
extern struct fs_dentry*dentry_move(struct fs_dentry*d,struct fs_dentry*parent,const char*name);
extern void dentry_exchange(struct fs_dentry*a,struct fs_dentry*b);
/* fo, found by the name of its dentry, has node; safe under namespace_lock. */
extern void dentry_set_inode(file*fo,struct inode*node);
/* The same as dentry_put where the caller holds locks, which puts eviction off. */
extern void dentry_put_deferred(struct fs_dentry*d);
/*
 * Readers of where a name is now, which no rename changes under them.
 *
 * dentry_prepend puts "/name" of d and of each folder above it before *at in
 * out, not going below low, up to but without top, or to the root of the file
 * system for a NULL top. It stops early at root, saying so in at_root. ENOENT
 * if top is not above d, ENAMETOOLONG if it does not fit.
 */
extern int dentry_prepend(
	struct fs_dentry*d,const struct fs_dentry*top,const struct fs_dentry*root,
	char*out,size_t*at,size_t low,bool*at_root
);
/* 1 if a folder above d, up to top, is root or has node; -1 if top is not above d. */
extern int dentry_within(
	struct fs_dentry*d,const struct fs_dentry*top,
	const struct fs_dentry*root,const struct inode*node
);
/*
 * Whether d is folder or below it. Looks no further up than FILE_PATH_MAX names,
 * which no mount point has more of: a bind shows a path of half as many at most,
 * and the folder it shows has as many above it.
 */
extern bool dentry_below(const struct fs_dentry*d,const struct fs_dentry*folder);
/* Whether a walk from the root of its file system gets to d; true for NULL. No further up either. */
extern bool dentry_attached(const struct fs_dentry*d);
/*
 * Takes d out of the lookup for another dentry to have its name, and tells where
 * it was; the caller puts *parent. False for a root or what has no name any more.
 * Only for filesystem_replace_dentry, which sees that nothing is mounted there.
 */
extern bool dentry_replace(struct fs_dentry*d,struct fs_dentry**parent,char name[FILE_NAME_MAX]);
/* A reference of the folder d is in, NULL for a root. */
extern struct fs_dentry*dentry_ref_parent(struct fs_dentry*d);
/* Copies the name d has now. */
extern void dentry_name(struct fs_dentry*d,char out[FILE_NAME_MAX]);
/* Whether a lookup of name in parent finds d. */
extern bool dentry_named(struct fs_dentry*d,const struct fs_dentry*parent,const char*name);
/* Dentries of fs which are still referenced. */
extern size_t dentry_count(filesystem*fs);
extern void dentry_set_test_fail(bool fail);
#endif
