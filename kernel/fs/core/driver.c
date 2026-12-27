/*
 *
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Filesystem driver registry and mounting
 *
 */

#include"fs.h"
#include<limits.h>
#include<kernel/core/cmdline.h>
#include<kernel/fs/buffer.h>
#include<kernel/fs/inode.h>
#include<kernel/fs/mount-generation.h>
#include<kernel/ns/mnt.h>
#include<kernel/task/fs.h>
#include<kernel/task/sync.h>
#include<kernel/task/task-api.h>
#include<kernel/task/wait-event.h>
#include<kernel/time/timer.h>
#include<kernel/storage/block-registry.h>
#include<kernel/mm/memory.h>

typedef struct fs_driver_entry{
	list list;
	fs_driver*drv;
}fs_driver_entry;

static list*fs_drivers=NULL;
static spinlock drv_lock=spinlock_initiator;
static uint64_t drv_generation=1;

static fs_driver*lookup_locked(const char*name){
	list*l;
	if((l=list_first(fs_drivers)))do{
		container_val(e,l,fs_driver_entry,list);
		if(unlikely(!e->drv))continue;
		if(strncmp(e->drv->name,name,sizeof(e->drv->name))!=0)continue;
		return e->drv;
	}while((l=list_next(l)));
	return NULL;
}

int fs_driver_register(fs_driver*drv){
	fs_driver_entry*e;
	if(unlikely(!drv||!drv->name[0]))RET(EINVAL);
	// a driver that cannot look anything up is of no use to the core
	if(unlikely(!drv->fs_open))RET(EINVAL);
	spinlock_lock(&drv_lock);
	if(unlikely(lookup_locked(drv->name))){
		spinlock_unlock(&drv_lock);
		RET(EEXIST);
	}
	if(unlikely(!(e=zalloc(sizeof(fs_driver_entry))))){
		spinlock_unlock(&drv_lock);
		RET(ENOMEM);
	}
	e->drv=drv;
	list_obj_add(&fs_drivers,&e->list);
	drv_generation++;
	spinlock_unlock(&drv_lock);
	log_verb("registered filesystem driver %s",drv->name);
	return 0;
}

uint64_t fs_driver_generation(void){
	uint64_t generation;
	spinlock_lock(&drv_lock);
	generation=drv_generation;
	spinlock_unlock(&drv_lock);
	return generation;
}

fs_driver*fs_driver_lookup(const char*name){
	fs_driver*drv;
	if(unlikely(!name||!name[0]))EPRET(EINVAL);
	spinlock_lock(&drv_lock);
	drv=lookup_locked(name);
	spinlock_unlock(&drv_lock);
	if(unlikely(!drv))EPRET(ENODEV);
	return drv;
}

int fs_driver_snapshot(
	fs_driver**out,size_t cap,size_t*written,size_t*total
){
	list*l;
	size_t count=0,copied=0;
	if(unlikely(!written||!total||(!out&&cap)))RET(EINVAL);
	*written=0,*total=0;
	spinlock_lock(&drv_lock);
	if((l=list_first(fs_drivers)))do{
		container_val(e,l,fs_driver_entry,list);
		if(unlikely(!e->drv))continue;
		if(copied<cap)out[copied++]=e->drv;
		count++;
	}while((l=list_next(l)));
	spinlock_unlock(&drv_lock);
	*written=copied,*total=count;
	return 0;
}

void fs_driver_dump(void){
	list*l;
	size_t cnt=0;
	spinlock_lock(&drv_lock);
	if((l=list_first(fs_drivers)))do{
		container_val(e,l,fs_driver_entry,list);
		if(unlikely(!e->drv))continue;
		cnt++;
		log_info("filesystem driver %s",e->drv->name);
	}while((l=list_next(l)));
	spinlock_unlock(&drv_lock);
	log_info("%"FMT_S" filesystem drivers registered",cnt);
}

/*
 * Mounts are recorded against the resolved path of the mount point, not
 * against a particular file object. There is no dentry cache, so every
 * lookup builds fresh objects from the parent's driver; keying on the path
 * is what lets file_lookup() notice that a folder it just resolved is a
 * mount point and redirect into the mounted filesystem instead.
 */
/* Where an entry is, by what a rename does not change. mount_lock, once it is on a list. */
typedef struct mount_anchor{
	/* The entry whose files it is mounted on, NULL for "/". Referenced. */
	struct mount_entry*parent;
	/* The name it covers, NULL for "/". Referenced, and its file system as a cache does. */
	struct fs_dentry*point;
	/* The folder of its file system which a bind shows, NULL for the top. Referenced. */
	struct fs_dentry*top;
}mount_anchor;

/* Where a mount point is, which a rename by another handle does not tell its own. */
typedef struct mount_place{
	file*parent;
	char name[FILE_NAME_MAX];
	/* What a walk of its path came to, held as the point of an anchor; NULL without one. */
	struct fs_dentry*walked;
	/* Its name went over to another dentry before the mount was there. */
	bool gone;
}mount_place;

typedef struct mount_entry{
	list list;
	mount_anchor anchor;
	/* The others mounted on names of the same file system. */
	struct mount_entry*point_prev,*point_next;
	unsigned refs;
	unsigned writers;
	char path[FILE_PATH_MAX];
	/* The folder of fs which shows at path, "" for its top. */
	char root[FILE_PATH_MAX];
	/* The namespace whose list it is on, NULL once it is on none. */
	mnt_namespace*ns;
	/* For a copy of the namespace, under mount_lock: the entry's own copy. */
	struct mount_entry*copy;
	filesystem*fs;
	/* Identity of this mount edge, distinct for every bind alias. */
	uint64_t id;
	/* Bind alias root, referenced; NULL for an ordinary mount. */
	file*alias;
	/* Per-mount flags; a bind may differ from its superblock's first edge. */
	uint64_t flags;
	/* Covered inode identity, independent of this namespace's path string. */
	dev_t target_dev;
	uint64_t target_ino;
	file_type target_type;
	dev_t target_parent_dev;
	uint64_t target_parent_ino;
	char target_name[FILE_NAME_MAX];
	/* MS_PRIVATE or MS_UNBINDABLE; peer propagation is not implemented. */
	unsigned propagation;
	/* The first MNT_EXPIRE probe leaves this set for the second call. */
	bool expired;
	bool mounting;
	/* Only this task may cross edges while a bind tree is being assembled. */
	task*activating_owner;
	bool unmounting;
	bool shutting_down;
	/* This namespace created the edge and owns the filesystem's mount link. */
	bool owner;
	/* Mount-point reference detached with the namespace, freed outside lock. */
	file*detached;
}mount_entry;

static mount_entry*mount_entry_new(void){
	mount_entry*e=zalloc(sizeof(*e));
	if(e)e->refs=1;
	return e;
}

mount_entry*file_mount_ref(mount_entry*e){
	if(e)__atomic_add_fetch(&e->refs,1,__ATOMIC_RELAXED);
	return e;
}

void file_mount_put(mount_entry*e){
	if(e&&!__atomic_sub_fetch(&e->refs,1,__ATOMIC_ACQ_REL))free(e);
}

uint64_t file_mount_id(const mount_entry*e){
	return e?e->id:0;
}

bool filesystem_gone(const filesystem*fs){
	return fs&&fs->drv&&fs->drv->requires_device&&fs->source&&blk_disk_is_gone(fs->source);
}

static uint64_t filesystem_policy_flags(const filesystem*fs){
	uint64_t flags;
	if(unlikely(!fs))return 0;
	flags=fs->fixed_flags;
	if(fs->mount_readonly||__atomic_load_n(&fs->fs_readonly,__ATOMIC_RELAXED)||
	   __atomic_load_n(&fs->write_stopped,__ATOMIC_ACQUIRE)||
	   __atomic_load_n(&fs->poisoned,__ATOMIC_ACQUIRE)||
	   filesystem_gone(fs))flags|=MS_RDONLY;
	return flags;
}

uint64_t file_mount_flags(const file*fo){
	if(!fo||!fo->fs)return 0;
	if(!fo->mount)return fo->fs->mount_flags|filesystem_policy_flags(fo->fs);
	return __atomic_load_n(&fo->mount->flags,__ATOMIC_RELAXED)|
		filesystem_policy_flags(fo->fs);
}

uint64_t filesystem_mount_flags(file*fo){
	if(!fo||!fo->fs)return 0;
	return file_mount_flags(fo);
}

static bool filesystem_options_has(const char*options,const char*name){
	size_t length;
	const char*at=options;
	if(!options||!name||!name[0])return false;
	length=strlen(name);
	while(at&&*at){
		const char*end=strchr(at,',');
		size_t current=end?(size_t)(end-at):strlen(at);
		if(current==length&&!memcmp(at,name,length))return true;
		at=end?end+1:NULL;
	}
	return false;
}

bool filesystem_mount_has_option(const filesystem*fs,const char*option){
	return fs&&filesystem_options_has(fs->mount_options,option);
}

bool filesystem_write_requested(const filesystem*fs){
	if(unlikely(!fs||!fs->drv))return false;
	if(fs->write_gate_required&&!filesystem_write_required(fs))return false;
	if(fs->mount_flags&MS_RDONLY||fs->request_flags&MS_RDONLY||
	   fs->fixed_flags&MS_RDONLY||
	   __atomic_load_n(&fs->fs_readonly,__ATOMIC_RELAXED)||
	   __atomic_load_n(&fs->write_stopped,__ATOMIC_ACQUIRE)||
	   __atomic_load_n(&fs->poisoned,__ATOMIC_ACQUIRE))return false;
	if(filesystem_mount_has_option(fs,"ro"))return false;
	return true;
}

bool filesystem_write_required(const filesystem*fs){
	return fs&&(fs->explicit_rw||filesystem_mount_has_option(fs,"rw"));
}

int filesystem_write_gate_check(filesystem*fs){
	const fs_write_gate*gate;
	fs_write_features actual;
	fs_driver*drv;
	gendisk*disk;
	int r;
	if(unlikely(!fs||!(drv=fs->drv)))RET(EINVAL);
	__atomic_store_n(&fs->write_admitted,false,__ATOMIC_RELEASE);
	if(!filesystem_write_requested(fs))RET(EROFS);
	if(unlikely(!(gate=drv->write_gate)||!fs_driver_writable(drv)))RET(EROFS);
	if(drv->requires_device){
		if(unlikely(!(disk=fs->source)))RET(ENODEV);
		if(blk_disk_read_only(disk))RET(EROFS);
		if(!gate->exclusive_claim(fs))RET(EROFS);
	}
	memzero(&actual,sizeof(actual));
	if((r=gate->snapshot(fs,&actual)))RET(r);
	for(unsigned i=0;i<FS_WRITE_FEATURE_WORDS;i++)
		if(actual.word[i]&~gate->writable.word[i])RET(EROFS);
	if((r=gate->check(fs)))RET(r);
	__atomic_store_n(&fs->write_admitted,true,__ATOMIC_RELEASE);
	return 0;
}

void filesystem_write_fallback(filesystem*fs){
	if(unlikely(!fs))return;
	__atomic_store_n(&fs->write_stopped,true,__ATOMIC_RELEASE);
	__atomic_store_n(&fs->write_admitted,false,__ATOMIC_RELEASE);
	fs->mount_flags|=MS_RDONLY;
	fs->request_flags|=MS_RDONLY;
	fs->fixed_flags|=MS_RDONLY;
}

int filesystem_write_fallback_driver(filesystem*fs){
	const fs_write_gate*gate=fs&&fs->drv?fs->drv->write_gate:NULL;
	filesystem_write_fallback(fs);
	return gate&&gate->fallback?gate->fallback(fs):0;
}

static bool filesystem_write_fatal(int error){
	return error==EIO||error==EUCLEAN||error==EBADMSG||
		error==ENOTRECOVERABLE;
}

void filesystem_write_failed(filesystem*fs,int error){
	bool first;
	if(unlikely(!fs||!error))return;
	/* Only mounts admitted through the block write gate track fatal errors. */
	if(!fs->write_gate_required)return;
	if(error==EROFS){
		__atomic_store_n(&fs->write_admitted,false,__ATOMIC_RELEASE);
		__atomic_store_n(&fs->write_stopped,true,__ATOMIC_RELEASE);
		__atomic_store_n(&fs->fs_readonly,true,__ATOMIC_RELEASE);
		fs->mount_flags|=MS_RDONLY;
		return;
	}
	if(!filesystem_write_fatal(error))return;
	first=!__atomic_exchange_n(&fs->poisoned,true,__ATOMIC_ACQ_REL);
	/* Its dirty data is never written now, and later calls only find it read-only. */
	if(first)filesystem_writeback_failed(fs,error);
	__atomic_store_n(&fs->write_admitted,false,__ATOMIC_RELEASE);
	__atomic_store_n(&fs->write_stopped,true,__ATOMIC_RELEASE);
	__atomic_store_n(&fs->fs_readonly,true,__ATOMIC_RELEASE);
	fs->fixed_flags|=MS_RDONLY;
	fs->mount_flags|=MS_RDONLY;
	if(first){
		const fs_write_gate*gate=fs->drv?fs->drv->write_gate:NULL;
		if(gate&&gate->fallback)(void)gate->fallback(fs);
		file_mapping_invalidate_fs(fs,MS_RDONLY);
		log_error("filesystem %s poisoned after write error %s",
			fs->name[0]?fs->name:"?",strerror(error));
	}
}

static spinlock mount_lock=spinlock_initiator;
static mutex mount_path_lock=mutex_initiator("mount-path");
static uint64_t next_mount_id=(UL(1)<<31)+1;
static uint64_t mount_generation=1;

/* How many mounts one namespace takes; lowering it keeps those which are there. */
static uint64_t mount_max=100000;
REGISTER_EARLY_CMDLINE(mount_max){
	.key="mount_max=",.type=cmd_cb_unsigned,
	.target.ptr=&mount_max,.val_len=sizeof(mount_max),
	.min.uint64=1,.max.uint64=UINT32_MAX,
};

uint64_t filesystem_mount_limit_swap(uint64_t limit){
	return __atomic_exchange_n(&mount_max,limit,__ATOMIC_RELAXED);
}

static size_t mount_count_locked(mnt_namespace*ns){
	return ns?ns->mount_count:0;
}

static filesystem_mount_point_test_hook mount_point_test_hook;
static void*mount_point_test_context;

/*
 * What mounting on target needs, taken before any lock: source is what a bind
 * shows, NULL for another mount. Its parent is only known under mount_lock, and
 * only there whether point still has its name: dentry_attached tells.
 */
static int mount_anchor_get(
	mount_anchor*anchor,const char*path,file*target,const mount_place*place,file*source
){
	struct fs_dentry*top=NULL,*point=NULL;
	*anchor=(mount_anchor){0};
	if(source&&unlikely(!(top=dentry_of(source))))RET(ENOMEM);
	// what is mounted on "/" is not to keep the root it covers
	if(path[1]&&unlikely(!(point=dentry_of(target))))RET(ENOMEM);
	// the name went over to another dentry since target was opened
	if(point&&place&&place->walked&&!dentry_attached(point))point=place->walked;
	anchor->top=dentry_ref(top);
	if(point)filesystem_cache_ref(point->sb),anchor->point=dentry_ref(point);
	if(mount_point_test_hook)mount_point_test_hook(mount_point_test_context);
	return 0;
}

/* Without a spinlock held, and before the reference of the mounted file system is dropped. */
static void mount_anchor_put(mount_anchor*anchor){
	filesystem*fs=anchor->point?anchor->point->sb:NULL;
	dentry_put(anchor->top);
	dentry_put(anchor->point);
	if(fs)filesystem_cache_unref(fs);
	file_mount_put(anchor->parent);
	*anchor=(mount_anchor){0};
}

static void mount_point_link_locked(mount_entry*entry){
	filesystem*fs=entry->anchor.point?entry->anchor.point->sb:NULL;
	if(!fs)return;
	entry->point_prev=NULL,entry->point_next=fs->mount_points;
	if(entry->point_next)entry->point_next->point_prev=entry;
	fs->mount_points=entry;
}

static void mount_point_unlink_locked(mount_entry*entry){
	if(!entry->anchor.point)return;
	if(entry->point_prev)entry->point_prev->point_next=entry->point_next;
	else entry->anchor.point->sb->mount_points=entry->point_next;
	if(entry->point_next)entry->point_next->point_prev=entry->point_prev;
	entry->point_prev=entry->point_next=NULL;
}

/* Every entry of a namespace goes on and off its list through these. */
static void mount_list_add_locked(mnt_namespace*ns,mount_entry*entry){
	list_obj_add(&ns->mounts,&entry->list);
	entry->ns=ns;
	ns->mount_count++;
	mount_point_link_locked(entry);
}

/* The caller puts its anchor once it has let go of mount_lock. */
static void mount_list_del_locked(mnt_namespace*ns,mount_entry*entry){
	list_obj_strip(&ns->mounts,&entry->list);
	entry->ns=NULL;
	ns->mount_count--;
	mount_point_unlink_locked(entry);
}

/*
 * A mount takes its places before it does any work, so that adding the entries
 * cannot fail. Those which are not used are given back.
 */
static int mount_reserve(mnt_namespace*ns,size_t count){
	int r=0;
	spinlock_lock(&mount_lock);
	const uint64_t max=__atomic_load_n(&mount_max,__ATOMIC_RELAXED);
	const uint64_t used=(uint64_t)ns->mount_count+ns->mount_reserved;
	if(used>max||count>max-used)r=ENOSPC;
	else ns->mount_reserved+=count;
	spinlock_unlock(&mount_lock);
	return r;
}

static void mount_unreserve(mnt_namespace*ns,size_t count){
	spinlock_lock(&mount_lock);
	ns->mount_reserved-=count;
	spinlock_unlock(&mount_lock);
}
#ifdef CONFIG_FULL_SELFTEST
static filesystem_mutation_test_hook mutation_test_hook;
static filesystem_sync_test_hook sync_test_hook;
#endif
/* A move of mount paths under way, which path walks under either wait for. */
typedef struct mount_move_mark{
	struct mount_move_mark*next;
	uint64_t id;
	/* From path to other; a rename is a MOVE, a PIN stays in its namespace. */
	mount_remove_guard what;
	/* What MS_MOVE is about to mount on, until it did. */
	const struct fs_dentry*point;
	bool active;
}mount_move_mark;
static mount_move_mark*mount_moves;
static uint64_t mount_move_id;
static wait_queue mount_move_wait=wait_queue_initiator("mount-move");
static mount_remove_guard*mount_remove_guards;
static unsigned mount_remove_count;
static wait_queue mount_remove_queue=wait_queue_initiator("mount-remove");
static filesystem_umount_sync_test_hook umount_sync_test_hook;
static void*umount_sync_test_context;
static filesystem_mount_restart_test_hook mount_restart_test_hook;
static void*mount_restart_test_context;
static filesystem_mount_restart_expired_test_hook mount_restart_expired_test_hook;
static void*mount_restart_expired_test_context;
static filesystem_move_commit_test_hook move_commit_test_hook;
static void*move_commit_test_context;
static filesystem_umount_detach_test_hook umount_detach_test_hook;
static void*umount_detach_test_context;
static filesystem_mount_driver_test_hook mount_driver_test_hook;
static void*mount_driver_test_context;
static bool mount_move_path_blocked_locked(mnt_namespace*ns,const char*path);
static bool mount_identity_overlaps_locked(const mount_remove_guard*a,const mount_remove_guard*b);
static bool mount_overlaps_unmount_locked(mnt_namespace*ns,const char*path);
static bool mount_remove_entry_blocked_locked(mount_entry*entry);

void filesystem_set_umount_sync_test_hook(
	filesystem_umount_sync_test_hook hook,void*context
){
	umount_sync_test_hook=hook;
	umount_sync_test_context=context;
}

void filesystem_set_mount_restart_test_hook(
	filesystem_mount_restart_test_hook hook,void*context
){
	mount_restart_test_hook=hook;
	mount_restart_test_context=context;
}

void filesystem_set_mount_restart_expired_test_hook(
	filesystem_mount_restart_expired_test_hook hook,void*context
){
	mount_restart_expired_test_hook=hook;
	mount_restart_expired_test_context=context;
}

void filesystem_set_move_commit_test_hook(
	filesystem_move_commit_test_hook hook,void*context
){
	move_commit_test_hook=hook;
	move_commit_test_context=context;
}

/* mount_lock is held; mark, from and to stay until mount_move_end(). */
static void mount_move_begin_locked(
	mount_move_mark*mark,mount_guard_kind kind,mnt_namespace*ns,filesystem*fs,
	const char*from,const char*to
){
	ns_get(&ns->ns);
	*mark=(mount_move_mark){.next=mount_moves,.id=++mount_move_id,.active=true,.what={
		.owner=task_current(),.ns=ns,.fs=fs,.path=from,.other=to,.kind=kind,
	}};
	mount_moves=mark;
}

static void mount_move_end(mount_move_mark*mark){
	mount_move_mark**at;
	if(!mark->active)return;
	spinlock_lock(&mount_lock);
	for(at=&mount_moves;*at&&*at!=mark;at=&(*at)->next);
	if(*at)*at=mark->next;
	mark->active=false;
	spinlock_unlock(&mount_lock);
	wait_queue_wake_all(&mount_move_wait);
	// releasing it takes mount_lock
	ns_put(&mark->what.ns->ns);
}

void filesystem_set_umount_detach_test_hook(
	filesystem_umount_detach_test_hook hook,void*context
){
	umount_detach_test_hook=hook;
	umount_detach_test_context=context;
}

