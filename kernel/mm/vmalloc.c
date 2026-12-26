/*
 *
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Virtually contiguous memory, populated on demand
 *
 * vmalloc() only reserves a range of the vmalloc window. Not a single page is
 * allocated or mapped until the memory is actually touched: the first access
 * to each page takes a translation fault, and mm_vmalloc_fault() allocates a
 * page and maps it there. A large reservation that is only partly used
 * therefore costs only the pages that were really written.
 *
 * Every reservation is followed by an unmapped guard page, so running off the
 * end of one faults on an address that belongs to no reservation and is
 * reported as a fatal fault rather than silently landing in the next one.
 *
 */

#define TAG "vmalloc"
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<readable.h>
#include<list.h>
#include<platform.h>
#include<kernel/core/log.h>
#include<kernel/core/kernel.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/tlb.h>
#include<kernel/core/spinlock.h>
#include<kernel/core/initdata.h>
#include<kernel/core/irq.h>
#include<kernel/soc/cpu.h>
#include<kernel/task/context.h>
#include<kernel/task/task-api.h>
#include<kernel/task/workqueue.h>
#ifdef CONFIG_MM_SELFTEST
#include<kernel/task/task.h>
#include<kernel/task/sync.h>
#endif
#include<kernel/mm/page.h>
#include<kernel/mm/fault.h>
#include<mmu.h>

typedef struct vm_struct vm_struct;
struct vm_struct{
	list node;
	uintn_t addr;
	// bytes reserved, not counting the guard page
	size_t size;
	// bytes actually backed by a page so far
	size_t populated;
	// mapping owns no buddy pages: it aliases a range starting at physical zero
	bool physical_zero;
	// mapping aliases externally owned pages and must only remove its PTEs
	bool external_physical;
	// its PTEs are gone already, only the range is left to release
	bool unmapped;
	mem_type type;
	memory_map_flags flags;
	// exact duplicate physical-zero aliases share the reservation;
	// once inserted, updated under vmalloc_lock and vmalloc_list_lock
	size_t refs;
	/*
	 * Under vmalloc_list_lock. Frees under way, queued or releasing, never
	 * more than there are holders: one, or refs of a physical-zero alias.
	 * deferred of them wait on vfree_pending for a worker.
	 */
	size_t claimed;
	list pending;
	size_t deferred;
#ifdef CONFIG_MM_SELFTEST
	vmalloc_test_watch*watch;
#endif
};

// reservations, kept sorted by address so a free gap is easy to find
static list*vmalloc_areas=NULL;
static spinlock vmalloc_lock=spinlock_initiator;
/*
 * Also held, irqsave, by whatever changes vmalloc_areas, so that a free which
 * may not wait for vmalloc_lock can still find its reservation. Nothing is
 * taken inside it.
 */
static spinlock vmalloc_list_lock=spinlock_initiator;
// reservations a worker is to release, under vmalloc_list_lock
static list*vfree_pending=NULL;
static size_t vmalloc_bytes=0;
static size_t vmalloc_pages=0;
#ifdef CONFIG_MODULE_SELFTEST
bool vmalloc_test_fail_unmap;
#endif
#ifdef CONFIG_MM_SELFTEST
// leave deferred frees waiting
bool vfree_test_hold;
// a second free of this address is the test's: counted, not warned about
uintn_t vfree_test_twice;
unsigned vfree_test_refused;
static spinlock vfree_test_hook_lock=spinlock_initiator;
static uintn_t vfree_test_pause_va;
static completion*vfree_test_pause_entered;
static completion*vfree_test_pause_resume;
static unsigned vfree_test_pause_active;
#endif

size_t vmalloc_reserved(void){
	return vmalloc_bytes;
}

size_t vmalloc_populated(void){
	return vmalloc_pages*PAGE_SIZE;
}

// find the reservation covering addr, vmalloc_lock or vmalloc_list_lock held
static vm_struct*find_area(uintn_t addr){
	list*l;
	if((l=list_first(vmalloc_areas)))do{
		container_val(a,l,vm_struct,node);
		if(addr<a->addr)continue;
		if(addr>=a->addr+a->size)continue;
		return a;
	}while((l=list_next(l)));
	return NULL;
}

/*
 * Find a hole big enough for size bytes plus a guard page. The list is kept
 * in address order, so the first gap that fits is the lowest one.
 */
