/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include"fs.h"
#include<ctype.h>
#include<kernel/fs/dcache.h>
#include<kernel/mm/page.h>
#include<kernel/task/task.h>
#include<kernel/task/workqueue.h>

#define DENTRY_BUCKETS 2048U
#define DENTRY_LIMIT 4096U
struct dentry{
	filesystem*sb;
	struct inode*parent,*node;
	/* The name in the tree, kept so that a lookup need not make it again. */
	struct fs_dentry*named;
	struct dentry*hash_next,*prev,*next,*sb_prev,*sb_next;
	uint64_t hash,time,generation;
	unsigned refs;
	bool hashed;
	char name[FILE_NAME_MAX];
	char path_name[FILE_NAME_MAX];
};

static struct dentry*d_hash[DENTRY_BUCKETS],*lru_head,*lru_tail;
static spinlock d_lock=spinlock_initiator;
static size_t entries;

static uint64_t name_hash(struct inode*parent,const char*name){
	uint64_t hash=UINT64_C(14695981039346656037)^(uintptr_t)parent;
	bool fold=parent->i_sb->drv->case_insensitive;
	for(;*name;name++)hash=(hash^(fold?tolower((unsigned char)*name):(unsigned char)*name))*UINT64_C(1099511628211);
	return hash;
}

static void unlink_lru(struct dentry*d){
	if(d->prev)d->prev->next=d->next;else lru_head=d->next;
	if(d->next)d->next->prev=d->prev;else lru_tail=d->prev;
	if(d->sb_prev)d->sb_prev->sb_next=d->sb_next;else d->sb->dentries=d->sb_next;
	if(d->sb_next)d->sb_next->sb_prev=d->sb_prev;else d->sb->dentry_tail=d->sb_prev;
}

static void link_lru(struct dentry*d){
	d->prev=NULL;d->next=lru_head;
	if(lru_head)lru_head->prev=d;else lru_tail=d;
	lru_head=d;
	d->sb_prev=NULL;d->sb_next=d->sb->dentries;
	if(d->sb_next)d->sb_next->sb_prev=d;else d->sb->dentry_tail=d;
	d->sb->dentries=d;
}

static void unhash(struct dentry*d){
	struct dentry**at=&d_hash[d->hash&(DENTRY_BUCKETS-1)];
	while(*at!=d)at=&(*at)->hash_next;
	*at=d->hash_next;
	unlink_lru(d);d->hashed=false;
	d->sb->dentry_count--;entries--;
}

static void dput(struct dentry*d){
	if(!d)return;
	spinlock_lock(&d_lock);
	bool dead=!--d->refs;
	spinlock_unlock(&d_lock);
	if(!dead)return;
	dentry_put(d->named);
	iput(d->node);iput(d->parent);free(d);
}

size_t dcache_count(filesystem*sb){
	spinlock_lock(&d_lock);
	size_t count=sb?sb->dentry_count:entries;
	spinlock_unlock(&d_lock);
	return count;
}

size_t shrink_dcache_sb(filesystem*sb,size_t target){
	if(!sb)return 0;
	size_t count=0;
	while(count<target){
		spinlock_lock(&d_lock);
		struct dentry*d=sb->dentry_tail;
		if(d)unhash(d);
		spinlock_unlock(&d_lock);
		if(!d)break;
		dput(d);count++;
	}
	return count;
}

size_t dcache_invalidate_begin(filesystem*sb){
	if(!sb)return 0;
	spinlock_lock(&d_lock);
	sb->cache_generation++;
	size_t count=sb->dentry_count;
	spinlock_unlock(&d_lock);
	return count;
}

void dcache_invalidate(filesystem*sb){
	shrink_dcache_sb(sb,dcache_invalidate_begin(sb));
}

static uint64_t dcache_generation(filesystem*sb){
	spinlock_lock(&d_lock);
	uint64_t generation=sb->cache_generation;
	spinlock_unlock(&d_lock);
	return generation;
}

/*
 * For callers which can report it: a fatal signal ends the wait behind a file
 * system which does not answer. A task on its way out still has what it must
 * finish, with that signal pending.
 */
static int namespace_lock_killable(filesystem*sb){
	task*t=task_current();
	if(t&&t->exiting)return mutex_lock_uninterruptible(&sb->namespace_lock);
	return mutex_lock_killable(&sb->namespace_lock);
}

int dcache_mutation_begin(filesystem*sb){
	int r=mutex_lock_uninterruptible(&sb->namespace_lock);
	if(!r)dcache_invalidate(sb);
	return r;
}

