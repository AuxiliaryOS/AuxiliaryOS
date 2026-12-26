/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * The tree of names, see kernel/fs/dentry.h
 *
 * A bucket lock holds its chain, and the name, parent and hash of what is on
 * it. tree_lock serializes what changes those, which takes two buckets. The
 * reference count is atomic, and only its way to zero takes a lock.
 */

#include"fs.h"
#include<ctype.h>
#include<limits.h>

#define DENTRY_HASH 1024U

static struct dentry_bucket{
	spinlock lock;
	struct fs_dentry*head;
}buckets[DENTRY_HASH];
static spinlock tree_lock=spinlock_initiator;
static bool test_fail;

void dentry_set_test_fail(bool fail){
	__atomic_store_n(&test_fail,fail,__ATOMIC_RELEASE);
}

static bool folds(filesystem*sb){
	return sb->drv&&sb->drv->case_insensitive;
}

static uint64_t dentry_hash(filesystem*sb,struct fs_dentry*parent,const char*name){
	uint64_t hash=UINT64_C(14695981039346656037)^(uintptr_t)sb^((uintptr_t)parent<<1);
	const bool fold=folds(sb);
	for(;*name;name++)hash=(hash^(fold?tolower((unsigned char)*name):(unsigned char)*name))*UINT64_C(1099511628211);
	return hash;
}

static struct dentry_bucket*bucket_of(uint64_t hash){
	return &buckets[hash&(DENTRY_HASH-1)];
}

/* The bucket of d, locked: a move may change it until then. */
static struct dentry_bucket*dentry_lock(struct fs_dentry*d){
	for(;;){
		uint64_t hash=__atomic_load_n(&d->hash,__ATOMIC_ACQUIRE);
		struct dentry_bucket*b=bucket_of(hash);
		spinlock_lock(&b->lock);
		if(__atomic_load_n(&d->hash,__ATOMIC_RELAXED)==hash)return b;
		spinlock_unlock(&b->lock);
	}
}

static void bucket_add(struct dentry_bucket*b,struct fs_dentry*d){
	d->hash_next=b->head,b->head=d,d->hashed=true;
}

static void bucket_del(struct dentry_bucket*b,struct fs_dentry*d){
	struct fs_dentry**at=&b->head;
	while(*at&&*at!=d)at=&(*at)->hash_next;
	if(*at)*at=d->hash_next;
	d->hash_next=NULL,d->hashed=false;
}

/* The name of d is gone, which dentry_attached reads without the bucket. */
static void bucket_drop(struct dentry_bucket*b,struct fs_dentry*d){
	bucket_del(b,d);
	__atomic_store_n(&d->deleted,true,__ATOMIC_RELAXED);
}

static struct fs_dentry*bucket_find(
	struct dentry_bucket*b,uint64_t hash,filesystem*sb,
	struct fs_dentry*parent,const char*name
){
	const bool fold=folds(sb);
	for(struct fs_dentry*d=b->head;d;d=d->hash_next){
		if(d->hash!=hash||d->sb!=sb||d->parent!=parent)continue;
		if(fold?!strcasecmp(d->name,name):!strcmp(d->name,name))return d;
	}
	return NULL;
}

struct fs_dentry*dentry_ref(struct fs_dentry*d){
	if(d)__atomic_add_fetch(&d->refs,1,__ATOMIC_RELAXED);
	return d;
}

