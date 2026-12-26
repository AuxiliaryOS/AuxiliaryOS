/*
 *
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Filesystem core internal header
 *
 */

#ifndef _KERNEL_FS_INTERNAL_H
#define _KERNEL_FS_INTERNAL_H
#define TAG "fs"
#include<assert.h>
#include<errno.h>
#include<defines.h>
#include<limits.h>
#include<stdint.h>
#include<stdbool.h>
#include<stddef.h>
#include<stdlib.h>
#include<string.h>
#include<stdio.h>
#include<sys/stat.h>
#include<list.h>
#include<kernel/core/log.h>
#include<kernel/core/kernel.h>
#include<kernel/mm/memory.h>
#include<kernel/core/spinlock.h>
#include<kernel/fs/filesystem.h>
#include<kernel/fs/inode.h>
#include<kernel/fs/dcache.h>
#include<kernel/fs/dentry.h>
#include<kernel/fs/devtmpfs.h>
#include<kernel/security/security.h>

// the driver a handle should be routed through, NULL when it has none
header_func fs_driver*file_driver(file*fo){
	if(unlikely(!fo||!fo->fs))return NULL;
	return fo->fs->drv;
}

/* Drivers with no seek callbacks keep their shared offset in file.pos. */
header_func bool file_has_generic_pos(file*fo){
	fs_driver*drv=file_driver(fo);
	return fo&&!fo->ops&&drv&&!drv->fs_set_pos&&!drv->fs_get_pos;
}

/*
 * Guards file.refcnt and filesystem.refcnt. Tasks run on several cpus, so a
 * plain int++ would lose updates and eventually free an object that live
 * handles still point at. Never held across mm_mem_free(), a driver callback
 * or the recursive unref of a parent.
 */
extern spinlock fs_lock;
extern filesystem*filesystem_cache_ref(filesystem*fs);
extern void filesystem_cache_unref(filesystem*fs);
/* Whether nothing but the caller's own references and caches holds fs. */
extern bool filesystem_unused(filesystem*fs,unsigned own);
/* Consumes one inode reference and one filesystem_cache_ref. */
extern void iput_deferred(struct inode*node);
/* Start a new description at what has already been reported, so that it reports what has not. */
extern void file_writeback_sample(file*fo);
/* The domain fs's writeback runs in, made at the first call; NULL for the shared one. */
extern writeback_domain*filesystem_writeback_domain(filesystem*fs);
/* Whether error means that data was lost; only such an error is recorded. */
extern bool sync_lost_data(int error);
/* A failed write of one file; filesystem.h has the one of the whole file system. */
extern void file_writeback_failed(file*fo,int error);
/* A positive errno fo has not been told of yet, for fsync or for syncfs; one a call. */
extern int file_writeback_check(file*fo);
extern int filesystem_writeback_check(file*fo);
extern int file_write_access_track(file*fo);
extern void file_write_access_drop(file*fo);
extern bool filesystem_has_mount_below(file*fo);

typedef enum mount_guard_kind{
	/* a name on its way out; nothing is mounted on it */
	MOUNT_GUARD_REMOVE,
	/* a rename or move, from path to other, while its driver works */
	MOUNT_GUARD_MOVE,
	/* paths a change of the mounts relies on: no move or removal starts there */
	MOUNT_GUARD_PIN,
}mount_guard_kind;

/*
 * Kept on the stack of the task, with the paths, which a rename or removal at,
 * above or below them waits for: remove_begin and move_begin return EAGAIN,
 * blocked true. For that, read filesystem_mount_remove_ended() before looking,
 * and let go of every lock before filesystem_mount_remove_wait(), which only a
 * fatal signal ends. No mount lock is held while the guarded work runs, so a
 * file system which does not answer keeps only what overlaps its paths waiting.
 * Overlapping is in one mount namespace, or in another one which has the file
 * system being changed at those paths: equal strings alone are nothing.
 */
typedef struct mount_remove_guard{
	struct mount_remove_guard*next;
	struct task*owner;
	const char*path,*name,*other;
	/* Referenced; NULL, when none could be had, overlaps every other. */
	struct mnt_namespace*ns;
	/* Whose names a removal or move changes. */
	filesystem*fs;
	dev_t dev,parent_dev;
	uint64_t ino,parent_ino;
	file_type type;
	mount_guard_kind kind;
	/* A move guard of a mount waiting for its file system: unmounts do not wait for it. */
	bool mounting;
}mount_remove_guard;

