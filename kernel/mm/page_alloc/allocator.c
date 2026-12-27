/*
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Buddy block allocation, release, compaction completion, and diagnostics.
 */

#define TAG "mm-page"
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<string.h>
#include<readable.h>
#include<list.h>
#include<kernel/core/log.h>
#include<kernel/core/kernel.h>
#include<kernel/mm/memory.h>
#include<kernel/core/spinlock.h>
#include<kernel/mm/page.h>
#include<kernel/mm/numa.h>
#include<kernel/mm/oom.h>
#include<kernel/mm/lmk.h>
#include<kernel/mm/cache.h>
#include<kernel/task/cgroup.h>
#include<kernel/time/timer.h>
#include"page-allocator-private.h"
#include"page-range-private.h"
#include<kernel/mm/page-range.h>
#include<kernel/mm/inventory.h>

void mm_page_compact_abort(void){
	uintn_t flags=spinlock_lock_irqsave(&page_lock);
	compact_active=false;
	compact_start_pfn=compact_end_pfn=0;
	spinlock_unlock_irqrestore(&page_lock,flags);
}

/* All of a free page's record but its list node: kind is FREE for the first of a block, FREE_TAIL for others. */
static void stamp_free_page(page*p,uint32_t kind,unsigned order){
	p->properties|=PAGE_PROP_MANAGED;
	p->flags=kind|(p->flags&PAGE_FLAG_UNCACHED);
	__atomic_store_n(&p->refcount,0,__ATOMIC_RELEASE);
	p->order=order;
	p->cache=NULL;
	p->freelist=NULL;
	memzero(p->slab_bitmap,sizeof(p->slab_bitmap));
	p->owner_mm=NULL;
	p->owner_va=0;
	p->inuse=0;
	p->objects=0;
	p->user_mappings=p->user_executable_mappings=0;
	p->kernel_executable_mappings=0;
}

/*
 * Stamp every page in a block that was not free, so compaction can classify
 * tails in O(1). A tail says only that it is one: no field of it tells of the
 * block, so it stays right when the block is split or merged.
 */
static void mark_free_block_locked(page*p,unsigned order){
	mm_inventory_write_begin();
	for(size_t i=0;i<(UL(1)<<order);i++)stamp_free_page(p+i,i?PAGE_FLAG_FREE_TAIL:PAGE_FLAG_FREE,i?0:order);
	mm_inventory_write_end();
}

void mark_free_head_locked(page*p,unsigned order){
	mm_inventory_write_begin();
	stamp_free_page(p,PAGE_FLAG_FREE,order);
	mm_inventory_write_end();
}

// put a block on its free list, merging upwards. page_lock must be held
void mm_page_free_block_locked(page*p,unsigned order){
	page*b;
	mm_zone*zone=mm_zone_for_page(p);
	if(unlikely(!zone))return;
	mm_inventory_write_begin();
	mark_free_block_locked(p,order);
	while(order<MAX_ORDER-1){
		if(!(b=find_buddy(p,order)))break;
		// take the buddy off its list and coalesce
		mm_free_list_remove(zone,b,order);
		// the merged block starts at whichever half comes first, and the other's first page is a tail now
		bool first=page_to_pfn(b)<page_to_pfn(p);
		stamp_free_page(first?p:b,PAGE_FLAG_FREE_TAIL,0);
		if(first)p=b;
		order++;
	}
	mark_free_head_locked(p,order);
	mm_inventory_write_end();
	page_poison_fill(p,order);
	mm_free_list_add(zone,p,order);
}

