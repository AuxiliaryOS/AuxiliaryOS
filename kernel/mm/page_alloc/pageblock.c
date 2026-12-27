/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Pageblocks: aligned blocks of physical memory, each kept to allocations that
 * can be moved or to those that cannot, so that what cannot does not end up
 * everywhere and large runs can still be had. After Linux's migrate types.
 *
 * All memory starts movable. A request with no block of its own kind left
 * takes the largest of the other, and one that takes half a pageblock or more
 * claims the whole. Off unless pageblock=on: then one list has everything.
 */

#define TAG "pageblock"
#include"page-allocator-private.h"
#include<kernel/core/cmdline.h>
#include<kernel/core/initdata.h>
#include<kernel/core/log.h>

/* Below this many free pages under 4 GiB, movable allocations leave them alone. */
#define LOW_SPARE_PAGES (SIZE_64MB/PAGE_SIZE)

static bool wanted,typed;
// pfns below this are low memory to keep some of; 0: none is
static uintn_t low_end_pfn;
static size_t low_free;
static size_t claims;

REGISTER_EARLY_CMDLINE(pageblock){
	.key="pageblock=",
	.type=cmd_cb_bool,
	.target.ptr=&wanted,
	.val_len=sizeof(wanted),
};

void mm_pageblock_init(size_t pages){
	uintn_t low=(uintn_t)(SIZE_4GB>>PAGE_SIZE_BITS);
	/* Small machines have too few pageblocks for keeping them apart to help. */
	typed=wanted&&pages>=SIZE_256MB/PAGE_SIZE&&pages/PAGEBLOCK_PAGES>=64U;
	low_end_pfn=typed&&mem_map_start_pfn<low&&mem_map_end_pfn>low?low:0;
}

bool mm_pageblocks_typed(void){
	return typed;
}

bool mm_low_memory_spare(void){
	return !low_end_pfn||low_free>LOW_SPARE_PAGES;
}

unsigned mm_page_list(const page*p){
	if(!typed||!(__atomic_load_n(&p->properties,__ATOMIC_RELAXED)&PAGE_PROP_MOVABLE))return FREE_UNMOVABLE;
	return p->pfn<low_end_pfn?FREE_MOVABLE_LOW:FREE_MOVABLE;
}

unsigned mm_alloc_list(uint32_t flags){
	return typed&&(flags&(MM_ALLOC_MOVABLE|MM_ALLOC_GROUP_MOVABLE))?FREE_MOVABLE:FREE_UNMOVABLE;
}

void mm_free_list_add(mm_zone*zone,page*p,unsigned order){
	spinlock_lock(&zone->lock);
	list_queue_push(&zone->free_area[order][mm_page_list(p)],&p->node);
	spinlock_unlock(&zone->lock);
	if(p->pfn<low_end_pfn)low_free+=UL(1)<<order;
}

void mm_free_list_remove(mm_zone*zone,page*p,unsigned order){
	spinlock_lock(&zone->lock);
	list_queue_remove(&zone->free_area[order][mm_page_list(p)],&p->node);
	spinlock_unlock(&zone->lock);
	if(p->pfn<low_end_pfn)low_free-=UL(1)<<order;
}

static void set_kind(page*p,unsigned list){
	uint32_t props=p->properties&~PAGE_PROP_MOVABLE;
	__atomic_store_n(&p->properties,list==FREE_UNMOVABLE?props:props|PAGE_PROP_MOVABLE,__ATOMIC_RELAXED);
}

void mm_pageblock_claim(page*p,unsigned list){
	uintn_t base=round_down(p->pfn,PAGEBLOCK_PAGES);
	__atomic_store_n(&claims,claims+1U,__ATOMIC_RELAXED);
	for(uintn_t pfn=base;pfn<base+PAGEBLOCK_PAGES;){
		page*q=mm_pfn_to_page_any(pfn);
		/* Hotplugged memory stays movable. */
		if(!q||!(q->properties&PAGE_PROP_MANAGED)||(q->properties&PAGE_PROP_HOTPLUG)){
			pfn++;
			continue;
		}
		if(has_bit(q->flags,PAGE_FLAG_FREE)){
			/* The list a free block is on goes by its first page, however large it is. */
			mm_zone*zone=mm_zone_for_page(q);
			unsigned order=q->order;
			size_t count=MIN(UL(1)<<order,PAGEBLOCK_PAGES);
			mm_free_list_remove(zone,q,order);
			for(size_t i=0;i<count;i++)set_kind(q+i,list);
			mm_free_list_add(zone,q,order);
			pfn+=count;
			continue;
		}
		set_kind(q,list);
		pfn++;
	}
}

bool mm_compact_window_allowed(uintn_t start,size_t pages,uint32_t flags){
	(void)pages;
	if(!(flags&(MM_ALLOC_MOVABLE|MM_ALLOC_GROUP_MOVABLE)))return true;
	// low memory goes to movable requests only while enough is left
	return start>=low_end_pfn||mm_low_memory_spare();
}

uintn_t mm_low_memory_end(void){
	return low_end_pfn;
}

/* One pageblock a hold of the lock: interrupts stay off no longer than that. */
void mm_pageblock_info(struct mm_pageblock_info*out){
	size_t run=0;
	if(!out)return;
	*out=(struct mm_pageblock_info){0};
	for(uintn_t base=round_down(mem_map_start_pfn,PAGEBLOCK_PAGES);base<mem_map_end_pfn;base+=PAGEBLOCK_PAGES){
		size_t managed=0,free=0;
		bool unmovable=false;
		uintn_t flags=spinlock_lock_irqsave(&page_lock);
		for(uintn_t pfn=base;pfn<base+PAGEBLOCK_PAGES;pfn++){
			page*p=mm_pfn_to_page_any(pfn);
			if(!p||!(p->properties&PAGE_PROP_MANAGED)){
				run=0;
				continue;
			}
			if(!managed++)unmovable=mm_page_list(p)==FREE_UNMOVABLE;
			if(!page_is_free_locked(p)){
				run=0;
				continue;
			}
			free++;
			out->largest_free_run=MAX(out->largest_free_run,++run);
		}
		spinlock_unlock_irqrestore(&page_lock,flags);
		if(!managed)continue;
		out->blocks++;
		if(typed&&unmovable)out->unmovable_blocks++;
		if(free==managed)out->free_blocks++;
		else if(free)out->partial_blocks++;
	}
	out->cached_pages=page_cache_count();
	out->claims=__atomic_load_n(&claims,__ATOMIC_RELAXED);
#ifdef CONFIG_FULL_SELFTEST
	for(unsigned i=0;i<2U;i++)out->longest_hold_ns[i]=__atomic_load_n(&mm_alloc_hold_longest[i],__ATOMIC_RELAXED);
#endif
}
