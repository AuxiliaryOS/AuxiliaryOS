/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Per-CPU caches of order-0 pages, so that most faults and frees take no lock
 * that other CPUs want. A cached page is free memory in no free list: it has
 * PAGE_FLAG_PCP alone and no reference.
 *
 * Whoever needs every free page in the free lists, to claim a run of them, to
 * move or remove memory or before giving up on an allocation, holds the caches
 * off meanwhile. That also empties the cache of a CPU which has gone offline.
 *
 * Only a machine with one memory node has caches. Hotplugged pages serve
 * movable requests only, as from the free lists. Interrupts may allocate and
 * free here, an NMI may not. Nothing empties a cache by timer.
 *
 * Lock order: a cache's lock, then page_lock. refcount_lock is not taken.
 */

#define TAG "page-cache"
#include"page-allocator-private.h"
#include<kernel/core/cmdline.h>
#include<kernel/core/initdata.h>
#include<kernel/core/irq.h>
#include<kernel/core/kernel.h>
#include<kernel/core/log.h>
#include<kernel/core/panic.h>
#include<kernel/mm/inventory.h>
#include<kernel/mm/lmk.h>
#include<kernel/mm/page-range.h>
#include<kernel/soc/cpu.h>

/* A CPU holds at most a page in 8192, and never more than 64. */
#define PAGE_CACHE_HIGH_MOST 64U
#define PAGE_CACHE_HIGH_LEAST 8U
#define PAGE_CACHE_PAGES_PER_HIGH 8192U

typedef struct page_cache{
	spinlock lock;
	// plain by kind: [0] what cannot be moved, [1] what can; see pageblock.c
	list_queue plain[2],hotplug;
}__attribute__((aligned(64))) page_cache;

static list_queue*home_list(page_cache*c,const page*p){
	if(has_bit(p->properties,PAGE_PROP_HOTPLUG))return &c->hotplug;
	return &c->plain[mm_page_list(p)!=FREE_UNMOVABLE];
}

static size_t cached_pages(const page_cache*c){
	return __atomic_load_n(&c->plain[0].count,__ATOMIC_RELAXED)+__atomic_load_n(&c->plain[1].count,__ATOMIC_RELAXED)+
		__atomic_load_n(&c->hotplug.count,__ATOMIC_RELAXED);
}

static page_cache caches[CPU_MAX_COUNT];
static unsigned page_cache_off;
/* 0: not in use */
static unsigned page_cache_high,page_cache_batch;
static uint32_t page_cache_wanted=1;

REGISTER_CMDLINE(page_pcp){
	.key="page_pcp=",.type=cmd_cb_unsigned,
	.target.uint32=&page_cache_wanted,.val_len=sizeof(page_cache_wanted),
};

static void page_bad(page*p,const char*what){
#ifdef CONFIG_DEBUG_PAGE_CACHE
	panic("page cache: %s: pfn %#llx flags %#x refcount %d order %u",what,
		(unsigned long long)p->pfn,p->flags,p->refcount,p->order);
#else
	log_error("%s: pfn %#llx flags %#x refcount %d, page left out",what,
		(unsigned long long)p->pfn,p->flags,p->refcount);
#endif
}

/* Interrupts off, so that it stays this CPU's. */
static page_cache*this_cache(void){
	cpu*c=cpu_get_current();
	return c&&c->index<CPU_MAX_COUNT?&caches[c->index]:NULL;
}

/* The cache's lock held: n of its pages, the coldest first, back to the free lists. */
static void flush(page_cache*c,size_t n,size_t*before,size_t*after){
	spinlock_lock(&page_lock);
	/* One write for the batch: those of the pages nest in it. */
	mm_inventory_write_begin();
	*before=free_pages_count;
	while(n--){
		list_queue*q=c->plain[0].count?&c->plain[0]:c->plain[1].count?&c->plain[1]:&c->hotplug;
		list*l=q->tail;
		if(!l)break;
		list_queue_remove(q,l);
		mm_page_put_locked(container_of(l,page,node));
	}
	*after=free_pages_count;
	mm_inventory_write_end();
	spinlock_unlock(&page_lock);
}