void mm_page_add_range(uintn_t phys,size_t len){
	uintn_t base,end,end_pfn,pfn,span_end;
	unsigned order;
	size_t added=0,span,before,after;
	page*p;
	mm_zone*zone;
	int nid;
	uintn_t flags;
	base=round_up(phys,PAGE_SIZE);
	end=round_down(phys+len,PAGE_SIZE);
	if(unlikely(base>=end))return;
	if(unlikely(!mem_map))return;
	flags=spinlock_lock_irqsave(&page_lock);
	before=free_pages_count;
	end_pfn=end>>PAGE_SIZE_BITS;
	for(pfn=base>>PAGE_SIZE_BITS;pfn<end_pfn;){
		span=mm_pfn_to_page_span_any(pfn,end_pfn-pfn,&p);
		if(unlikely(!span))break;
		if(unlikely(!p)){
			pfn+=span;
			continue;
		}
		span_end=pfn+span;
		nid=numa_node_for_phys(pfn<<PAGE_SIZE_BITS);
		if(nid<0||(unsigned)nid>=mm_zone_count)nid=0;
		zone=&mm_zones[nid];
		/*
		 * Give back the largest block that is both aligned at this pfn
		 * and still inside the range, so the free lists start out with
		 * big contiguous runs instead of a pile of order 0 pages.
		 */
		order=0;
		while(
			order+1<MAX_ORDER&&
			(pfn&((UL(1)<<(order+1))-1))==0&&
			pfn+(UL(1)<<(order+1))<=span_end
		){
			int block_nid=numa_node_for_range(
				pfn<<PAGE_SIZE_BITS,
				(pfn+(UL(1)<<(order+1)))<<PAGE_SIZE_BITS
			);
			if(block_nid<0||(unsigned)block_nid>=mm_zone_count)block_nid=0;
			if(block_nid!=nid)break;
			order++;
		}
		for(size_t index=0;index<(UL(1)<<order);index++){
			p[index].nid=(uint16_t)nid;
			p[index].zone=0;
			// all memory starts movable
			p[index].properties|=PAGE_PROP_MOVABLE;
		}
		mm_page_free_block_locked(p,order);
		free_pages_count+=UL(1)<<order;
		total_pages_count+=UL(1)<<order;
		zone->free_pages+=UL(1)<<order;
		zone->managed_pages+=UL(1)<<order;
		if(pfn<zone->start_pfn)zone->start_pfn=pfn;
		if(pfn+(UL(1)<<order)>zone->end_pfn)
			zone->end_pfn=pfn+(UL(1)<<order);
		added+=UL(1)<<order;
		pfn+=UL(1)<<order;
	}
	update_watermarks_locked();
	after=free_pages_count;
	spinlock_unlock_irqrestore(&page_lock,flags);
	if(added)mm_lmk_post_free(before,after);
	log_verbose(
		"added %"FMT_S" pages at 0x%"FMT_HN" - 0x%"FMT_HN,
		added,base,end
	);
}

static unsigned alloc_node_distance(const mm_alloc_request_t*request,unsigned nid){
	return request->preferred_nid==NUMA_NO_NODE?NUMA_DIST_REMOTE:
		numa_distance(request->preferred_nid,(int)nid);
}

static unsigned alloc_node_order(const mm_alloc_request_t*request,int*node_order){
	unsigned count=0;
	for(unsigned nid=0;nid<mm_zone_count;nid++){
		if(!nodemask_test(&request->allowed,nid)||!mm_zones[nid].managed_pages)continue;
		/* one node has no order to keep, and its distance costs a lock */
		unsigned distance=mm_zone_count>1?alloc_node_distance(request,nid):0;
		unsigned at=count++;
		while(at&&(
			alloc_node_distance(request,node_order[at-1])>distance||
			(alloc_node_distance(request,node_order[at-1])==distance&&
			(unsigned)node_order[at-1]>nid)
		)){
			node_order[at]=node_order[at-1];
			at--;
		}
		node_order[at]=(int)nid;
	}
	return count;
}

/* Whether what a request would have of the block at p is in memory movable_min= keeps. */
static bool reserved_for_movable(const page*p,size_t need){
	for(size_t i=0;i<need;i+=PAGEBLOCK_PAGES)if(p[i].properties&PAGE_PROP_MOVABLE_ONLY)return true;
	return false;
}

/* The first block on one free list, at floor or above, this request may have. */
static page*usable_block(
	const mm_alloc_request_t*request,mm_zone*zone,unsigned order,unsigned kind,unsigned pass,uintn_t floor
){
	size_t need=UL(1)<<request->order;
	for(list*l=zone->free_area[order][kind].head;l;l=list_next(l)){
		page*p=container_of(l,page,node);
		if(p->pfn<floor)continue;
		bool hotplug=has_bit(p->properties,PAGE_PROP_HOTPLUG);
		if(has_bit(request->flags,MM_ALLOC_MOVABLE)){
			if((pass==0&&!hotplug)||(pass==1&&hotplug))continue;
		}else if(hotplug)continue;
		if(page_to_pfn(p)>request->max_pfn-need)continue;
		if(block_overlaps_compaction(p,order))continue;
		if(!(request->flags&(MM_ALLOC_MOVABLE|MM_ALLOC_GROUP_MOVABLE))&&reserved_for_movable(p,need))continue;
		return p;
	}
	return NULL;
}