struct fs_dentry*dentry_get(filesystem*sb,struct fs_dentry*parent,const char*name){
	if(unlikely(!sb||!name||strlen(name)>=FILE_NAME_MAX))return NULL;
	const uint64_t hash=dentry_hash(sb,parent,name);
	struct dentry_bucket*b=bucket_of(hash);
	spinlock_lock(&b->lock);
	struct fs_dentry*d=dentry_ref(bucket_find(b,hash,sb,parent,name));
	spinlock_unlock(&b->lock);
	if(d)return d;
	if(__atomic_load_n(&test_fail,__ATOMIC_ACQUIRE)||!(d=zalloc(sizeof(*d))))return NULL;
	d->sb=sb,d->hash=hash,d->refs=1;
	d->parent=dentry_ref(parent);
	strlcpy(d->name,name,sizeof(d->name));
	spinlock_lock(&b->lock);
	struct fs_dentry*other=dentry_ref(bucket_find(b,hash,sb,parent,name));
	if(!other){
		bucket_add(b,d);
		__atomic_add_fetch(&sb->dentry_live,1,__ATOMIC_RELAXED);
	}
	spinlock_unlock(&b->lock);
	if(other){
		// the reference it took is not the last one, others hold the parent
		if(parent)__atomic_sub_fetch(&parent->refs,1,__ATOMIC_RELEASE);
		free(d);
		return other;
	}
	return d;
}

/* deferred: the caller may hold a namespace_lock, so eviction is for later. */
static void dentry_release(struct fs_dentry*d,bool deferred){
	while(d){
		unsigned refs=__atomic_load_n(&d->refs,__ATOMIC_RELAXED);
		while(refs>1)if(__atomic_compare_exchange_n(&d->refs,&refs,refs-1,
			false,__ATOMIC_RELEASE,__ATOMIC_RELAXED))return;
		// the last one goes under the lock a lookup takes to find it
		struct dentry_bucket*b=dentry_lock(d);
		if(__atomic_sub_fetch(&d->refs,1,__ATOMIC_ACQ_REL)){
			spinlock_unlock(&b->lock);
			return;
		}
		if(d->hashed)bucket_del(b,d);
		spinlock_unlock(&b->lock);
		struct fs_dentry*parent=d->parent;
		filesystem*sb=d->sb;
		if(d->inode){
			if(deferred){
				filesystem_cache_ref(sb);
				iput_deferred(d->inode);
			}else iput(d->inode);
		}
		__atomic_sub_fetch(&sb->dentry_live,1,__ATOMIC_RELEASE);
		free(d);
		d=parent;
	}
}

void dentry_put(struct fs_dentry*d){
	dentry_release(d,false);
}