static uintn_t find_gap(size_t size){
	list*l;
	uintn_t cur = VIRT_VMALLOC_START, end;
	size_t need;

	if (unlikely(size > VIRT_VMALLOC_SIZE - PAGE_SIZE))
		return 0;
	need = size + PAGE_SIZE;
	if((l=list_first(vmalloc_areas)))do{
		container_val(a,l,vm_struct,node);
		if (a->addr >= cur && a->addr - cur >= need)
			break;
		if (a->addr > VIRT_VMALLOC_END ||
		    a->size > VIRT_VMALLOC_END - a->addr)
			return 0;
		end = a->addr + a->size;
		if (VIRT_VMALLOC_END - end < PAGE_SIZE)
			return 0;
		cur = end + PAGE_SIZE;
	}while((l=list_next(l)));
	if (cur > VIRT_VMALLOC_END)
		return 0;
	if (unlikely(need > VIRT_VMALLOC_END - cur))
		return 0;
	return cur;
}

// keep the list sorted, vmalloc_lock must be held
static void insert_area(vm_struct*n){
	list*l;
	uintn_t flags=spinlock_lock_irqsave(&vmalloc_list_lock);
	if((l=list_first(vmalloc_areas)))do{
		container_val(a,l,vm_struct,node);
		if(a->addr<n->addr)continue;
		list_insert(&a->node,&n->node);
		if(vmalloc_areas==&a->node)vmalloc_areas=&n->node;
		goto done;
	}while((l=list_next(l)));
	list_obj_add(&vmalloc_areas,&n->node);
	done:
	spinlock_unlock_irqrestore(&vmalloc_list_lock,flags);
}

#ifdef CONFIG_MM_SELFTEST
// vmalloc_lock held: bind a newly reserved area to the caller's test watch
static void vmalloc_watch_attach(vm_struct*a){
	task*owner=task_current();
	vmalloc_test_watch*watch=owner?owner->vmalloc_test_watch:NULL;
	if(!watch)return;
	a->watch=watch;
	watch->areas++;
	watch->reserved_bytes+=a->size;
	if(!a->external_physical)watch->populated_pages+=a->populated/PAGE_SIZE;
}
#else
static inline void vmalloc_watch_attach(vm_struct*a){(void)a;}
#endif

void*vmalloc(size_t size){
	vm_struct*a;
	uintn_t addr;
	if(unlikely(size==0))EPRET(EINVAL);
	if (unlikely(size >= VIRT_VMALLOC_SIZE))
		EPRET(ENOMEM);
	size=round_up(size,PAGE_SIZE);
	if(unlikely(size>=VIRT_VMALLOC_SIZE))EPRET(ENOMEM);
	// what waits to be freed goes first, here and before every other reservation
	(void)vfree_flush();
	if(unlikely(!(a=zalloc(sizeof(vm_struct)))))EPRET(ENOMEM);
	spinlock_lock(&vmalloc_lock);
	if(unlikely((addr=find_gap(size))==0)){
		spinlock_unlock(&vmalloc_lock);
		free(a);
		EPRET(ENOMEM);
	}
	a->addr=addr;
	a->size=size;
	a->populated=0;
	insert_area(a);
	vmalloc_bytes+=size;
	vmalloc_watch_attach(a);
	spinlock_unlock(&vmalloc_lock);
	log_verbose("reserved 0x%"FMT_HN" - 0x%"FMT_HN,addr,addr+size);
	return (void*)addr;
}

void*vzalloc(size_t size){
	void*p;
	size_t offset, length;
	/*
	 * Pages come from the buddy allocator on fault and are not zeroed, so
	 * touch the whole range. That also forces it to be populated, which is
	 * the point of asking for zeroed memory in the first place.
	 */
	p = vmalloc(size);
	if (unlikely(!p))
		return NULL;
	length = round_up(size, PAGE_SIZE);
	for (offset = 0; offset < length; offset += PAGE_SIZE) {
		fault_info fi = {
			.addr = (uintn_t)p + offset,
			.kind = FAULT_TRANSLATION,
		};
		if (unlikely(!mm_vmalloc_fault(&fi))) {
			vfree(p);
			EPRET(ENOMEM);
		}
	}
	memset(p, 0, length);
	return p;
}