/*
 * A block to borrow from a list of another kind, its order in *cur. The
 * smallest of a pageblock or more, so that what was split for the last claim
 * is used up before another large run is broken into; with none, half a
 * pageblock, which claims it too. What is smaller claims nothing: the smallest
 * that will do, or page after page would break up the largest there is.
 */
static page*borrow_block(
	const mm_alloc_request_t*request,mm_zone*zone,unsigned kind,unsigned first,unsigned passes,
	uintn_t floor,unsigned*cur
){
	page*p;
	const unsigned half=PAGEBLOCK_ORDER-1U,least=MAX((unsigned)PAGEBLOCK_ORDER,request->order);
	for(unsigned order=least;order<MAX_ORDER;order++)
		for(unsigned pass=first;pass<passes;pass++)
			if((p=usable_block(request,zone,order,kind,pass,floor))){
				*cur=order;
				return p;
			}
	if(request->order<=half)for(unsigned pass=first;pass<passes;pass++)
		if((p=usable_block(request,zone,half,kind,pass,floor))){
			*cur=half;
			return p;
		}
	for(unsigned order=request->order;order<half;order++)
		for(unsigned pass=first;pass<passes;pass++)
			if((p=usable_block(request,zone,order,kind,pass,floor))){
				*cur=order;
				return p;
			}
	return NULL;
}

static page*alloc_pages_locked(const mm_alloc_request_t*request,nodemask_t*wake){
	int node_order[NUMA_MAX_NODES];
	unsigned own=mm_alloc_list(request->flags);
	bool borrowed=false;
	unsigned nodes=alloc_node_order(request,node_order);
	unsigned cur,pass,passes=has_bit(request->flags,MM_ALLOC_MOVABLE)?2U:1U;
	/*
	 * The hotplug pass walks every free block to find none when no range
	 * online keeps hotplug pages: ranges onlined in parts (a kexec's free
	 * RAM) serve every allocation and are not looked for there.
	 */
	unsigned first=passes==2U&&!mm_page_hotplug_movable_online()?1U:0U;
	page*p,*half;
	mm_zone*zone;
	struct page_fault_report report={0};
	bool bad=false;
	size_t need=UL(1)<<request->order,mark;
	for(unsigned node=0;node<nodes;node++){
		zone=&mm_zones[node_order[node]];
		if(!has_bit(request->flags,MM_ALLOC_RESERVE)){
			switch(request->level){
				case MM_WMARK_MIN:mark=zone->watermarks.min;break;
				case MM_WMARK_LOW:mark=zone->watermarks.low;break;
				case MM_WMARK_HIGH:mark=zone->watermarks.high;break;
				default:return NULL;
			}
			if(zone->free_pages<need||zone->free_pages-need<mark){
				if(wake)nodemask_set(wake,zone->nid);
				continue;
			}
		}else if(zone->free_pages<need)continue;
		/* Movable users prefer hotplug memory. Kernel allocations never use it. */
		for(pass=first;pass<passes;pass++)
			for(cur=request->order;cur<MAX_ORDER;cur++)
				if((p=usable_block(request,zone,cur,own,pass,0)))goto found;
		/* Movable memory below 4 GiB, while enough is left for who must be there. */
		if(own==FREE_MOVABLE&&mm_low_memory_spare())
			for(pass=first;pass<passes;pass++)
				for(cur=request->order;cur<MAX_ORDER;cur++)
					if((p=usable_block(request,zone,cur,FREE_MOVABLE_LOW,pass,0)))goto found;
		if(!mm_pageblocks_typed())continue;
		/*
		 * None of its own: borrow from the other kind. A movable request takes
		 * what is low only after what is high; low movable memory last.
		 */
		unsigned other=own==FREE_MOVABLE?FREE_UNMOVABLE:FREE_MOVABLE;
		uintn_t high=own==FREE_MOVABLE?mm_low_memory_end():0;
		borrowed=true;
		for(uintn_t floor=high;;floor=0){
			if((p=borrow_block(request,zone,other,first,passes,floor,&cur)))goto found;
			if(!floor)break;
		}
		borrowed=own!=FREE_MOVABLE;
		if((p=borrow_block(request,zone,FREE_MOVABLE_LOW,first,passes,0,&cur)))goto found;
		borrowed=false;
	}
	return NULL;
	found:
	/*
	 * The head of a free list must be free. If it is not, the list and the
	 * page flags disagree, which means a block was handed out twice or put
	 * back while still in use, and every allocation after this one is
	 * suspect.
	 */
	if(unlikely(!has_bit(p->flags,PAGE_FLAG_FREE))){
		report.what="was on a free list without being free";
		report.phys=page_to_phys(p);
		report.order=cur;
		bad=true;
	}else bad=!page_poison_check(p,cur,&report);
	if(unlikely(bad)){
		spinlock_unlock(&page_lock);
		page_report_panic(&report);
	}
	mm_inventory_write_begin();
	mm_free_list_remove(zone,p,cur);
	p->flags&=~PAGE_FLAG_FREE;
	/*
	 * Half a pageblock or more taken from another kind claims the pageblock,
	 * once the block is down to one: what it leaves free there follows.
	 */
	bool claim=borrowed&&cur+1>=PAGEBLOCK_ORDER&&request->order<PAGEBLOCK_ORDER;
	if(claim&&cur<=PAGEBLOCK_ORDER){
		mm_pageblock_claim(p,own);
		claim=false;
	}
	// split the block down, returning each unused upper half to its list
	while(cur>request->order){
		cur--;
		half=p+(UL(1)<<cur);
		mark_free_head_locked(half,cur);
		page_poison_fill(half,cur);
		mm_free_list_add(zone,half,cur);
		if(claim&&cur==PAGEBLOCK_ORDER){
			mm_pageblock_claim(p,own);
			claim=false;
		}
	}
	/*
	 * More than a pageblock takes all of its own, borrowed or not: a merged
	 * block is listed by its first pageblock, whatever the others are kept to.
	 */
	const bool whole=mm_pageblocks_typed()&&request->order>=PAGEBLOCK_ORDER;
	/* The count last: a reference can be taken as soon as it is one. */
	for(size_t i=0;i<(UL(1)<<request->order);i++){
		if(whole)mm_page_keep(&p[i],own);
		p[i].flags=i?0:PAGE_FLAG_HEAD;
		p[i].order=i?0:request->order;
		p[i].cache=NULL,p[i].freelist=NULL;
		memzero(p[i].slab_bitmap,sizeof(p[i].slab_bitmap));
		p[i].owner_mm=NULL,p[i].owner_va=0;
		p[i].inuse=0,p[i].objects=0;
		p[i].user_mappings=p[i].user_executable_mappings=0;
		p[i].kernel_executable_mappings=0;
		__atomic_store_n(&p[i].refcount,i?0:1,__ATOMIC_RELEASE);
	}
	free_pages_count-=UL(1)<<request->order;
	zone->free_pages-=UL(1)<<request->order;
	if(wake&&!has_bit(request->flags,MM_ALLOC_RESERVE)&&zone->free_pages<=zone->watermarks.low)
		nodemask_set(wake,zone->nid);
	mm_inventory_write_end();
	return p;
}

