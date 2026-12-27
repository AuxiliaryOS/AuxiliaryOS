/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef KERNEL_MM_PAGE_ALLOC_PAGE_ALLOCATOR_PRIVATE_H
#define KERNEL_MM_PAGE_ALLOC_PAGE_ALLOCATOR_PRIVATE_H

#include<defines.h>
#include<assert.h>
#include<limits.h>
#include<stddef.h>
#include<stdint.h>
#include<stdbool.h>
#include<list.h>
#include<kernel/core/kernel.h>
#include<kernel/core/spinlock.h>
#include<kernel/mm/page.h>
#include<kernel/mm/nodemask.h>
#include<kernel/task/task.h>

#define MM_ALLOC_RECLAIM_RETRIES 1
#define MM_ALLOC_OOM_RETRIES 1
#define MM_HOTPLUG_CHUNK_PAGES 256U
#define MM_PAGE_NID_NONE UINT16_MAX
#define MM_PAGE_ZONE_NONE UINT8_MAX

enum lru_list{LRU_NONE,LRU_INACTIVE_FILE,LRU_ACTIVE_FILE,NR_LRU_LISTS};

struct lruvec{
	spinlock lock;
	list_queue lists[NR_LRU_LISTS];
	uint64_t direct_reclaimed,kswapd_reclaimed;
};

/*
 * The free lists of an order, by the pageblock a block starts in. Movable
 * memory below 4 GiB is kept apart, to be taken after the rest: whoever needs
 * low addresses has no other place.
 */
enum free_list{FREE_UNMOVABLE,FREE_MOVABLE,FREE_MOVABLE_LOW,FREE_LISTS};

typedef struct mm_zone{
	int nid;
	uintn_t start_pfn;
	uintn_t end_pfn;
	spinlock lock;
	list_queue free_area[MAX_ORDER][FREE_LISTS];
	struct mm_page_watermarks watermarks;
	size_t managed_pages;
	size_t free_pages;
	size_t reserved_pages;
	struct lruvec file_lru;
	wait_queue kswapd_wait;
	bool kswapd_ready,kswapd_pending;
}mm_zone;

typedef struct mm_alloc_request{
	unsigned order;
	enum mm_watermark_level level;
	uint32_t flags;
	int preferred_nid;
	nodemask_t allowed;
	uintn_t max_pfn;
	bool strict;
	bool unrestricted;
}mm_alloc_request_t;

typedef struct mm_page_boot_range{
	uintn_t base;
	uintn_t size;
}mm_page_boot_range;

typedef struct mm_page_boot_plan{
	uintn_t start_pfn;
	uintn_t end_pfn;
	size_t range_count;
	size_t total_pages;
	size_t metadata_bytes;
	size_t mapped_bytes;
	size_t dense_bytes;
	size_t dense_mapped_bytes;
	uintn_t largest_range_bytes;
}mm_page_boot_plan;

struct page_fault_report{
	const char*what;
	uintn_t phys;
	unsigned order;
	size_t offset;
	unsigned value;
};

extern mm_zone*mm_zones;
extern unsigned mm_zone_count;
extern size_t free_pages_count;
extern size_t total_pages_count;
extern spinlock page_lock;
extern spinlock refcount_lock;
// so many pages of a run at most are counted while it is held with interrupts off
#define PAGE_COUNT_BATCH 32U
extern bool compact_active;
extern uintn_t compact_start_pfn;
extern uintn_t compact_end_pfn;
#ifdef CONFIG_MM_SELFTEST
extern void mm_page_hotplug_test_set_errno_sentinel(int error);
extern void mm_page_hotplug_test_scatter(bool scattered);
extern void mm_page_hotplug_test_lookup(uintn_t pfn,int*sorted,int*scanned);
/* Keep [start_pfn, end_pfn) out of every allocation; 0,0 ends it. */
extern void mm_page_test_withhold(uintn_t start_pfn,uintn_t end_pfn);
#endif
extern struct mm_page_watermarks page_watermarks;

extern void update_watermarks_locked(void);
extern int mm_page_boot_init(void);
extern size_t mm_page_boot_metadata_bytes(void);
extern int mm_page_boot_metadata_plan(
	const mm_page_boot_range*ranges,size_t count,mm_page_boot_plan*plan
);
extern page*mm_pfn_to_page_any(uintn_t pfn);
struct mm_page_hotplug;
extern bool mm_page_hotplug_registered(void);
/* Some range online whole, whose pages movable allocations prefer. */
extern bool mm_page_hotplug_movable_online(void);
/* Metadata stays allocated after unregister. Geometry alone does not grant
 * visibility or make an offline physical range usable by the allocator. */