uintn_t vmalloc_reserve_boot(size_t size){
	vm_struct*a;
	if(unlikely(!size||size%PAGE_SIZE||size>=VIRT_VMALLOC_SIZE||!(a=zalloc(sizeof(*a)))))return 0;
	spinlock_lock(&vmalloc_lock);
	if(likely((a->addr=find_gap(size)))){
		a->size=a->populated=size,a->external_physical=true;
		a->type=MEM_KERNEL,a->flags.num=MEM_FLAG_RW,a->refs=1;
		insert_area(a);
		vmalloc_bytes+=size;
	}
	spinlock_unlock(&vmalloc_lock);
	if(unlikely(!a->addr)){
		free(a);
		return 0;
	}
	return a->addr;
}

/*
 * Give back a range of vmalloc_reserve_boot() whose mapping stopped part way:
 * done bytes are mapped, and of what follows them maybe a beginning. vfree()
 * alone stops at the first hole and keeps the range.
 */
int vmalloc_release_boot(uintn_t va,size_t done){
	vm_struct*a;
	table_desc*d;
	u8 level;
	int r=0;
	spinlock_lock(&vmalloc_lock);
	a=find_area(va);
	if(unlikely(!a||a->addr!=va||!a->external_physical||done>a->size))r=EINVAL;
	else if(done)r=mm_unmap_virt(va,done);
	for(uintn_t at=va+done;!r&&at<va+a->size&&(d=mmu_lookup_map(at,&level))&&d->valid;){
		size_t len=MMU_BLOCK_SIZE(level);
		if(likely(!(r=mm_unmap_virt(at,len))))at+=len;
	}
	if(likely(!r))a->unmapped=true;
	spinlock_unlock(&vmalloc_lock);
	if(likely(!r))vfree((void*)va);
	return r;
}

void*vmap_phys(uintn_t phys,size_t len,mem_type type,memory_map_flags flags){
	vm_struct*a;
	uintn_t addr;
	int r;
	if(unlikely(!len||phys%PAGE_SIZE||len%PAGE_SIZE))EPRET(EINVAL);
	if(unlikely(phys>PHY_ADDR_MAX||len-1>PHY_ADDR_MAX-phys))EPRET(ERANGE);
	if(unlikely(len>=VIRT_VMALLOC_SIZE))EPRET(ENOMEM);
	(void)vfree_flush();
	memory_map request={
		.base=phys,.size=len,.type=type,.flags=flags
	};
	int conflict=mm_phy_mapping_conflict_check(&request);
	if(conflict)EPRET(conflict);
	if(unlikely(!(a=zalloc(sizeof(*a)))))EPRET(ENOMEM);
	spinlock_lock(&vmalloc_lock);
	if(unlikely((addr=find_gap(len))==0)){
		spinlock_unlock(&vmalloc_lock);
		free(a);
		EPRET(ENOMEM);
	}
	if(unlikely((r=mm_map_virt_to_phy(addr,phys,len,type,flags))!=0)){
		/* A mapper may have installed a prefix before running out of tables. */
		(void)mm_unmap_virt(addr,len);
		spinlock_unlock(&vmalloc_lock);
		free(a);
		EPRET(r);
	}
	a->addr=addr,a->size=len,a->populated=len,a->external_physical=true;
	a->type=type,a->flags=flags,a->refs=1;
	insert_area(a);
	vmalloc_bytes+=len;
	vmalloc_watch_attach(a);
	spinlock_unlock(&vmalloc_lock);
	return (void*)addr;
}

void*vmap_pages(page*const*pages,size_t n,memory_map_flags flags){
	vm_struct*a;
	uintn_t addr;
	size_t len,i,run;
	int r=0;
	if(unlikely(!pages||!n))EPRET(EINVAL);
	if(unlikely(n>=VIRT_VMALLOC_SIZE/PAGE_SIZE))EPRET(ENOMEM);
	len=n*PAGE_SIZE;
	(void)vfree_flush();
	if(unlikely(!(a=zalloc(sizeof(*a)))))EPRET(ENOMEM);
	spinlock_lock(&vmalloc_lock);
	if(unlikely((addr=find_gap(len))==0)){
		spinlock_unlock(&vmalloc_lock);
		free(a);
		EPRET(ENOMEM);
	}
	// pages that follow one another in memory go in one call
	for(i=0;i<n&&!r;i+=run){
		uintn_t phys=page_to_phys(pages[i]);
		for(run=1;i+run<n&&page_to_phys(pages[i+run])==phys+run*PAGE_SIZE;run++);
		r=mm_map_virt_to_phy(addr+i*PAGE_SIZE,phys,run*PAGE_SIZE,MEM_KERNEL,flags);
	}
	if(unlikely(r!=0)){
		(void)mm_unmap_virt(addr,len);
		spinlock_unlock(&vmalloc_lock);
		free(a);
		EPRET(r);
	}
	a->addr=addr,a->size=len,a->populated=len,a->external_physical=true;
	a->type=MEM_KERNEL,a->flags=flags,a->refs=1;
	insert_area(a);
	vmalloc_bytes+=len;
	vmalloc_watch_attach(a);
	spinlock_unlock(&vmalloc_lock);
	return (void*)addr;
}