page*mm_page_compact_finish(uintn_t start_pfn,unsigned order,uint32_t alloc_flags){
	unsigned cur;
	uintn_t block_start,target=start_pfn;
	page*p,*half;
	list*l;
	mm_zone*zone=NULL;
	struct page_fault_report report={0};
	bool bad=false;
	uintn_t flags;
	if(unlikely(order==0||order>=MAX_ORDER))return NULL;
	flags=spinlock_lock_irqsave(&page_lock);
	if(!compact_active||compact_start_pfn!=start_pfn||compact_end_pfn!=start_pfn+(UL(1)<<order))goto fail;
	// what movable_min= keeps is never for a request that cannot be moved
	if(!mm_compact_window_allowed(start_pfn,UL(1)<<order,alloc_flags))goto fail;
	for(unsigned nid=0;nid<mm_zone_count&&!zone;nid++)
		for(cur=order;cur<MAX_ORDER;cur++)
			for(unsigned kind=0;kind<FREE_LISTS;kind++)
				for(l=mm_zones[nid].free_area[cur][kind].head;l;l=list_next(l)){
					p=container_of(l,page,node);
					block_start=page_to_pfn(p);
					if(target<block_start||target+(UL(1)<<order)>block_start+(UL(1)<<cur))continue;
					zone=&mm_zones[nid];
					goto found;
				}
	goto fail;
	found:
	if(unlikely(!has_bit(p->flags,PAGE_FLAG_FREE))){
		report.what="was on a free list without being free";
		report.phys=page_to_phys(p);
		report.order=cur;
		bad=true;
	}else bad=!page_poison_check(p,cur,&report);
	if(unlikely(bad)){
		compact_active=false;
		compact_start_pfn=compact_end_pfn=0;
		spinlock_unlock(&page_lock);
		page_report_panic(&report);
	}
	mm_inventory_write_begin();
	mm_free_list_remove(zone,p,cur);
	p->flags&=~PAGE_FLAG_FREE;
	while(cur>order){
		cur--;
		half=p+(UL(1)<<cur);
		if(target>=page_to_pfn(half)){
			mark_free_head_locked(p,cur);
			page_poison_fill(p,cur);
			mm_free_list_add(zone,p,cur);
			p=half;
		}else{
			mark_free_head_locked(half,cur);
			page_poison_fill(half,cur);
			mm_free_list_add(zone,half,cur);
		}
	}
	/* As borrowing does: half a pageblock or more makes it the request's. */
	const bool whole=mm_pageblocks_typed()&&order>=PAGEBLOCK_ORDER;
	if(mm_pageblocks_typed()&&order+1==PAGEBLOCK_ORDER)mm_pageblock_claim(p,mm_alloc_list(alloc_flags));
	spinlock_lock(&refcount_lock);
	for(size_t i=0;i<(UL(1)<<order);i++){
		if(whole)mm_page_keep(&p[i],mm_alloc_list(alloc_flags));
		p[i].flags=i?0:PAGE_FLAG_HEAD;
		__atomic_store_n(&p[i].refcount,i?0:1,__ATOMIC_RELEASE);
		p[i].order=i?0:order;
		p[i].cache=NULL,p[i].freelist=NULL;
		memzero(p[i].slab_bitmap,sizeof(p[i].slab_bitmap));
		p[i].owner_mm=NULL,p[i].owner_va=0;
		p[i].inuse=0,p[i].objects=0;
		p[i].user_mappings=p[i].user_executable_mappings=0;
		p[i].kernel_executable_mappings=0;
	}
	spinlock_unlock(&refcount_lock);
	free_pages_count-=UL(1)<<order;
	zone->free_pages-=UL(1)<<order;
	compact_active=false;
	compact_start_pfn=compact_end_pfn=0;
	mm_inventory_write_end();
	spinlock_unlock_irqrestore(&page_lock,flags);
	return p;
	fail:
	compact_active=false;
	compact_start_pfn=compact_end_pfn=0;
	spinlock_unlock_irqrestore(&page_lock,flags);
	return NULL;
}