void filesystem_set_mount_driver_test_hook(filesystem_mount_driver_test_hook hook,void*context){
	mount_driver_test_context=context;
	mount_driver_test_hook=hook;
}

void filesystem_set_mount_point_test_hook(filesystem_mount_point_test_hook hook,void*context){
	mount_point_test_context=context;
	mount_point_test_hook=hook;
}

int filesystem_mount_path_begin(void){
	return mutex_lock_uninterruptible(&mount_path_lock);
}

int filesystem_mount_path_trybegin(void){
	return mutex_trylock(&mount_path_lock);
}

void filesystem_mount_path_end(void){
	mutex_unlock(&mount_path_lock);
}

uint64_t filesystem_mount_generation(void){
	uint64_t generation;
	spinlock_lock(&mount_lock);
	generation=mount_generation;
	spinlock_unlock(&mount_lock);
	return generation;
}

static void notify_mount_change(void){
	FOREACH_INITDATA(INITDATA_FS_MOUNT_OBSERVER,item){
		filesystem_mount_observer observer=item.data->value;
		observer();
	}
}

void filesystem_mount_notify_change(void){
	spinlock_lock(&mount_lock);
	mount_generation++;
	spinlock_unlock(&mount_lock);
	notify_mount_change();
}

static mount_entry*mount_lookup_locked(mnt_namespace*ns,const char*path){
	list*l;
	if(ns&&(l=list_first(ns->mounts)))do{
		container_val(e,l,mount_entry,list);
		if(strncmp(e->path,path,sizeof(e->path))!=0)continue;
		return e;
	}while((l=list_next(l)));
	return NULL;
}

static file*mount_entry_root_locked(mount_entry*entry){
	if(unlikely(!entry))return NULL;
	if(entry->alias)return entry->alias->alias_of?:entry->alias;
	return entry->fs?entry->fs->mount:NULL;
}

static bool mount_entry_matches_file_locked(mount_entry*entry,file*fo){
	file*entry_root,*file_root;
	if(unlikely(!entry||!fo))return false;
	if(entry->alias&&fo->mount!=entry)
		return fo->mount_id==entry->id&&
			entry->target_dev==(fo->fs?fo->fs->dev:0)&&
		entry->target_ino==file_inode_number(fo)&&entry->target_type==fo->type;
	if(unlikely(!entry->fs||entry->fs!=fo->fs))return false;
	if(fo->mount_id&&fo->mount_id!=entry->id)return false;
	entry_root=mount_entry_root_locked(entry);
	file_root=fo->alias_of?:fo;
	return entry_root&&file_root&&entry_root->fs==file_root->fs&&
		file_inode_number(entry_root)==file_inode_number(file_root)&&
		entry_root->type==file_root->type;
}

/* The mount fo is the root of, while that is in a namespace; fo has to be the root of one. */
static mount_entry*mount_of_root_locked(const file*fo){
	mount_entry*e=fo->mount;
	return e&&e->ns&&e->fs==fo->fs?e:NULL;
}

/*
 * What to unmount in ns by a handle: the mount it is the root of, wherever that
 * is by now, or the one on it, for the handle a mount point was opened by. path
 * is where it is, for one which belongs to another namespace.
 */
static mount_entry*mount_lookup_file_locked(mnt_namespace*ns,file*at,const char*path){
	mount_entry*on=at->mount;
	if(on&&on->fs==at->fs&&file_is_mount_root(at)){
		if(on->ns==ns)return on;
		// unmounted: what is at the path now is another one
		if(!on->ns)return NULL;
	}else if(at->dentry)for(mount_entry*e=at->dentry->sb->mount_points;e;e=e->point_next)
		if(e->ns==ns&&e->anchor.point==at->dentry&&e->anchor.parent==on)return e;
	return mount_lookup_locked(ns,path);
}

/* Move a handle onto the copied edge with the same path in a new namespace. */
file*file_mount_namespace_rebind(file*fo,mnt_namespace*to){
	mount_entry*e=NULL;
	file*view;
	char path[FILE_PATH_MAX];
	if(unlikely(!fo||!to))return NULL;
	if(!fo->mount&&!file_get_path(fo,path,sizeof(path)))return NULL;
	spinlock_lock(&mount_lock);
	if(fo->mount)e=mount_lookup_locked(to,fo->mount->path);
	else e=mount_lookup_locked(to,path);
	if(e&&!e->mounting&&!e->unmounting)e=file_mount_ref(e);
	else e=NULL;
	spinlock_unlock(&mount_lock);
	if(!e)return NULL;
	view=file_new_mount_view(fo,e);
	file_mount_put(e);
	return view;
}

int file_mount_writer_get(file*fo){
	mount_entry*e;
	int r=0;
	if(!fo)return EINVAL;
	if(!fo->fs)return 0;
	e=fo->mount;
	spinlock_lock(&mount_lock);
	if(file_mount_flags(fo)&MS_RDONLY)r=EROFS;
	else{
		if(e)e->writers++;
		fo->fs->fs_writers++;
	}
	spinlock_unlock(&mount_lock);
	return r;
}

void file_mount_writer_put(file*fo){
	if(!fo||!fo->fs)return;
	mount_entry*e=fo->mount;
	spinlock_lock(&mount_lock);
	if(e){
		PANIC_IF(!e->writers,"unbalanced mount writer");
		e->writers--;
	}
	PANIC_IF(!fo->fs->fs_writers,"unbalanced filesystem writer");
	fo->fs->fs_writers--;
	spinlock_unlock(&mount_lock);
}

#ifdef CONFIG_FULL_SELFTEST
void filesystem_set_mutation_test_hook(filesystem_mutation_test_hook hook)
{
	mutation_test_hook = hook;
}

#ifdef CONFIG_FULL_SELFTEST
void filesystem_set_sync_test_hook(filesystem_sync_test_hook hook){
	sync_test_hook=hook;
}
#endif

void filesystem_test_mutation_hook(file *fo)
{
	if (mutation_test_hook)
		mutation_test_hook(fo);
}
#endif

static mount_entry*mount_lookup_id_locked(
	mnt_namespace*ns,uint64_t id,filesystem*fs
){
	list*l;
	if(ns&&(l=list_first(ns->mounts)))do{
		container_val(e,l,mount_entry,list);
		if(e->id==id&&e->fs==fs)return e;
	}while((l=list_next(l)));
	return NULL;
}

/*
 * Returns a *referenced* filesystem, or NULL. Taking the reference inside the
 * lock is what stops a concurrent umount from freeing it between the lookup
 * and the caller's own ref. The caller owns the reference and must drop it.
 */
static filesystem*mount_lookup_fs_locked(mnt_namespace*ns,const char*path){
	mount_entry*e;
	filesystem*fs=NULL;
	if((e=mount_lookup_locked(ns,path))&&
		(!e->mounting||e->activating_owner==task_current()))
		fs=filesystem_ref(e->fs);
	return fs;
}

static bool mount_path_contains(const char*parent,const char*path){
	size_t len;
	if(unlikely(!parent||!path))return false;
	len=strlen(parent);
	if(!len||strncmp(parent,path,len))return false;
	if(len==1&&parent[0]=='/')return path[0]=='/';
	return path[len]==0||path[len]=='/';
}

/* Whether a walk of path in ns is under what is being moved. */
static bool mount_move_path_blocked_locked(mnt_namespace*ns,const char*path){
	task*current=task_current();
	const mount_remove_guard walk={.ns=ns,.path=path,.kind=MOUNT_GUARD_PIN};
	for(const mount_move_mark*mark=mount_moves;mark;mark=mark->next){
		if(current&&current==mark->what.owner)continue;
		if((mount_path_contains(mark->what.path,path)||mount_path_contains(mark->what.other,path))&&
			mount_identity_overlaps_locked(&mark->what,&walk)){
			// the one a restart of this walk has to wait for
			if(current)current->mount_restart_move=mark->id;
			return true;
		}
	}
	return false;
}

/* The same for the current namespace, mount_lock not held. */
static bool mount_move_path_blocked(const char*path){
	mnt_namespace*ns=mnt_ns_current();
	spinlock_lock(&mount_lock);
	const bool blocked=mount_move_path_blocked_locked(ns,path);
	spinlock_unlock(&mount_lock);
	if(ns)ns_put(&ns->ns);
	return blocked;
}

static bool mount_move_live_locked(uint64_t id){
	for(const mount_move_mark*mark=mount_moves;mark;mark=mark->next)
		if(mark->id==id)return true;
	return false;
}

void filesystem_mount_restart_mark(void){
	task*current=task_current();
	if(unlikely(!current||!current->mount_restart_active||current->mount_restart_block))
		return;
	if(!current->mount_restart_pending){
		current->mount_restart_pending=true;
		if(mount_restart_test_hook)
			mount_restart_test_hook(mount_restart_test_context);
	}
}

void filesystem_mount_restart_block_begin(void){
	task*current=task_current();
	if(current)current->mount_restart_block++;
}

void filesystem_mount_restart_block_end(void){
	task*current=task_current();
	if(current&&current->mount_restart_block)current->mount_restart_block--;
}

fs_mount_restart_action filesystem_mount_restart_retry(uint64_t*deadline){
	fs_mount_restart_action action=FS_MOUNT_RESTART_SKIP;
	uint64_t now;
	int r;
	if(unlikely(!deadline))return action;
	if(unlikely(!sched_can_block())){
		*deadline=0;
		return action;
	}
	/* Only the move which held the walk, not whichever else is under way. */
	task*current=task_current();
	const uint64_t move=current?current->mount_restart_move:0;
	if(current)current->mount_restart_move=0;
	spinlock_lock(&mount_lock);
	if(unlikely(!mount_move_live_locked(move))){
		*deadline=0;
		spinlock_unlock(&mount_lock);
		return action;
	}
	if(!*deadline)*deadline=timer_deadline(timer_read_milliseconds(),1000);
	action=FS_MOUNT_RESTART_WAITED;
	while(mount_move_live_locked(move)){
		now=timer_read_milliseconds();
		if(now>=*deadline){
			action=FS_MOUNT_RESTART_EXPIRED;
			break;
		}
		r=wait_queue_wait_guarded_uninterruptible_timeout(
			&mount_move_wait,&mount_lock,*deadline-now
		);
		if(r==ETIMEDOUT){
			now=timer_read_milliseconds();
			action=mount_move_live_locked(move)?FS_MOUNT_RESTART_EXPIRED:
				FS_MOUNT_RESTART_WAITED;
			break;
		}
		if(r){
			*deadline=0;
			action=FS_MOUNT_RESTART_SKIP;
			break;
		}
	}
	spinlock_unlock(&mount_lock);
	if(action==FS_MOUNT_RESTART_EXPIRED&&mount_restart_expired_test_hook)
		mount_restart_expired_test_hook(mount_restart_expired_test_context,*deadline,now);
	return action;
}

int filesystem_mount_move_path_create_check(file*parent,const char*name){
	char path[FILE_PATH_MAX];
	size_t length;
	int written;
	if(unlikely(!parent||!name||!name[0]||strchr(name,'/')))RET(EINVAL);
	/* Match cross_mount(): an unavailable parent path means no gate here. */
	if(unlikely(!file_get_path(parent,path,sizeof(path))))return 0;
	length=strlen(path);
	if(length==1&&path[0]=='/')
		written=snprintf(path,sizeof(path),"/%s",name);
	else written=snprintf(path+length,sizeof(path)-length,"/%s",name);
	if(written<0||(size_t)written>=sizeof(path)-length){
		/* The parent alone still tells us whether the child is gated. */
		if(!mount_move_path_blocked(path))return 0;
		filesystem_mount_restart_mark();
		return EAGAIN;
	}
	if(!mount_move_path_blocked(path))return 0;
	filesystem_mount_restart_mark();
	return EAGAIN;
}

int filesystem_lookup_file_mount(
	const char*path,mount_entry**mount,filesystem**fs,file**alias
){
	mnt_namespace*ns;
	mount_entry*e;
	int r=0;
	*mount=NULL,*fs=NULL,*alias=NULL;
	if(unlikely(!(ns=mnt_ns_current())))RET(ENOENT);
	spinlock_lock(&mount_lock);
	if(mount_move_path_blocked_locked(ns,path))r=EAGAIN;
	else if((e=mount_lookup_locked(ns,path))&&e->shutting_down)r=EAGAIN;
	else if(e&&(!e->mounting||e->activating_owner==task_current())){
		*mount=file_mount_ref(e);
		if(e->alias)*alias=file_ref(e->alias);
		else *fs=filesystem_ref(e->fs);
	}
	spinlock_unlock(&mount_lock);
	ns_put(&ns->ns);
	if(r==EAGAIN)filesystem_mount_restart_mark();
	return r;
}

int filesystem_lookup_mount_checked(const char*path,filesystem**out){
	mnt_namespace*ns;
	filesystem*fs=NULL;
	int r=0;
	if(unlikely(!path||!out))RET(EINVAL);
	*out=NULL;
	if(unlikely(!(ns=mnt_ns_current())))RET(ENOENT);
	spinlock_lock(&mount_lock);
	mount_entry*e=mount_lookup_locked(ns,path);
	if((e&&e->shutting_down)||mount_move_path_blocked_locked(ns,path))r=EAGAIN;
	else if(e&&!e->mounting)fs=filesystem_ref(e->fs);
	spinlock_unlock(&mount_lock);
	ns_put(&ns->ns);
	if(r==EAGAIN)filesystem_mount_restart_mark();
	if(!r)*out=fs;
	return r;
}

bool filesystem_mount_shows_file(file*at){
	mnt_namespace**namespaces=NULL;
	size_t count=0;
	bool found=false;
	if(unlikely(!at))return false;
	const struct fs_dentry*named=dentry_of(at);
	if(unlikely(!named||mnt_ns_snapshot(&namespaces,&count)!=0))return true;
	for(size_t index=0;index<count&&!found;index++){
		mnt_namespace*ns=namespaces[index];
		list*l;
		spinlock_lock(&mount_lock);
		if((l=list_first(ns->mounts)))do{
			container_val(entry,l,mount_entry,list);
			// another name of the file may be shown as well
			if(entry->anchor.point==named||entry->anchor.top==named||
				file_same_inode(entry->alias,at)){
				found=true;
				break;
			}
		}while((l=list_next(l)));
		spinlock_unlock(&mount_lock);
	}
	for(size_t index=0;index<count;index++)ns_put(&namespaces[index]->ns);
	kvfree(namespaces);
	return found;
}

/* The mount which covers the folder path's name is in, without copying that. */
static mount_entry*mount_covering_parent_locked(mnt_namespace*ns,const char*path){
	mount_entry*best=NULL;
	size_t best_len=0,len,parent;
	const char*slash=strrchr(path,'/');
	list*l;
	parent=slash&&slash!=path?(size_t)(slash-path):1;
	if(ns&&(l=list_first(ns->mounts)))do{
		container_val(entry,l,mount_entry,list);
		len=strlen(entry->path);
		if(!len||len>parent||len<best_len||strncmp(entry->path,path,len))continue;
		if(len>1&&len<parent&&path[len]!='/')continue;
		best=entry,best_len=len;
	}while((l=list_next(l)));
	return best;
}

/* The parent of what is mounted at path, referenced; NULL for "/". */
static mount_entry*mount_parent_get_locked(mnt_namespace*ns,const char*path){
	return path[1]?file_mount_ref(mount_covering_parent_locked(ns,path)):NULL;
}

/*
 * Whether a change of the name at path in fs shows in ns. A mount still being
 * made may fail and leave what it covers, so it hides nothing.
 */
static bool mount_shows_locked(mnt_namespace*ns,const filesystem*fs,const char*path){
	const mount_entry*entry=mount_covering_parent_locked(ns,path);
	return !entry||entry->mounting||entry->fs==fs;
}

/* Whether what guard changes shows in ns, which is not its own. */
static bool mount_guard_reaches_locked(const mount_remove_guard*guard,mnt_namespace*ns){
	if(guard->kind==MOUNT_GUARD_PIN)return false;
	return mount_shows_locked(ns,guard->fs,guard->path)||
		(guard->other&&mount_shows_locked(ns,guard->fs,guard->other));
}

/*
 * Whether two users of overlapping paths are about the same names: guards and
 * marks alike. The strings are compared first, as this walks the mounts.
 */
static bool mount_identity_overlaps_locked(const mount_remove_guard*a,const mount_remove_guard*b){
	return !a->ns||!b->ns||a->ns==b->ns||
		mount_guard_reaches_locked(a,b->ns)||mount_guard_reaches_locked(b,a->ns);
}

static bool mount_same_view_locked(
	mnt_namespace*current,mnt_namespace*ns,const char*path
){
	mount_entry*left,*right;
	if(current==ns)return true;
	left=mount_covering_parent_locked(current,path);
	right=mount_covering_parent_locked(ns,path);
	if(!left||!right)return false;
	return left->fs==right->fs&&!strcmp(left->root,right->root)&&
		!strcmp(left->path,right->path);
}

static int mount_path_walk(file*at,const char*path,bool nofollow,mount_place*place){
	file_flag flags=FILE_PATH;
	file*check=NULL;
	int r;
	if(unlikely(!at||!path))RET(EINVAL);
	if(!at->fs||!at->fs->mount||at->fs->anonymous)return 0;
	if(nofollow)flags|=FILE_NOFOLLOW;
	if(at->type==FILE_FOLDER)flags|=FILE_DIR;
	filesystem_mount_restart_block_begin();
	r=file_open_from_root(filesystem_get_root(),&check,path,flags);
	filesystem_mount_restart_block_end();
	if(r!=0)
		return r;
	if(!file_same_inode(check,at)||check->type!=at->type)r=EBUSY;
	else if(place&&(place->walked=dentry_ref(dentry_of(check))))
		filesystem_cache_ref(place->walked->sb);
	file_unref(check);
	return r;
}

int filesystem_mount_path_still_valid(file*at,const char*path,bool nofollow){
	return mount_path_walk(at,path,nofollow,NULL);
}

bool filesystem_mount_path_is_ancestor(const char*parent,const char*path){
	return mount_path_contains(parent,path);
}

static int mount_path_rebase(
	const char*from,const char*to,const char*path,char*out,size_t size
){
	size_t from_len=strlen(from),to_len=strlen(to),suffix_len;
	const char*suffix;
	if(unlikely(!mount_path_contains(from,path)))RET(EINVAL);
	suffix=path+from_len,suffix_len=strlen(suffix);
	if(unlikely(to_len+suffix_len>=size))RET(ENAMETOOLONG);
	memcpy(out,to,to_len);
	memcpy(out+to_len,suffix,suffix_len+1);
	return 0;
}

/* What a rename takes from its place, and the one it gets. */
typedef struct mount_rename_side{
	struct fs_dentry*moved,*folder;
	char name[FILE_NAME_MAX];
}mount_rename_side;

typedef struct mount_rename{
	filesystem*fs;
	/* An exchange has two. */
	mount_rename_side side[2];
	unsigned sides;
	/* The name taken, whether or not anything has it. */
	struct fs_dentry*to;
	/* While what is at to may be replaced, under mount_lock. */
	struct mount_rename*next;
	task*owner;
	bool replaces;
}mount_rename;
static mount_rename*mount_renames;

bool filesystem_replace_dentry(struct fs_dentry*d,struct fs_dentry**parent,char name[FILE_NAME_MAX]){
	bool mounted=false;
	spinlock_lock(&mount_lock);
	for(const mount_entry*entry=d->sb->mount_points;entry&&!mounted;entry=entry->point_next)
		mounted=dentry_below(entry->anchor.point,d);
	const bool replaced=!mounted&&dentry_replace(d,parent,name);
	spinlock_unlock(&mount_lock);
	return replaced;
}

/*
 * Whether point is on what a rename by another task may replace. A walk
 * through that file system waits for the rename's namespace lock, so what asks
 * this while one runs walked before it, by a path its pin did not share: a bind
 * of the same folders. MS_MOVE arriving there is checked by the function below.
 */
static bool mount_replaced_locked(const struct fs_dentry*point){
	if(!point)return false;
	for(const mount_rename*move=mount_renames;move;move=move->next)
		if(move->fs==point->sb&&move->owner!=task_current()&&
			dentry_below(point,move->to))return true;
	return false;
}

/* The same for a mount which MS_MOVE is about to put there. */
static bool mount_arrives_within_locked(const mount_rename*move){
	for(const mount_move_mark*mark=mount_moves;mark;mark=mark->next)
		if(mark->point&&mark->point->sb==move->fs&&
			dentry_below(mark->point,move->to))return true;
	return false;
}

/* The side which takes d along. The same before the rename and after it. */
static const mount_rename_side*mount_rename_takes(const mount_rename*move,const struct fs_dentry*d){
	if(!d||d->sb!=move->fs)return NULL;
	for(unsigned i=0;i<move->sides;i++)
		if(dentry_below(d,move->side[i].moved))return &move->side[i];
	return NULL;
}

/* The same for what is mounted at an entry, NULL if the bind it is on goes along. */
static const mount_rename_side*mount_rename_takes_entry(const mount_rename*move,const mount_entry*entry){
	const mount_rename_side*side=mount_rename_takes(move,entry->anchor.point);
	const mount_entry*parent=entry->anchor.parent;
	return side&&parent&&parent->anchor.top&&dentry_below(parent->anchor.top,side->moved)?NULL:side;
}

/* Whether the rename changes the path of entry: it, or what it is on, goes along. */
static bool mount_rename_moves_locked(const mount_rename*move,const mount_entry*entry){
	for(;entry;entry=entry->anchor.parent)
		if(mount_rename_takes_entry(move,entry))return true;
	return false;
}