void*vmap_phys_zero(size_t len,mem_type type,memory_map_flags flags){
	vm_struct*a;
	list*l;
	uintn_t addr;
	int r;
	if(unlikely(!len||len%PAGE_SIZE))EPRET(EINVAL);
	if(unlikely((uint64_t)len>(uint64_t)PHY_ADDR_MAX+1))EPRET(ERANGE);
	if(unlikely(len>=VIRT_VMALLOC_SIZE))EPRET(ENOMEM);
	(void)vfree_flush();
	if(unlikely(!(a=zalloc(sizeof(*a)))))EPRET(ENOMEM);
	spinlock_lock(&vmalloc_lock);
	if((l=list_first(vmalloc_areas)))do{
		container_val(found,l,vm_struct,node);
		if(!found->physical_zero)continue;
		if(found->size==len){
			if(found->type!=type||found->flags.num!=flags.num){
				r=EADDRINUSE;
				goto fail_locked;
			}
			uintn_t list_flags=spinlock_lock_irqsave(&vmalloc_list_lock);
			if(unlikely(found->refs==SIZE_MAX)){
				spinlock_unlock_irqrestore(&vmalloc_list_lock,list_flags);
				r=EOVERFLOW;
				goto fail_locked;
			}
			found->refs++;
			spinlock_unlock_irqrestore(&vmalloc_list_lock,list_flags);
			addr=found->addr;
			spinlock_unlock(&vmalloc_lock);
			free(a);
			return (void*)addr;
		}
		if(found->type!=type||found->flags.num!=flags.num){
			r=EADDRINUSE;
			goto fail_locked;
		}
	}while((l=list_next(l)));
	if(unlikely((addr=find_gap(len))==0)){
		r=ENOMEM;
		goto fail_locked;
	}
	if(unlikely((r=mm_map_virt_to_phy(addr,0,len,type,flags))!=0)){
		/* A mapper may have installed a prefix before running out of tables. */
		(void)mm_unmap_virt(addr,len);
		goto fail_locked;
	}
	a->addr=addr,a->size=len,a->populated=len;
	a->physical_zero=true,a->external_physical=true;
	a->type=type,a->flags=flags,a->refs=1;
	insert_area(a);
	vmalloc_bytes+=len;
	vmalloc_watch_attach(a);
	spinlock_unlock(&vmalloc_lock);
	return (void*)addr;
	fail_locked:
	spinlock_unlock(&vmalloc_lock);
	free(a);
	EPRET(r);
}