static void alloc_request_init(
	mm_alloc_request_t*request,unsigned order,uint32_t flags,uintn_t max_pfn
){
	*request=(mm_alloc_request_t){
		.order=order,.level=MM_WMARK_LOW,.flags=flags,
		.preferred_nid=NUMA_NO_NODE,.max_pfn=max_pfn,
	};
	nodemask_zero(&request->allowed);
	numa_memory_mask(&request->allowed);
	if(nodemask_empty(&request->allowed))nodemask_set(&request->allowed,0);
	request->preferred_nid=numa_cpu_node((unsigned)cpu_get_number());
	request->unrestricted=true;
}

/*
 * A block of at most 1<<most pages for a per-CPU cache, which leaves the low
 * watermark alone. The smallest order with a block free is taken, so fragments
 * are used up first, as page by page would use them.
 */
page*mm_page_take_locked(uint32_t flags,unsigned most,unsigned*order,nodemask_t*wake){
	mm_alloc_request_t request={
		.level=MM_WMARK_LOW,.flags=flags&(MM_ALLOC_MOVABLE|MM_ALLOC_GROUP_MOVABLE),.max_pfn=UINTN_MAX,
	};
	page*p;
	nodemask_zero(&request.allowed);
	nodemask_set(&request.allowed,0);
	while(request.order<most&&!mm_zones[0].free_area[request.order][mm_alloc_list(flags)].count)request.order++;
	while(!(p=alloc_pages_locked(&request,wake))&&request.order)request.order--;
	*order=request.order;
	return p;
}

/* An order-0 page of a per-CPU cache goes back to the free lists. */
void mm_page_put_locked(page*p){
	mm_zone*zone=mm_zone_for_page(p);
	if(WARN_ON(!zone))return;
	mm_page_free_block_locked(p,0);
	free_pages_count++;
	zone->free_pages++;
}