int dcache_mutation_begin_killable(filesystem*sb){
	int r=namespace_lock_killable(sb);
	if(!r)dcache_invalidate(sb);
	return r;
}

void dcache_mutation_end(filesystem*sb){
	mutex_unlock(&sb->namespace_lock);
}

static struct dentry*dlookup(struct inode*parent,const char*name){
	uint64_t hash=name_hash(parent,name);
	spinlock_lock(&d_lock);
	struct dentry*d=d_hash[hash&(DENTRY_BUCKETS-1)];
	for(;d;d=d->hash_next){
		if(d->hash!=hash||d->parent!=parent||d->generation!=parent->i_sb->cache_generation)continue;
		if(parent->i_sb->drv->case_insensitive?strcasecmp(d->name,name):strcmp(d->name,name))continue;
		d->refs++;unlink_lru(d);link_lru(d);break;
	}
	spinlock_unlock(&d_lock);
	return d;
}

static void dadd(file*parent,file*fo,const char*name,uint64_t generation,
	uint64_t negative_until){
	struct dentry*d=zalloc(sizeof(*d));
	if(!d)return;
	d->sb=parent->fs;d->parent=igrab(parent->f_inode);
	d->node=fo?igrab(fo->f_inode):NULL;
	d->named=fo?dentry_ref(fo->dentry):NULL;
	d->time=fo?fo->cache_time:negative_until;d->refs=1;d->hashed=true;
	d->generation=generation;
	d->hash=name_hash(d->parent,name);
	strlcpy(d->name,name,sizeof(d->name));
	strlcpy(d->path_name,fo?fo->name:name,sizeof(d->path_name));
	spinlock_lock(&d_lock);
	if(d->sb->cache_generation!=generation){
		spinlock_unlock(&d_lock);dput(d);return;
	}
	unsigned bucket=d->hash&(DENTRY_BUCKETS-1);
	d->hash_next=d_hash[bucket];d_hash[bucket]=d;
	link_lru(d);d->sb->dentry_count++;entries++;
	bool excess=d->sb->dentry_count>DENTRY_LIMIT;
	spinlock_unlock(&d_lock);
	if(excess)shrink_dcache_sb(parent->fs,1);
}

static int dcache_lookup_locked(file*parent,file**out,const char*name,file_flag flags,uint64_t generation){
	fs_driver*drv=parent->fs->drv;
	int r;
	struct dentry*d=dlookup(parent->f_inode,name);
	if(d){
		bool valid=!drv->fs_d_revalidate||drv->fs_d_revalidate(parent,d->node,d->time);
		if(valid){
			r=d->node?drv->fs_open_inode(parent,out,d->path_name,d->node,flags):ENOENT;
			if(!r)r=file_attach_inode(*out);
			dput(d);
			return r;
		}
		spinlock_lock(&d_lock);
		bool hashed=d->hashed;
		if(hashed)unhash(d);
		spinlock_unlock(&d_lock);
		if(hashed)dput(d);
		dput(d);
	}
	uint64_t negative_until=0;
	r=drv->fs_open_cached?
		drv->fs_open_cached(parent,out,name,flags,&negative_until):
		drv->fs_open(parent,out,name,flags);
	if(!r)r=file_attach_inode(*out);
	if(!r||r==ENOENT){
		struct inode*node=!r?(*out)->f_inode:NULL;
		uint64_t time=!r?(*out)->cache_time:negative_until;
		if(!drv->fs_d_revalidate||drv->fs_d_revalidate(parent,node,time))
			dadd(parent,r?NULL:*out,name,generation,negative_until);
	}
	return r;
}

#define LOOKUP_TRIES 4

/*
 * For a driver which opens no inodes by itself and where names move: it looks
 * the name up, which may read the disk, with no lock. The handle gets its inode
 * under the lock, and only if no name changed since, whatever the driver said.
 * The generation is first read under the lock too, as a change which already
 * has it bumped may still be on its way through the driver.
 */