/* Allocate outside vmalloc_lock, then revalidate before publishing the page. */
bool mm_vmalloc_fault(fault_info*fi){
	int r;
	page*p;
	vm_struct*a;
	uintn_t va;
	u8 level;
	table_desc *d;
	memory_map_flags flags={.num=MEM_FLAG_RW};
	if(unlikely(!fi))return false;
	if(fi->addr<VIRT_VMALLOC_START||fi->addr>=VIRT_VMALLOC_END)return false;
	// only a missing translation is ours to fix
	if(fi->kind!=FAULT_TRANSLATION)return false;
	// user space must never reach the kernel vmalloc window
	if(unlikely(fi->user))return false;
	va=round_down(fi->addr,PAGE_SIZE);
	spinlock_lock(&vmalloc_lock);
	a=find_area(va);
	// a guard page, or an address nobody reserved, stays fatal
	if(!a||a->external_physical){
		spinlock_unlock(&vmalloc_lock);
		return false;
	}
#ifdef CONFIG_MM_SELFTEST
	bool fail_fault=false;
	if(a->watch&&a->watch->fault_alloc_fail){
		a->watch->fault_alloc_fail=false;
		fail_fault=true;
	}
#endif
	spinlock_unlock(&vmalloc_lock);
#ifdef CONFIG_MM_SELFTEST
	if(unlikely(fail_fault))return false;
	bool can_block=sched_can_block();
#endif
	if(unlikely(!(p=alloc_page()))){
		log_error("out of memory populating 0x%"FMT_HN,va);
		return false;
	}
	spinlock_lock(&vmalloc_lock);
	a = find_area(va);
	if (!a || a->external_physical) {
		spinlock_unlock(&vmalloc_lock);
		free_page(p);
		return false;
	}
	d = mmu_lookup_map(va, &level);
	if (d && d->valid) {
		spinlock_unlock(&vmalloc_lock);
		free_page(p);
		return true;
	}
	p->flags|=PAGE_FLAG_VMALLOC;
	/*
	 * Go through mm_map_virt_to_phy rather than mmu_virtual_table: that
	 * global still holds the *physical* address the root table had before
	 * the jump to the virtual kernel, while this picks the live table out
	 * of TTBR1 and converts it properly.
	 */
	r=mm_map_virt_to_phy(va,page_to_phys(p),PAGE_SIZE,MEM_KERNEL,flags);
	if(unlikely(r!=0)){
		spinlock_unlock(&vmalloc_lock);
		log_error("map 0x%"FMT_HN" failed: %s",va,strerror(r));
		free_page(p);
		return false;
	}
	arch_flush_tlb_after_map(va);
	a->populated+=PAGE_SIZE;
	vmalloc_pages++;
#ifdef CONFIG_MM_SELFTEST
	if(a->watch){
		a->watch->populated_pages++;
		if(!can_block)a->watch->fault_alloc_atomic=true;
	}
#endif
	spinlock_unlock(&vmalloc_lock);
	return true;
}

// release every page backing the range, then the range itself
static int unmap_area(vm_struct*a){
	int r,status=0;
	uint8_t lvl;
	uintn_t va;
	page*p;
	table_desc*d;
#ifdef CONFIG_MODULE_SELFTEST
	if(vmalloc_test_fail_unmap){
		vmalloc_test_fail_unmap=false;
		return ENOMEM;
	}
#endif
	if(a->external_physical)return a->unmapped?0:mm_unmap_virt(a->addr,a->size);
	for(va=a->addr;va<a->addr+a->size;va+=PAGE_SIZE){
		if(!(d=mmu_lookup_map(va,&lvl)))continue;
		if(!d->valid||lvl!=MMU_LAST_LEVEL)continue;
		p=phys_to_page(ADDR_FROM_PAGE(d->page));
		if(unlikely((r=mm_unmap_virt(va,PAGE_SIZE))!=0)){
			if(!status)status=r;
			continue;
		}
		arch_flush_tlb_page(va);
		if(likely(p)){
			p->flags&=~PAGE_FLAG_VMALLOC;
			free_page(p);
#ifdef CONFIG_MM_SELFTEST
			if(a->watch)a->watch->released_pages++;
#endif
			if(vmalloc_pages>0)vmalloc_pages--;
		}
	}
	return status;
}

// vmalloc_list_lock held: one holder gives a up, false when none is left to
static bool vfree_claim(vm_struct*a){
	if(a->claimed>=(a->physical_zero?a->refs:1U))return false;
	a->claimed++;
	return true;
}

static void vfree_refuse(uintn_t va){
#ifdef CONFIG_MM_SELFTEST
	if(va==__atomic_load_n(&vfree_test_twice,__ATOMIC_ACQUIRE)){
		__atomic_add_fetch(&vfree_test_refused,1,__ATOMIC_RELAXED);
		return;
	}
#endif
	WARN_WITH(true,"0x%"FMT_HN" freed again while it is being freed: ignored",va);
}

/*
 * Unmap and give back now, where vmalloc_lock may be waited for. claimed: a
 * worker doing what was queued, which holds its claim already.
 */