void mm_page_wake_first_node(uint32_t flags){
	/* Movable faults also permit mm->lock to nest outside sched_lock. */
	if(sched_can_block()||has_bit(flags,MM_ALLOC_MOVABLE))wakeup_kswapd(&mm_zones[0]);
}

/* Short of memory above the min watermark: reclaim, compact, then kill. */
static page*alloc_pages_short(mm_alloc_request_t*request,size_t need){
	page*p;
	size_t free,target;
	struct mm_page_watermarks wm;
	nodemask_t memory;
	uintn_t irq_flags;
	bool can_reclaim;
	irq_flags=spinlock_lock_irqsave(&page_lock);
	p=alloc_pages_locked(request,NULL);
	spinlock_unlock_irqrestore(&page_lock,irq_flags);
	if(likely(p))return p;
	can_reclaim=sched_can_block()&&!task_current()->memalloc;
	if(can_reclaim&&(request->flags&(MM_ALLOC_RECLAIM|MM_ALLOC_OOM))){
		mm_page_watermarks_get(&wm);
		free=mm_page_free_count();
		target=free<wm.high+need?wm.high+need-free:need;
		mm_direct_reclaim_nodes(target,request->flags,&request->allowed,request->preferred_nid);
		mm_lmk_post_reclaim(request->order,request->flags,request->unrestricted);
		irq_flags=spinlock_lock_irqsave(&page_lock);
		p=alloc_pages_locked(request,NULL);
		spinlock_unlock_irqrestore(&page_lock,irq_flags);
		if(p)return p;
	}
	/* The existing compactor cannot preserve node and physical constraints. */
	if(can_reclaim&&request->order>0&&request->max_pfn==UINTN_MAX&&
		has_bit(request->flags,MM_ALLOC_RECLAIM)&&
		!(request->flags&(MM_ALLOC_NORETRY|MM_ALLOC_NOFS|MM_ALLOC_NOIO))){
		numa_memory_mask(&memory);
		if(nodemask_equal(&request->allowed,&memory)){
			// a window of it, from the top down
			p=mm_compact_alloc(request->order,request->flags);
			if(p)return p;
		}
	}
	/* Only memory pressure warrants a victim; fragmentation does not. */
	free=mm_page_free_count();
	mm_page_watermarks_get(&wm);
	if(can_reclaim&&has_bit(request->flags,MM_ALLOC_OOM)&&
		!(request->flags&(MM_ALLOC_NORETRY|MM_ALLOC_NOFS|MM_ALLOC_NOIO))&&
		(free<need||(!has_bit(request->flags,MM_ALLOC_RESERVE)&&free-need<wm.low))){
		if(!oom_handle_allocation(request->order,request->flags))goto no_oom_retry;
		irq_flags=spinlock_lock_irqsave(&page_lock);
		p=alloc_pages_locked(request,NULL);
		spinlock_unlock_irqrestore(&page_lock,irq_flags);
		if(likely(p))return p;
	}
	no_oom_retry:
	/* Non-blocking callers commonly use failure as flow control under a lock. */
	if(unlikely(!(request->flags&(MM_ALLOC_RECLAIM|MM_ALLOC_OOM)))){
		errno=ENOMEM;
		return NULL;
	}
	EPRET(ENOMEM);
}

#ifdef CONFIG_FULL_SELFTEST
uint64_t mm_alloc_hold_last,mm_alloc_hold_longest[2];

static void mm_alloc_hold_note(unsigned order,uint64_t ticks){
	uint64_t frequency=timer_read_freq();
	uint64_t*longest=&mm_alloc_hold_longest[order+1U>=PAGEBLOCK_ORDER];
	mm_alloc_hold_last=frequency?ticks*1000000000U/frequency:0;
	*longest=MAX(*longest,mm_alloc_hold_last);
}
#endif