/*
 * Puts the names of d, up to top, before *at in out: those it has now, or those
 * it gets from side. EBUSY if that takes it from below top.
 */
static int mount_names_prepend(
	struct fs_dentry*d,const struct fs_dentry*top,const mount_rename_side*side,char*out,size_t*at
){
	int r;
	if(!side)return dentry_prepend(d,top,NULL,out,at,0,NULL);
	if(top&&!dentry_below(side->folder,top))return EBUSY;
	if((r=dentry_prepend(d,side->moved,NULL,out,at,0,NULL)))return r;
	const size_t length=strlen(side->name);
	if(*at<length+1)return ENAMETOOLONG;
	*at-=length;
	memcpy(out+*at,side->name,length);
	out[--*at]='/';
	return dentry_prepend(side->folder,top,NULL,out,at,0,NULL);
}

/* The path of entry as move, if given, will leave it, or as it is by the names now. */
static int mount_path_locked(const mount_entry*entry,const mount_rename*move,char out[FILE_PATH_MAX]){
	size_t at=FILE_PATH_MAX-1;
	int r;
	out[at]=0;
	for(const mount_entry*item=entry;item&&item->anchor.point;item=item->anchor.parent){
		const mount_entry*parent=item->anchor.parent;
		if((r=mount_names_prepend(item->anchor.point,parent?parent->anchor.top:NULL,
			move?mount_rename_takes_entry(move,item):NULL,out,&at)))
			// what it is on does not show it, so there is no path to give
			return r==ENOENT?EBUSY:r;
	}
	memmove(out,out+at,FILE_PATH_MAX-at);
	return 0;
}

struct fs_dentry*file_mount_point(file*fo){
	struct fs_dentry*point=NULL;
	if(!fo->mount||!fo->parent)return NULL;
	spinlock_lock(&mount_lock);
	const mount_entry*entry=mount_of_root_locked(fo);
	if(entry&&(!fo->parent->mount||fo->parent->mount==entry->anchor.parent))
		point=dentry_ref(entry->anchor.point);
	spinlock_unlock(&mount_lock);
	return point;
}

int mount_prepend_path(file*fo,file*root,char*out,size_t*at,size_t low,bool*done){
	const size_t begin=*at;
	struct fs_dentry*stop=NULL;
	int r=0;
	*done=false;
	if(!fo->mount)return 0;
	if(root&&unlikely(!(stop=dentry_of(root))))return ENOMEM;
	spinlock_lock(&mount_lock);
	const mount_entry*entry=mount_of_root_locked(fo),*within=root?root->mount:NULL;
	// a root in another namespace is known by its dentry alone
	if(entry&&within&&within->ns!=entry->ns)within=NULL;
	while(entry){
		const mount_entry*parent=entry->anchor.parent;
		const struct fs_dentry*top=entry->anchor.top;
		bool found;
		// root is what this mount shows
		if(stop&&(!within||within==entry)&&(top?stop==top:!stop->parent&&stop->sb==entry->fs)){
			*done=true;
			break;
		}
		if(!entry->anchor.point){
			*done=!root;
			break;
		}
		if((r=dentry_prepend(entry->anchor.point,parent?parent->anchor.top:NULL,
			!within||within==parent?stop:NULL,out,at,low,&found)))break;
		if(found||!parent){
			*done=found||!root;
			break;
		}
		entry=parent;
	}
	spinlock_unlock(&mount_lock);
	if(!*done)*at=begin;
	return r;
}

/* The same for the name, in its file system, of the folder a bind shows. */
static int mount_top_path(struct fs_dentry*top,const mount_rename_side*side,char out[FILE_PATH_MAX]){
	size_t at=FILE_PATH_MAX-1;
	int r;
	out[at]=0;
	if(top&&(r=mount_names_prepend(top,NULL,side,out,&at)))return r;
	memmove(out,out+at,FILE_PATH_MAX-at);
	return 0;
}

struct mount_move_plan{
	mnt_namespace**namespaces;
	size_t namespace_count;
	dev_t target_parent_dev;
	uint64_t target_parent_ino;
	char from[FILE_PATH_MAX],to[FILE_PATH_MAX];
	mount_rename rename;
	/* Under mount_lock only. */
	char path[FILE_PATH_MAX];
	mount_move_mark mark;
};

/* Ends what the plan holds back; its references stay until it is released. */
static void mount_move_plan_settle(mount_move_plan*plan){
	if(unlikely(!plan))return;
	if(plan->rename.replaces){
		mount_rename**at;
		spinlock_lock(&mount_lock);
		for(at=&mount_renames;*at!=&plan->rename;at=&(*at)->next);
		*at=plan->rename.next;
		spinlock_unlock(&mount_lock);
		plan->rename.replaces=false;
	}
	mount_move_end(&plan->mark);
}

void filesystem_mount_move_release(mount_move_plan*plan){
	if(!plan)return;
	for(size_t index=0;index<plan->namespace_count;index++)
		ns_put(&plan->namespaces[index]->ns);
	for(unsigned i=0;i<ARRAYLEN(plan->rename.side);i++){
		dentry_put(plan->rename.side[i].moved);
		dentry_put(plan->rename.side[i].folder);
	}
	dentry_put(plan->rename.to);
	kvfree(plan->namespaces);
	free(plan);
}

/* References of all the names a rename is about, before any lock is taken. */
static int mount_rename_init(
	mount_rename*move,file*fo,file*folder,const char*name,file*exchange
){
	struct fs_dentry*from=dentry_of(fo),*dir=dentry_of(folder);
	if(unlikely(!from||!dir))RET(ENOMEM);
	move->fs=dir->sb;
	move->to=exchange?dentry_ref(dentry_of(exchange)):dentry_get(dir->sb,dir,name);
	if(unlikely(!move->to))RET(ENOMEM);
	move->side[0].moved=dentry_ref(from);
	move->side[0].folder=dentry_ref(dir);
	strlcpy(move->side[0].name,name,sizeof(move->side[0].name));
	move->sides=1;
	if(!exchange)return 0;
	move->side[1].moved=dentry_ref(move->to);
	if(unlikely(!(move->side[1].folder=dentry_ref_parent(from))))RET(EBUSY);
	dentry_name(from,move->side[1].name);
	move->sides=2;
	return 0;
}

/* What the rename refuses for being mounted on the names it is about itself. */
static bool mount_rename_busy_locked(const mount_rename*move,mnt_namespace*current){
	const struct fs_dentry*from=move->side[0].moved;
	for(const mount_entry*entry=move->fs->mount_points;entry;entry=entry->point_next){
		const struct fs_dentry*point=entry->anchor.point;
		// a mount point here by any path, or anywhere for one it changes places with
		if(point==from&&(move->sides>1||entry->ns==current))return true;
		if(move->sides>1&&point==move->to)return true;
		// below what is replaced, where a mount which moves could end up too
		if(move->replaces&&dentry_below(point,move->to)&&!dentry_below(point,from))return true;
	}
	return false;
}

/* Whether entry can follow; *follows if it has to. */
static int mount_rename_check_locked(mount_move_plan*plan,mount_entry*entry,bool*follows){
	const mount_rename*move=&plan->rename;
	const mount_rename_side*side=mount_rename_takes(move,entry->anchor.top);
	int r;
	if(side){
		if((r=mount_top_path(entry->anchor.top,side,plan->path)))return r;
		*follows=true;
	}
	if(!mount_rename_moves_locked(move,entry))return 0;
	if(mount_remove_entry_blocked_locked(entry)||entry->mounting||entry->unmounting)return EBUSY;
	*follows=true;
	return mount_path_locked(entry,move,plan->path);
}

void filesystem_mount_move_cancel(mount_move_plan*plan){
	mount_move_plan_settle(plan);
}

int filesystem_mount_move_prepare(
	file*fo,file*folder,const char*name,const char*from,const char*to,
	file*exchange,mount_move_plan**out
){
	mount_move_plan*plan=NULL;
	mnt_namespace*current;
	mount_rename*move;
	bool affected=false;
	int r=0;
	if(unlikely(!fo||!folder||!name||!from||!to||!out))RET(EINVAL);
	*out=NULL;
	if(!strcmp(from,to))return 0;
	if(unlikely(!(current=mnt_ns_current())))RET(ENOENT);
	if(unlikely(!(plan=zalloc(sizeof(*plan))))){r=ENOMEM;goto fail;}
	plan->target_parent_dev=folder->fs?folder->fs->dev:0;
	plan->target_parent_ino=file_inode_number(folder);
	move=&plan->rename;
	if((r=mount_rename_init(move,fo,folder,name,exchange)))goto fail;
	if(unlikely((r=mnt_ns_snapshot(&plan->namespaces,
		&plan->namespace_count))!=0))goto fail;
	strlcpy(plan->from,from,sizeof(plan->from));
	strlcpy(plan->to,to,sizeof(plan->to));
	spinlock_lock(&mount_lock);
	// nothing is mounted there from here on, by any path; an exchange replaces
	// nothing, nor does a name which only changes its case
	if(!exchange&&move->to!=move->side[0].moved){
		move->owner=task_current(),move->replaces=true;
		move->next=mount_renames,mount_renames=move;
		if(mount_arrives_within_locked(move))r=EBUSY;
	}
	if(!r&&mount_rename_busy_locked(move,current))r=EBUSY;
	spinlock_unlock(&mount_lock);
	for(size_t index=0;index<plan->namespace_count&&!r;index++){
		mnt_namespace*ns=plan->namespaces[index];
		list*l;
		spinlock_lock(&mount_lock);
		// what a namespace with other files there unmounts is nothing to this
		if((mount_same_view_locked(current,ns,from)||
			(exchange&&mount_same_view_locked(current,ns,to)))&&
			(mount_overlaps_unmount_locked(ns,from)||
			mount_overlaps_unmount_locked(ns,to))){
			spinlock_unlock(&mount_lock);
			r=EBUSY;
			break;
		}
		for(l=list_first(ns->mounts);l&&!r;l=list_next(l))
			r=mount_rename_check_locked(plan,container_of(l,mount_entry,list),&affected);
		spinlock_unlock(&mount_lock);
	}
	if(r)goto fail;
	if(affected){
		spinlock_lock(&mount_lock);
		mount_move_begin_locked(&plan->mark,MOUNT_GUARD_MOVE,current,folder->fs,plan->from,plan->to);
		spinlock_unlock(&mount_lock);
	}
	*out=plan;
	ns_put(&current->ns);
	return 0;
fail:
	ns_put(&current->ns);
	// a namespace in the snapshot may be gone but for this, so the caller releases it
	mount_move_plan_settle(plan);
	*out=plan;
	return r;
}

void filesystem_mount_move_commit(mount_move_plan*plan){
	bool changed=false;
	if(unlikely(!plan))return;
	const mount_rename*move=&plan->rename;
	spinlock_lock(&mount_lock);
	// walked again: another path to the folder may have mounted or unmounted
	for(size_t index=0;index<plan->namespace_count;index++)
		for(list*l=list_first(plan->namespaces[index]->mounts);l;l=list_next(l)){
			mount_entry*entry=container_of(l,mount_entry,list);
			// the names are as the rename left them, so each is read by itself
			if(mount_rename_takes(move,entry->anchor.top)&&
				!mount_top_path(entry->anchor.top,NULL,plan->path))
				strlcpy(entry->root,plan->path,sizeof(entry->root));
			if(entry->anchor.point==move->side[0].moved){
				entry->target_parent_dev=plan->target_parent_dev;
				entry->target_parent_ino=plan->target_parent_ino;
				strlcpy(entry->target_name,move->side[0].name,sizeof(entry->target_name));
			}
			if(!mount_rename_moves_locked(move,entry)||
				mount_path_locked(entry,NULL,plan->path)||!strcmp(plan->path,entry->path))continue;
			strlcpy(entry->path,plan->path,sizeof(entry->path));
			changed=true;
		}
	spinlock_unlock(&mount_lock);
	mount_move_plan_settle(plan);
	if(changed)filesystem_mount_notify_change();
}

/* Whether entry is top, or on it or on one which is. */
static bool mount_within_locked(const mount_entry*entry,const mount_entry*top){
	while(entry&&entry!=top)entry=entry->anchor.parent;
	return entry;
}

/* What is on another one has that as its parent, so the nearest are enough. */
static bool mount_has_descendant_locked(mnt_namespace*ns,mount_entry*entry){
	list*l;
	if(unlikely(!entry))return false;
	if(ns&&(l=list_first(ns->mounts)))do{
		container_val(child,l,mount_entry,list);
		if(child->anchor.parent==entry)return true;
	}while((l=list_next(l)));
	return false;
}

bool filesystem_has_mount_below(file*fo){
	mnt_namespace**namespaces=NULL;
	size_t count=0;
	bool found=false;
	if(!fo||!fo->fs)return false;
	if(mnt_ns_snapshot(&namespaces,&count)!=0)return true;
	spinlock_lock(&mount_lock);
	for(size_t index=0;index<count&&!found;index++){
		mnt_namespace*ns=namespaces[index];
		for(list*l=list_first(ns->mounts);l;l=list_next(l)){
			mount_entry*entry=container_of(l,mount_entry,list);
			if(entry->target_type!=fo->type||
			   entry->target_ino!=file_inode_number(fo))continue;
			if(!fo->fs||entry->target_dev!=fo->fs->dev)continue;
			if(fo->parent&&(entry->target_parent_dev!=fo->parent->fs->dev||
				entry->target_parent_ino!=file_inode_number(fo->parent)||
				strncmp(entry->target_name,fo->name,sizeof(entry->target_name))))
				continue;
			found=true;
			if(found)break;
		}
	}
	spinlock_unlock(&mount_lock);
	for(size_t index=0;index<count;index++)ns_put(&namespaces[index]->ns);
	kvfree(namespaces);
	return found;
}

/*
 * The table and the permanent mount-point handle account for the two base
 * filesystem references.  The caller may be that permanent handle or a
 * freshly resolved alias, and the unmount path optionally holds one private
 * reference while it calls into the driver without the mount lock held.
 */
static file*mount_alias_root(mount_entry*entry){
	file*root=entry&&entry->alias?entry->alias:NULL;
	while(root&&root->alias_of)root=root->alias_of;
	return root;
}

static bool mount_alias_root_seen_locked(
	mnt_namespace**namespaces,size_t count,size_t skip_ns,list*skip_node,
	file*root
){
	for(size_t index=0;index<count;index++){
		mnt_namespace*ns=namespaces[index];
		list*l;
		if(ns&&(l=list_first(ns->mounts)))do{
			mount_entry*item=container_of(l,mount_entry,list);
			if(index==skip_ns&&l==skip_node)return false;
			if(mount_alias_root(item)==root)return true;
		}while((l=list_next(l)));
	}
	return false;
}

static size_t mount_fs_entry_refs_locked(
	mnt_namespace**namespaces,size_t count,filesystem*fs
){
	/*
	 * The mount-edge part of the filesystem reference ledger is:
	 * 1. every mount entry owns one reference through item->fs;
	 * 2. every alias chain owns one reference through its terminal
	 *    non-borrowed file, counted once even when cloned entries or
	 *    several mount points share that chain;
	 * 3. fs->mount owns one reference when it is not already an alias
	 *    chain owner;
	 * 4. a non-borrowed caller handle owns one reference unless it is
	 *    fs->mount or an alias chain owner, and unmount adds one
	 *    temporary reference while calling the driver without the lock.
	 * Borrowed aliases own no reference of their own.  Anything above
	 * this ledger is an open or in-flight handle, which is exactly what
	 * makes a non-alias unmount busy.
	 */
	size_t refs=0;
	for(size_t index=0;index<count;index++){
		mnt_namespace*ns=namespaces[index];
		list*l;
		if(ns&&(l=list_first(ns->mounts)))do{
			container_val(item,l,mount_entry,list);
			if(item->fs==fs)refs++;
			file*root=mount_alias_root(item);
			if(root&&root->fs==fs&&!root->fs_borrowed&&!mount_alias_root_seen_locked(
				namespaces,count,index,l,root))refs++;
		}while((l=list_next(l)));
	}
	return refs;
}

static bool mount_fs_has_other_entry_locked(mnt_namespace**namespaces,
	size_t count,filesystem*fs,mount_entry*exclude){
	for(size_t index=0;index<count;index++){
		mnt_namespace*ns=namespaces[index];
		list*l;
		if(!ns||(l=list_first(ns->mounts))==NULL)continue;
		do{
			mount_entry*item=container_of(l,mount_entry,list);
			if(item!=exclude&&item->fs==fs)return true;
		}while((l=list_next(l)));
	}
	return false;
}

/*
 * Handles opened through a bind alias hold the mount edge or a file on the
 * alias chain instead of a filesystem reference. Each file on the chain is
 * held once by every alias of it, plus the table or fs->mount link.
 */
static bool mount_alias_open_locked(mount_entry*entry,file*at){
	if(__atomic_load_n(&entry->refs,__ATOMIC_ACQUIRE)>1U+(at->mount==entry))
		return true;
	for(file*fo=entry->alias;fo;fo=fo->alias_of){
		size_t held=fo->alias_users+(fo==entry->alias)+
			(fo==entry->fs->mount)+(fo==at);
		if((size_t)file_ref_count(fo)>held)return true;
	}
	return false;
}

/* The lost writes were already reported; they cannot keep the mount alive. */
static bool filesystem_poisoned(filesystem*fs){
	return fs&&(__atomic_load_n(&fs->poisoned,__ATOMIC_ACQUIRE)||filesystem_gone(fs));
}

/*
 * Another entry keeps a filesystem with a teardown mounted, so removing this
 * one loses nothing and the last entry reports the error.
 */
static bool filesystem_umount_sync_optional(filesystem*fs,bool shutdown){
	return filesystem_poisoned(fs)||
		(!shutdown&&fs&&fs->drv&&fs->drv->fs_shutdown);
}

static bool filesystem_writeback_ref_held(filesystem*fs){
	if(!fs)return false;
	return __atomic_load_n(&fs->f_writeback_ref,__ATOMIC_ACQUIRE);
}

static unsigned filesystem_writeback_ref_count(filesystem*fs){
	if(!fs)return 0;
	return (filesystem_writeback_ref_held(fs)?1:0)+
		__atomic_load_n(&fs->f_writeback_active,__ATOMIC_ACQUIRE);
}

static bool filesystem_writeback_busy(filesystem*fs){
	return filesystem_writeback_ref_count(fs)!=0;
}

/* A written entry is off its queue before the release which drops its reference has run. */
static bool filesystem_writeback_releasing(filesystem*fs){
	return filesystem_writeback_ref_held(fs)&&!__atomic_load_n(&fs->f_writeback.queued,__ATOMIC_ACQUIRE);
}

static void filesystem_writeback_wait_idle(filesystem*fs){
	while(fs&&(__atomic_load_n(&fs->f_writeback_active,__ATOMIC_ACQUIRE)||filesystem_writeback_releasing(fs)))
		task_msleep(1);
}

static bool mount_has_external_refs_locked(
	mount_entry*entry,file*at,bool temporary,bool include_writeback,
	mnt_namespace**namespaces,size_t namespace_count
){
	size_t expected;
	bool busy;
	filesystem*fs=entry?entry->fs:NULL;
	if(unlikely(!fs))return true;
	expected=mount_fs_entry_refs_locked(namespaces,namespace_count,fs);
	if(fs->mount&&!fs->mount->fs_borrowed&&!mount_alias_root_seen_locked(namespaces,
		namespace_count,SIZE_MAX,NULL,fs->mount))expected++;
	if(at&&at!=fs->mount&&at->fs==fs&&!at->fs_borrowed&&!mount_alias_root_seen_locked(
		namespaces,namespace_count,SIZE_MAX,NULL,at))expected++;
	if(include_writeback)expected+=filesystem_writeback_ref_count(fs);
	if(temporary)expected++;
	spinlock_lock(&fs_lock);
	busy=fs->refcnt>expected+(int)fs->cache_refs;
	spinlock_unlock(&fs_lock);
	return busy;
}

/* The unmount succeeds whatever failed before it, and no syncfs can ask afterwards. */
static void filesystem_writeback_report(filesystem*fs){
	int error=errseq_check(&fs->f_wb_err,errseq_sample(&fs->f_wb_err));
	if(error)log_warn("%s: unmounted with write errors no syncfs has reported: %s",fs->name,strerror(-error));
}

/*
 * Counted: unmounts of one file system may write it out side by side, and it
 * stays closed to new writes until the last of them is done. Each blocks once
 * and unblocks once.
 */
static void filesystem_writeback_block(filesystem*fs,bool blocked){
	if(!fs)return;
	mutex_lock_uninterruptible(&fs->f_writeback_lock);
	if(blocked)fs->f_writeback_blockers++;
	else if(fs->f_writeback_blockers)fs->f_writeback_blockers--;
	mutex_unlock(&fs->f_writeback_lock);
}

static bool mount_paths_overlap(const char*a,const char*b){
	return b&&(mount_path_contains(a,b)||mount_path_contains(b,a));
}

/* Whether a path of one is at, above or below one of the other's, of the same files. */
static bool mount_guards_meet_locked(const mount_remove_guard*a,const mount_remove_guard*b){
	return (mount_paths_overlap(a->path,b->path)||mount_paths_overlap(a->path,b->other)||
		(a->other&&(mount_paths_overlap(a->other,b->path)||mount_paths_overlap(a->other,b->other))))&&
		mount_identity_overlaps_locked(a,b);
}