extern int filesystem_mount_path_remove_begin(file*fo,const char*path,mount_remove_guard*guard);
extern int filesystem_mount_path_move_begin(file*fo,const char*from,const char*to,mount_remove_guard*guard);
/*
 * Pins the paths, then waits for the moves already there. With refuse, one below
 * path is EBUSY at once, as for the unmount of what is being renamed in. With
 * past_mounts, for unmounts and pivot_root, a mount under way is not waited for:
 * its entry in the table answers, and the source of a bind under way is EBUSY.
 */
extern int filesystem_mount_path_pin(
	const char*path,const char*other,bool refuse,bool past_mounts,mount_remove_guard*guard
);
/* Ends a guard of any kind. */
extern void filesystem_mount_path_remove_end(mount_remove_guard*guard);
extern bool filesystem_mount_remove_file_blocked(file*fo);
extern bool filesystem_mount_remove_path_blocked(const char*path);
extern unsigned filesystem_mount_remove_ended(void);
extern int filesystem_mount_remove_wait(unsigned ended);

// what a new file starts as: its owner, mode and lists, see perm.c
typedef struct file_create_perm{
	file_perm perm;
	// a new folder's default list, its parent's
	struct perm_acl*dflt;
	/*
	 * The set-id bits a file asks for, kept out of the mode it is made
	 * with: until its owner is set it is root's, and must not be a root
	 * program meanwhile. They go with its owner, where owners are kept.
	 */
	mode_t setid;
}file_create_perm;

/*
 * Before making a name in parent: write and search permission on it, and
 * the owner, mode and lists the new file gets, mode then being what to
 * make it with. Once it is made, or not, file_create_end gives it the
 * rest and lets fn go; fo NULL only lets go.
 */
extern int file_create_begin(file*parent,file_flag flag,mode_t mode,bool folder,file_create_perm*fn);
extern void file_create_end(file*fo,file_create_perm*fn);

// whether the current task may take fo out of its folder dir
extern int file_may_delete(file*dir,file*fo);

extern int file_url_open_mode(
	file**out,const char*url,file_flag flag,mode_t mode
);
/* Drop a filesystem kept mounted by URL access; EINVAL when fs is not one. */
extern int file_url_umount(filesystem*fs);
extern int file_open_from_root(
	file*root,file**out,const char*path,file_flag flag
);
extern int filesystem_mount_path_still_valid(file*at,const char*path,bool nofollow);
extern bool filesystem_mount_path_is_ancestor(const char*parent,const char*path);
/* Whether any namespace has a mount on at, or a bind which shows it. */
extern bool filesystem_mount_shows_file(file*at);
extern int filesystem_mount_path_trybegin(void);
/* Sets the mounts a namespace may have and returns what it was. */
extern uint64_t filesystem_mount_limit_swap(uint64_t limit);
typedef void(*filesystem_umount_sync_test_hook)(void*);
extern void filesystem_set_umount_sync_test_hook(
	filesystem_umount_sync_test_hook hook,void*context
);
typedef void(*filesystem_mount_move_commit_test_hook)(void*);
extern void filesystem_set_mount_move_commit_test_hook(
	filesystem_mount_move_commit_test_hook hook,void*context
);
typedef int(*filesystem_move_commit_test_hook)(void*,size_t);
extern void filesystem_set_move_commit_test_hook(
	filesystem_move_commit_test_hook hook,void*context
);
typedef void(*filesystem_umount_detach_test_hook)(void*);
extern void filesystem_set_umount_detach_test_hook(
	filesystem_umount_detach_test_hook hook,void*context
);
/* Test-only: called where a mount waits for a file system, fs_mount or a recursive bind's walk. */
typedef void(*filesystem_mount_driver_test_hook)(void*);
extern void filesystem_set_mount_driver_test_hook(filesystem_mount_driver_test_hook hook,void*context);
/* Test-only: called once a mount has the name it goes on, before it is there. */
typedef void(*filesystem_mount_point_test_hook)(void*);
extern void filesystem_set_mount_point_test_hook(filesystem_mount_point_test_hook hook,void*context);
/* Test-only normalized view of every mount edge in the current namespace. */
typedef struct filesystem_mount_tree_snapshot filesystem_mount_tree_snapshot;
extern filesystem_mount_tree_snapshot*filesystem_mount_tree_snapshot_take(void);
extern bool filesystem_mount_tree_snapshot_same(
	const filesystem_mount_tree_snapshot*left,
	const filesystem_mount_tree_snapshot*right
);
extern size_t filesystem_mount_tree_snapshot_count(
	const filesystem_mount_tree_snapshot*snapshot
);
extern void filesystem_mount_tree_snapshot_free(
	filesystem_mount_tree_snapshot*snapshot
);
typedef void(*file_open_retry_test_hook)(void*);
extern void file_open_set_retry_test_hook(
	file_open_retry_test_hook hook,void*context
);
extern void filesystem_mount_restart_mark(void);
extern void filesystem_mount_restart_block_begin(void);
extern void filesystem_mount_restart_block_end(void);
extern int filesystem_mount_move_path_create_check(file*parent,const char*name);
typedef void(*filesystem_mount_restart_test_hook)(void*);
extern void filesystem_set_mount_restart_test_hook(
	filesystem_mount_restart_test_hook hook,void*context
);
typedef void(*filesystem_mount_restart_expired_test_hook)(void*,uint64_t,uint64_t);
extern void filesystem_set_mount_restart_expired_test_hook(
	filesystem_mount_restart_expired_test_hook hook,void*context
);
typedef void(*file_create_test_hook)(void*);
extern void file_create_set_test_hook(file_create_test_hook hook,void*context);
typedef void(*file_create_conflict_test_hook)(void*);
extern void file_create_set_conflict_test_hook(
	file_create_conflict_test_hook hook,void*context
);
extern void file_create_run_conflict_test(void);
extern void file_create_run_failed_test(file*fo);
extern int file_create_finish(file*fo,file*parent);
/* Whether fo is what its mount is entered by, not a name below that. */
extern bool file_is_mount_root(file*fo);
/* The first such of fo and the folders above its handle, NULL for a circle. */
extern file*file_mount_top(file*fo);
extern int file_get_place(file*fo,file**parent,char name[FILE_NAME_MAX]);
/*
 * A reference of what the mount fo is the root of is on, if that is in the
 * mount of the folder fo was opened in, or else NULL.
 */