static int lookup_unlocked(file*parent,file**out,const char*name,file_flag flags){
	filesystem*sb=parent->fs;
	int r;
	for(unsigned attempt=0;attempt<LOOKUP_TRIES;attempt++){
		if((r=namespace_lock_killable(sb)))return r;
		const uint64_t generation=dcache_generation(sb);
		mutex_unlock(&sb->namespace_lock);
		const int found=sb->drv->fs_open(parent,out,name,flags);
		bool current=false;
		if(!(r=namespace_lock_killable(sb))){
			current=dcache_generation(sb)==generation;
			if(current)r=found?:file_attach_inode(*out);
			mutex_unlock(&sb->namespace_lock);
		}
		// released with no lock held
		if((r||!current)&&*out){file_unref(*out);*out=NULL;}
		if(r||current)return r;
	}
	// names change too often for that: hold them still, so that this ends
	r=dcache_open_name_held(parent,out,name,flags);
	if(r&&*out){file_unref(*out);*out=NULL;}
	return r;
}

int dcache_lookup(file*parent,file**out,const char*name,file_flag flags){
	filesystem*sb=parent->fs;
	int r;
	*out=NULL;
	/*
	 * Every handle gets its inode as it is opened: one attaching only after its folder was removed would get a live
	 * inode of its own.
	 */
	if(!sb->drv->fs_open_inode){
		/*
		 * Where names move, not between the lookup and the attach: the attach
		 * may give the handle a dentry of its own, which a move would miss.
		 */
		if(sb->drv->fs_rename||sb->drv->fs_move)return lookup_unlocked(parent,out,name,flags);
		if(!(r=sb->drv->fs_open(parent,out,name,flags))&&(r=file_attach_inode(*out)))file_unref(*out),*out=NULL;
		return r;
	}
	if((r=file_attach_inode(parent)))return r;
	for(unsigned attempt=0;attempt<LOOKUP_TRIES;attempt++){
		if((r=namespace_lock_killable(sb)))return r;
		uint64_t generation=dcache_generation(sb);
		r=dcache_lookup_locked(parent,out,name,flags,generation);
		bool current=dcache_generation(sb)==generation;
		mutex_unlock(&sb->namespace_lock);
		if(r||!current){file_unref(*out);*out=NULL;}
		if(current)return r;
	}
	return ESTALE;
}

static int open_name(file*parent,file**out,const char*name,file_flag flags,bool killable){
	filesystem*sb=parent->fs;
	int r=killable?namespace_lock_killable(sb):mutex_lock_uninterruptible(&sb->namespace_lock);
	if(r)return r;
	r=sb->drv->fs_open(parent,out,name,flags);
	// as any other handle, so that a folder it goes over is marked as removed
	int attached=r?0:file_attach_inode(*out);
	mutex_unlock(&sb->namespace_lock);
	return attached?:r;
}

/* Open a name past the cache, once whoever changes names there is done with it. */
int dcache_open_name(file*parent,file**out,const char*name,file_flag flags){
	int r=open_name(parent,out,name,flags,false);
	if(r&&*out){file_unref(*out);*out=NULL;}
	return r;
}

int dcache_open_name_held(file*parent,file**out,const char*name,file_flag flags){
	return open_name(parent,out,name,flags,true);
}

static size_t dcache_shrink_count(void*private){
	(void)private;
	return dcache_count(NULL);
}

size_t shrink_dcache_memory(size_t target){
	if(!system_wq)return 0;
	size_t count=0;
	while(count<target){
		spinlock_lock(&d_lock);
		struct dentry*d=lru_tail;
		/* Final superblock teardown purges under d_lock before freeing sb. */
		for(;d;d=d->prev){
			spinlock_lock(&fs_lock);
			bool live=d->sb->refcnt>0;
			if(live){d->sb->refcnt++;d->sb->cache_refs++;}
			spinlock_unlock(&fs_lock);
			if(live)break;
		}
		if(!d){spinlock_unlock(&d_lock);break;}
		unhash(d);
		bool dead=!--d->refs;
		struct inode*parent=dead?d->parent:igrab(d->parent);
		struct inode*node=dead?d->node:NULL;
		filesystem*sb=d->sb;
		spinlock_unlock(&d_lock);
		if(dead)dentry_put_deferred(d->named);
		if(node){filesystem_cache_ref(sb);iput_deferred(node);}
		iput_deferred(parent);
		if(dead)free(d);
		count++;
	}
	return count;
}

static size_t dcache_shrink_scan(void*private,size_t target){
	(void)private;
	return shrink_dcache_memory(target);
}

static mm_shrinker dcache_shrinker={
	.name="dcache",
	.count=dcache_shrink_count,
	.scan=dcache_shrink_scan,
};

void dcache_init(void){
	int r=mm_shrinker_register(&dcache_shrinker);
	PANIC_IF(r,"cannot register dcache shrinker: %s",strerror(r));
}