/* The first guard of one of the kinds which what meets. */
static mount_remove_guard*mount_guard_find_locked(const mount_remove_guard*what,unsigned kinds){
	for(mount_remove_guard*guard=mount_remove_guards;guard;guard=guard->next)
		if((kinds&(1U<<guard->kind))&&mount_guards_meet_locked(what,guard))return guard;
	return NULL;
}

/* What no mount may be put on: a name going away, or one another task is moving. */
static bool mount_overlaps_guard_locked(mnt_namespace*ns,const char*path){
	task*current=task_current();
	const mount_remove_guard mounted={.ns=ns,.path=path,.kind=MOUNT_GUARD_PIN};
	for(mount_remove_guard*guard=mount_remove_guards;guard;guard=guard->next){
		if(guard->kind==MOUNT_GUARD_PIN||(guard->kind==MOUNT_GUARD_MOVE&&guard->owner==current))continue;
		if(mount_guards_meet_locked(&mounted,guard))return true;
	}
	return false;
}

static bool mount_overlaps_unmount_locked(mnt_namespace*ns,const char*path){
	list*l;
	if(unlikely(!path))return true;
	if(mount_overlaps_guard_locked(ns,path))return true;
	if(ns&&(l=list_first(ns->mounts)))do{
		container_val(entry,l,mount_entry,list);
		if(!entry->unmounting)continue;
		if(mount_path_contains(entry->path,path)||mount_path_contains(path,entry->path))return true;
	}while((l=list_next(l)));
	return false;
}

static bool mount_remove_file_blocked_locked(file*fo){
	if(unlikely(!fo||!fo->fs))return false;
	for(mount_remove_guard*guard=mount_remove_guards;guard;guard=guard->next){
		if(guard->kind!=MOUNT_GUARD_REMOVE||guard->dev!=fo->fs->dev||guard->ino!=file_inode_number(fo)||
		   guard->type!=fo->type)
			continue;
		if(!fo->parent||(guard->parent_dev==fo->parent->fs->dev&&
			guard->parent_ino==file_inode_number(fo->parent)&&
			!strcmp(guard->name,fo->name)))return true;
	}
	return false;
}

/* By the same identity as mount_remove_file_blocked_locked(): the name too. */
static bool mount_remove_entry_blocked_locked(mount_entry*entry){
	for(mount_remove_guard*guard=mount_remove_guards;guard;guard=guard->next){
		if(guard->kind!=MOUNT_GUARD_REMOVE||guard->dev!=entry->target_dev||
			guard->ino!=entry->target_ino||guard->type!=entry->target_type)continue;
		if(!entry->target_parent_ino||(guard->parent_dev==entry->target_parent_dev&&
			guard->parent_ino==entry->target_parent_ino&&
			!strcmp(guard->name,entry->target_name)))return true;
	}
	return false;
}

bool filesystem_mount_remove_file_blocked(file*fo){
	bool blocked;
	if(unlikely(!fo))return false;
	spinlock_lock(&mount_lock);
	blocked=mount_remove_file_blocked_locked(fo);
	spinlock_unlock(&mount_lock);
	return blocked;
}

bool filesystem_mount_remove_path_blocked(const char*path){
	bool blocked;
	mnt_namespace*ns=mnt_ns_current();
	const mount_remove_guard look={.ns=ns,.path=path,.kind=MOUNT_GUARD_PIN};
	spinlock_lock(&mount_lock);
	blocked=mount_guard_find_locked(&look,1U<<MOUNT_GUARD_REMOVE)!=NULL;
	spinlock_unlock(&mount_lock);
	if(ns)ns_put(&ns->ns);
	return blocked;
}

#define MOUNT_GUARD_ALL ((1U<<MOUNT_GUARD_REMOVE)|(1U<<MOUNT_GUARD_MOVE)|(1U<<MOUNT_GUARD_PIN))

/* Links guard unless it meets one of kinds; its namespace is taken here. */
static int mount_guard_add(mount_remove_guard*guard,unsigned kinds){
	int r=0;
	guard->ns=mnt_ns_current();
	spinlock_lock(&mount_lock);
	mount_remove_guard*found=mount_guard_find_locked(guard,kinds);
	// one within a removal or move of the same task would wait for itself
	if(found)r=found->owner==guard->owner?EBUSY:EAGAIN;
	else guard->next=mount_remove_guards,mount_remove_guards=guard;
	spinlock_unlock(&mount_lock);
	if(r&&guard->ns)ns_put(&guard->ns->ns);
	return r;
}

/* The file system whose names a change of fo changes. */
static filesystem*mount_guard_fs(file*fo){
	return fo->parent&&fo->parent->fs?fo->parent->fs:fo->fs;
}

int filesystem_mount_path_move_begin(file*fo,const char*from,const char*to,mount_remove_guard*guard){
	if(unlikely(!fo||!from||!to||!guard))RET(EINVAL);
	*guard=(mount_remove_guard){
		.owner=task_current(),.path=from,.other=to,.fs=mount_guard_fs(fo),.kind=MOUNT_GUARD_MOVE,
	};
	return mount_guard_add(guard,MOUNT_GUARD_ALL);
}

/* Whether a move other than by guard's task is in the way, inside: below path only. */
static bool mount_move_in_way_locked(const mount_remove_guard*guard,bool inside,bool past_mounts){
	for(mount_remove_guard*other=mount_remove_guards;other;other=other->next){
		if(other->kind!=MOUNT_GUARD_MOVE||other->owner==guard->owner)continue;
		if(past_mounts&&other->mounting)continue;
		if(inside){
			if((mount_path_contains(guard->path,other->path)||
				mount_path_contains(guard->path,other->other))&&
				mount_identity_overlaps_locked(guard,other))return true;
		}else if(mount_guards_meet_locked(guard,other))return true;
	}
	return false;
}

/*
 * Whether a recursive bind under way is copying what is at or below path, which
 * is not to go from under it. "/" is pinned by those which unmount nothing.
 */
static bool mount_bind_source_locked(const mount_remove_guard*guard){
	if(!strcmp(guard->path,"/"))return false;
	for(mount_remove_guard*other=mount_remove_guards;other;other=other->next)
		if(other->mounting&&other->owner!=guard->owner&&mount_paths_overlap(guard->path,other->other)&&
			mount_identity_overlaps_locked(guard,other))return true;
	return false;
}

int filesystem_mount_path_pin(
	const char*path,const char*other,bool refuse,bool past_mounts,mount_remove_guard*guard
){
	int r=0;
	if(unlikely(!path||!guard))RET(EINVAL);
	*guard=(mount_remove_guard){.owner=task_current(),.path=path,.other=other,.kind=MOUNT_GUARD_PIN};
	guard->ns=mnt_ns_current();
	uintn_t flags=spinlock_lock_irqsave(&mount_lock);
	// linked before waiting, so that new moves cannot keep it waiting for ever
	guard->next=mount_remove_guards,mount_remove_guards=guard;
	if(past_mounts&&mount_bind_source_locked(guard))r=EBUSY;
	while(!r&&mount_move_in_way_locked(guard,false,past_mounts)){
		if(refuse&&mount_move_in_way_locked(guard,true,past_mounts))r=EBUSY;
		else r=wait_queue_wait_guarded_irqsave_killable(&mount_remove_queue,&mount_lock,&flags);
	}
	spinlock_unlock_irqrestore(&mount_lock,flags);
	if(r)filesystem_mount_path_remove_end(guard);
	return r;
}

/*
 * Whether a move under way would leave a copy of from with old paths: one which
 * shows there and has a mount of from at or below it. None can be added under a
 * move, so what has none needs no waiting for.
 */
static bool mount_clone_misses_locked(mnt_namespace*from){
	const mount_remove_guard copy={.ns=from,.kind=MOUNT_GUARD_PIN};
	list*l;
	for(const mount_remove_guard*move=mount_remove_guards;move;move=move->next){
		/* A mount under way moves nothing: a copy takes its entry as it is, without waiting. */
		if(move->kind!=MOUNT_GUARD_MOVE||move->mounting||!mount_identity_overlaps_locked(move,&copy))continue;
		if((l=list_first(from->mounts)))do{
			container_val(entry,l,mount_entry,list);
			if(mount_path_contains(move->path,entry->path)||
				mount_path_contains(move->other,entry->path))return true;
		}while((l=list_next(l)));
	}
	return false;
}

/*
 * A copy of from is in no rename's list of namespaces until it is tracked, so
 * it waits for the moves it would miss, with nothing held or pinned. Then a
 * pin of everything keeps new ones out for the copy, which waits for nobody.
 */
int filesystem_mount_clone_begin(mnt_namespace*from,mount_remove_guard**out){
	int r;
	mount_remove_guard*guard=zalloc(sizeof(*guard));
	if(unlikely(!guard))RET(ENOMEM);
	*guard=(mount_remove_guard){.owner=task_current(),.path="/",.kind=MOUNT_GUARD_PIN,.ns=from};
	ns_get(&from->ns);
	while(!(r=filesystem_mount_path_begin())){
		spinlock_lock(&mount_lock);
		const unsigned ended=mount_remove_count;
		const bool wait=mount_clone_misses_locked(from);
		if(!wait)guard->next=mount_remove_guards,mount_remove_guards=guard;
		spinlock_unlock(&mount_lock);
		if(!wait){
			*out=guard;
			return 0;
		}
		filesystem_mount_path_end();
		if((r=filesystem_mount_remove_wait(ended)))break;
	}
	ns_put(&from->ns);
	free(guard);
	return r;
}

void filesystem_mount_clone_end(mount_remove_guard*guard){
	filesystem_mount_path_end();
	filesystem_mount_path_remove_end(guard);
	free(guard);
}

int filesystem_mount_path_remove_begin(
	file*fo,const char*path,mount_remove_guard*guard
){
	const char*slash;
	if(unlikely(!fo||!path||!guard))RET(EINVAL);
	slash=strrchr(path,'/');
	*guard=(mount_remove_guard){
		.owner=task_current(),.path=path,.name=slash?slash+1:path,.fs=mount_guard_fs(fo),
		.dev=fo->fs?fo->fs->dev:0,.ino=file_inode_number(fo),.type=fo->type,
		.parent_dev=fo->parent&&fo->parent->fs?fo->parent->fs->dev:0,
		.parent_ino=fo->parent?file_inode_number(fo->parent):0,
	};
	return mount_guard_add(guard,MOUNT_GUARD_ALL);
}

void filesystem_mount_path_remove_end(mount_remove_guard*guard){
	mount_remove_guard**at;
	spinlock_lock(&mount_lock);
	for(at=&mount_remove_guards;*at&&*at!=guard;at=&(*at)->next);
	if(*at)*at=guard->next;
	mount_remove_count++;
	spinlock_unlock(&mount_lock);
	wait_queue_wake_all(&mount_remove_queue);
	// off the list, so nothing reads it; releasing it takes mount_lock
	if(guard->ns)ns_put(&guard->ns->ns),guard->ns=NULL;
}

unsigned filesystem_mount_remove_ended(void){
	unsigned ended;
	spinlock_lock(&mount_lock);
	ended=mount_remove_count;
	spinlock_unlock(&mount_lock);
	return ended;
}

int filesystem_mount_remove_wait(unsigned ended){
	int r=0;
	uintn_t flags=spinlock_lock_irqsave(&mount_lock);
	while(!r&&mount_remove_count==ended)
		r=wait_queue_wait_guarded_irqsave_killable(&mount_remove_queue,&mount_lock,&flags);
	spinlock_unlock_irqrestore(&mount_lock,flags);
	return r;
}

static uint64_t mount_parent_id_locked(const mount_entry*entry){
	if(unlikely(!entry||!entry->fs))return 0;
	const mount_entry*parent=entry->anchor.parent;
	while(parent&&(parent->mounting||!parent->fs))parent=parent->anchor.parent;
	return parent?parent->id:entry->id;
}

int filesystem_mount_snapshot_ns(
	mnt_namespace*ns,
	filesystem_mount_record*out,size_t cap,size_t*written,size_t*total
){
	list*l;
	size_t n=0,copied=0;
	if(unlikely(!written||!total||(!out&&cap)))RET(EINVAL);
	*written=0,*total=0;
	spinlock_lock(&mount_lock);
	if(ns&&(l=list_first(ns->mounts)))do{
		container_val(e,l,mount_entry,list);
		filesystem*fs=e->fs;
		filesystem_mount_record*info;
		if(e->mounting||!fs||!fs->drv)continue;
		if(copied<cap){
			info=&out[copied++];
			memzero(info,sizeof(*info));
			info->mount_id=e->id;
			info->parent_id=mount_parent_id_locked(e);
			info->dev=fs->dev;
			info->flags=e->flags;
			info->magic=fs->drv->sign;
			strlcpy(info->root,e->root[0]?e->root:"/",sizeof(info->root));
			strlcpy(
				info->source,fs->source_name[0]?fs->source_name:fs->name,
				sizeof(info->source)
			);
			strlcpy(info->target,e->path,sizeof(info->target));
			strlcpy(info->type,fs->drv->name,sizeof(info->type));
			strlcpy(info->options,fs->mount_options,sizeof(info->options));
		}
		n++;
	}while((l=list_next(l)));
	spinlock_unlock(&mount_lock);
	*written=copied,*total=n;
	return 0;
}

int filesystem_mount_snapshot(
	filesystem_mount_record*out,size_t cap,size_t*written,size_t*total
){
	mnt_namespace*ns;
	int r;
	if(unlikely(!(ns=mnt_ns_current())))RET(ENOENT);
	r=filesystem_mount_snapshot_ns(ns,out,cap,written,total);
	ns_put(&ns->ns);
	return r;
}

typedef struct mount_tree_snapshot_entry{
	char path[FILE_PATH_MAX];
	filesystem*fs;
	uint64_t id;
	file*alias;
	file*alias_of;
	bool alias_borrowed;
	unsigned alias_users;
	uint64_t alias_ino;
	file_type alias_type;
	mode_t alias_mode;
	file_flag alias_flags;
	filesystem*alias_fs;
	uint64_t flags;
	dev_t target_dev;
	uint64_t target_ino;
	file_type target_type;
	dev_t target_parent_dev;
	uint64_t target_parent_ino;
	char target_name[FILE_NAME_MAX];
	unsigned propagation;
	bool expired;
	bool mounting;
	bool unmounting;
	bool owner;
	task*activating_owner;
	file*detached;
	file*fs_mount;
	uint64_t fs_mount_ino;
	file_type fs_mount_type;
	dev_t fs_dev;
	uint64_t fs_mount_id;
	char fs_name[FILE_NAME_MAX];
}mount_tree_snapshot_entry;

struct filesystem_mount_tree_snapshot{
	size_t count;
	mount_tree_snapshot_entry*entries;
};

static void mount_tree_snapshot_fill(
	mount_tree_snapshot_entry*entry,mount_entry*source
){
	memzero(entry,sizeof(*entry));
	strlcpy(entry->path,source->path,sizeof(entry->path));
	entry->fs=source->fs;
	entry->id=source->id;
	entry->flags=source->flags;
	entry->target_dev=source->target_dev;
	entry->target_ino=source->target_ino;
	entry->target_type=source->target_type;
	entry->target_parent_dev=source->target_parent_dev;
	entry->target_parent_ino=source->target_parent_ino;
	strlcpy(entry->target_name,source->target_name,sizeof(entry->target_name));
	entry->propagation=source->propagation;
	entry->expired=source->expired;
	entry->mounting=source->mounting;
	entry->unmounting=source->unmounting;
	entry->owner=source->owner;
	entry->activating_owner=source->activating_owner;
	entry->detached=source->detached;
	if(source->alias){
		entry->alias=source->alias;
		entry->alias_of=source->alias->alias_of;
		entry->alias_borrowed=source->alias->fs_borrowed;
		entry->alias_users=source->alias->alias_users;
		entry->alias_ino=file_inode_number(source->alias);
		entry->alias_type=source->alias->type;
		entry->alias_mode=source->alias->mode;
		entry->alias_flags=source->alias->flags;
		entry->alias_fs=source->alias->fs;
	}
	if(source->fs){
		entry->fs_dev=source->fs->dev;
		entry->fs_mount_id=source->fs->mount_id;
		strlcpy(entry->fs_name,source->fs->name,sizeof(entry->fs_name));
		entry->fs_mount=source->fs->mount;
		if(entry->fs_mount){
			entry->fs_mount_ino=file_inode_number(entry->fs_mount);
			entry->fs_mount_type=entry->fs_mount->type;
		}
	}
}

filesystem_mount_tree_snapshot*filesystem_mount_tree_snapshot_take(void){
	mnt_namespace*ns;
	filesystem_mount_tree_snapshot*snapshot;
	int attempt;
	if(unlikely(!(ns=mnt_ns_current())))return NULL;
	for(attempt=0;attempt<8;attempt++){
		size_t capacity=filesystem_mount_namespace_count(ns);
		size_t actual=0;
		list*l;
		snapshot=zalloc(sizeof(*snapshot));
		if(unlikely(!snapshot))break;
		if(capacity&&unlikely(!(snapshot->entries=
			kvzalloc(capacity*sizeof(*snapshot->entries))))){
			free(snapshot);
			snapshot=NULL;
			break;
		}
		spinlock_lock(&mount_lock);
		if((l=list_first(ns->mounts)))do{
			mount_entry*entry=container_of(l,mount_entry,list);
			if(actual<capacity)
				mount_tree_snapshot_fill(&snapshot->entries[actual],entry);
			actual++;
		}while((l=list_next(l)));
		spinlock_unlock(&mount_lock);
		if(actual<=capacity){
			snapshot->count=actual;
			ns_put(&ns->ns);
			return snapshot;
		}
		kvfree(snapshot->entries);
		free(snapshot);
		snapshot=NULL;
	}
	ns_put(&ns->ns);
	return snapshot;
}

bool filesystem_mount_tree_snapshot_same(
	const filesystem_mount_tree_snapshot*left,
	const filesystem_mount_tree_snapshot*right
){
	if(!left||!right||left->count!=right->count)return false;
	if(!left->count)return true;
	return memcmp(left->entries,right->entries,
		left->count*sizeof(*left->entries))==0;
}

size_t filesystem_mount_tree_snapshot_count(
	const filesystem_mount_tree_snapshot*snapshot
){
	return snapshot?snapshot->count:0;
}

void filesystem_mount_tree_snapshot_free(
	filesystem_mount_tree_snapshot*snapshot
){
	if(!snapshot)return;
	kvfree(snapshot->entries);
	free(snapshot);
}

void filesystem_dump_mounts(void){
	mnt_namespace*ns;
	list*l;
	size_t i,idx,n=0;
	bool found;
	char path[FILE_PATH_MAX],name[FILE_NAME_MAX],drv[FILE_NAME_MAX];
	if(unlikely(!(ns=mnt_ns_current())))return;
	/*
	 * One entry at a time: logging allocates so it cannot happen under the
	 * lock, and a whole snapshot of these buffers would not fit in the
	 * 4 KiB the build allows a stack frame.
	 */
	for(idx=0;;idx++){
		found=false,i=0;
		spinlock_lock(&mount_lock);
		if((l=list_first(ns->mounts)))do{
			container_val(e,l,mount_entry,list);
			if(e->mounting)continue;
			if(i++!=idx)continue;
			// copy the strings, not pointers into an entry umount could free
			strlcpy(path,e->path,sizeof(path));
			strlcpy(name,e->fs?e->fs->name:"?",sizeof(name));
			strlcpy(drv,(e->fs&&e->fs->drv)?e->fs->drv->name:"?",sizeof(drv));
			found=true;
			break;
		}while((l=list_next(l)));
		spinlock_unlock(&mount_lock);
		if(!found)break;
		log_info("%s on %s type %s",name,path,drv);
		n++;
	}
	log_info("%"FMT_S" filesystems mounted",n);
	ns_put(&ns->ns);
}

/* A stacked source may sit on disk, so it counts as being on it. */
static bool filesystem_on_disk(const filesystem*fs,const gendisk*disk){
	gendisk*source;
	if(!fs->drv||!fs->drv->requires_device||!(source=fs->source))return false;
	if(source->ops&&source->ops->lower_gone)return true;
	for(;source;source=source->parent)if(source==disk)return true;
	return false;
}

/* Flush one mounted filesystem as a whole, and record and tell what fails. */
static int filesystem_sync_one(filesystem*fs){
	int r;
#ifdef CONFIG_FULL_SELFTEST
	/* An injected error is not left on live file systems for others to find. */
	if(sync_test_hook)r=sync_test_hook(fs);
	else
#endif
	{
		r=fs->drv&&fs->drv->fs_sync?fs->drv->fs_sync(fs):0;
		filesystem_writeback_failed(fs,r);
	}
	if(r){
		filesystem_write_failed(fs,r);
		log_warn("filesystem sync failed for %s: %s",fs->name,strerror(r));
	}
	return r;
}

#define SYNC_STALL_CHECK_MS 5000U
#define REBOOT_SYNC_STALL_MS 30000U
#define REBOOT_SYNC_DISKLESS_STALL_MS 300000U

/* Woken as a request finishes and as a domain is cut, either of which ends a wait for it. */
static wait_queue mount_sync_done=wait_queue_initiator("mount-sync");

static void mount_sync_put(writeback_sync_request*item){
	filesystem*fs=item->owner;
	writeback_domain*domain=item->domain;
	const bool allocated=item->allocated;
	/* An item of a file system or domain may go with it: nothing of it is read after its hold is let go. */
	if(__atomic_sub_fetch(&item->refs,1,__ATOMIC_ACQ_REL))return;
	if(allocated)free(item);
	if(fs)filesystem_unref(fs);
	else writeback_bdi_put(domain);
}