/* The cache's lock held. */
static void refill(page_cache*c,unsigned batch,uint32_t flags,nodemask_t*wake){
	spinlock_lock(&page_lock);
	mm_inventory_write_begin();
	for(unsigned got=0,order;got<batch;got+=1U<<order){
		unsigned most=0;
		while(2U<<most<=batch-got)most++;
		page*p=mm_page_take_locked(flags,most,&order,wake);
		if(!p)break;
		for(unsigned i=0;i<1U<<order;i++){
			p[i].flags=PAGE_FLAG_PCP;
			p[i].order=0;
			__atomic_store_n(&p[i].refcount,0,__ATOMIC_RELEASE);
			/* For whoever asked, whatever block they came from. */
			list_queue_push(has_bit(p[i].properties,PAGE_PROP_HOTPLUG)?&c->hotplug:
				&c->plain[mm_alloc_list(flags)!=FREE_UNMOVABLE],&p[i].node);
		}
	}
	mm_inventory_write_end();
	spinlock_unlock(&page_lock);
}

/* The cache's lock held: a page of it for flags, now allocated, or NULL. */
static page*take(page_cache*c,uint32_t flags){
	for(;;){
		list*l=has_bit(flags,MM_ALLOC_MOVABLE)?list_queue_pop(&c->hotplug):NULL;
		if(!l)l=list_queue_pop(&c->plain[mm_alloc_list(flags)!=FREE_UNMOVABLE]);
		if(!l)return NULL;
		page*p=container_of(l,page,node);
		if(unlikely(p->flags!=PAGE_FLAG_PCP||p->refcount)){
			page_bad(p,"changed while cached");
			continue;
		}
		mm_inventory_write_begin();
		p->flags=PAGE_FLAG_HEAD;
		__atomic_store_n(&p->refcount,1,__ATOMIC_RELEASE);
		mm_inventory_write_end();
		return p;
	}
}

#ifdef CONFIG_MM_SELFTEST
static bool page_cache_test_low;

void mm_page_cache_test_low(bool low){
	__atomic_store_n(&page_cache_test_low,low,__ATOMIC_RELEASE);
}

unsigned mm_page_cache_test_held(void){
	return __atomic_load_n(&page_cache_off,__ATOMIC_ACQUIRE);
}
#endif

/* Below the min watermark only the slow path may say who still gets a page. */
static bool below_min(void){
#ifdef CONFIG_MM_SELFTEST
	if(__atomic_load_n(&page_cache_test_low,__ATOMIC_ACQUIRE))return true;
#endif
	return __atomic_load_n(&mm_zones[0].free_pages,__ATOMIC_RELAXED)<mm_zones[0].watermarks.min;
}

page*page_cache_alloc(uint32_t flags,const nodemask_t*allowed){
	unsigned batch=__atomic_load_n(&page_cache_batch,__ATOMIC_ACQUIRE);
	nodemask_t wake={};
	page*p=NULL;
	if(!batch||(allowed&&!nodemask_test(allowed,0)))return NULL;
	if(!(flags&MM_ALLOC_RESERVE)&&below_min())return NULL;
	uintn_t irqs=irq_save();
	page_cache*c=this_cache();
	if(c){
		spinlock_lock(&c->lock);
		if(!__atomic_load_n(&page_cache_off,__ATOMIC_ACQUIRE)&&!(p=take(c,flags))){
			refill(c,batch,flags,&wake);
			p=take(c,flags);
		}
		spinlock_unlock(&c->lock);
	}
	irq_restore(irqs);
	if(!nodemask_empty(&wake))mm_page_wake_first_node(flags);
	return p;
}