static page*alloc_pages_request(mm_alloc_request_t*request){
	page*p;
	size_t need;
	nodemask_t wake={};
	uintn_t irq_flags;
	if(unlikely(request->order>=MAX_ORDER||
		request->max_pfn<UL(1)<<request->order))EPRET(EINVAL);
	need=UL(1)<<request->order;
	/* Above low, allocation is the one-lock fast path. */
	irq_flags=spinlock_lock_irqsave(&page_lock);
#ifdef CONFIG_FULL_SELFTEST
	uint64_t held=timer_read_tick();
#endif
	p=alloc_pages_locked(request,&wake);
#ifdef CONFIG_FULL_SELFTEST
	mm_alloc_hold_note(request->order,timer_read_tick()-held);
#endif
	spinlock_unlock_irqrestore(&page_lock,irq_flags);
	/* Movable faults also permit mm->lock to nest outside sched_lock. */
	if(!nodemask_empty(&wake)&&(sched_can_block()||has_bit(request->flags,MM_ALLOC_MOVABLE)))
		for(unsigned nid=0;nid<mm_zone_count;nid++)
			if(nodemask_test(&wake,nid))wakeup_kswapd(&mm_zones[nid]);
	if(likely(p))return p;
	/* Let kswapd work while there is still headroom above min. */
	request->level=MM_WMARK_MIN;
	irq_flags=spinlock_lock_irqsave(&page_lock);
	p=alloc_pages_locked(request,NULL);
	spinlock_unlock_irqrestore(&page_lock,irq_flags);
	if(likely(p))return p;
	/* What is missing may be no more than what the per-CPU caches hold. */
	mm_page_cache_disable();
	p=alloc_pages_short(request,need);
	mm_page_cache_enable();
	return p;
}

static page*alloc_pages_limit_flags(unsigned order,uint32_t flags,uintn_t max_pfn){
	mm_alloc_request_t request;
	page*p;
	if(unlikely(order>=MAX_ORDER||max_pfn<UL(1)<<order))EPRET(EINVAL);
	if(!order&&max_pfn==UINTN_MAX&&(p=page_cache_alloc(flags,NULL)))return p;
	alloc_request_init(&request,order,flags,max_pfn);
	request.unrestricted=max_pfn==UINTN_MAX;
	return alloc_pages_request(&request);
}

page*alloc_pages_node(int nid,unsigned order,uint32_t flags){
	mm_alloc_request_t request;
	if(order>=MAX_ORDER)EPRET(EINVAL);
	if(nid<0||(unsigned)nid>=mm_zone_count)EPRET(EINVAL);
	alloc_request_init(&request,order,flags,UINTN_MAX);
	request.preferred_nid=nid;
	request.unrestricted=false;
	return alloc_pages_request(&request);
}

page*alloc_pages_policy_node(
	int nid,unsigned order,uint32_t flags,const nodemask_t*allowed,bool strict
){
	mm_alloc_request_t request;
	nodemask_t memory;
	page*p;
	if(order>=MAX_ORDER||!allowed)EPRET(EINVAL);
	if(!order&&(p=page_cache_alloc(flags,allowed)))return p;
	alloc_request_init(&request,order,flags,UINTN_MAX);
	numa_memory_mask(&memory);
	nodemask_and(&request.allowed,allowed,&memory);
	if(nodemask_empty(&request.allowed))EPRET(ENOMEM);
	if(nid!=NUMA_NO_NODE)request.preferred_nid=nid;
	request.strict=strict;
	request.unrestricted=false;
	return alloc_pages_request(&request);
}

page*alloc_pages_policy(
	unsigned order,uint32_t flags,const nodemask_t*allowed,bool strict
){
	return alloc_pages_policy_node(NUMA_NO_NODE,order,flags,allowed,strict);
}

page*alloc_pages_flags(unsigned order,uint32_t flags){
	return alloc_pages_limit_flags(order,flags,UINTN_MAX);
}

page*alloc_pages_below(unsigned order,uintn_t max_phys){
	uintn_t max_pfn=max_phys==UINTN_MAX?UINTN_MAX:(max_phys+1U)>>PAGE_SIZE_BITS;
	return alloc_pages_limit_flags(order,MM_ALLOC_DEFAULT,max_pfn);
}

page*alloc_pages(unsigned order){
	return alloc_pages_flags(order,MM_ALLOC_DEFAULT);
}

void page_split(page*p,unsigned order){
	size_t count;
	uint32_t keep;
	uintn_t flags;
	if(unlikely(!p||!order||order>=MAX_ORDER))return;
	count=UL(1)<<order;
	flags=spinlock_lock_irqsave(&page_lock);
	if(WARN_ON((p->flags&(PAGE_FLAG_FREE|PAGE_FLAG_RANGE|PAGE_FLAG_SLAB))||
		!has_bit(p->flags,PAGE_FLAG_HEAD)||p->order!=order)){
		spinlock_unlock_irqrestore(&page_lock,flags);
		return;
	}
	keep=p->flags&PAGE_FLAG_UNCACHED;
	mm_inventory_write_begin();
	spinlock_lock(&refcount_lock);
	for(size_t i=0;i<count;i++){
		p[i].flags=PAGE_FLAG_HEAD|keep;
		__atomic_store_n(&p[i].refcount,1,__ATOMIC_RELEASE);
		p[i].order=0;
	}
	spinlock_unlock(&refcount_lock);
	mm_inventory_write_end();
	spinlock_unlock_irqrestore(&page_lock,flags);
}