extern struct fs_dentry*file_mount_point(file*fo);
/*
 * Puts the names the mount fo is the root of is reached by before *at, up to
 * root if that is not NULL, as dentry_prepend does. Without done, nothing was
 * put there: the mount is in no namespace, or not below root.
 */
extern int mount_prepend_path(file*fo,file*root,char*out,size_t*at,size_t low,bool*done);
extern int namespace_add_begin(file*dir);
typedef void(*file_create_failed_test_hook)(void*,file*);
extern void file_create_set_failed_test_hook(
	file_create_failed_test_hook hook,void*context
);
typedef void(*file_rename_target_test_hook)(void*);
extern void file_remove_set_test_hook(
	file_rename_target_test_hook hook,void*context
);
extern void file_rename_target_set_test_hook(
	file_rename_target_test_hook hook,void*context
);
extern int filesystem_lookup_mount_checked(const char*path,filesystem**out);
extern int filesystem_lookup_file_mount(
	const char*path,struct mount_entry**mount,filesystem**fs,file**alias
);
extern struct mount_entry*file_mount_ref(struct mount_entry*mount);
extern void file_mount_put(struct mount_entry*mount);
extern uint64_t file_mount_id(const struct mount_entry*mount);
extern void file_set_mount(file*fo,struct mount_entry*mount);
extern file*file_new_mount_view(file*source,struct mount_entry*mount);
extern int file_mount_writer_get(file*fo);
extern void file_mount_writer_put(file*fo);

typedef struct mount_move_plan mount_move_plan;
/*
 * fo is to be name in folder, or to change places with exchange, which is that,
 * unless NULL. from and to are its paths. *plan is to be released even on
 * failure; commit or cancel only one which succeeded.
 */
extern int filesystem_mount_move_prepare(
	file*fo,file*folder,const char*name,const char*from,const char*to,
	file*exchange,mount_move_plan**plan
);
/*
 * dentry_replace, unless anything is mounted, in any namespace, on d or on a name
 * below it: that would not follow a rename of the new one. No mount gets there
 * in between.
 */
extern bool filesystem_replace_dentry(
	struct fs_dentry*d,struct fs_dentry**parent,char name[FILE_NAME_MAX]
);
extern void filesystem_mount_move_commit(mount_move_plan*plan);
extern void filesystem_mount_move_cancel(mount_move_plan*plan);
extern void filesystem_mount_move_release(mount_move_plan*plan);

#endif
