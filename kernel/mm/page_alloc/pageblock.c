/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Pageblocks: aligned blocks of physical memory, each kept to allocations that
 * can be moved or to those that cannot, so that what cannot does not end up
 * everywhere and large runs can still be had. After Linux's migrate types.
 *
 * All memory starts movable. A request with no block of its own kind left
 * takes the largest of the other, and one that takes half a pageblock or more
 * claims the whole. With pageblock=off one list has everything.
 */

#define TAG "pageblock"
#include"page-allocator-private.h"
#include<kernel/core/cmdline.h>
#include<kernel/core/initdata.h>
#include<kernel/core/log.h>

/* Below this many free pages under 4 GiB, movable allocations leave them alone. */
#define LOW_SPARE_PAGES (SIZE_64MB/PAGE_SIZE)

static bool wanted=true,typed;
/*
 * MiB of memory, from the top, which no other allocation than a movable one may
 * have. Physical ranges may: large runs for the EFI images and the kexec of the
 * next system are what it is kept for, and those come back whole.
 */
static uint64_t movable_min;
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

REGISTER_EARLY_CMDLINE(movable_min){
	.key="movable_min=",
	.type=cmd_cb_unsigned,
	.target.ptr=&movable_min,
	.val_len=sizeof(movable_min),
	.min.uint64=0,
	.max.uint64=UINT64_MAX/SIZE_1MB,
};

void mm_pageblock_init(size_t pages,size_t whole){
	uintn_t low=(uintn_t)(SIZE_4GB>>PAGE_SIZE_BITS);
	/*
	 * Small machines have too few pageblocks for keeping them apart to help. The
	 * same goes for memory which a kexec handed over in pieces: the few whole
	 * ones would go to single pages, although the rest is nothing but those.
	 */
	typed=wanted&&pages>=SIZE_256MB/PAGE_SIZE&&whole/PAGEBLOCK_PAGES>=64U&&whole>=pages/2U;
	if(wanted&&!typed)log_info("pageblocks are not kept apart: %zu of %zu pages are in whole ones",whole,pages);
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
		/* Hotplugged memory stays movable, and so does what is reserved. */
		if(!q||!(q->properties&PAGE_PROP_MANAGED)||(q->properties&(PAGE_PROP_HOTPLUG|PAGE_PROP_MOVABLE_ONLY))){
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

/* Whether any pageblock of the pages from start is kept by movable_min=. */
static bool window_reserved(uintn_t start,size_t pages){
	for(size_t i=0;i<pages;i+=PAGEBLOCK_PAGES){
		page*p=mm_pfn_to_page_any(start+i);
		if(p&&(p->properties&PAGE_PROP_MOVABLE_ONLY))return true;
	}
	return false;
}

bool mm_compact_window_allowed(uintn_t start,size_t pages,uint32_t flags){
	if(!(flags&(MM_ALLOC_MOVABLE|MM_ALLOC_GROUP_MOVABLE)))return !window_reserved(start,pages);
	// low memory goes to movable requests only while enough is left
	return start>=low_end_pfn||mm_low_memory_spare();
}

uintn_t mm_low_memory_end(void){
	return low_end_pfn;
}

/* At most half of the pages: the kernel has to live in the rest. */
uint64_t mm_movable_reserve_want(uint64_t mib,uint64_t pages){
	uint64_t each=PAGEBLOCK_PAGES*PAGE_SIZE/SIZE_1MB;
	uint64_t want=mib/each+(mib%each!=0);
	return MIN(want,pages/PAGEBLOCK_PAGES/2U);
}

/* page_lock held: reserve the pageblock at base if all of it is free. */
static bool reserve_pageblock(uintn_t base){
	for(uintn_t pfn=base;pfn<base+PAGEBLOCK_PAGES;pfn++){
		page*p=mm_pfn_to_page_any(pfn);
		if(!p||!(p->properties&PAGE_PROP_MANAGED)||(p->properties&PAGE_PROP_HOTPLUG)||!page_is_free_locked(p))return false;
	}
	mm_pageblock_claim(mm_pfn_to_page_any(base),FREE_MOVABLE);
	for(uintn_t pfn=base;pfn<base+PAGEBLOCK_PAGES;pfn++)mm_pfn_to_page_any(pfn)->properties|=PAGE_PROP_MOVABLE_ONLY;
	return true;
}

/* After all boot memory is in, and before much of the top of it is in use. */
static void movable_reserve_init(void){
	if(!movable_min)return;
	if(!typed){
		log_warn("movable_min= needs pageblocks, which are off here");
		return;
	}
	uint64_t each=PAGEBLOCK_PAGES*PAGE_SIZE/SIZE_1MB;
	uint64_t want=mm_movable_reserve_want(movable_min,mm_page_total_count()),have=0;
	uintn_t base=round_down(mem_map_end_pfn-1,PAGEBLOCK_PAGES);
	for(;have<want&&base>=mem_map_start_pfn&&base<mem_map_end_pfn;base-=PAGEBLOCK_PAGES){
		uintn_t flags=spinlock_lock_irqsave(&page_lock);
		if(reserve_pageblock(base))have++;
		spinlock_unlock_irqrestore(&page_lock,flags);
	}
	if(have*each<movable_min)log_warn("movable_min=%llu: only %llu MiB could be kept for movable allocations",
		(unsigned long long)movable_min,(unsigned long long)(have*each));
	else log_info("kept %llu MiB for movable allocations",(unsigned long long)(have*each));
}
REGISTER_PROBE_INIT(movable_reserve_init);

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