static int vfree_internal(void*addr,bool claimed){
	vm_struct*a;
	int r;
	uintn_t flags;
	uintn_t va=(uintn_t)addr;
	if(unlikely(!addr))return 0;
	if(WARN_ON(va<VIRT_VMALLOC_START||va>=VIRT_VMALLOC_END))return EINVAL;
	spinlock_lock(&vmalloc_lock);
	if(unlikely(!(a=find_area(va)))){
		spinlock_unlock(&vmalloc_lock);
		WARN_ON(true);
		return ENOENT;
	}
	if(unlikely(a->addr!=va)){
		// only the pointer vmalloc() returned may be freed
		spinlock_unlock(&vmalloc_lock);
		WARN_ON(true);
		return EINVAL;
	}
	flags=spinlock_lock_irqsave(&vmalloc_list_lock);
	if(unlikely(!claimed&&!vfree_claim(a))){
		spinlock_unlock_irqrestore(&vmalloc_list_lock,flags);
		spinlock_unlock(&vmalloc_lock);
		vfree_refuse(va);
		return EBUSY;
	}
	if(a->physical_zero&&a->refs>1){
		a->refs--,a->claimed--;
		spinlock_unlock_irqrestore(&vmalloc_list_lock,flags);
		spinlock_unlock(&vmalloc_lock);
		return 0;
	}
	spinlock_unlock_irqrestore(&vmalloc_list_lock,flags);
	/* Keep the reservation visible until all of its old PTEs are gone. */
	if(unlikely((r=unmap_area(a))!=0)){
		// it stays, and may be freed again
		flags=spinlock_lock_irqsave(&vmalloc_list_lock);
		a->claimed--;
		spinlock_unlock_irqrestore(&vmalloc_list_lock,flags);
		spinlock_unlock(&vmalloc_lock);
		return r;
	}
	flags=spinlock_lock_irqsave(&vmalloc_list_lock);
	list_obj_strip(&vmalloc_areas,&a->node);
	spinlock_unlock_irqrestore(&vmalloc_list_lock,flags);
	if(vmalloc_bytes>=a->size)vmalloc_bytes-=a->size;
#ifdef CONFIG_MM_SELFTEST
	if(a->watch){
		a->watch->releases++;
		a->watch->unreserved_bytes+=a->size;
		if(mm_virt_to_phys(a->addr)==UINTN_MAX)a->watch->unmapped++;
	}
#endif
	spinlock_unlock(&vmalloc_lock);
	log_verbose("released 0x%"FMT_HN" - 0x%"FMT_HN,a->addr,a->addr+a->size);
	free(a);
	return 0;
}

static void vfree_now(void*addr,bool claimed){
	int r=vfree_internal(addr,claimed);
	// a free refused as a second one has been told about
	if(r&&r!=EBUSY)log_error("release 0x%"FMT_HN" failed: %s",(uintn_t)addr,strerror(r));
}

#ifdef CONFIG_MM_SELFTEST
void vfree_test_set_pending_hooks(
	const void*addr,struct completion*entered,struct completion*resume
){
	if(addr&&entered){
		while(__atomic_load_n(&vfree_test_pause_active,__ATOMIC_ACQUIRE))
			task_yield();
		uintn_t flags=spinlock_lock_irqsave(&vfree_test_hook_lock);
		vfree_test_pause_va=(uintn_t)addr;
		vfree_test_pause_entered=entered;
		vfree_test_pause_resume=resume;
		spinlock_unlock_irqrestore(&vfree_test_hook_lock,flags);
		return;
	}
	uintn_t flags=spinlock_lock_irqsave(&vfree_test_hook_lock);
	completion*old_resume=vfree_test_pause_resume;
	vfree_test_pause_va=0;
	vfree_test_pause_entered=NULL;
	vfree_test_pause_resume=NULL;
	spinlock_unlock_irqrestore(&vfree_test_hook_lock,flags);
	if(old_resume)complete_all(old_resume);
	while(__atomic_load_n(&vfree_test_pause_active,__ATOMIC_ACQUIRE))
		task_yield();
}

static void vfree_test_pause_pending(uintn_t va){
	completion*entered=NULL,*resume=NULL;
	uintn_t flags=spinlock_lock_irqsave(&vfree_test_hook_lock);
	if(vfree_test_pause_va&&vfree_test_pause_va==va){
		vfree_test_pause_va=0;
		entered=vfree_test_pause_entered;
		resume=vfree_test_pause_resume;
		__atomic_add_fetch(&vfree_test_pause_active,1,__ATOMIC_RELAXED);
	}
	spinlock_unlock_irqrestore(&vfree_test_hook_lock,flags);
	if(!entered)return;
	complete(entered);
	if(resume)(void)wait_for_completion_uninterruptible(resume);
	__atomic_sub_fetch(&vfree_test_pause_active,1,__ATOMIC_RELEASE);
}
#endif