static void mount_sync_work(work_struct*work){
	writeback_sync_request*item=container_of(work,writeback_sync_request,work);
	if(writeback_is_cut(item->domain))item->result=ETIMEDOUT;
	else item->result=item->owner?filesystem_sync_one(item->owner):writeback_sync(item->domain);
	__atomic_store_n(&item->finished,true,__ATOMIC_RELEASE);
	(void)wait_queue_wake_all(&mount_sync_done);
	mount_sync_put(item);
}

static bool mount_sync_over(const writeback_sync_request*item){
	return __atomic_load_n(&item->finished,__ATOMIC_ACQUIRE)||writeback_is_cut(item->domain);
}

/* One more asker of an item which an earlier reboot left queued or running. */
static bool mount_sync_join(writeback_sync_request*item){
	unsigned refs=__atomic_load_n(&item->refs,__ATOMIC_ACQUIRE);
	while(refs)if(__atomic_compare_exchange_n(&item->refs,&refs,refs+1,true,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return true;
	return false;
}

/*
 * Queue on domain's worker, appending to the caller's list. A reboot uses the item which fs or domain holds for
 * it; anything else allocates one, and false is without memory.
 */
static bool mount_sync_queue(writeback_sync_request***tail,writeback_domain*domain,filesystem*fs,bool reboot){
	writeback_sync_request*item;
	if(reboot)item=fs?&fs->f_reboot:&domain->reboot;
	else if(!(item=zalloc(sizeof(*item))))return false;
	const bool waiting=reboot&&mount_sync_join(item);
	item->next=NULL;
	item->skipped=false;
	if(!waiting){
		item->domain=domain;
		item->owner=fs;
		item->allocated=!reboot;
		item->refs=2;
		if(fs)(void)filesystem_ref(fs);
		else writeback_bdi_hold(domain);
		item->finished=false;
		INIT_WORK(&item->work,mount_sync_work);
	}
	**tail=item,*tail=&item->next;
	if(!waiting)(void)queue_work(domain->queue,&item->work);
	return true;
}

/* What shows that a device is still being written: entries finished, and the writes its disk has completed. */
static uint64_t writeback_progress(writeback_domain*wb){
	uint64_t done=__atomic_load_n(&wb->finished,__ATOMIC_ACQUIRE);
	gendisk*disk=wb->dev?blk_disk_get_by_dev(wb->dev):NULL;
	if(disk){
		blk_stat_summary stats;
		blk_disk_stats_get(disk,&stats);
		done+=stats.writes+stats.write_sectors+stats.flushes+stats.discards;
		blk_disk_put(disk);
	}
	return done;
}

/*
 * False once nothing has been written on the item's device for stall_ms; a slow device which still writes is
 * waited for. Zero waits as long as it takes.
 */
static bool mount_sync_wait(writeback_sync_request*item,uint32_t stall_ms){
	if(!stall_ms){
		(void)wait_event_uninterruptible(&mount_sync_done,mount_sync_over(item));
		return true;
	}
	uint64_t last=writeback_progress(item->domain);
	uint32_t idle=0;
	while(wait_event_uninterruptible_timeout(&mount_sync_done,mount_sync_over(item),SYNC_STALL_CHECK_MS)==ETIMEDOUT){
		const uint64_t now=writeback_progress(item->domain);
		if(now!=last)last=now,idle=0;
		else if((idle+=SYNC_STALL_CHECK_MS)>=stall_ms)return false;
	}
	return true;
}

/*
 * Without a disk nothing counts what the transport moves before a call returns: such a file system is allowed
 * much longer, so that a slow one is not taken for a stuck one and its data dropped.
 */
static uint32_t mount_sync_limit(const writeback_sync_request*item,uint32_t stall_ms){
	const filesystem*fs=item->owner;
	const bool diskless=fs?!(fs->drv&&fs->drv->requires_device):!item->domain->dev&&(item->domain->key>>63);
	return stall_ms&&diskless?REBOOT_SYNC_DISKLESS_STALL_MS:stall_ms;
}

static void mount_sync_report_skip(const writeback_sync_request*item,uint32_t stall_ms){
	gendisk*disk=item->domain->dev?blk_disk_get_by_dev(item->domain->dev):NULL;
	const filesystem*fs=item->owner;
	log_error("sync: nothing written on %s for %u seconds, leaving %u dirty pages and %u metadata blocks unwritten",
		disk?disk->name:fs?fs->name:"?",stall_ms/1000,
		writeback_dirty_pages(item->domain),disk?buffer_dirty_count(disk):0);
	if(disk)blk_disk_put(disk);
}

/*
 * Sync the entries of every device, then every mounted filesystem, each on its device's worker so that they all
 * proceed at once and one which hangs holds up no other. Takes no reference of the caller's. A reboot, which
 * gives stall_ms, waits for nothing in its own task which could hang, and needs no memory for its items.
 */
static int filesystem_sync_devices(filesystem**mounted,size_t used,uint32_t stall_ms){
	writeback_sync_request*head=NULL,**tail=&head,*next;
	const bool reboot=stall_ms!=0;
	writeback_domain*shared=writeback_shared_domain();
	/* A file system without a disk is in the shared domain: all which waits there is given its time. */
	bool shared_diskless=false;
	int first=shared?0:ENOMEM,r;
	if(shared&&!(reboot&&mount_sync_queue(&tail,shared,NULL,true)))first=writeback_sync(shared);
	for(writeback_domain*wb=NULL;(wb=writeback_bdi_next(wb));){
		if(writeback_is_cut(wb)){
			if(!first)first=ETIMEDOUT;
			continue;
		}
		if(mount_sync_queue(&tail,wb,NULL,reboot))continue;
		if((r=writeback_sync(wb))&&!first)first=r;
	}
	for(size_t i=0;i<used;i++){
		filesystem*fs=mounted[i];
		bool seen=false;
		/* Mounted twice, it is synced once: it has one item. */
		for(size_t before=0;before<i&&!seen;before++)seen=mounted[before]==fs;
		if(seen)continue;
		writeback_domain*wb=NULL;
		if(fs->drv&&fs->drv->fs_sync)wb=filesystem_writeback_domain(fs)?:reboot?shared:NULL;
		if(wb&&writeback_is_cut(wb)){
			if(!first)first=ETIMEDOUT;
			continue;
		}
		if(wb&&wb==shared&&!fs->drv->requires_device)shared_diskless=true;
		if(wb&&mount_sync_queue(&tail,wb,fs,reboot))continue;
		if((r=filesystem_sync_one(fs))&&!first)first=r;
	}
	for(writeback_sync_request*item=head;item;item=next){
		next=item->next;
		uint32_t limit=mount_sync_limit(item,stall_ms);
		if(limit&&shared_diskless&&item->domain==shared)limit=REBOOT_SYNC_DISKLESS_STALL_MS;
		if(!item->skipped&&!mount_sync_wait(item,limit)){
			mount_sync_report_skip(item,limit);
			/*
			 * Nothing more of the device is to be written, asked by this reboot or by a sync beside it,
			 * whose callers wake now.
			 */
			writeback_cut(item->domain);
			(void)wait_queue_wake_all(&mount_sync_done);
			for(writeback_sync_request*same=item;same;same=same->next){
				if(same->domain!=item->domain)continue;
				same->skipped=true;
				filesystem_writeback_failed(same->owner,ETIMEDOUT);
			}
		}
		r=item->skipped||!__atomic_load_n(&item->finished,__ATOMIC_ACQUIRE)?ETIMEDOUT:item->result;
		if(r&&!first)first=r;
		mount_sync_put(item);
	}
	return first;
}

/* Every mounted filesystem, or only those on disk. */
static int filesystem_sync_mounted(const gendisk*disk,uint32_t stall_ms){
	mnt_namespace*ns;
	filesystem**mounted=NULL;
	list*l;
	size_t count=0,used=0,i;
	int first=0,r;
	if(unlikely(!(ns=mnt_ns_current())))RET(ENOENT);
	spinlock_lock(&mount_lock);
	if((l=list_first(ns->mounts)))do{
		container_val(e,l,mount_entry,list);
		if(!e->mounting&&e->fs)count++;
	}while((l=list_next(l)));
	spinlock_unlock(&mount_lock);
	if(count&&unlikely(!(mounted=kvmalloc(count*sizeof(*mounted))))){
		ns_put(&ns->ns);
		RET(ENOMEM);
	}
	spinlock_lock(&mount_lock);
	if((l=list_first(ns->mounts)))do{
		container_val(e,l,mount_entry,list);
		if(e->mounting||!e->fs||used>=count)continue;
		mounted[used++]=filesystem_ref(e->fs);
	}while((l=list_next(l)));
	spinlock_unlock(&mount_lock);
	if(!disk)first=filesystem_sync_devices(mounted,used,stall_ms);
	for(i=0;i<used;i++){
		if(disk&&filesystem_on_disk(mounted[i],disk)){
			r=writeback_global_sync_scope(mounted[i]);
			if(r&&!first)first=r;
			if((r=filesystem_sync_one(mounted[i]))&&!first)first=r;
		}
		filesystem_unref(mounted[i]);
	}
	kvfree(mounted);
	ns_put(&ns->ns);
	return first;
}

int filesystem_sync_all(void){
	return filesystem_sync_mounted(NULL,0);
}

int filesystem_sync_reboot(void){
	return filesystem_sync_mounted(NULL,REBOOT_SYNC_STALL_MS);
}

int filesystem_sync_disk(gendisk*disk){
	if(unlikely(!disk))RET(EINVAL);
	return filesystem_sync_mounted(disk,0);
}

uint32_t filesystem_mount_namespace_count(mnt_namespace*ns){
	uint32_t count;
	spinlock_lock(&mount_lock);
	count=(uint32_t)mount_count_locked(ns);
	spinlock_unlock(&mount_lock);
	return count;
}

int filesystem_mount_namespace_clone(mnt_namespace*from,mnt_namespace*to){
	mount_entry**copy=NULL;
	list*l;
	size_t count=0,seen=0,i;
	int attempt;
	if(unlikely(!from||!to||from==to||to->mounts||to->mount_reserved))RET(EINVAL);
	for(attempt=0;attempt<4;attempt++){
		spinlock_lock(&mount_lock);
		count=mount_count_locked(from);
		spinlock_unlock(&mount_lock);
		if(!count)return 0;
		if(count>__atomic_load_n(&mount_max,__ATOMIC_RELAXED))RET(ENOSPC);
		if(unlikely(!(copy=kvzalloc(count*sizeof(*copy)))))RET(ENOMEM);
		for(i=0;i<count;i++)if(unlikely(!(copy[i]=mount_entry_new()))){
			while(i)file_mount_put(copy[--i]);
			kvfree(copy),copy=NULL;
			RET(ENOMEM);
		}
		spinlock_lock(&mount_lock);
		if(unlikely(count!=mount_count_locked(from))){
			spinlock_unlock(&mount_lock);
			for(i=0;i<count;i++)file_mount_put(copy[i]);
			kvfree(copy),copy=NULL;
			continue;
		}
		for(l=list_first(from->mounts);l;l=list_next(l)){
			mount_entry*src=container_of(l,mount_entry,list);
			if(src->mounting||src->unmounting){
				spinlock_unlock(&mount_lock);
				for(i=0;i<count;i++)file_mount_put(copy[i]);
				kvfree(copy);
				copy=NULL;
				RET(EBUSY);
			}
		}
		for(l=list_first(from->mounts);l;l=list_next(l)){
			mount_entry*src=container_of(l,mount_entry,list);
			mount_entry*dst=copy[seen++];
			dst->fs=filesystem_ref(src->fs);
			dst->id=src->id;
			dst->alias=src->alias?file_ref(src->alias):NULL;
			if(dst->alias){
				dst->alias->mount_id=dst->id;
			}
			dst->flags=src->flags;
			dst->target_dev=src->target_dev;
			dst->target_ino=src->target_ino;
			dst->target_type=src->target_type;
			dst->target_parent_dev=src->target_parent_dev;
			dst->target_parent_ino=src->target_parent_ino;
			strlcpy(dst->target_name,src->target_name,sizeof(dst->target_name));
			dst->propagation=src->propagation;
			strlcpy(dst->root,src->root,sizeof(dst->root));
			dst->mounting=src->mounting;
			dst->unmounting=false;
			dst->owner=false;
			strlcpy(dst->path,src->path,sizeof(dst->path));
			dst->anchor.top=dentry_ref(src->anchor.top);
			if((dst->anchor.point=dentry_ref(src->anchor.point)))
				filesystem_cache_ref(dst->anchor.point->sb);
			src->copy=dst;
			mount_list_add_locked(to,dst);
		}
		for(l=list_first(from->mounts);l;l=list_next(l)){
			mount_entry*src=container_of(l,mount_entry,list);
			if(src->anchor.parent)
				src->copy->anchor.parent=file_mount_ref(src->anchor.parent->copy);
		}
		for(l=list_first(from->mounts);l;l=list_next(l))
			container_of(l,mount_entry,list)->copy=NULL;
		spinlock_unlock(&mount_lock);
		kvfree(copy);
		return 0;
	}
	return EBUSY;
}

void filesystem_mount_namespace_release(mnt_namespace*ns){
	mount_entry*entry;
	mnt_namespace**live=NULL;
	size_t live_count=0;
	bool snapshot_ok=false;
	list*mounts,*node,*next;
	if(unlikely(!ns))return;
	if(mnt_ns_snapshot(&live,&live_count)==0)snapshot_ok=true;
	spinlock_lock(&mount_lock);
	mounts=ns->mounts;
	ns->mounts=NULL;
	ns->mount_count=0;
	for(node=mounts?list_first(mounts):NULL;node;node=list_next(node)){
		entry=container_of(node,mount_entry,list);
		mount_point_unlink_locked(entry);
		entry->ns=NULL;
		if(entry->fs&&entry->fs->mount&&
			snapshot_ok&&mount_fs_entry_refs_locked(
				live,live_count,entry->fs)==0){
			entry->detached=entry->fs->mount;
			entry->fs->mount=NULL;
		}
	}
	spinlock_unlock(&mount_lock);
	for(size_t index=0;index<live_count;index++)ns_put(&live[index]->ns);
	kvfree(live);
	for(node=mounts?list_first(mounts):NULL;node;node=next){
		next=list_next(node);
		entry=container_of(node,mount_entry,list);
		mount_anchor_put(&entry->anchor);
		if(entry->detached)file_unref(entry->detached);
		if(entry->alias)file_unref(entry->alias);
		filesystem_unref(entry->fs);
		file_mount_put(entry);
	}
}

static bool mount_hidden_by_unbindable_locked(const mount_entry*item,const char*source){
	if(item->propagation==MS_UNBINDABLE)return true;
	while((item=item->anchor.parent))
		if(item->propagation==MS_UNBINDABLE&&strcmp(item->path,source))return true;
	return false;
}

typedef struct bind_mount_desc{
	char source[FILE_PATH_MAX];
	char target[FILE_PATH_MAX];
	size_t length;
}bind_mount_desc;

static __attribute__((noinline)) int bind_descendant_target(
	const char*source,const char*target,const char*path,char*out
){
	char suffix[FILE_PATH_MAX];
	size_t source_len=strlen(source);
	if(!strcmp(path,source))suffix[0]=0;
	else strlcpy(suffix,path+source_len,sizeof(suffix));
	if(!strcmp(source,"/"))strlcpy(suffix,path,sizeof(suffix));
	if(snprintf(out,FILE_PATH_MAX,"%s%s",target,suffix)>=FILE_PATH_MAX)
		return ENAMETOOLONG;
	return 0;
}

static __attribute__((noinline)) int bind_collect_descendants(
	mnt_namespace*ns,const char*source,const char*target,
	bind_mount_desc**out,size_t*out_count
){
	bind_mount_desc*desc=NULL;
	list*l;
	size_t found=0,used=0;
	bool overflow=false;
	if(unlikely(!ns||!source||!target||!out||!out_count))RET(EINVAL);
	*out=NULL,*out_count=0;
	spinlock_lock(&mount_lock);
	if((l=list_first(ns->mounts)))do{
		mount_entry*item=container_of(l,mount_entry,list);
		char path[FILE_PATH_MAX];
		if(item->mounting||!mount_path_contains(source,item->path)||
			!strcmp(source,item->path))continue;
		if(mount_hidden_by_unbindable_locked(item,source))continue;
		if(bind_descendant_target(source,target,item->path,path)){
			overflow=true;
			continue;
		}
		found++;
	}while((l=list_next(l)));
	spinlock_unlock(&mount_lock);
	if(unlikely(overflow))RET(ENAMETOOLONG);
	if(!found)return 0;
	if(unlikely(!(desc=kvzalloc(found*sizeof(*desc)))))RET(ENOMEM);
	spinlock_lock(&mount_lock);
	if((l=list_first(ns->mounts)))do{
		mount_entry*item=container_of(l,mount_entry,list);
		bind_mount_desc entry;
		size_t at;
		if(item->mounting||!mount_path_contains(source,item->path)||
			!strcmp(source,item->path))continue;
		if(mount_hidden_by_unbindable_locked(item,source))continue;
		if(bind_descendant_target(source,target,item->path,entry.target)){
			spinlock_unlock(&mount_lock);
			kvfree(desc);
			RET(EBUSY);
		}
		if(unlikely(used>=found)){
			spinlock_unlock(&mount_lock);
			kvfree(desc);
			RET(EBUSY);
		}
		strlcpy(entry.source,item->path,sizeof(entry.source));
		entry.length=strlen(entry.source);
		at=used;
		while(at&&desc[at-1].length>entry.length){
			desc[at]=desc[at-1];
			at--;
		}
		desc[at]=entry;
		used++;
	}while((l=list_next(l)));
	spinlock_unlock(&mount_lock);
	*out=desc,*out_count=used;
	return 0;
}

static __attribute__((noinline)) int bind_descendant_mounts(
	mnt_namespace*ns,const bind_mount_desc*desc,size_t count,size_t*reserved,bool*gone
){
	mount_entry*candidate;
	file*root=NULL,*parent=NULL,*node=NULL;
	file*alias=NULL;
	filesystem*fs=NULL;
	mount_entry*e;
	char parent_path[FILE_PATH_MAX];
	char*leaf;
	uint64_t flags=0;
	int r=0;
	if(mount_driver_test_hook)mount_driver_test_hook(mount_driver_test_context);
	for(size_t index=0;index<count;index++){
		candidate=NULL;
		spinlock_lock(&mount_lock);
		candidate=mount_lookup_locked(ns,desc[index].source);
		if(candidate&&(candidate->mounting||
			mount_lookup_locked(ns,desc[index].target)))candidate=NULL;
		if(!candidate){
			spinlock_unlock(&mount_lock);
			r=EBUSY;
			goto fail;
		}
		root=candidate->alias?file_ref(candidate->alias):
			(candidate->fs&&candidate->fs->mount?file_ref(candidate->fs->mount):NULL);
		fs=candidate->fs?filesystem_ref(candidate->fs):NULL;
		flags=candidate->flags;
		spinlock_unlock(&mount_lock);
		if(!root||!fs){
			r=EINVAL;
			goto fail;
		}
		strlcpy(parent_path,desc[index].target,sizeof(parent_path));
		leaf=strrchr(parent_path,'/');
		if(!leaf||leaf==parent_path||!leaf[1]){
			r=EINVAL;
			goto fail;
		}
		*leaf++=0;
		if((r=file_open(NULL,&parent,parent_path,FILE_PATH|FILE_DIR|FILE_NOFOLLOW))){
			log_error("recursive bind parent %s: %s",parent_path,strerror(r));
			goto fail;
		}
		if((r=file_open(parent,&node,leaf,FILE_PATH|FILE_NOFOLLOW))){
			log_error("recursive bind target %s/%s: %s",parent_path,leaf,strerror(r));
			goto fail;
		}
		if(unlikely(!(alias=file_new_alias(root,parent,leaf)))){
			r=ENOMEM;
			goto fail;
		}
		if(unlikely(!(e=mount_entry_new()))){
			r=ENOMEM;
			goto fail;
		}
		if(unlikely((r=mount_anchor_get(&e->anchor,desc[index].target,node,NULL,root)))){
			file_mount_put(e);
			goto fail;
		}
		strlcpy(e->path,desc[index].target,sizeof(e->path));
		e->fs=fs,fs=NULL;
		e->alias=alias,alias=NULL;
		e->flags=flags;
		e->target_dev=node->fs?node->fs->dev:0;
		e->target_ino=file_inode_number(node);
		e->target_type=node->type;
		e->target_parent_dev=parent->fs?parent->fs->dev:0;
		e->target_parent_ino=file_inode_number(parent);
		strlcpy(e->target_name,leaf,sizeof(e->target_name));
		e->mounting=true;
		e->activating_owner=task_current();
		spinlock_lock(&mount_lock);
		*gone=!dentry_attached(e->anchor.point);
		if(unlikely(*gone||mount_lookup_locked(ns,e->path)||
			mount_remove_file_blocked_locked(node)||
			mount_top_path(e->anchor.top,NULL,e->root)||
			mount_replaced_locked(e->anchor.point)||
			mount_overlaps_unmount_locked(ns,e->path))){
			spinlock_unlock(&mount_lock);
			mount_anchor_put(&e->anchor);
			filesystem_unref(e->fs);
			file_unref(e->alias);
			file_mount_put(e);
			r=*gone?ENOENT:EBUSY;
			goto fail;
		}
		e->id=next_mount_id++;
		if(unlikely(next_mount_id==0))next_mount_id=(UL(1)<<31)+1;
		e->alias->mount_id=e->id;
		ns->mount_reserved--,(*reserved)--;
		e->anchor.parent=mount_parent_get_locked(ns,e->path);
		mount_list_add_locked(ns,e);
		mount_generation++;
		spinlock_unlock(&mount_lock);
		file_unref(parent),parent=NULL;
		file_unref(node),node=NULL;
		file_unref(root),root=NULL;
	}
	return 0;
fail:
	if(parent)file_unref(parent);
	if(node)file_unref(node);
	if(root)file_unref(root);
	if(alias)file_unref(alias);
	if(fs)filesystem_unref(fs);
	return r;
}

static void bind_finish(mnt_namespace*ns,const char*target){
	list*l;
	spinlock_lock(&mount_lock);
	if((l=list_first(ns->mounts)))do{
		mount_entry*item=container_of(l,mount_entry,list);
		if(item->mounting&&mount_path_contains(target,item->path))
			item->mounting=false,item->activating_owner=NULL;
	}while((l=list_next(l)));
	mount_generation++;
	spinlock_unlock(&mount_lock);
}

static void bind_rollback(mnt_namespace*ns,const char*target){
	for(;;){
		mount_entry*item=NULL;
		list*l;
		spinlock_lock(&mount_lock);
		if((l=list_first(ns->mounts)))do{
			mount_entry*candidate=container_of(l,mount_entry,list);
			if(candidate->mounting&&candidate->activating_owner==task_current()&&
				mount_path_contains(target,candidate->path)){
				item=candidate;
				break;
			}
		}while((l=list_next(l)));
		if(!item){
			spinlock_unlock(&mount_lock);
			break;
		}
		mount_list_del_locked(ns,item);
		mount_generation++;
		spinlock_unlock(&mount_lock);
		mount_anchor_put(&item->anchor);
		if(item->alias)file_unref(item->alias);
		if(item->fs)filesystem_unref(item->fs);
		file_mount_put(item);
	}
}

/* How often what changed under a mount's feet is looked at again. */
#define MOUNT_PATH_TRIES 16U

static void mount_place_put(mount_place*place){
	filesystem*fs=place->walked?place->walked->sb:NULL;
	dentry_put(place->walked),place->walked=NULL;
	if(fs)filesystem_cache_unref(fs);
	file_unref(place->parent),place->parent=NULL;
}

/* Whether a mount which returned r is to look at its path once more. */
static bool mount_place_retry(const mount_place*place,int r,bool*again){
	return r&&place->gone&&!*again&&(*again=true);
}

static void mount_entry_set_target(mount_entry*e,file*target,const mount_place*place){
	e->target_dev=target->fs?target->fs->dev:0;
	e->target_ino=file_inode_number(target);
	e->target_type=target->type;
	e->target_parent_dev=place->parent&&place->parent->fs?place->parent->fs->dev:0;
	e->target_parent_ino=place->parent?file_inode_number(place->parent):0;
	strlcpy(e->target_name,place->name,sizeof(e->target_name));
}

/* What security_sb_mount is asked about a mount. */
typedef struct mount_request{
	const char*type;
	uint64_t flags;
	const char*options;
}mount_request;

#ifdef CONFIG_FULL_SELFTEST
static bool mount_place_view_fails;

void filesystem_test_fail_mount_place_view(bool fail){
	mount_place_view_fails=fail;
}
#endif

/*
 * A handle on fo as one opened at place has it. That of fo itself keeps what a
 * policy settled for the name it was opened by, which a rename leaves behind.
 */
static int mount_place_view(file*fo,const mount_place*place,file**out){
#ifdef CONFIG_FULL_SELFTEST
	if(unlikely(mount_place_view_fails))return ENOMEM;
#endif
	// the top of a tree has no name to lose
	if(!place->parent||!place->name[0])*out=file_ref(fo);
	else *out=file_new_alias(fo,place->parent,place->name);
	return *out?0:errno?:ENOMEM;
}

static int mount_place_permission(file*target,const mount_place*place,const mount_request*request){
	file*view;
	int r;
	if((r=mount_place_view(target,place,&view)))return r;
	r=security_sb_mount(view,request->type,request->flags,request->options);
	file_unref(view);
	return r;
}

/*
 * Takes the mount path lock for a mount on target, of source if not NULL, with
 * their paths pinned and target seen still to be at its own, which place tells
 * and where request is permitted. The walks which see that run before the lock:
 * they may wait for a file system. Without a request it is for pivot_root, which
 * has asked by itself and never waits for a mount under way.
 */
static int mount_path_enter(
	file*source,char*source_path,file*target,char*target_path,mount_place*place,
	const mount_request*request,mount_remove_guard*guard
){
	char*now=malloc(FILE_PATH_MAX);
	int r;
	*place=(mount_place){0};
	if(unlikely(!now))RET(ENOMEM);
	for(unsigned attempt=1;;attempt++){
		bool moved=false;
		if((source&&!file_get_path(source,source_path,FILE_PATH_MAX))||
			!file_get_path(target,target_path,FILE_PATH_MAX)){
			r=ENAMETOOLONG;
			break;
		}
		if((r=filesystem_mount_path_pin(target_path,source?source_path:NULL,false,!request,guard)))break;
		// renamed before the pin was there
		if(!file_get_path(target,now,FILE_PATH_MAX)||strcmp(now,target_path)||
			(source&&(!file_get_path(source,now,FILE_PATH_MAX)||strcmp(now,source_path))))moved=true;
		else{
			const uint64_t generation=filesystem_mount_generation();
			if(!(r=mount_path_walk(target,target_path,false,place))&&
				!(r=file_get_place(target,&place->parent,place->name))&&
				!(r=request?mount_place_permission(target,place,request):0)&&
				!(r=filesystem_mount_path_begin())){
				if(generation==filesystem_mount_generation())break;
				filesystem_mount_path_end();
				moved=true;
			}
			mount_place_put(place);
		}
		if(moved||r)filesystem_mount_path_remove_end(guard);
		if(!moved)break;
		if(attempt==MOUNT_PATH_TRIES){
			r=EBUSY;
			break;
		}
	}
	free(now);
	return r;
}

/*
 * Lets go of the mount path lock for a call which may wait for a file system.
 * The pin becomes a move in the folders of covered meanwhile: a mount, unmount
 * or rename at, above or below waits for it, and no other does.
 */
static void mount_guard_hold(mount_remove_guard*guard,filesystem*covered){
	spinlock_lock(&mount_lock);
	guard->fs=covered;
	guard->kind=MOUNT_GUARD_MOVE;
	guard->mounting=true;
	spinlock_unlock(&mount_lock);
	filesystem_mount_path_end();
}

static void mount_guard_resume(mount_remove_guard*guard){
	/* What was inserted before has to be finished or taken out. */
	(void)filesystem_mount_path_begin();
	spinlock_lock(&mount_lock);
	guard->kind=MOUNT_GUARD_PIN;
	guard->mounting=false;
	guard->fs=NULL;
	mount_remove_count++;
	spinlock_unlock(&mount_lock);
	wait_queue_wake_all(&mount_remove_queue);
}

static void mount_path_leave(mount_remove_guard*guard,mount_place*place){
	filesystem_mount_path_end();
	filesystem_mount_path_remove_end(guard);
	mount_place_put(place);
}

static int bind_mount_once(
	file*source,file*target,bool recursive,const mount_request*request,mount_place*place
){
	int r;
	char source_path[FILE_PATH_MAX],target_path[FILE_PATH_MAX];
	file*alias;
	mount_entry*e;
	bind_mount_desc*desc=NULL;
	size_t desc_count=0,reserved=0;
	mnt_namespace*ns=NULL;
	mount_remove_guard guard;
	list*l;
	if((r=mount_path_enter(source,source_path,target,target_path,place,request,&guard))!=0)return r;
	if(unlikely(!(ns=mnt_ns_current()))){r=ENOENT;goto done;}
	if(unlikely(!strcmp(target_path,"/"))){
		r=EBUSY;
		goto done;
	}
	if(source->type==FILE_FOLDER&&target->type!=FILE_FOLDER){
		r=ENOTDIR;
		goto done;
	}
	if(source->type!=FILE_FOLDER&&target->type==FILE_FOLDER){
		r=EINVAL;
		goto done;
	}
	if(unlikely(!source->fs||!source->fs->drv)){
		r=EINVAL;
		goto done;
	}
	spinlock_lock(&mount_lock);
	mount_entry*source_entry=mount_lookup_locked(ns,source_path);
	if(source_entry&&source_entry->propagation==MS_UNBINDABLE){
		spinlock_unlock(&mount_lock);
		r=EINVAL;
		goto done;
	}
	spinlock_unlock(&mount_lock);
	if(recursive&&source->type==FILE_FOLDER&&
		(r=bind_collect_descendants(ns,source_path,target_path,
			&desc,&desc_count))!=0)goto done;
	// all of the tree or none of it
	if((r=mount_reserve(ns,1+desc_count))!=0)goto done;
	reserved=1+desc_count;
	if(unlikely(!(alias=file_new_alias(source,place->parent,place->name)))){
		r=ENOMEM;
		goto done;
	}
	if(unlikely(!(e=mount_entry_new()))){
		file_unref(alias);
		r=ENOMEM;
		goto done;
	}
	if(unlikely((r=mount_anchor_get(&e->anchor,target_path,target,place,source)))){
		file_unref(alias);
		file_mount_put(e);
		goto done;
	}
	strlcpy(e->path,target_path,sizeof(e->path));
	e->fs=filesystem_ref(source->fs);
	e->alias=alias;
	e->flags=file_mount_flags(source);
	mount_entry_set_target(e,target,place);
	e->propagation=MS_PRIVATE;
	e->mounting=true;
	e->activating_owner=task_current();
	spinlock_lock(&mount_lock);
	place->gone=!dentry_attached(e->anchor.point);
	if(unlikely(place->gone||mount_lookup_locked(ns,e->path)||mount_remove_file_blocked_locked(target)||
		mount_top_path(e->anchor.top,NULL,e->root)||
		mount_replaced_locked(e->anchor.point)||
		mount_overlaps_unmount_locked(ns,e->path))){
		spinlock_unlock(&mount_lock);
		mount_anchor_put(&e->anchor);
		filesystem_unref(e->fs);
		file_unref(e->alias);
		file_mount_put(e);
		r=place->gone?ENOENT:EBUSY;
		goto done;
	}
	if((l=list_first(ns->mounts)))do{
		mount_entry*item=container_of(l,mount_entry,list);
		/* Nor of a file system which is writing its last. */
		if(mount_path_contains(target_path,item->path)||(item->shutting_down&&item->fs==source->fs)){
			spinlock_unlock(&mount_lock);
			mount_anchor_put(&e->anchor);
			filesystem_unref(e->fs);
			file_unref(e->alias);
			file_mount_put(e);
			r=EBUSY;
			goto done;
		}
	}while((l=list_next(l)));
	e->id=next_mount_id++;
	if(unlikely(next_mount_id==0))next_mount_id=(UL(1)<<31)+1;
	target->mount_id=e->id;
	alias->mount_id=e->id;
	ns->mount_reserved--,reserved--;
	e->anchor.parent=mount_parent_get_locked(ns,e->path);
	mount_list_add_locked(ns,e);
	mount_generation++;
	spinlock_unlock(&mount_lock);
	if(recursive&&source->type==FILE_FOLDER){
		/* It looks up each target, through whatever file systems those are in. */
		mount_guard_hold(&guard,target->fs);
		r=bind_descendant_mounts(ns,desc,desc_count,&reserved,&place->gone);
		mount_guard_resume(&guard);
	}else r=0;
	if(r){
		bind_rollback(ns,target_path);
		goto done;
	}
	bind_finish(ns,target_path);
	notify_mount_change();
	log_info("bound %s on %s",source_path,target_path);
done:
	if(desc)kvfree(desc);
	if(reserved)mount_unreserve(ns,reserved);
	if(ns)ns_put(&ns->ns);
	mount_path_leave(&guard,place);
	return r;
}

/* request NULL: for pivot_root, see mount_path_enter. */
static int bind_mount(file*source,file*target,bool recursive,const mount_request*request){
	mount_place place;
	bool again=false;
	int r;
	if(unlikely(!source||!target))RET(EINVAL);
	do r=bind_mount_once(source,target,recursive,request,&place);
	while(mount_place_retry(&place,r,&again));
	return r;
}

int filesystem_bind(file*source,file*target,bool recursive){
	const mount_request request={.flags=MS_BIND|(recursive?MS_REC:0)};
	int r;
	if(unlikely(!source||!target))RET(EINVAL);
	if((r=security_sb_mount(target,NULL,request.flags,NULL)))return r;
	return bind_mount(source,target,recursive,&request);
}

typedef struct mount_tree_move_update{
	mount_entry*entry;
	char path[FILE_PATH_MAX];
	char old_path[FILE_PATH_MAX];
}mount_tree_move_update;

static int filesystem_move_once(file*source,file*target,mount_place*place){
	// of FILE_PATH_MAX each, which is too much for the stack
	char*source_path=malloc(3*FILE_PATH_MAX),*target_path,*rebase_path;
	char old_target_name[FILE_NAME_MAX];
	file*root=NULL,*alias=NULL,*old=NULL;
	mount_tree_move_update*updates=NULL;
	size_t update_capacity=0,update_count=0,committed_descendants=0;
	mount_entry*e;
	mnt_namespace*ns=NULL;
	dev_t old_target_dev,old_target_parent_dev;
	uint64_t old_target_ino,old_target_parent_ino;
	file_type old_target_type;
	list*l;
	mount_move_mark mark={0};
	mount_anchor anchor={0};
	mount_remove_guard guard;
	const mount_request request={.flags=MS_MOVE};
	int r;
	*place=(mount_place){0};
	if(unlikely(!source_path))RET(ENOMEM);
	target_path=source_path+FILE_PATH_MAX;
	rebase_path=target_path+FILE_PATH_MAX;
	if((r=mount_path_enter(source,source_path,target,target_path,place,&request,&guard))!=0){
		free(source_path);
		return r;
	}
	if(unlikely(!(ns=mnt_ns_current()))){r=ENOENT;goto done;}
	if((source->type==FILE_FOLDER)!=(target->type==FILE_FOLDER)){
		r=EINVAL;
		goto done;
	}
	if(!strcmp(source_path,"/")||!strcmp(source_path,target_path)||
		mount_path_contains(source_path,target_path)||
		!place->parent||!place->name[0]){
		r=EINVAL;
		goto done;
	}
	if(unlikely((r=mount_anchor_get(&anchor,target_path,target,place,NULL))))goto done;
	spinlock_lock(&mount_lock);
	update_capacity=mount_count_locked(ns);
	spinlock_unlock(&mount_lock);
	if(update_capacity&&
		unlikely(!(updates=kvzalloc(update_capacity*sizeof(*updates))))){
		r=ENOMEM;
		goto done;
	}
	spinlock_lock(&mount_lock);
	if(unlikely(!(e=mount_lookup_file_locked(ns,source,source_path)))||e->mounting||e->unmounting||
		mount_lookup_locked(ns,target_path)){
		spinlock_unlock(&mount_lock);
		r=EINVAL;
		goto done;
	}
	if(unlikely(!mount_entry_matches_file_locked(e,source))){
		spinlock_unlock(&mount_lock);
		r=EBUSY;
		goto done;
	}
	root=file_ref(e->alias?(e->alias->alias_of?:e->alias):source);
	spinlock_unlock(&mount_lock);
	if(unlikely(!(alias=file_new_alias(root,place->parent,place->name)))){
		r=ENOMEM;
		goto done;
	}
	spinlock_lock(&mount_lock);
	if(unlikely(mount_remove_file_blocked_locked(target)||
		mount_replaced_locked(anchor.point)||
		mount_overlaps_unmount_locked(ns,target_path))){
		spinlock_unlock(&mount_lock);
		r=EBUSY;
		goto done;
	}
	if((l=list_first(ns->mounts)))do{
		mount_entry*item=container_of(l,mount_entry,list);
		if(item==e)continue;
		if(mount_path_contains(target_path,item->path)||
			(item->alias&&mount_within_locked(item,e))){
			spinlock_unlock(&mount_lock);
			r=EBUSY;
			goto done;
		}
	}while((l=list_next(l)));
	if((l=list_first(ns->mounts)))do{
		mount_entry*item=container_of(l,mount_entry,list);
		if(!mount_within_locked(item,e))continue;
		if(unlikely((r=mount_path_rebase(source_path,target_path,
			item->path,rebase_path,FILE_PATH_MAX))!=0))goto unlock;
		if(unlikely(item!=e&&mount_lookup_locked(ns,rebase_path))){
			r=EBUSY;
			goto unlock;
		}
		if(unlikely(item->mounting||item->unmounting||mount_overlaps_unmount_locked(ns,rebase_path))){
			r=EBUSY;
			goto unlock;
		}
		if(unlikely(update_count>=update_capacity)){
			r=EBUSY;
			goto unlock;
		}
		updates[update_count].entry=item;
		strlcpy(updates[update_count].old_path,item->path,
			sizeof(updates[update_count].old_path));
		strlcpy(updates[update_count].path,rebase_path,
			sizeof(updates[update_count].path));
		update_count++;
	}while((l=list_next(l)));
	mount_move_begin_locked(&mark,MOUNT_GUARD_PIN,ns,NULL,source_path,target_path);
	mark.point=anchor.point;
	spinlock_unlock(&mount_lock);
	if(move_commit_test_hook&&move_commit_test_hook(
		move_commit_test_context,0)){
		r=EIO;
		goto done;
	}
	spinlock_lock(&mount_lock);
	old_target_dev=e->target_dev;
	old_target_ino=e->target_ino;
	old_target_type=e->target_type;
	old_target_parent_dev=e->target_parent_dev;
	old_target_parent_ino=e->target_parent_ino;
	strlcpy(old_target_name,e->target_name,sizeof(old_target_name));
	mount_entry_set_target(e,target,place);
	for(size_t index=0;index<update_count;index++){
		mount_entry*entry=updates[index].entry;
		strlcpy(entry->path,updates[index].path,sizeof(entry->path));
		if(entry!=e)committed_descendants++;
		if(move_commit_test_hook){
			spinlock_unlock(&mount_lock);
			r=move_commit_test_hook(
				move_commit_test_context,committed_descendants);
			spinlock_lock(&mount_lock);
			if(r){
				r=EIO;
				goto rollback;
			}
		}
	}
	// mount_lock is not let go of from here until it is there
	if(unlikely((place->gone=!dentry_attached(anchor.point)))){
		r=ENOENT;
		goto rollback;
	}
	old=e->alias;
	alias->mount_id=e->id;
	e->alias=alias,alias=NULL;
	// what is mounted below stays where it is in it; anchor takes what is let go of
	const mount_anchor left={.parent=e->anchor.parent,.point=e->anchor.point};
	mount_point_unlink_locked(e);
	e->anchor.parent=mount_parent_get_locked(ns,target_path);
	e->anchor.point=anchor.point;
	mount_point_link_locked(e);
	anchor=left,mark.point=NULL;
	mount_generation++;
	spinlock_unlock(&mount_lock);
	mount_move_end(&mark);
	if(old)file_unref(old),old=NULL;
	notify_mount_change();
	log_info("moved mount to %s",target_path);
	r=0;
	goto done;
rollback:
	e->target_dev=old_target_dev;
	e->target_ino=old_target_ino;
	e->target_type=old_target_type;
	e->target_parent_dev=old_target_parent_dev;
	e->target_parent_ino=old_target_parent_ino;
	strlcpy(e->target_name,old_target_name,sizeof(e->target_name));
	for(size_t index=0;index<update_count;index++)
		strlcpy(updates[index].entry->path,updates[index].old_path,
			sizeof(updates[index].entry->path));
unlock:
	spinlock_unlock(&mount_lock);
done:
	mount_move_end(&mark);
	mount_anchor_put(&anchor);
	if(updates)kvfree(updates);
	if(root)file_unref(root);
	if(alias)file_unref(alias);
	if(old)file_unref(old);
	if(ns)ns_put(&ns->ns);
	mount_path_leave(&guard,place);
	free(source_path);
	return r;
}

int filesystem_move(file*source,file*target){
	mount_place place;
	bool again=false;
	int r;
	if(unlikely(!source||!target))RET(EINVAL);
	if((r=security_sb_mount(target,NULL,MS_MOVE,NULL)))return r;
	do r=filesystem_move_once(source,target,&place);
	while(mount_place_retry(&place,r,&again));
	return r;
}

/* Asks about both where they are now. The caller keeps renames away. */
static int pivot_place_permission(file*new_root,file*put_old){
	file*const files[]={new_root,put_old};
	file*views[2]={NULL,NULL};
	int r=0;
	for(size_t index=0;index<2&&!r;index++){
		mount_place place={.parent=NULL};
		if(!(r=file_get_place(files[index],&place.parent,place.name)))
			r=mount_place_view(files[index],&place,&views[index]);
		file_unref(place.parent);
	}
	if(!r)r=security_sb_pivotroot(views[0],views[1]);
	file_unref(views[0]);
	file_unref(views[1]);
	return r;
}

int filesystem_pivot_root(file*new_root,file*put_old){
	char*storage=NULL,*new_path,*old_path,*put_path,*cwd_path;
	file*old_root=NULL,*cwd=NULL;
	fs_context*ctx=NULL;
	mount_entry*entry;
	mnt_namespace*ns;
	task*tsk=task_current();
	mount_remove_guard guard;
	bool pinned=false;
	int r=0;
	if(unlikely(!new_root||!put_old||!tsk))RET(EINVAL);
	if((r=security_sb_pivotroot(new_root,put_old)))return r;
	if(unlikely(new_root->type!=FILE_FOLDER||put_old->type!=FILE_FOLDER))
		RET(ENOTDIR);
	if(unlikely(!(ns=mnt_ns_current())))RET(ENOENT);
	if(unlikely(!(storage=malloc(4*FILE_PATH_MAX)))){
		r=ENOMEM;
		goto done;
	}
	new_path=storage,old_path=new_path+FILE_PATH_MAX;
	put_path=old_path+FILE_PATH_MAX,cwd_path=put_path+FILE_PATH_MAX;
	/*
	 * Every path changes under it: all moves are waited for. Not mounts under
	 * way: one at what it works on is EBUSY by the checks below.
	 */
	if((r=filesystem_mount_path_pin("/",NULL,false,true,&guard))!=0)goto done;
	pinned=true;
	old_root=task_get_root(tsk);
	if(!old_root&&filesystem_get_root())old_root=file_ref(filesystem_get_root());
	if(unlikely(!old_root)){
		r=ENOENT;
		goto done;
	}
	if(unlikely(!file_get_path(new_root,new_path,FILE_PATH_MAX)||
		!file_get_path(put_old,put_path,FILE_PATH_MAX)||
		!file_get_path(old_root,old_path,FILE_PATH_MAX))){
		r=ENAMETOOLONG;
		goto done;
	}
	if((r=pivot_place_permission(new_root,put_old)))goto done;
	if(new_root==old_root||!strcmp(new_path,old_path)||
		!strcmp(new_path,put_path)){
		r=EBUSY;
		goto done;
	}
	if(!mount_path_contains(new_path,put_path)||!strcmp(new_path,put_path)){
		r=EINVAL;
		goto done;
	}
	spinlock_lock(&mount_lock);
	/* Nothing is pivoted over, or away from under, a mount still being made. */
	for(list*l=list_first(ns->mounts);l;l=list_next(l)){
		const mount_entry*item=container_of(l,mount_entry,list);
		if(!item->mounting||!mount_path_contains(new_path,item->path))continue;
		spinlock_unlock(&mount_lock);
		r=EBUSY;
		goto done;
	}
	entry=mount_lookup_locked(ns,new_path);
	if(!entry||entry->mounting||entry->unmounting||strcmp(entry->path,new_path)||
		!mount_lookup_locked(ns,old_path)||mount_lookup_locked(ns,put_path)){
		spinlock_unlock(&mount_lock);
		r=EINVAL;
		goto done;
	}
	spinlock_unlock(&mount_lock);
	if(unlikely(!(ctx=task_fs_get(tsk)))){
		r=ENOENT;
		goto done;
	}
	/* Reattach the old root as a real mount edge below the new root. */
	if((r=bind_mount(old_root,put_old,false,NULL))!=0)goto done;
	cwd=fs_context_get_cwd(ctx);
	if(!cwd||!file_get_path_from_root(new_root,cwd,cwd_path,FILE_PATH_MAX)){
		if(cwd)file_unref(cwd);
		if(unlikely(!(cwd=file_ref(new_root)))){
			r=ENOMEM;
			goto done;
		}
	}
	if((r=fs_context_pivot(ctx,new_root,cwd))==0)
		log_info("pivoted root from %s to %s",old_path,new_path);
done:
	if(cwd)file_unref(cwd);
	if(ctx)fs_context_put(ctx);
	if(old_root)file_unref(old_root);
	if(pinned)filesystem_mount_path_remove_end(&guard);
	ns_put(&ns->ns);
	free(storage);
	return r;
}

/*
 * The gate's check judges a volume as it was found at mount: a running f2fs
 * with an orphan in its checkpoint fails it. What stops writes later takes the
 * admission away.
 */
static int filesystem_remount_write_check(filesystem*fs){
	if(!fs||!fs->write_gate_required)return 0;
	return __atomic_load_n(&fs->write_admitted,__ATOMIC_ACQUIRE)?0:EROFS;
}

int filesystem_remount(file*at,uint64_t flags){
	char path[FILE_PATH_MAX];
	mount_entry*e;
	mnt_namespace*ns;
	filesystem*fs=NULL;
	uint64_t mount_id=0;
	uint64_t fixed=0;
	uint64_t old_policy=0,new_policy=0;
	uint64_t readonly_flags=0;
	bool close_write_session=false,remount_committed=false;
	int r;
	if(unlikely(!at))RET(EINVAL);
	if((r=security_sb_mount(at,NULL,flags|MS_REMOUNT,NULL)))return r;
	if(unlikely(!(ns=mnt_ns_current())))RET(EINVAL);
	if(unlikely(!file_get_path(at,path,sizeof(path)))){
		ns_put(&ns->ns);
		return ENAMETOOLONG;
	}
	spinlock_lock(&mount_lock);
	if(unlikely(!(e=mount_lookup_file_locked(ns,at,path)))||e->mounting||e->unmounting)r=EINVAL;
	// the path may lead to another mount by now, and at is what was checked
	else if(unlikely(!mount_entry_matches_file_locked(e,at)))r=EBUSY;
	else if((fixed=e->fs?e->fs->fixed_flags:0)&
		~(flags&~(uint64_t)MS_REMOUNT))r=EROFS;
	else{
		old_policy=e->flags|filesystem_policy_flags(e->fs);
		if(flags&MS_BIND){
			if((flags&MS_RDONLY)&&e->writers)r=EBUSY;
			else{
				uint64_t new_flags=flags&~(uint64_t)(MS_REMOUNT|MS_BIND);
				if(e->fs->mount_readonly)new_flags|=MS_RDONLY;
				r=!(new_flags&MS_RDONLY)?filesystem_remount_write_check(e->fs):0;
				if(!r){
					__atomic_store_n(&e->flags,new_flags,__ATOMIC_RELAXED);
					new_policy=new_flags|filesystem_policy_flags(e->fs);
					fs=e->fs?filesystem_ref(e->fs):NULL;
					mount_id=e->id;
					mount_generation++;
					r=0;
				}
			}
		}else if((flags&MS_RDONLY)&&e->fs->fs_writers)r=EBUSY;
		else{
			uint64_t new_flags=flags&~(uint64_t)(MS_REMOUNT|MS_BIND);
			r=!(new_flags&MS_RDONLY)?filesystem_remount_write_check(e->fs):0;
			if(!r&&(new_flags&MS_RDONLY)&&!(old_policy&MS_RDONLY)&&
				e->fs->write_gate_required){
				const fs_write_gate*gate=e->fs->drv?e->fs->drv->write_gate:NULL;
				if(!gate||!gate->remount_readonly)r=EOPNOTSUPP;
				else{
					readonly_flags=new_flags|MS_RDONLY;
					e->flags=readonly_flags;
					e->unmounting=true;
					fs=filesystem_ref(e->fs);
					mount_id=e->id;
					close_write_session=true;
					mount_generation++;
					r=0;
				}
			}
			else if(!r){
				if(e->fs->mount_readonly)new_flags|=MS_RDONLY;
				__atomic_store_n(&e->flags,new_flags,__ATOMIC_RELAXED);
				__atomic_store_n(&e->fs->fs_readonly,
					!!(new_flags&MS_RDONLY),__ATOMIC_RELAXED);
				new_policy=new_flags|filesystem_policy_flags(e->fs);
				fs=e->fs?filesystem_ref(e->fs):NULL;
				mount_id=e->id;
				mount_generation++;
				r=0;
			}
		}
	}
	spinlock_unlock(&mount_lock);
	if(close_write_session){
		const fs_write_gate*gate=fs->drv?fs->drv->write_gate:NULL;
		int close_error=fs->drv&&fs->drv->fs_sync?fs->drv->fs_sync(fs):0;
		if(!close_error)close_error=gate->remount_readonly(fs);
		if(close_error){
			log_warn("%s: remounting read-only after a failed final write: %s",fs->name,strerror(close_error));
			filesystem_writeback_failed(fs,close_error);
			filesystem_write_failed(fs,close_error);
			__atomic_store_n(&fs->fs_readonly,true,__ATOMIC_RELEASE);
			(void)filesystem_write_fallback_driver(fs);
		}
		filesystem_write_fallback(fs);
		spinlock_lock(&mount_lock);
		e=mount_lookup_id_locked(ns,mount_id,fs);
		if(e&&e->unmounting){
			e->flags=readonly_flags;
			e->unmounting=false;
			fs->mount_flags|=MS_RDONLY;
			fs->fs_readonly=true;
			new_policy=e->flags|filesystem_policy_flags(fs);
			remount_committed=true;
		}else if(!close_error)close_error=ESTALE;
		spinlock_unlock(&mount_lock);
		r=close_error;
		if(remount_committed)
			file_mapping_invalidate_mount(fs,mount_id,old_policy,new_policy);
		filesystem_unref(fs);
		fs=NULL;
		if(remount_committed)notify_mount_change();
	}
	if(!close_write_session&&!r){
		file_mapping_invalidate_mount(fs,mount_id,old_policy,new_policy);
		if(fs)filesystem_unref(fs);
		notify_mount_change();
	}
	ns_put(&ns->ns);
	return r;
}

#ifdef CONFIG_FULL_SELFTEST
int filesystem_test_set_superblock_readonly(file*fo,bool readonly){
	if(!fo||!fo->fs)return EINVAL;
	spinlock_lock(&mount_lock);
	__atomic_store_n(&fo->fs->fs_readonly,readonly,__ATOMIC_RELAXED);
	spinlock_unlock(&mount_lock);
	notify_mount_change();
	return 0;
}
#endif

/*
 * Pins at where it is now, which path tells, and asks for request there. As for
 * an unmount, a mount under way is not waited for: its entry answers.
 */
static int mount_path_pin_permitted(
	file*at,char*path,const mount_request*request,mount_remove_guard*guard
){
	mount_place place={.parent=NULL};
	char*now=malloc(FILE_PATH_MAX);
	int r;
	if(unlikely(!now))RET(ENOMEM);
	for(unsigned attempt=1;;attempt++){
		if(!file_get_path(at,path,FILE_PATH_MAX)){
			r=ENAMETOOLONG;
			break;
		}
		if((r=filesystem_mount_path_pin(path,NULL,false,true,guard)))break;
		if(file_get_path(at,now,FILE_PATH_MAX)&&!strcmp(now,path)){
			if(!(r=file_get_place(at,&place.parent,place.name)))
				r=mount_place_permission(at,&place,request);
			file_unref(place.parent);
			if(r)filesystem_mount_path_remove_end(guard);
			break;
		}
		// renamed before the pin was there
		filesystem_mount_path_remove_end(guard);
		if(attempt==MOUNT_PATH_TRIES){
			r=EBUSY;
			break;
		}
	}
	free(now);
	return r;
}

int filesystem_set_propagation(file*at,uint64_t flags,bool recursive){
	// mount takes MS_REMOUNT along with a propagation and ignores it
	const mount_request request={.flags=flags&~(uint64_t)MS_REMOUNT};
	char path[FILE_PATH_MAX];
	mount_remove_guard guard;
	mount_entry*e;
	mnt_namespace*ns;
	unsigned kind;
	list*l;
	int r=0;
	if(unlikely(!at))RET(EINVAL);
	if((r=security_sb_mount(at,NULL,request.flags,NULL)))return r;
	if(unlikely(!(ns=mnt_ns_current())))RET(EINVAL);
	if(flags&(MS_SHARED|MS_SLAVE)){
		ns_put(&ns->ns);
		return EOPNOTSUPP;
	}
	if(flags&MS_PRIVATE)kind=MS_PRIVATE;
	else if(flags&MS_UNBINDABLE)kind=MS_UNBINDABLE;
	else{
		ns_put(&ns->ns);
		return EINVAL;
	}
	if((r=mount_path_pin_permitted(at,path,&request,&guard))){
		ns_put(&ns->ns);
		return r;
	}
	spinlock_lock(&mount_lock);
	if(unlikely(!(e=mount_lookup_file_locked(ns,at,path)))||e->mounting||e->unmounting){
		r=EINVAL;
		goto unlock;
	}
	if(unlikely(!mount_entry_matches_file_locked(e,at))){
		r=EBUSY;
		goto unlock;
	}
	if((l=list_first(ns->mounts)))do{
		mount_entry*item=container_of(l,mount_entry,list);
		if(recursive?mount_within_locked(item,e):item==e)item->propagation=kind;
	}while((l=list_next(l)));
	mount_generation++;
unlock:
	spinlock_unlock(&mount_lock);
	filesystem_mount_path_remove_end(&guard);
	ns_put(&ns->ns);
	return r;
}

static int filesystem_mount_ex_ns(
	mnt_namespace*ns,
	file*at,const char*driver,const char*name,void*userdata,
	uint64_t flags,const char*options,filesystem**out,mount_place*place,
	mount_remove_guard*guard
){
	int r;
	filesystem*fs,*old;
	void*old_data;
	struct inode*old_inode;
	uint64_t old_ino,old_time;
	mode_t old_mode;
	dev_t old_rdev;
	uint64_t old_mount_id;
	fs_driver*drv;
	mount_entry*e;
	bool explicit_rw,explicit_ro,block_backed,gated_block_backed;
	bool requested_write,readonly_fixed=false;
	bool volatile_source=false;
	if(unlikely(!ns||!at||!driver))RET(EINVAL);
	if(unlikely(at->type!=FILE_FOLDER))RET(ENOTDIR);
	if(unlikely(!(drv=fs_driver_lookup(driver))))RET(ENODEV);
	explicit_rw=filesystem_options_has(options,"rw");
	explicit_ro=(flags&MS_RDONLY)||filesystem_options_has(options,"ro");
	if(explicit_rw&&explicit_ro)RET(EROFS);
	block_backed=drv->requires_device&&userdata!=NULL;
	gated_block_backed=block_backed&&fs_driver_writable(drv);
	volatile_source=userdata&&blk_disk_is_registered(userdata)&&
		blk_disk_private_copy(userdata);
	if(filesystem_options_has(options,"volatile")&&!volatile_source)RET(EINVAL);
	if(block_backed&&!gated_block_backed){
		if(explicit_rw)RET(EROFS);
		flags|=MS_RDONLY;
		readonly_fixed=true;
	}else if(explicit_ro||(gated_block_backed&&!explicit_rw))flags|=MS_RDONLY;
	if(block_backed&&blk_disk_is_registered(userdata))blk_wait_rescan(userdata);
	requested_write=!(flags&MS_RDONLY);
	if(unlikely(!(e=mount_entry_new())))RET(ENOMEM);
	if(unlikely(!file_get_path(at,e->path,sizeof(e->path)))){
		file_mount_put(e);
		RET(ENAMETOOLONG);
	}
	// cheap early rejection, re-checked under the lock before inserting
	spinlock_lock(&mount_lock);
	old=mount_lookup_fs_locked(ns,e->path);
	spinlock_unlock(&mount_lock);
	if(unlikely(old)){
		// the lookup handed us a reference, give it straight back
		filesystem_unref(old);
		file_mount_put(e);
		RET(EBUSY);
	}
	if((r=mount_reserve(ns,1))!=0){
		file_mount_put(e);
		return r;
	}
	if(unlikely(!(fs=filesystem_new()))){
		mount_unreserve(ns,1);
		file_mount_put(e);
		RET(ENOMEM);
	}
	fs->drv=drv;
	fs->source=userdata;
	fs->userdata=NULL;
	fs->mount_flags=flags;
	fs->request_flags=flags&~(uint64_t)MS_REMOUNT;
	fs->explicit_rw=explicit_rw;
	fs->write_gate_required=gated_block_backed;
	if(readonly_fixed)fs->fixed_flags|=MS_RDONLY;
	fs->volatile_media=volatile_source;
	strlcpy(fs->name,name?:driver,sizeof(fs->name));
	strlcpy(fs->source_name,name?:driver,sizeof(fs->source_name));
	if(options)strlcpy(fs->mount_options,options,sizeof(fs->mount_options));
	if(fs->volatile_media&&!filesystem_options_has(fs->mount_options,"volatile")){
		if(fs->mount_options[0])strlcat(fs->mount_options,",volatile",
			sizeof(fs->mount_options));
		else strlcpy(fs->mount_options,"volatile",sizeof(fs->mount_options));
	}
	if((r=security_sb_set_mnt_opts(fs,options))){
		mount_unreserve(ns,1);
		filesystem_unref(fs);free(e);return r;
	}
	if(unlikely((r=mount_anchor_get(&e->anchor,e->path,at,place,NULL)))){
		mount_unreserve(ns,1);
		filesystem_unref(fs);
		file_mount_put(e);
		return r;
	}
	e->fs=fs,e->mounting=true,e->owner=true;
	e->flags=flags;
	mount_entry_set_target(e,at,place);
	spinlock_lock(&mount_lock);
	place->gone=!dentry_attached(e->anchor.point);
	if(unlikely(place->gone||mount_lookup_locked(ns,e->path)||mount_remove_file_blocked_locked(at)||
		mount_replaced_locked(e->anchor.point)||
		mount_overlaps_unmount_locked(ns,e->path))){
		spinlock_unlock(&mount_lock);
		mount_unreserve(ns,1);
		mount_anchor_put(&e->anchor);
		filesystem_unref(fs);
		file_mount_put(e);
		RET(place->gone?ENOENT:EBUSY);
	}
	e->id=next_mount_id++;
	if(unlikely(next_mount_id==0))next_mount_id=(UL(1)<<31)+1;
	fs->mount_id=e->id;
	ns->mount_reserved--;
	e->anchor.parent=mount_parent_get_locked(ns,e->path);
	mount_list_add_locked(ns,e);
	/* A mount which walked before this has to walk again. */
	mount_generation++;
	spinlock_unlock(&mount_lock);
	/*
	 * Hand the mount point to the driver so it can turn it into its root
	 * directory. This is also what every later lookup that lands on the
	 * mount point calls, so the two paths produce identical roots.
	 *
	 * The old filesystem is kept until that has succeeded: releasing it
	 * first and then failing would leave the directory with no filesystem
	 * at all, and every path below it unreachable.
	 */
	old=at->fs;
	old_data=at->userdata;
	old_mount_id=at->mount_id;
	spinlock_lock(&fs_lock);
	bool target_pinned=at->alias_users||at->fs_borrowed;
	spinlock_unlock(&fs_lock);
	if(target_pinned){
		spinlock_lock(&mount_lock);
		mount_list_del_locked(ns,e);
		spinlock_unlock(&mount_lock);
		mount_anchor_put(&e->anchor);
		filesystem_unref(fs);
		file_mount_put(e);
		RET(EBUSY);
	}
	old_inode=at->f_inode;old_ino=at->ino;old_mode=at->mode;old_rdev=at->rdev;old_time=at->cache_time;
	at->f_inode=NULL;
	// as the root of the new one it gets a name there once something needs it
	struct fs_dentry*old_dentry=at->dentry;
	at->dentry=NULL;
	at->cache_time=0;
	at->fs=fs;
	at->mount_id=e->id;
	at->userdata=NULL;
	mount_guard_hold(guard,old);
	if(mount_driver_test_hook)mount_driver_test_hook(mount_driver_test_context);
	r=drv->fs_mount?drv->fs_mount(fs,at):0;
	if(!r&&block_backed){
		if(!requested_write){
			if(!(fs->mount_flags&MS_RDONLY))fs->mount_flags|=MS_RDONLY;
		}else if(fs->mount_flags&MS_RDONLY){
			if(explicit_rw)r=EROFS;
			else r=filesystem_write_fallback_driver(fs);
		}else{
			r=filesystem_write_gate_check(fs);
		}
	}
	/* The old driver's release of what it attached may wait for its file system too. */
	if(!r&&old&&old->drv&&old->drv->fs_close&&old_data){
		void*keep=at->userdata;
		filesystem*keepfs=at->fs;
		struct inode*keep_inode=at->f_inode;
		at->fs=old,at->userdata=old_data,at->f_inode=old_inode;
		old->drv->fs_close(at);
		at->fs=keepfs,at->userdata=keep,at->f_inode=keep_inode;
	}
	mount_guard_resume(guard);
	if(unlikely(r!=0)){
		dentry_put(at->dentry),at->dentry=old_dentry;
		iput(at->f_inode);
		at->fs=old;
		at->mount_id=old_mount_id;
		at->userdata=old_data;
		at->f_inode=old_inode;at->ino=old_ino;at->mode=old_mode;at->rdev=old_rdev;
		at->type=FILE_FOLDER;at->cache_time=old_time;
		spinlock_lock(&mount_lock);
		mount_list_del_locked(ns,e);
		spinlock_unlock(&mount_lock);
		mount_anchor_put(&e->anchor);
		filesystem_unref(fs);
		file_mount_put(e);
		RET(r);
	}
	// the mount succeeded, only now is the old filesystem finished with
	dentry_put(old_dentry);
	if(old){
		iput(old_inode);
		filesystem_unref(old);
	}else iput(old_inode);
	/* Its own name and folder lead to it from now on. The caller drops the old one. */
	file*left=at->parent;
	at->parent=place->parent,place->parent=left;
	strlcpy(at->name,place->name,sizeof(at->name));
	// the table holds a reference of its own, independent of any handle
	filesystem_ref(fs);
	fs->mount=file_ref(at);
	file_set_mount(at,e);
	fs->mount_readonly=(fs->mount_flags&MS_RDONLY)&&
		(drv->requires_device||!drv->fs_create);
	spinlock_lock(&mount_lock);
	e->flags=fs->mount_flags|fs->fixed_flags;
	e->mounting=false;
	mount_generation++;
	spinlock_unlock(&mount_lock);
	if(out)*out=fs;
	notify_mount_change();
	log_info("mounted %s (%s) on %s",fs->name,drv->name,e->path);
	return 0;
}

int filesystem_mount_ex(
	file*at,const char*driver,const char*name,void*userdata,
	uint64_t flags,const char*options,filesystem**out
){
	mnt_namespace*ns;
	mount_remove_guard guard;
	mount_place place;
	const mount_request request={.type=driver,.flags=flags,.options=options};
	char*path;
	bool again=false;
	int r;
	if((r=security_sb_mount(at,driver,flags,options)))return r;
	if(unlikely(!at))RET(EINVAL);
	if(unlikely(!(path=malloc(FILE_PATH_MAX))))RET(ENOMEM);
	do{
		if((r=mount_path_enter(NULL,NULL,at,path,&place,&request,&guard))!=0)break;
		if(unlikely(!(ns=mnt_ns_current())))r=ENOENT;
		else{
			r=filesystem_mount_ex_ns(ns,at,driver,name,userdata,flags,options,out,&place,&guard);
			ns_put(&ns->ns);
		}
		mount_path_leave(&guard,&place);
	}while(mount_place_retry(&place,r,&again));
	free(path);
	return r;
}

int filesystem_mount(
	file*at,const char*driver,const char*name,void*userdata,filesystem**out
){
	return filesystem_mount_ex(at,driver,name,userdata,0,NULL,out);
}

/*
 * Pins the path at has now. Unless wait_inside, a rename within it is EBUSY at
 * once, as for any other user of a mount.
 */
static int mount_pin_file(file*at,char*path,bool wait_inside,mount_remove_guard*guard){
	char*now=malloc(FILE_PATH_MAX);
	int r;
	if(unlikely(!now))RET(ENOMEM);
	for(;;){
		if(!file_get_path(at,path,FILE_PATH_MAX)){
			r=EINVAL;
			break;
		}
		if((r=filesystem_mount_path_pin(path,NULL,!wait_inside,true,guard)))break;
		if(file_get_path(at,now,FILE_PATH_MAX)&&!strcmp(now,path))break;
		filesystem_mount_path_remove_end(guard);
	}
	free(now);
	return r;
}

static int filesystem_umount_ns(mnt_namespace*ns,file*at,bool replace_root,bool force){
	char path[FILE_PATH_MAX],pinned_path[FILE_PATH_MAX];
	mount_remove_guard guard;
	bool pinned=false,locked=true;
	mount_entry*e;
	filesystem*fs;
	file*alias=NULL;
	mnt_namespace**namespaces=NULL;
	size_t namespace_count=0;
	bool release_root=false;
	bool external_busy=false;
	uint64_t id;
	int r,shutdown_error=0;
	bool shutdown;
	if(unlikely(!ns||!at))RET(EINVAL);
	/* Neither a URL mount nor the root which stays is a path anything moves in. */
	if(replace_root||(!(at->fs&&at->fs->anonymous)&&file_get_path(at,path,sizeof(path))&&strcmp(path,"/"))){
		if((r=mount_pin_file(at,pinned_path,force||replace_root,&guard)))return r;
		pinned=true;
	}
	if((r=filesystem_mount_path_begin())!=0){
		if(pinned)filesystem_mount_path_remove_end(&guard);
		return r;
	}
	if(unlikely(!file_get_path(at,path,sizeof(path)))){
		r=EINVAL;
		goto done;
	}
	/* A URL mount has no mount point: unmounting its root ends it. */
	if(at->fs&&at->fs->anonymous&&!replace_root){
		r=strcmp(path,"/")?EINVAL:file_url_umount(at->fs);
		goto done;
	}
	/* The global root object has no replacement to reveal after detachment. */
	if(unlikely(!strcmp(path,"/")&&!replace_root)){
		r=EBUSY;
		goto done;
	}
	if((r=mnt_ns_snapshot(&namespaces,&namespace_count))!=0)goto done;
	spinlock_lock(&mount_lock);
	/* Asked again under the lock: a recursive bind may have begun to copy it since the pin. */
	if(unlikely(!(e=mount_lookup_file_locked(ns,at,path)))||e->mounting||e->unmounting||
		(pinned&&mount_bind_source_locked(&guard))){
		spinlock_unlock(&mount_lock);
		r=e?EBUSY:EINVAL;
		goto done;
	}
	/* A parent cannot disappear while mounts below it remain reachable. */
	if(unlikely(mount_has_descendant_locked(ns,e))){
		spinlock_unlock(&mount_lock);
		r=EBUSY;
		goto done;
	}
	id=e->id;
	e->unmounting=true;
	fs=filesystem_ref(e->fs);
	shutdown=fs&&fs->drv&&fs->drv->fs_shutdown&&
		!mount_fs_has_other_entry_locked(namespaces,namespace_count,fs,e);
	spinlock_unlock(&mount_lock);
	/*
	 * Writing out runs with no mount lock: it may take as long as the file system
	 * likes. The entry stays, marked unmounting, which refuses a second unmount
	 * and mounts at or below it. Walks and opens still pass, so that an unmount
	 * which fails harms nobody; the check after the writes turns them into EBUSY.
	 */
	filesystem_mount_path_end();
	locked=false;
	/* Stop new writeback reservations before checking handles and flushing. */
	filesystem_writeback_block(fs,true);
	/* Existing reservations are drained by the two scoped barriers below. */
	spinlock_lock(&mount_lock);
	e=mount_lookup_id_locked(ns,id,fs);
	if(e&&!e->mounting&&e->unmounting&&(!e->alias||shutdown))
		external_busy=mount_has_external_refs_locked(
			e,at,true,true,namespaces,namespace_count)||
			(e->alias&&mount_alias_open_locked(e,at));
	if(external_busy)e->unmounting=false;
	spinlock_unlock(&mount_lock);
	if(external_busy){
		filesystem_writeback_block(fs,false);
		filesystem_unref(fs);
		r=EBUSY;
		goto done;
	}
	/* Flush only handles owned by this filesystem before its ref check. */
	if(unlikely((r=writeback_global_sync_scope(fs))!=0&&
		!force&&!filesystem_umount_sync_optional(fs,shutdown))){
		filesystem_writeback_block(fs,false);
		spinlock_lock(&mount_lock);
		e=mount_lookup_id_locked(ns,id,fs);
		if(e)e->unmounting=false;
		spinlock_unlock(&mount_lock);
		filesystem_unref(fs);
		goto done;
	}
	if(r)log_warn("%s: unmounting %s despite failed writeback: %s",fs?fs->name:"?",path,strerror(r));
	if(!shutdown&&fs&&fs->drv&&fs->drv->fs_sync&&unlikely((r=fs->drv->fs_sync(fs))!=0)){
		filesystem_writeback_failed(fs,r);
		filesystem_write_failed(fs,r);
		if(!force&&!filesystem_umount_sync_optional(fs,shutdown)){
			filesystem_writeback_block(fs,false);
			spinlock_lock(&mount_lock);
			e=mount_lookup_id_locked(ns,id,fs);
			if(e)e->unmounting=false;
			spinlock_unlock(&mount_lock);
			filesystem_unref(fs);
			goto done;
		}
		log_warn("%s: unmounting %s despite a failed sync: %s",
			fs->name,path,strerror(r));
	}
	if(umount_sync_test_hook)umount_sync_test_hook(umount_sync_test_context);
	filesystem_writeback_wait_idle(fs);
	if(unlikely((r=writeback_global_sync_scope(fs))!=0&&
		!force&&!filesystem_umount_sync_optional(fs,shutdown))){
		filesystem_writeback_block(fs,false);
		spinlock_lock(&mount_lock);
		e=mount_lookup_id_locked(ns,id,fs);
		if(e)e->unmounting=false;
		spinlock_unlock(&mount_lock);
		filesystem_unref(fs);
		goto done;
	}
	if(r)log_warn("%s: unmounting %s despite failed writeback: %s",fs?fs->name:"?",path,strerror(r));
	/* The background worker may have written the entry just now, which the barrier does not wait for. */
	filesystem_writeback_wait_idle(fs);
	if((r=filesystem_mount_path_begin())!=0){
		spinlock_lock(&mount_lock);
		e=mount_lookup_id_locked(ns,id,fs);
		if(e)e->unmounting=false;
		spinlock_unlock(&mount_lock);
		filesystem_writeback_block(fs,false);
		filesystem_unref(fs);
		goto done;
	}
	locked=true;
	/* A namespace copied while nothing was locked has the mount too: look again. */
	for(size_t index=0;index<namespace_count;index++)ns_put(&namespaces[index]->ns);
	kvfree(namespaces);
	namespaces=NULL,namespace_count=0;
	if((r=mnt_ns_snapshot(&namespaces,&namespace_count))!=0){
		spinlock_lock(&mount_lock);
		e=mount_lookup_id_locked(ns,id,fs);
		if(e)e->unmounting=false;
		spinlock_unlock(&mount_lock);
		filesystem_writeback_block(fs,false);
		filesystem_unref(fs);
		goto done;
	}
	spinlock_lock(&mount_lock);
	e=mount_lookup_id_locked(ns,id,fs);
	if(unlikely(!e||e->mounting||!e->unmounting)){
		if(e)e->unmounting=false;
		spinlock_unlock(&mount_lock);
		filesystem_writeback_block(fs,false);
		filesystem_unref(fs);
		r=EBUSY;
		goto done;
	}
	/* Only the last entry shuts down, whether it is an alias or not. */
	shutdown=fs&&fs->drv&&fs->drv->fs_shutdown&&
		!mount_fs_has_other_entry_locked(namespaces,namespace_count,fs,e);
	/* Opens may have raced with writeback; child insertion is rechecked too. */
	if(unlikely(mount_has_descendant_locked(ns,e)||(pinned&&mount_bind_source_locked(&guard))||
		((!e->alias||shutdown)&&(filesystem_writeback_busy(fs)||
			mount_has_external_refs_locked(e,at,true,false,namespaces,namespace_count)))||
		(e->alias&&shutdown&&mount_alias_open_locked(e,at)))){
		e->unmounting=false;
		spinlock_unlock(&mount_lock);
		filesystem_writeback_block(fs,false);
		filesystem_unref(fs);
		r=EBUSY;
		goto done;
	}
	if(shutdown){
		bool finished=false;
		/*
		 * Close admission before dropping both locks for the last device writes.
		 * One which does not finish leaves the file system as it was.
		 */
		e->shutting_down=true;
		spinlock_unlock(&mount_lock);
		filesystem_mount_path_end();
		locked=false;
		shutdown_error=fs->drv->fs_shutdown(fs,&finished);
		filesystem_writeback_failed(fs,shutdown_error);
		/* The state is settled either way, so the lock has to be had. */
		(void)filesystem_mount_path_begin();
		locked=true;
		spinlock_lock(&mount_lock);
		if(!finished){
			e->shutting_down=false;
			e->unmounting=false;
			spinlock_unlock(&mount_lock);
			filesystem_writeback_block(fs,false);
			filesystem_unref(fs);
			r=shutdown_error;
			goto done;
		}
	}
	mount_list_del_locked(ns,e);
	alias=e->alias;
	e->alias=NULL;
	release_root=fs&&fs->mount&&
		mount_fs_entry_refs_locked(namespaces,namespace_count,fs)==0;
	mount_generation++;
	spinlock_unlock(&mount_lock);
	filesystem_writeback_block(fs,false);
	log_info("unmounting %s from %s",fs?fs->name:"?",path);
	/* Nothing more can reach a gone device, so detaching it has not failed. */
	if(filesystem_gone(fs))shutdown_error=0;
	mount_anchor_put(&e->anchor);
	if(fs){
		if(release_root&&fs->drv&&fs->drv->fs_abort)
			fs->drv->fs_abort(fs);
		// break the cycle the mount point and the filesystem share
		if(release_root&&fs->mount){
			file*m=fs->mount;
			fs->mount=NULL;
			file_unref(m);
		}
		if(release_root)filesystem_writeback_report(fs);
		// drop the table's own reference
		filesystem_unref(fs);
	}
	/* Drop the temporary reference acquired before syncing. */
	if(fs)filesystem_unref(fs);
	if(alias)file_unref(alias);
	file_mount_put(e);
	notify_mount_change();
	r=shutdown_error;
done:
	if(namespaces){
		for(size_t index=0;index<namespace_count;index++)
			ns_put(&namespaces[index]->ns);
		kvfree(namespaces);
	}
	if(locked)filesystem_mount_path_end();
	if(pinned)filesystem_mount_path_remove_end(&guard);
	return r;
}

int filesystem_umount(file*at){
	mnt_namespace*ns;
	int r;
	if((r=security_sb_umount(at?at->fs:NULL,0)))return r;
	if(unlikely(!(ns=mnt_ns_current())))RET(ENOENT);
	r=filesystem_umount_ns(ns,at,false,false);
	ns_put(&ns->ns);
	return r;
}

int filesystem_umount2(file*at,unsigned flags){
	char base[FILE_PATH_MAX];
	mount_entry*e;
	mnt_namespace*ns;
	mnt_namespace**live=NULL;
	mount_entry**removed=NULL;
	size_t live_count=0;
	size_t removed_capacity=0,removed_count=0;
	filesystem**sync_fs=NULL;
	size_t sync_used=0;
	list*l;
	bool path_locked=false,pinned=false;
	mount_remove_guard guard;
	bool live_ok=false,skipped=false;
	int r;
	if(unlikely(!at||flags&~((unsigned)MNT_FORCE|MNT_DETACH|MNT_EXPIRE|
		UMOUNT_NOFOLLOW)))RET(EINVAL);
	if((r=security_sb_umount(at->fs,flags)))return r;
	/* Only a connection which others serve can be cut, so that what waits on it ends. */
	const bool force=flags&MNT_FORCE;
	if(unlikely(force&&(!at->fs||!at->fs->drv||!at->fs->drv->fs_abort)))RET(EOPNOTSUPP);
	// a URL mount outlives its unmounting as long as files in it are open
	if(at->fs&&at->fs->anonymous)flags&=~(unsigned)MNT_DETACH;
	if(unlikely(!(ns=mnt_ns_current())))RET(ENOENT);
	if(force){
		if(unlikely(!file_get_path(at,base,sizeof(base)))){
			ns_put(&ns->ns);
			RET(ENAMETOOLONG);
		}
		spinlock_lock(&mount_lock);
		e=mount_lookup_file_locked(ns,at,base);
		/* Not of one still being mounted: it is busy, as for any unmount. */
		r=e&&mount_entry_matches_file_locked(e,at)?(e->mounting?EBUSY:0):EINVAL;
		spinlock_unlock(&mount_lock);
		if(unlikely(r)){
			ns_put(&ns->ns);
			return r;
		}
		at->fs->drv->fs_abort(at->fs);
	}
	if(flags&MNT_DETACH){
		/* A lazy unmount does not fail over a rename: it waits, killably, for it to end. */
		if((r=mount_pin_file(at,base,true,&guard))!=0){
			ns_put(&ns->ns);
			return r;
		}
		pinned=true;
		if((r=filesystem_mount_path_trybegin())!=0){
			filesystem_mount_path_remove_end(&guard);
			ns_put(&ns->ns);
			return r;
		}
		path_locked=true;
		if(mnt_ns_snapshot(&live,&live_count)==0)live_ok=true;
		spinlock_lock(&mount_lock);
		removed_capacity=mount_count_locked(ns);
		spinlock_unlock(&mount_lock);
		if(removed_capacity&&unlikely(!(removed=kvzalloc(
			removed_capacity*sizeof(*removed))))){
			r=ENOMEM;
			goto done;
		}
		if(removed_capacity&&unlikely(!(sync_fs=kvmalloc(
			removed_capacity*sizeof(*sync_fs))))){
			r=ENOMEM;
			goto done;
		}
	}
	if(unlikely(!file_get_path(at,base,sizeof(base)))){
		r=ENAMETOOLONG;
		goto done;
	}
	// all others are below this one, and nothing is above to go back to
	if(unlikely((flags&MNT_DETACH)&&!strcmp(base,"/"))){
		r=EINVAL;
		goto done;
	}
	if(flags&MNT_EXPIRE){
		spinlock_lock(&mount_lock);
		e=mount_lookup_file_locked(ns,at,base);
		if(!e){spinlock_unlock(&mount_lock);r=EINVAL;}
		else if(!e->expired){e->expired=true;spinlock_unlock(&mount_lock);r=EAGAIN;}
		else{e->expired=false;spinlock_unlock(&mount_lock);r=0;}
		if(r)goto done;
	}
	if(!(flags&MNT_DETACH)){
		r=filesystem_umount_ns(ns,at,false,force);
		goto done;
	}
	spinlock_lock(&mount_lock);
	if(unlikely(!(e=mount_lookup_file_locked(ns,at,base))||e->mounting||e->unmounting||
		!mount_entry_matches_file_locked(e,at)||mount_bind_source_locked(&guard))){
		spinlock_unlock(&mount_lock);
		r=e?EBUSY:EINVAL;
		goto done;
	}
	if((l=list_first(ns->mounts)))do{
		mount_entry*item=container_of(l,mount_entry,list);
		if(!mount_within_locked(item,e))continue;
		if(item->mounting||item->unmounting||removed_count>=removed_capacity){
			skipped=true;
			break;
		}
		removed[removed_count++]=item;
	}while((l=list_next(l)));
	if(!skipped){
		for(size_t index=0;index<removed_count;index++){
			mount_entry*item=removed[index];
			bool seen=false;
			item->unmounting=true;
			for(size_t scope=0;scope<sync_used;scope++)
				if(sync_fs[scope]==item->fs){seen=true;break;}
			if(!seen)sync_fs[sync_used++]=filesystem_ref(item->fs);
		}
	}
	spinlock_unlock(&mount_lock);
	if(skipped||!removed_count){r=EBUSY;goto done;}
	/*
	 * Written out with no mount lock. The entries stay, marked unmounting, until
	 * both barriers passed: nothing is mounted on or below them meanwhile, and a
	 * failure only has to clear the marks.
	 */
	filesystem_mount_path_end();
	path_locked=false;
	for(size_t index=0;index<sync_used;index++)
		filesystem_writeback_block(sync_fs[index],true);
	r=0;
	for(size_t index=0;!r&&index<sync_used;index++)
		r=writeback_global_sync_scope(sync_fs[index]);
	if(!r){
		if(umount_detach_test_hook)
			umount_detach_test_hook(umount_detach_test_context);
		for(size_t index=0;index<sync_used;index++)
			filesystem_writeback_wait_idle(sync_fs[index]);
		for(size_t index=0;!r&&index<sync_used;index++)
			r=writeback_global_sync_scope(sync_fs[index]);
	}
	if(!r&&!(r=filesystem_mount_path_begin()))path_locked=true;
	if(r){
		for(size_t block=0;block<sync_used;block++)
			filesystem_writeback_block(sync_fs[block],false);
		spinlock_lock(&mount_lock);
		for(size_t index=0;index<removed_count;index++)
			removed[index]->unmounting=false;
		spinlock_unlock(&mount_lock);
		goto done;
	}
	/* A namespace copied meanwhile holds them too. */
	for(size_t index=0;index<live_count;index++)ns_put(&live[index]->ns);
	kvfree(live);
	live=NULL,live_count=0;
	live_ok=mnt_ns_snapshot(&live,&live_count)==0;
	spinlock_lock(&mount_lock);
	/* A recursive bind which began to copy the tree while it was written out. */
	if(mount_bind_source_locked(&guard)){
		for(size_t index=0;index<removed_count;index++)removed[index]->unmounting=false;
		spinlock_unlock(&mount_lock);
		for(size_t block=0;block<sync_used;block++)filesystem_writeback_block(sync_fs[block],false);
		r=EBUSY;
		goto done;
	}
	for(size_t index=0;index<removed_count;index++){
		mount_entry*item=removed[index];
		mount_list_del_locked(ns,item);
		if(item->fs&&item->fs->mount&&live_ok&&mount_fs_entry_refs_locked(
			live,live_count,item->fs)==0){
			item->detached=item->fs->mount;
			item->fs->mount=NULL;
		}
	}
	mount_generation++;
	spinlock_unlock(&mount_lock);
	/* Once for each file system it was blocked for, however many entries show it. */
	for(size_t index=0;index<sync_used;index++)filesystem_writeback_block(sync_fs[index],false);
	for(size_t index=0;index<removed_count;index++){
		mount_entry*item=removed[index];
		if(item->detached&&item->fs&&item->fs->drv&&item->fs->drv->fs_abort)
			item->fs->drv->fs_abort(item->fs);
		if(item->detached&&item->fs)filesystem_writeback_report(item->fs);
		mount_anchor_put(&item->anchor);
		if(item->detached)file_unref(item->detached);
		if(item->alias)file_unref(item->alias);
		if(item->fs)filesystem_unref(item->fs);
		file_mount_put(item);
	}
	notify_mount_change();
	r=0;
done:
	for(size_t index=0;index<sync_used;index++)filesystem_unref(sync_fs[index]);
	kvfree(sync_fs);
	for(size_t index=0;index<live_count;index++)ns_put(&live[index]->ns);
	kvfree(live);
	kvfree(removed);
	if(path_locked)filesystem_mount_path_end();
	if(pinned)filesystem_mount_path_remove_end(&guard);
	ns_put(&ns->ns);
	return r;
}

int filesystem_replace_root(file*root){
	mnt_namespace*ns;
	int r;
	if(unlikely(!root||root!=filesystem_get_root()))RET(EINVAL);
	if(unlikely(!(ns=mnt_ns_current())))RET(ENOENT);
	r=filesystem_umount_ns(ns,root,true,false);
	ns_put(&ns->ns);
	return r;
}