/* Whether the cache took the page over. One it does not is for the free lists to judge. */
bool page_cache_free(page*p){
	unsigned high=__atomic_load_n(&page_cache_high,__ATOMIC_ACQUIRE);
	size_t before=0,after=0;
	bool taken=false;
	if(!high)return false;
	uintn_t irqs=irq_save();
	page_cache*c=this_cache();
	if(c){
		spinlock_lock(&c->lock);
		/* Looked at under the lock: earlier, the page could have been freed and given out again. */
		uint32_t flags=__atomic_load_n(&p->flags,__ATOMIC_ACQUIRE);
#ifdef CONFIG_DEBUG_PAGE_CACHE
		if(flags&(PAGE_FLAG_FREE|PAGE_FLAG_FREE_TAIL|PAGE_FLAG_PCP))page_bad(p,"freed while free");
		if(__atomic_load_n(&p->refcount,__ATOMIC_ACQUIRE)>1)page_bad(p,"freed while referenced");
#endif
		/* A page of a window being compacted has to reach the free lists. */
		if(!__atomic_load_n(&page_cache_off,__ATOMIC_ACQUIRE)&&(flags&PAGE_FLAG_HEAD)&&!p->order&&
			!(flags&(PAGE_FLAG_FREE|PAGE_FLAG_FREE_TAIL|PAGE_FLAG_PCP|PAGE_FLAG_UNCACHED|
				PAGE_FLAG_RANGE|PAGE_FLAG_QUARANTINE))&&!block_overlaps_compaction(p,0)){
			mm_inventory_write_begin();
			/* Of two CPUs freeing the page at once, one gets here. */
			taken=__atomic_compare_exchange_n(&p->flags,&flags,PAGE_FLAG_PCP,false,
				__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
			if(taken){
				__atomic_store_n(&p->refcount,0,__ATOMIC_RELEASE);
				p->cache=NULL,p->freelist=NULL;
				memzero(p->slab_bitmap,sizeof(p->slab_bitmap));
				p->owner_mm=NULL,p->owner_va=0;
				p->inuse=0,p->objects=0;
				p->user_mappings=p->user_executable_mappings=0;
				p->kernel_executable_mappings=0;
				list_queue_push_head(home_list(c,p),&p->node);
				if(cached_pages(c)>high)
					flush(c,__atomic_load_n(&page_cache_batch,__ATOMIC_RELAXED),&before,&after);
			}
			mm_inventory_write_end();
		}
		spinlock_unlock(&c->lock);
	}
	irq_restore(irqs);
	if(after>before)mm_lmk_post_free(before,after);
	return taken;
}

/* Pages in all the caches; exact while nothing allocates or frees. */
size_t page_cache_count(void){
	size_t n=0;
	if(!__atomic_load_n(&page_cache_high,__ATOMIC_ACQUIRE))return 0;
	for(unsigned i=0;i<CPU_MAX_COUNT;i++)
		n+=cached_pages(&caches[i]);
	return n;
}

void mm_page_cache_disable(void){
	__atomic_add_fetch(&page_cache_off,1U,__ATOMIC_SEQ_CST);
	if(!__atomic_load_n(&page_cache_high,__ATOMIC_ACQUIRE))return;
	/* Under each lock: whoever was putting a page there has done so. */
	for(unsigned i=0;i<CPU_MAX_COUNT;i++){
		page_cache*c=&caches[i];
		size_t before=0,after=0;
		uintn_t irqs=spinlock_lock_irqsave(&c->lock);
		if(cached_pages(c))flush(c,SIZE_MAX,&before,&after);
		spinlock_unlock_irqrestore(&c->lock,irqs);
		if(after>before)mm_lmk_post_free(before,after);
	}
}

/*
 * Stop pages entering and leaving the caches without emptying them: at rest a
 * cached page is free memory to whoever classifies it. Without wait, false
 * and nothing held if a CPU is at its cache now. Undone by enable.
 */
bool mm_page_cache_freeze(bool wait){
	__atomic_add_fetch(&page_cache_off,1U,__ATOMIC_SEQ_CST);
	if(!__atomic_load_n(&page_cache_high,__ATOMIC_ACQUIRE))return true;
	for(unsigned i=0;i<CPU_MAX_COUNT;i++){
		spinlock*lock=&caches[i].lock;
		uintn_t irqs=irq_save();
		if(wait)spinlock_lock(lock);
		else if(spinlock_trylock(lock)){
			irq_restore(irqs);
			mm_page_cache_enable();
			return false;
		}
		spinlock_unlock(lock);
		irq_restore(irqs);
	}
	return true;
}

void mm_page_cache_enable(void){
	unsigned off=__atomic_fetch_sub(&page_cache_off,1U,__ATOMIC_SEQ_CST);
	WARN_ON(!off);
}

static void page_cache_init(void){
	size_t high=MIN(mm_page_total_count()/PAGE_CACHE_PAGES_PER_HIGH,(size_t)PAGE_CACHE_HIGH_MOST);
	if(!page_cache_wanted||mm_zone_count!=1U||page_poison_is_enabled()||high<PAGE_CACHE_HIGH_LEAST)return;
	for(unsigned i=0;i<CPU_MAX_COUNT;i++)spinlock_init(&caches[i].lock);
	__atomic_store_n(&page_cache_batch,(unsigned)high/4U,__ATOMIC_RELEASE);
	__atomic_store_n(&page_cache_high,(unsigned)high,__ATOMIC_RELEASE);
	log_debug("order-0 pages cached per CPU: at most %zu, %zu at a time",high,high/4U);
}
REGISTER_PROBE_INIT(page_cache_init);