// release one waiting free and count its pages: false when none waits
static bool vfree_pending_one(size_t*pages){
	uintn_t va=0;
	uintn_t flags=spinlock_lock_irqsave(&vmalloc_list_lock);
	list*l=list_first(vfree_pending);
	if(l){
		container_val(a,l,vm_struct,pending);
		va=a->addr;
		if(!--a->deferred){
			list_obj_strip(&vfree_pending,l);
			if(!a->external_physical)*pages+=a->populated/PAGE_SIZE;
		}
	}
	spinlock_unlock_irqrestore(&vmalloc_list_lock,flags);
	if(!va)return false;
#ifdef CONFIG_MM_SELFTEST
	vfree_test_pause_pending(va);
#endif
	// the claim this carries keeps the reservation until here
	vfree_now((void*)va,true);
	return true;
}

size_t vfree_flush(void){
	size_t pages=0;
	if(!__atomic_load_n(&vfree_pending,__ATOMIC_RELAXED)||!sched_can_block())return 0;
#ifdef CONFIG_MM_SELFTEST
	if(__atomic_load_n(&vfree_test_hold,__ATOMIC_ACQUIRE))return 0;
#endif
	while(vfree_pending_one(&pages));
	return pages;
}

static void vfree_work_fn(work_struct*work){
	(void)work;
	(void)vfree_flush();
}
static DECLARE_WORK(vfree_work,vfree_work_fn);

void vfree_run_deferred(void){
	(void)schedule_work(&vfree_work);
}

/*
 * Where vmalloc_lock may not be waited for, as its holder may be what was
 * interrupted here, or may be waiting for what this CPU holds.
 */
static bool vfree_must_defer(void){
	cpu*c=cpu_get_current();
	if(!c)return false;
	if(c->irq_frame)return true;
	// before the scheduler there is neither another holder nor a worker
	if(!sched_is_enabled())return false;
	return !irq_enabled()||c->spinlock_depth||sched_lock_held();
}

/*
 * The reservation stays, mapped, until a worker releases it, so neither its
 * addresses nor its pages are given out again meanwhile. Nothing is allocated
 * and nothing is written to the memory itself, which may be a device's.
 */
static void vfree_defer(uintn_t va){
	uintn_t flags=spinlock_lock_irqsave(&vmalloc_list_lock);
	vm_struct*a=find_area(va);
	bool found=a&&a->addr==va;
	bool claimed=found&&vfree_claim(a);
	if(claimed&&!a->deferred++){
		a->pending.prev=a->pending.next=NULL;
		list_obj_add(&vfree_pending,&a->pending);
	}
	spinlock_unlock_irqrestore(&vmalloc_list_lock,flags);
	if(WARN_ON(!found))return;
	if(unlikely(!claimed)){
		vfree_refuse(va);
		return;
	}
	// waking the worker takes sched_lock
	if(!sched_unlock_defer(SCHED_UNLOCK_VFREE))vfree_run_deferred();
}

void vfree(void*addr){
	uintn_t va=(uintn_t)addr;
	if(va>=VIRT_VMALLOC_START&&va<VIRT_VMALLOC_END&&vfree_must_defer())vfree_defer(va);
	else vfree_now(addr,false);
}

#ifdef CONFIG_MODULES
// for who needs the result, and may wait: not to be called where vfree() defers
int vfree_checked(void*addr){return vfree_internal(addr,false);}
#endif

// memory short of pages: what waits to be freed is the cheapest to get back
static size_t vfree_shrink_count(void*private){
	list*l;
	size_t pages=0;
	(void)private;
	uintn_t flags=spinlock_lock_irqsave(&vmalloc_list_lock);
	if((l=list_first(vfree_pending)))do{
		container_val(a,l,vm_struct,pending);
		if(!a->external_physical)pages+=a->populated/PAGE_SIZE;
	}while((l=list_next(l)));
	spinlock_unlock_irqrestore(&vmalloc_list_lock,flags);
	return pages;
}

static size_t vfree_shrink_scan(void*private,size_t target){
	(void)private,(void)target;
	return vfree_flush();
}