struct fs_dentry*dentry_of(file*fo){
	if(unlikely(!fo))return NULL;
	struct fs_dentry*d=__atomic_load_n(&fo->dentry,__ATOMIC_ACQUIRE);
	if(d||!fo->fs)return d;
	if(fo->alias_of&&fo->alias_of->fs==fo->fs)d=dentry_ref(dentry_of(fo->alias_of));
	else if(fo->parent&&fo->parent->fs==fo->fs){
		struct fs_dentry*up=dentry_of(fo->parent);
		if(!up)return NULL;
		d=dentry_get(up->sb,up,fo->name);
	// what has no folder of its own file system is the root of it
	}else d=dentry_get(fo->fs,NULL,"");
	if(!d)return NULL;
	struct fs_dentry*expected=NULL;
	if(__atomic_compare_exchange_n(&fo->dentry,&expected,d,false,
		__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return d;
	dentry_put(d);
	return expected;
}

void dentry_unlink(struct fs_dentry*d){
	if(!d)return;
	struct dentry_bucket*b=dentry_lock(d);
	if(d->hashed)bucket_drop(b,d);
	spinlock_unlock(&b->lock);
}

bool dentry_replace(struct fs_dentry*d,struct fs_dentry**parent,char name[FILE_NAME_MAX]){
	// others share d and may move it, so its place is read under the lock
	struct dentry_bucket*b=dentry_lock(d);
	// a root stays, or its mount points and views would part into two trees
	const bool drop=d->parent&&d->hashed;
	if(drop){
		*parent=dentry_ref(d->parent);
		strlcpy(name,d->name,FILE_NAME_MAX);
		bucket_drop(b,d);
	}
	spinlock_unlock(&b->lock);
	return drop;
}

static void buckets_lock(struct dentry_bucket*a,struct dentry_bucket*b){
	spinlock_lock(&(a<b?a:b)->lock);
	if(a!=b)spinlock_lock(&(a<b?b:a)->lock);
}

static void buckets_unlock(struct dentry_bucket*a,struct dentry_bucket*b){
	if(a!=b)spinlock_unlock(&b->lock);
	spinlock_unlock(&a->lock);
}

struct fs_dentry*dentry_move(struct fs_dentry*d,struct fs_dentry*parent,const char*name){
	if(unlikely(!d||!parent||!name))return NULL;
	const uint64_t hash=dentry_hash(d->sb,parent,name);
	spinlock_lock(&tree_lock);
	struct dentry_bucket*from=bucket_of(d->hash),*to=bucket_of(hash);
	buckets_lock(from,to);
	if(d->hashed)bucket_del(from,d);
	// whatever had the name there was replaced
	struct fs_dentry*old;
	while((old=bucket_find(to,hash,d->sb,parent,name)))bucket_drop(to,old);
	old=d->parent;
	d->parent=dentry_ref(parent);
	strlcpy(d->name,name,sizeof(d->name));
	__atomic_store_n(&d->hash,hash,__ATOMIC_RELEASE);
	bucket_add(to,d);
	d->deleted=false;
	buckets_unlock(from,to);
	spinlock_unlock(&tree_lock);
	return old;
}

void dentry_exchange(struct fs_dentry*a,struct fs_dentry*b){
	if(unlikely(!a||!b||a==b))return;
	spinlock_lock(&tree_lock);
	struct dentry_bucket*first=bucket_of(a->hash),*second=bucket_of(b->hash);
	buckets_lock(first,second);
	const bool a_hashed=a->hashed,b_hashed=b->hashed;
	if(a_hashed)bucket_del(first,a);
	if(b_hashed)bucket_del(second,b);
	// each takes the other's place, so the folders keep as many references
	struct fs_dentry*parent=a->parent;
	a->parent=b->parent,b->parent=parent;
	char name[FILE_NAME_MAX];
	strlcpy(name,a->name,sizeof(name));
	strlcpy(a->name,b->name,sizeof(a->name));
	strlcpy(b->name,name,sizeof(b->name));
	const uint64_t hash=a->hash;
	__atomic_store_n(&a->hash,b->hash,__ATOMIC_RELEASE);
	__atomic_store_n(&b->hash,hash,__ATOMIC_RELEASE);
	// whether the name was removed goes with the name
	const bool deleted=a->deleted;
	a->deleted=b->deleted,b->deleted=deleted;
	if(b_hashed)bucket_add(second,a);
	if(a_hashed)bucket_add(first,b);
	buckets_unlock(first,second);
	spinlock_unlock(&tree_lock);
}

/* Takes a reference of node for d, unless it already has an inode. */
static bool dentry_take_inode(struct fs_dentry*d,struct inode*node){
	// d holds what it has, so an equal pointer is the same inode
	struct inode*expected=__atomic_load_n(&d->inode,__ATOMIC_ACQUIRE);
	if(expected)return expected==node;
	igrab(node);
	if(__atomic_compare_exchange_n(&d->inode,&expected,node,false,
		__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return true;
	// the caller has a reference of its own, so this is not the last one
	iput(node);
	return expected==node;
}

void dentry_set_inode(file*fo,struct inode*node){
	struct fs_dentry*d=fo?__atomic_load_n(&fo->dentry,__ATOMIC_ACQUIRE):NULL;
	if(!d||!node||dentry_take_inode(d,node))return;
	/*
	 * Another file has the name, by a change this tree was not told of. Only
	 * one nobody else holds yet changes over, the others keep what they have.
	 */
	if(file_ref_count(fo)!=1)return;
	struct fs_dentry*parent;
	char name[FILE_NAME_MAX];
	if(!filesystem_replace_dentry(d,&parent,name))return;
	struct fs_dentry*fresh=dentry_get(d->sb,parent,name);
	dentry_release(parent,true);
	if(!fresh)return;
	dentry_take_inode(fresh,node);
	__atomic_store_n(&fo->dentry,fresh,__ATOMIC_RELEASE);
	dentry_release(d,true);
}

void dentry_put_deferred(struct fs_dentry*d){
	dentry_release(d,true);
}

int dentry_prepend(
	struct fs_dentry*d,const struct fs_dentry*top,const struct fs_dentry*root,
	char*out,size_t*at,size_t low,bool*at_root
){
	int r=0;
	if(at_root)*at_root=false;
	// more names than the longest path can have, however large out is
	unsigned depth=PATH_MAX/2;
	spinlock_lock(&tree_lock);
	/*
	 * Folders are renamed under this lock, and each holds the one above it.
	 * Every step takes a byte of out, which bounds the time it is held.
	 */
	for(;d!=top;d=d->parent){
		if(root&&d==root){
			if(at_root)*at_root=true;
			break;
		}
		if(!d->parent){
			if(top)r=ENOENT;
			break;
		}
		const size_t length=strlen(d->name);
		if(!depth--||*at<length+1+low){r=ENAMETOOLONG;break;}
		*at-=length;
		memcpy(out+*at,d->name,length);
		out[--*at]='/';
	}
	spinlock_unlock(&tree_lock);
	return r;
}

int dentry_within(
	struct fs_dentry*d,const struct fs_dentry*top,
	const struct fs_dentry*root,const struct inode*node
){
	int r=0;
	// no path of more names than this can be assembled
	unsigned depth=FILE_PATH_MAX/2;
	spinlock_lock(&tree_lock);
	while(d!=top){
		if(!(d=d->parent)||!depth--){
			if(top||d)r=-1;
			break;
		}
		if(d==root||(node&&__atomic_load_n(&d->inode,__ATOMIC_ACQUIRE)==node)){r=1;break;}
	}
	spinlock_unlock(&tree_lock);
	return r;
}

bool dentry_below(const struct fs_dentry*d,const struct fs_dentry*folder){
	unsigned depth=FILE_PATH_MAX;
	spinlock_lock(&tree_lock);
	while(d&&d!=folder&&depth--)d=d->parent;
	spinlock_unlock(&tree_lock);
	return d==folder;
}

bool dentry_attached(const struct fs_dentry*d){
	unsigned depth=FILE_PATH_MAX;
	spinlock_lock(&tree_lock);
	while(d&&!__atomic_load_n(&d->deleted,__ATOMIC_RELAXED)&&depth--)d=d->parent;
	spinlock_unlock(&tree_lock);
	return !d;
}

struct fs_dentry*dentry_ref_parent(struct fs_dentry*d){
	spinlock_lock(&tree_lock);
	struct fs_dentry*parent=dentry_ref(d->parent);
	spinlock_unlock(&tree_lock);
	return parent;
}

void dentry_name(struct fs_dentry*d,char out[FILE_NAME_MAX]){
	spinlock_lock(&tree_lock);
	strlcpy(out,d->name,FILE_NAME_MAX);
	spinlock_unlock(&tree_lock);
}

bool dentry_named(struct fs_dentry*d,const struct fs_dentry*parent,const char*name){
	spinlock_lock(&tree_lock);
	struct dentry_bucket*b=dentry_lock(d);
	const bool named=d->hashed&&d->parent==parent&&
		(folds(d->sb)?!strcasecmp(d->name,name):!strcmp(d->name,name));
	spinlock_unlock(&b->lock);
	spinlock_unlock(&tree_lock);
	return named;
}

size_t dentry_count(filesystem*fs){
	return fs?__atomic_load_n(&fs->dentry_live,__ATOMIC_ACQUIRE):0;
}