void free_pages(page*p,unsigned order){
	bool bad=false;
	size_t before=0,after=0;
	mm_zone*zone;
	uintn_t flags;
	if(unlikely(!p))return;
	if(WARN_ON(order>=MAX_ORDER))return;
	if(unlikely(!mem_map))return;
	if(unlikely(pfn_to_page(page_to_pfn(p))!=p)){
		WARN_ON(true);
		return;
	}
	if(unlikely(!(zone=mm_zone_for_page(p)))){
		WARN_ON(true);
		return;
	}
	/*
	 * Uncharging can free its charge record and re-enter the allocator, so
	 * it happens outside page_lock, for a block found good first. Nothing
	 * charges a page being given back: an unmarked one needs one look.
	 */
	if(__atomic_load_n(&p->charged,__ATOMIC_ACQUIRE)){
		flags=spinlock_lock_irqsave(&page_lock);
		bad=(p->flags&(PAGE_FLAG_FREE|PAGE_FLAG_PCP|PAGE_FLAG_RANGE))||
			!has_bit(p->flags,PAGE_FLAG_HEAD)||p->order!=order;
		spinlock_unlock_irqrestore(&page_lock,flags);
		if(!bad)cgroup_memory_uncharge_page(p);
	}
	if(!bad&&!order&&page_cache_free(p))return;
	flags=spinlock_lock_irqsave(&page_lock);
	if((p->flags&(PAGE_FLAG_FREE|PAGE_FLAG_PCP|PAGE_FLAG_RANGE))||!has_bit(p->flags,PAGE_FLAG_HEAD)||p->order!=order)bad=true;
	else{
		before=free_pages_count;
		if(p->flags&PAGE_FLAG_UNCACHED)cache_inv_data(page_to_virt(p),PAGE_SIZE<<order);
		mm_inventory_write_begin();
		p->flags&=~(PAGE_FLAG_HEAD|PAGE_FLAG_SLAB);
		mm_page_free_block_locked(p,order);
		free_pages_count+=UL(1)<<order;
		after=free_pages_count;
		zone->free_pages+=UL(1)<<order;
		mm_inventory_write_end();
	}
	spinlock_unlock_irqrestore(&page_lock,flags);
	if(!bad)mm_lmk_post_free(before,after);
	if(bad)WARN_ON(true);
}

void mm_page_dump(void){
	char buff[64];
	unsigned order;
	size_t total=0,n;
	int cnt[MAX_ORDER];
	uintn_t flags;
	/*
	 * Snapshot under the lock and log afterwards. Logging allocates, and
	 * an allocation takes page_lock, so logging while holding it
	 * deadlocks the cpu against itself.
	 */
	flags=spinlock_lock_irqsave(&page_lock);
	for(order=0;order<MAX_ORDER;order++){
		cnt[order]=0;
		for(unsigned nid=0;nid<mm_zone_count;nid++)
			cnt[order]+=(int)mm_free_blocks(&mm_zones[nid],order);
	}
	spinlock_unlock_irqrestore(&page_lock,flags);
	for(order=0;order<MAX_ORDER;order++){
		if(cnt[order]<=0)continue;
		n=(size_t)cnt[order]*(UL(1)<<order);
		total+=n;
log_debug(
			"order %2u: %5d blocks, %"FMT_S" pages (%s)",
			order,cnt[order],n,readable_float(buff,n*PAGE_SIZE)
		);
	}
log_debug(
		"%"FMT_S" of %"FMT_S" pages free (%s)",
		total,total_pages_count,readable_float(buff,total*PAGE_SIZE)
	);
}

bool mm_physical_managed(uint64_t address,size_t size){
	if(!size||address%PAGE_SIZE||address>UINT64_MAX-size)return false;
	size=round_up(size,PAGE_SIZE);
	if(address>UINT64_MAX-size)return false;
	for(size_t offset=0;offset<size;offset+=PAGE_SIZE){
		page*target=mm_pfn_to_page((address+offset)>>PAGE_SIZE_BITS);
		if(!target||!(target->properties&PAGE_PROP_MANAGED))return false;
	}
	return true;
}
