/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * The names files are known by
 *
 * One dentry stands for a name in a folder, shared by every file reached by
 * it. A rename moves it and a removal takes it out of the lookup, so that each
 * of those files finds the name as it is now. Only tests read it so far,
 * file->parent and file->name still stand.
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
/* Dentries of fs which are still referenced. */
extern size_t dentry_count(filesystem*fs);
extern void dentry_set_test_fail(bool fail);
#endif