extern size_t mm_page_hotplug_metadata_span(const struct mm_page_hotplug*range,size_t index,size_t limit,page**first);
/* Same visibility as the scalar any lookup. Returns a nonzero bounded span
 * for nonzero limit/output, including holes with *first=NULL. Callers retain
 * the allocator/classification locks while consuming metadata. */
extern size_t mm_pfn_to_page_span_any(uintn_t pfn,size_t limit,page**first);
extern page*find_buddy(page*p,unsigned order);
static inline mm_zone*mm_zone_for_nid(int nid){
	if(nid<0||(unsigned)nid>=mm_zone_count)return NULL;
	return &mm_zones[nid];
}
static inline mm_zone*mm_zone_for_page(page*p){
	return p?mm_zone_for_nid(p->nid):NULL;
}

/* pageblock.c: page_lock held for all but init. */
// before any memory is added, with how many pages there will be and how many of them in whole pageblocks
extern void mm_pageblock_init(size_t pages,size_t whole);
// which list a block starting at p is on; FREE_UNMOVABLE alone without pageblocks
extern unsigned mm_page_list(const page*p);
// the list a request with flags takes from first
extern unsigned mm_alloc_list(uint32_t flags);
// whether movable memory below 4 GiB may still be taken by who does not need it
extern bool mm_low_memory_spare(void);
// the pfn below which memory is such, or 0; and what movable_min= comes to
extern uintn_t mm_low_memory_end(void);
extern uint64_t mm_movable_reserve_want(uint64_t mib,uint64_t pages);
extern void mm_free_list_add(mm_zone*zone,page*p,unsigned order);
extern void mm_free_list_remove(mm_zone*zone,page*p,unsigned order);
// keep the pageblock of p to what list says from now on, its free blocks with it
extern void mm_pageblock_claim(page*p,unsigned list);
// the same for one page of a pageblock that is taken whole: none of it is on a list
static inline void mm_page_keep(page*p,unsigned list){
	uint32_t props=p->properties;
	if(props&(PAGE_PROP_HOTPLUG|PAGE_PROP_MOVABLE_ONLY))return;
	props=list==FREE_UNMOVABLE?props&~PAGE_PROP_MOVABLE:props|PAGE_PROP_MOVABLE;
	__atomic_store_n(&p->properties,props,__ATOMIC_RELAXED);
}
#ifdef CONFIG_FULL_SELFTEST
/* How long an allocation held page_lock, in ns: the last, and the longest up to and from half a pageblock. */
extern uint64_t mm_alloc_hold_last,mm_alloc_hold_longest[2];
#endif
static inline size_t mm_free_blocks(const mm_zone*zone,unsigned order){
	size_t n=0;
	for(unsigned list=0;list<FREE_LISTS;list++)n+=zone->free_area[order][list].count;
	return n;
}
extern bool page_is_free_locked(page*p);
// p starts a free block of its own from now on; all of it is free already
extern void mark_free_head_locked(page*p,unsigned order);
extern void page_poison_fill(page*p,unsigned order);
extern bool page_poison_check(page*p,unsigned order,struct page_fault_report*r);
bool page_poison_is_enabled(void);
extern noreturn void page_report_panic(const struct page_fault_report*r);
extern bool block_overlaps_compaction(page*p,unsigned order);
extern size_t shrink_node(mm_zone*zone,size_t target,bool background);
extern void wakeup_kswapd(mm_zone*zone);
extern size_t mm_direct_reclaim_nodes(size_t target,uint32_t flags,const nodemask_t*allowed,int preferred);

/* pcp.c: NULL or false leaves the work to the free lists. */
extern page*page_cache_alloc(uint32_t flags,const nodemask_t*allowed);
extern bool page_cache_free(page*p);
extern size_t page_cache_count(void);
/* allocator.c, for pcp.c: page_lock held for the first two. */
extern page*mm_page_take_locked(uint32_t flags,unsigned most,unsigned*order,nodemask_t*wake);
extern void mm_page_put_locked(page*p);
extern void mm_page_wake_first_node(uint32_t flags);

#endif