static mm_shrinker vfree_shrinker={
	.name="vfree-deferred",
	.count=vfree_shrink_count,
	.scan=vfree_shrink_scan,
};

static void vfree_shrinker_init(void){
	int r=mm_shrinker_register(&vfree_shrinker);
	if(r)log_error("cannot register the vfree shrinker: %s",strerror(r));
}
KERNEL_CONSTRUCTOR(vfree_shrinker_init);

void vmalloc_dump(void){
	char b1[32],b2[32];
	list*l;
	size_t n=0;
	struct{
		uintn_t addr;
		size_t size;
		size_t populated;
	}snap[16];
	// snapshot first, logging allocates and would re-enter the allocator
	spinlock_lock(&vmalloc_lock);
	if((l=list_first(vmalloc_areas)))do{
		container_val(a,l,vm_struct,node);
		if(n>=ARRAYLEN(snap))break;
		snap[n].addr=a->addr;
		snap[n].size=a->size;
		snap[n].populated=a->populated;
		n++;
	}while((l=list_next(l)));
	spinlock_unlock(&vmalloc_lock);
for(size_t i=0;i<n;i++)log_debug(
		"0x%"FMT_HN" size %s populated %s",
		snap[i].addr,
		readable_float(b1,snap[i].size),
		readable_float(b2,snap[i].populated)
	);
	log_debug(
		"%s reserved, %s populated",
		readable_float(b1,vmalloc_bytes),
		readable_float(b2,vmalloc_pages*PAGE_SIZE)
	);
}

#ifdef CONFIG_MM_SELFTEST
bool vmalloc_test_query(const void*addr,vmalloc_test_area*out){
	vm_struct*a;
	uintn_t flags;
	uintn_t va=(uintn_t)addr;
	if(out)memzero(out,sizeof(*out));
	if(!addr||va<VIRT_VMALLOC_START||va>=VIRT_VMALLOC_END)return false;
	spinlock_lock(&vmalloc_lock);
	a=find_area(va);
	if(!a||a->addr!=va){
		spinlock_unlock(&vmalloc_lock);
		return false;
	}
	if(out){
		flags=spinlock_lock_irqsave(&vmalloc_list_lock);
		out->claimed=a->claimed>0;
		out->refs=a->refs;
		spinlock_unlock_irqrestore(&vmalloc_list_lock,flags);
		out->present=true;
		out->size=a->size;
		out->populated=a->populated;
	}
	spinlock_unlock(&vmalloc_lock);
	return true;
}

void vmalloc_test_watch_begin(vmalloc_test_watch*watch){
	task*owner=task_current();
	if(watch)memzero(watch,sizeof(*watch));
	if(owner)owner->vmalloc_test_watch=watch;
}

bool vmalloc_test_watch_area(const void*addr,vmalloc_test_watch*watch){
	vm_struct*a;
	uintn_t va=(uintn_t)addr;
	if(!addr||va<VIRT_VMALLOC_START||va>=VIRT_VMALLOC_END)return false;
	spinlock_lock(&vmalloc_lock);
	a=find_area(va);
	if(!a||a->addr!=va){
		spinlock_unlock(&vmalloc_lock);
		return false;
	}
	if(a->watch!=watch){
		a->watch=watch;
		if(watch){
			watch->areas++;
			watch->reserved_bytes+=a->size;
			if(!a->external_physical)watch->populated_pages+=a->populated/PAGE_SIZE;
		}
	}
	spinlock_unlock(&vmalloc_lock);
	return true;
}

void vmalloc_test_watch_read(const vmalloc_test_watch*watch,vmalloc_test_watch*out){
	if(!out)return;
	if(!watch){
		memzero(out,sizeof(*out));
		return;
	}
	spinlock_lock(&vmalloc_lock);
	*out=*watch;
	spinlock_unlock(&vmalloc_lock);
}

void vmalloc_test_watch_end(vmalloc_test_watch*watch){
	list*l;
	task*owner=task_current();
	if(owner&&owner->vmalloc_test_watch==watch)
		owner->vmalloc_test_watch=NULL;
	if(!watch)return;
	spinlock_lock(&vmalloc_lock);
	if((l=list_first(vmalloc_areas)))do{
		container_val(a,l,vm_struct,node);
		if(a->watch==watch)a->watch=NULL;
	}while((l=list_next(l)));
	spinlock_unlock(&vmalloc_lock);
}
#endif
