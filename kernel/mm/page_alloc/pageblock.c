/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Pageblocks: the aligned blocks of physical memory fragmentation is looked at
 * in, and later kept to one kind of user.
 */

#include"page-allocator-private.h"

/* One pageblock a hold of the lock: interrupts stay off no longer than that. */
void mm_pageblock_info(struct mm_pageblock_info*out){
	size_t run=0;
	if(!out)return;
	*out=(struct mm_pageblock_info){0};
	for(uintn_t base=round_down(mem_map_start_pfn,PAGEBLOCK_PAGES);base<mem_map_end_pfn;base+=PAGEBLOCK_PAGES){
		size_t managed=0,free=0;
		uintn_t flags=spinlock_lock_irqsave(&page_lock);
		for(uintn_t pfn=base;pfn<base+PAGEBLOCK_PAGES;pfn++){
			page*p=mm_pfn_to_page_any(pfn);
			if(!p||!(p->properties&PAGE_PROP_MANAGED)){
				run=0;
				continue;
			}
			managed++;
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
		if(free==managed)out->free_blocks++;
		else if(free)out->partial_blocks++;
	}
	out->cached_pages=page_cache_count();
}
