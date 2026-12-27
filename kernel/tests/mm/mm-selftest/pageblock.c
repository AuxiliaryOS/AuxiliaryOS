/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include "mm-selftest-private.h"
#include "../../../mm/page_alloc/page-allocator-private.h"

/* Half a pageblock is the least which claims one, so where it lands says what it is kept to. */
#define HALF_ORDER (PAGEBLOCK_ORDER-1)

static bool movable_block(const page*p){
	return mm_page_list(p)!=FREE_UNMOVABLE;
}

static void claimed_kind(uint32_t flags,bool movable,const char*what){
	page*p=alloc_pages_flags(HALF_ORDER,flags);
	if(!p){
		check(false,what);
		return;
	}
	check(movable_block(p)==movable,what);
	free_pages(p,HALF_ORDER);
}

/* Merging joins pageblocks of either kind, and neither forgets what it is. */
static void merged_blocks(void){
	page*whole=alloc_pages_flags(PAGEBLOCK_ORDER+1,MM_ALLOC_DEFAULT);
	if(!whole){
		check(false,"two pageblocks in one run");
		return;
	}
	page_split(whole,PAGEBLOCK_ORDER+1);
	for(size_t i=0;i<2*PAGEBLOCK_PAGES;i++)free_page(whole+i);
	bool free=true,kept=true;
	/* A page freed here may sit in a per-CPU cache until it is emptied. */
	mm_page_cache_disable();
	uintn_t flags=spinlock_lock_irqsave(&page_lock);
	for(size_t i=0;i<2*PAGEBLOCK_PAGES;i++){
		if(!page_is_free_locked(whole+i))free=false;
		if(movable_block(whole+i))kept=false;
	}
	spinlock_unlock_irqrestore(&page_lock,flags);
	mm_page_cache_enable();
	check(!free||kept,"pageblocks claimed for unmovable use stay so when merged");
}

static void compacted(uint32_t flags,bool movable,const char*what){
	page*p=mm_compact_alloc(HALF_ORDER,flags);
	if(!p){
		log_info("no window could be compacted for %s",what);
		return;
	}
	bool right=movable_block(p)==movable;
	for(size_t i=0;i<(UL(1)<<HALF_ORDER);i++)
		if(!movable&&(p[i].properties&PAGE_PROP_MOVABLE_ONLY))right=false;
	check(right,what);
	free_pages(p,HALF_ORDER);
}

#ifdef CONFIG_FULL_SELFTEST
#define HOLD_ROUNDS 1000U

/* How long page_lock is held for a block, which is of the other kind each time. Told, not judged. */
static void held_for(unsigned order){
	static uint64_t took[HOLD_ROUNDS];
	unsigned count=0;
	for(unsigned i=0;i<HOLD_ROUNDS;i++){
		page*p=alloc_pages_flags(order,i&1U?MM_ALLOC_MOVABLE:0U);
		if(!p)break;
		uint64_t held=mm_alloc_hold_last;
		free_pages(p,order);
		unsigned at=count++;
		for(;at&&took[at-1U]>held;at--)took[at]=took[at-1U];
		took[at]=held;
	}
	if(count)log_info("page_lock held with pageblocks %s, order %u: median %llu ns, 99%% within %llu ns, most %llu ns, %u times",
		mm_pageblocks_typed()?"on":"off",order,(unsigned long long)took[count/2U],
		(unsigned long long)took[(count-1U)*99U/100U],(unsigned long long)took[count-1U],count);
}
#endif

void test_pageblock(void){
	uint64_t pages=mm_page_total_count(),most=pages/PAGEBLOCK_PAGES/2U;
	uint64_t each=PAGEBLOCK_PAGES*PAGE_SIZE/SIZE_1MB;
	check(!mm_movable_reserve_want(0,pages),"no reservation asked for is none");
	check(mm_movable_reserve_want(each+1,pages)==MIN(UINT64_C(2),most),"a reservation is rounded up to pageblocks");
	check(mm_movable_reserve_want(UINT64_MAX/SIZE_1MB,pages)==most&&mm_movable_reserve_want(UINT64_MAX,pages)==most,
		"a reservation larger than memory is cut to half of it, not wrapped");
#ifdef CONFIG_FULL_SELFTEST
	const unsigned orders[]={3,PAGEBLOCK_ORDER-1,PAGEBLOCK_ORDER,PAGEBLOCK_ORDER+2,MAX_ORDER-1};
	for(unsigned i=0;i<ARRAY_SIZE(orders);i++)held_for(orders[i]);
#endif
	if(!mm_pageblocks_typed()){
		log_info("pageblocks are off: kinds are not checked");
		return;
	}
	claimed_kind(MM_ALLOC_DEFAULT,false,"half a pageblock which cannot move is in an unmovable pageblock");
	claimed_kind(MM_ALLOC_DEFAULT|MM_ALLOC_MOVABLE,true,"half a movable pageblock is in a movable one");
	merged_blocks();
	compacted(MM_ALLOC_RECLAIM,false,"compaction claims for an unmovable request, never what is reserved");
	compacted(MM_ALLOC_RECLAIM|MM_ALLOC_MOVABLE,true,"compaction claims for a movable request");
	uintn_t low=mm_low_memory_end();
	if(!low){
		log_info("no memory above 4 GiB: nothing keeps movable pages out of low memory");
		return;
	}
	page*p=alloc_pages_flags(HALF_ORDER,MM_ALLOC_DEFAULT|MM_ALLOC_MOVABLE);
	check(p&&page_to_pfn(p)>=low,"a movable block is taken above 4 GiB while there is one");
	if(p)free_pages(p,HALF_ORDER);
}
