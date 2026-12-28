/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * fmreclaim: the small holes a kexec handover leaves in RAM.
 *
 * The old system marks every page it cannot prove free (kernel/mm/unusable.c).
 * Most of those lie in thousands of holes of a few pages: a boot library of
 * the next OS has no room for a map of them. The old system is gone, so a
 * page is still someone's only if
 *
 *  - a device writes it, or an IOMMU reads its tables there: every IOMMU must
 *    have its driver here and cut off what no driver here attached, which is
 *    why this waits for the last probes;
 *  - it was lent away and is not in our stage 2: a read aborts, recoverably
 *    (ESR 0x96000010), and a write does if we may only read it. One we may
 *    read and write but not run is lent as well (fetch-probe.S asks). One
 *    shared with every permission left to us looks like ours;
 *  - another owner shares it so: nothing we try tells, so the old system lists it
 *    (FMR_SHARED_PROP). Without the list nothing is tried.
 *
 * What passes gets a pattern, and fmr_verify() finds what changed later.
 *
 * fmreclaim=1 does this and keeps every page out of use, to measure whether
 * the holes can be taken back. Any abort but the expected one ends the run.
 * On /kernel/mm/reclaim, Measure tries again where an IOMMU was not ready to
 * let go, Verify checks the pattern again, and State says what they found.
 *
 * With fmreclaim=2, Take gives the holes back, after it checked all of this
 * once more, and that no master of the old system runs without an IOMMU
 * (previous-masters.h). Taken lists what it gave.
 */
#define TAG "fmreclaim"
#include<defines.h>
#include<errno.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<platform.h>
#include<irqflags.h>
#include<mmu.h>
#include<libfdt.h>
#include<kernel/core/fdt.h>
#include<kernel/core/boot.h>
#include<kernel/core/log.h>
#include<kernel/core/kernel.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/driver.h>
#include<kernel/core/initdata.h>
#include<kernel/core/irq.h>
#include<kernel/core/sections.h>
#include<kernel/ipc/ipcbus.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/page.h>
#include<kernel/mm/fault.h>
#include<kernel/mm/cache.h>
#include<kernel/mm/tlb.h>
#include<kernel/mm/unusable.h>
#include<kernel/soc/iommu.h>
#include<kernel/task/sync.h>
#include<kernel/task/workqueue.h>
#include<kernel/time/timer.h>
#include<probe-access.h>
#include"fmreclaim-internal.h"
#include"previous-masters.h"

#define FMR_SEED UINT64_C(0x9e3779b97f4a7c15)
#define FMR_WINDOW ((size_t)FMR_HOLE_PAGES*PAGE_SIZE)
#define ESR_EC(_esr) (((_esr)>>26)&0x3fU)
#define ESR_EC_DATA_ABORT_SAME_EL 0x25U
#define ESR_EC_FETCH_ABORT_LOWER_EL 0x20U
#define ESR_EC_FETCH_ABORT_SAME_EL 0x21U
#define ESR_EC_BREAKPOINT_LOWER_EL 0x30U
#define ESR_EC_BREAKPOINT_SAME_EL 0x31U
#define ESR_EC_BRK64 0x3cU
#define ARM64_BRK 0xd4200000U
#define FETCH_AT 0x7f8U
#define ESR_FNV (UINT64_C(1)<<10)
#define ESR_DFSC(_esr) ((_esr)&0x3fU)
#define ESR_DFSC_EXTERNAL_ABORT 0x10U
/* for a driver that enters its memory in the physical map just then */
#define TAKE_WAIT_MS 1000U

static const char*const state_name[FMR_STATES]={
	"held","shared","device","lent","read_only","no_execute","written","untried","taken",
};

static uint32_t fmreclaim_on;

REGISTER_CMDLINE(fmreclaim){
	.key="fmreclaim=",.type=cmd_cb_unsigned,
	.target.uint32=&fmreclaim_on,.val_len=sizeof(fmreclaim_on),
	.min.uint32=0,.max.uint32=2,
};

static fmr_run*current_run;
static previous_region device_regions[PREVIOUS_REGIONS_MAX];
static mutex run_lock=mutex_initiator("fmreclaim");

static int hardware_map(void*window,uint64_t phys,size_t len,bool device){
	memory_map_flags flags={.num=MEM_FLAG_RW|(device?0:MEM_FLAG_UNCACHED)};
	return mm_map_marked((uintn_t)window,(uintn_t)phys,len,device?MEM_MMIO:MEM_RESERVED,flags);
}

static void hardware_unmap(void*window,size_t len){
	(void)mm_unmap_virt((uintn_t)window,len);
	arch_flush_tlb_all();
}

static bool hardware_expected_abort(const volatile uint64_t*addr){
	uint64_t esr=arm64_probe_last_esr;
	return ESR_EC(esr)==ESR_EC_DATA_ABORT_SAME_EL&&ESR_DFSC(esr)==ESR_DFSC_EXTERNAL_ABORT&&
		((esr&ESR_FNV)||arm64_probe_last_far==(uint64_t)(uintptr_t)addr);
}

fetch_result fetch_probe_result(const fetch_probe*probe,uint64_t address,bool el0){
	unsigned class=(unsigned)ESR_EC(probe->esr);
	if(probe->stage!=FETCH_STAGE_FETCH)return FETCH_UNKNOWN;
	if(class==(el0?ESR_EC_FETCH_ABORT_LOWER_EL:ESR_EC_FETCH_ABORT_SAME_EL))return FETCH_REFUSED;
	/* EL2 took each abort and went on with the next instruction, up to the BRK of the page behind */
	if(class==ESR_EC_BRK64&&probe->elr==(address|(PAGE_SIZE-1))+1)return FETCH_REFUSED;
	if(class!=(el0?ESR_EC_BREAKPOINT_LOWER_EL:ESR_EC_BREAKPOINT_SAME_EL))return FETCH_UNKNOWN;
	if(probe->elr==address)return FETCH_RUNS;
	/* EL2 took the abort, and resumed at the start of the page */
	return probe->elr==(address&~(uint64_t)(PAGE_SIZE-1))?FETCH_REFUSED:FETCH_UNKNOWN;
}

/* A page of ours, all BRK should a breakpoint not stop what it is set on. No hole reaches the window's last page. */
static page*fetch_own;
#define FETCH_OWN (FMR_WINDOW-PAGE_SIZE)

/*
 * One fetch from the middle of the page, for EL1 or EL0; without execute
 * permission of ours it has to abort. Whether breakpoints work is each CPU's
 * own matter, and without them the page would run: so our own page is tried
 * first, every time, on the same CPU with nothing in between.
 */
static fetch_result fetch_page(void*window,uint64_t phys,bool el0,bool marked,bool executable){
	memory_map_flags flags={.num=executable?MEM_FLAG_ROX:MEM_FLAG_RO},own_flags={.num=MEM_FLAG_ROX};
	mem_type type=el0?MEM_USER_CODE:MEM_KERNEL;
	uintn_t address=(uintn_t)window+FETCH_AT,own=address+FETCH_OWN,irqs;
	fetch_probe probe={0};
	fetch_result result;
	if(mm_map_virt_to_phy((uintn_t)window+FETCH_OWN,page_to_phys(fetch_own),PAGE_SIZE,type,own_flags))return FETCH_UNKNOWN;
	if(marked?mm_map_marked((uintn_t)window,(uintn_t)phys,PAGE_SIZE,type,flags):
		mm_map_virt_to_phy((uintn_t)window,(uintn_t)phys,PAGE_SIZE,type,flags)){
		hardware_unmap((uint8_t*)window+FETCH_OWN,PAGE_SIZE);
		return FETCH_UNKNOWN;
	}
	irqs=arch_local_irq_save();
	arm64_fetch_probe(own,el0,&probe);
	if(fetch_probe_result(&probe,own,el0)!=FETCH_RUNS)result=FETCH_UNKNOWN;
	else{
		probe=(fetch_probe){0};
		arm64_fetch_probe(address,el0,&probe);
		result=fetch_probe_result(&probe,address,el0);
	}
	arch_local_irq_restore(irqs);
	(void)mm_unmap_virt((uintn_t)window+FETCH_OWN,PAGE_SIZE);
	hardware_unmap(window,PAGE_SIZE);
	if(result!=FETCH_RUNS)log_debug("fetch by EL%d from 0x%"FMT_H64": syndrome 0x%"FMT_H64", at +0x%"FMT_H64", vector %d, stage %d",
		el0?0:1,phys,probe.esr,probe.elr-(uint64_t)(uintn_t)window,(int)probe.vector,(int)probe.stage);
	return result;
}

static fetch_result hardware_fetch(void*window,uint64_t phys){
	fetch_result result=fetch_page(window,phys,false,true,true);
	return result==FETCH_RUNS?fetch_page(window,phys,true,true,true):result;
}

/* That the page of ours stops, and that it is refused once it may not run. */
static const char*hardware_fetch_ready(void*window){
	if(!fetch_own){
		uint32_t*code;
		if(!(fetch_own=alloc_page()))return "no page to test fetches with";
		code=page_to_virt(fetch_own);
		for(size_t i=0;i<PAGE_SIZE/sizeof(*code);i++)code[i]=ARM64_BRK;
		cache_inv_ins(code,PAGE_SIZE);
	}
	for(unsigned el0=0;el0<2;el0++){
		if(fetch_page(window,page_to_phys(fetch_own),el0,false,true)!=FETCH_RUNS)return "a breakpoint does not stop a fetch here";
		if(fetch_page(window,page_to_phys(fetch_own),el0,false,false)!=FETCH_REFUSED)
			return "a fetch that may not run is not refused here";
	}
	return NULL;
}

#ifdef CONFIG_FULL_SELFTEST
bool fmr_test_unmapped;
#endif

/* Whether the kernel's tables lead from the page's linear address to it. */
static bool linear_mapped(uintn_t phys){
	uintn_t virt=mm_phys_to_virt(phys),size;
	uint8_t level;
	table_desc*desc=mmu_lookup_map(virt,&level);
#ifdef CONFIG_FULL_SELFTEST
	if(fmr_test_unmapped)return false;
#endif
	if(!desc||level>3U)return false;
	size=(uintn_t)PAGE_SIZE<<(9U*(3U-level));
	return (ADDR_FROM_PAGE(desc->page)&~(size-1U))+(virt&(size-1U))==phys;
}

#ifdef CONFIG_FULL_SELFTEST
void(*fmr_test_in_take)(void);
#endif

/* EBUSY when the hole is no longer whole within RAM: a device or a reservation came after it was tried. */
static int take_pages(uint64_t phys,size_t len){
	uint64_t until=timer_read_milliseconds()+TAKE_WAIT_MS;
	memory_map part;
	uintn_t irqs;
	int r;
	if((r=mm_unusable_prepare()))return r;
	/*
	 * No other entry comes to the map over the hole, nor is mapped there,
	 * until this is through: who has one waits, so nothing may stop this CPU.
	 */
	for(;;){
		irqs=irq_save();
		if((r=mm_phy_take_begin(&part,(uintn_t)phys,len))!=EAGAIN)break;
		irq_restore(irqs);
		if(timer_read_milliseconds()>=until)return r;
		cpu_relax();
	}
	if(r){
		irq_restore(irqs);
		return r;
	}
	/* the bank's entry covers its holes: only the mapping and the allocator lack them, and nothing marked is mapped */
	if(!(r=mm_unusable_release((uintn_t)phys,len))){
		mm_mmu_update(&part);
		for(size_t off=0;!r&&off<len;off+=PAGE_SIZE)if(!linear_mapped((uintn_t)phys+off))r=EFAULT;
#ifdef CONFIG_FULL_SELFTEST
		if(fmr_test_in_take)fmr_test_in_take();
#endif
		if(r){
			part.flags.bits.nomap=true;
			mm_mmu_update(&part);
			mm_unusable_restore((uintn_t)phys,len);
		}
	}
	mm_phy_take_end(!r);
	irq_restore(irqs);
	return r;
}

/* The hole must coalesce with the free pages beside it, cached ones too. */
static int hardware_take(uint64_t phys,size_t len){
	mm_page_cache_disable();
	int r=take_pages(phys,len);
	mm_page_cache_enable();
	return r;
}

static const fmr_ops hardware={
	.take=hardware_take,
	.map=hardware_map,
	.unmap=hardware_unmap,
	.read=arm64_probe_read64,
	.write=arm64_probe_write64,
	.expected_abort=hardware_expected_abort,
	.fetch_ready=hardware_fetch_ready,
	.fetch=hardware_fetch,
	.clean_invalidate=cache_wb_inv_data,
};

static uint32_t be32(const uint8_t*p){
	return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];
}

static uint64_t be64(const uint8_t*p){
	return (uint64_t)be32(p)<<32|be32(p+4);
}

int fmr_shared_check(const void*prop,int len,uint32_t*count){
	const uint8_t*p=prop;
	uint32_t n;
	if(!p)return ENOENT;
	if(len<(int)FMR_SHARED_HEADER)return EBADMSG;
	if(be32(p)!=FMR_SHARED_VERSION)return ENOENT;
	if(!previous_list_whole(p,(size_t)len))return EBADMSG;
	n=be32(p+4),p+=FMR_SHARED_HEADER;
	if(n>FMR_SHARED_MAX||(uint32_t)len<FMR_SHARED_HEADER+n*16U)return EBADMSG;
	for(uint32_t i=0;i<n;i++){
		uint64_t base=be64(p+i*16U),len=be64(p+8U+i*16U);
		if(len>UINT64_MAX-base)return EBADMSG;
		/* whoever makes the list names each buffer once: two that meet say it is not what it seems */
		for(uint32_t k=0;k<i;k++){
			uint64_t other=be64(p+k*16U),size=be64(p+8U+k*16U);
			if(base-other<(size?:1U)||other-base<(len?:1U))return EBADMSG;
		}
	}
	*count=n;
	return 0;
}

bool fmr_shared_hit(const void*prop,uint32_t count,uint64_t base,uint64_t len){
	const uint8_t*p=(const uint8_t*)prop+FMR_SHARED_HEADER;
	for(uint32_t i=0;i<count;i++,p+=16){
		uint64_t at=be64(p),size=be64(p+8);
		if(at<base+len&&base<at+(size?:1U))return true;
	}
	return false;
}

uint64_t fmr_pattern(uint64_t phys){
	return phys*FMR_SEED^UINT64_C(0x3c3c3c3cc3c3c3c3);
}

/* A hole lies between two usable runs of one bank, in RAM the page allocator describes. */
size_t fmr_find(fdt tree,fmr_hole*holes,size_t cap){
	uint64_t bank,size;
	size_t count=0,run;
	for(int i=0;fdt_get_memory(tree,i,&bank,&size);i++){
		uintn_t at=(uintn_t)bank,end=(uintn_t)(bank+size),last=0;
		for(;(run=mm_usable_next(&at,end));at+=run,last=at){
			memory_map item;
			size_t len=at-last;
			if(!last||!len||len>=FMR_WINDOW||!mm_unusable_same_range(last,at))continue;
			if(!mm_lookup_phy_map_item(&item,last)||
				(item.type!=MEM_HEAP&&item.type!=MEM_AVAILABLE)||
				item.base+item.size<at)continue;
			if(holes&&count<cap)holes[count]=(fmr_hole){
				.base=last,.pages=(uint16_t)(len/PAGE_SIZE),.state=FMR_UNTRIED,
			};
			count++;
		}
	}
	return count;
}

/* Reads the first word of every page, and writes it back if asked. False ends the run. */
static bool access_hole(fmr_run*run,const fmr_hole*hole,bool write,fmr_state*state){
	const fmr_ops*ops=run->ops;
	size_t len=(size_t)hole->pages*PAGE_SIZE;
	if(ops->map(run->window,hole->base,len,true)){
		run->stopped="a hole could not be mapped";
		return false;
	}
	for(size_t off=0;off<len&&*state==FMR_HELD;off+=PAGE_SIZE){
		volatile uint64_t*word=(volatile uint64_t*)((uint8_t*)run->window+off);
		uint64_t value=0;
		if(ops->read(word,&value))*state=FMR_LENT;
		else if(write&&ops->write(word,value))*state=FMR_READ_ONLY;
		if(*state!=FMR_HELD&&!ops->expected_abort(word)){
			run->stopped="an access failed in a way a lent page does not";
			break;
		}
	}
	ops->unmap(run->window,len);
	return !run->stopped;
}

/*
 * A page lent with read and write left to us (the tables of a secure IOMMU
 * are) passes every access, and is still read by whoever has it: only that
 * it cannot be run tells. So nothing is written before that was asked of
 * every page of the hole. False ends the run.
 */
static bool try_hole(fmr_run*run,fmr_hole*hole){
	fmr_state state=FMR_HELD;
	if(!access_hole(run,hole,false,&state))return false;
	for(unsigned page=0;page<hole->pages&&state==FMR_HELD;page++)
		switch(run->ops->fetch(run->window,hole->base+(uint64_t)page*PAGE_SIZE)){
			case FETCH_RUNS:break;
			case FETCH_REFUSED:state=FMR_NO_EXECUTE;break;
			default:
				run->stopped="it cannot be told whether a page may be run";
				return false;
		}
	if(state==FMR_HELD&&!access_hole(run,hole,true,&state))return false;
	hole->state=state;
	return true;
}

static bool fill_hole(fmr_run*run,const fmr_hole*hole){
	const fmr_ops*ops=run->ops;
	size_t len=(size_t)hole->pages*PAGE_SIZE;
	uint64_t*words=run->window;
	if(ops->map(run->window,hole->base,len,false)){
		run->stopped="a hole could not be mapped";
		return false;
	}
	/* what the old system left dirty in a cache must not land on the pattern later */
	ops->clean_invalidate(words,len);
	for(size_t i=0;i<len/sizeof(*words);i++)
		*(volatile uint64_t*)&words[i]=fmr_pattern(hole->base+i*sizeof(*words));
	mem_barrier();
	ops->unmap(run->window,len);
	return true;
}

static bool region_hit(const fmr_run*run,const fmr_hole*hole){
	uint64_t end=hole->base+(uint64_t)hole->pages*PAGE_SIZE;
	for(size_t i=0;i<run->region_count;i++){
		const previous_region*region=&run->regions[i];
		if(region->base<end&&hole->base<region->base+region->size)return true;
	}
	return false;
}

void fmr_try(fmr_run*run,const void*shared,uint32_t shared_count){
	if((run->stopped=run->ops->fetch_ready(run->window)))return;
	for(size_t i=0;i<run->count;i++){
		fmr_hole*hole=&run->holes[i];
		if(region_hit(run,hole)){
			hole->state=FMR_DEVICE;
			continue;
		}
		if(fmr_shared_hit(shared,shared_count,hole->base,(uint64_t)hole->pages*PAGE_SIZE)){
			hole->state=FMR_SHARED;
			continue;
		}
		if(!try_hole(run,hole))return;
		if(hole->state==FMR_HELD&&!fill_hole(run,hole)){
			hole->state=FMR_UNTRIED;
			return;
		}
	}
}

/* Checks a held hole's pattern, and zeroes it if it is whole and the caller asks. Gives the pages found changed. */
static size_t check_hole(fmr_run*run,fmr_hole*hole,bool zero){
	const fmr_ops*ops=run->ops;
	size_t len=(size_t)hole->pages*PAGE_SIZE,found=0;
	volatile uint64_t*words=run->window;
	if(ops->map(run->window,hole->base,len,false)){
		hole->state=FMR_UNTRIED;
		return 0;
	}
	for(size_t w=0;w<len/sizeof(*words);w++){
		uint64_t phys=hole->base+w*sizeof(*words),value=words[w];
		if(value==(run->cleared?0:fmr_pattern(phys)))continue;
		if(run->changed<FMR_CHANGES)run->changes[run->changed]=(fmr_change){
			.phys=phys,.value=value,.seconds=timer_read_milliseconds()/1000U,
		};
		run->changed++;
		found++;
		/* one word a page is enough */
		w|=PAGE_SIZE/sizeof(*words)-1U;
	}
	if(zero&&!found){
		for(size_t w=0;w<len/sizeof(*words);w++)words[w]=0;
		mem_barrier();
	}
	ops->unmap(run->window,len);
	if(found)hole->state=FMR_WRITTEN;
	return found;
}

size_t fmr_verify(fmr_run*run){
	size_t found=0;
	for(size_t i=0;i<run->count;i++)
		if(run->holes[i].state==FMR_HELD)found+=check_hole(run,&run->holes[i],false);
	return found;
}

size_t fmr_take(fmr_run*run){
	size_t taken=0,held=0,checked=0,cleared=0;
	run->failed=NULL;
	if(run->stopped)return 0;
	/* every hole first, and all of them or none: one that cannot be checked is missing evidence */
	for(size_t i=0;i<run->count;i++)held+=run->holes[i].state==FMR_HELD;
	(void)fmr_verify(run);
	for(size_t i=0;i<run->count;i++)checked+=run->holes[i].state==FMR_HELD;
	if(!run->changed&&checked!=held)run->stopped="a hole could not be checked again";
	/* then each again as it is cleared, still before the first is given out */
	for(;!run->changed&&!run->stopped&&cleared<run->count;cleared++){
		fmr_hole*hole=&run->holes[cleared];
		if(hole->state!=FMR_HELD||check_hole(run,hole,true))continue;
		if(hole->state!=FMR_HELD)run->stopped="a hole could not be checked again";
	}
	if(run->changed&&!run->stopped)run->stopped="someone wrote to a hole";
	/* some cleared, some not: nothing is given, and those have no pattern left to check */
	if(run->stopped&&!run->cleared)for(size_t i=0;i<cleared;i++)
		if(run->holes[i].state==FMR_HELD)run->holes[i].state=FMR_UNTRIED;
	if(!run->stopped)run->cleared=true;
	/* one that fails ends this call only: the next checks and takes what is still held, this one too if it may */
	for(size_t i=0;!run->stopped&&!run->failed&&i<run->count;i++){
		fmr_hole*hole=&run->holes[i];
		int r;
		if(hole->state!=FMR_HELD)continue;
		if((r=run->ops->take(hole->base,(size_t)hole->pages*PAGE_SIZE))){
			if(r==EBUSY)hole->state=FMR_DEVICE;
			run->failed=r==EBUSY?"a hole became part of something else":"a hole could not be taken back yet";
			break;
		}
		hole->state=FMR_TAKEN;
		taken+=hole->pages;
	}
	return taken;
}

/*
 * The first enabled IOMMU that does not serve here, or NULL: until each does,
 * a stream may still pass. A driver that failed or deferred is none.
 */
const char*fmr_unclaimed_iommu(fdt tree){
	int depth=0;
	for(int node=fdt_next_node(tree,-1,&depth);node>=0;node=fdt_next_node(tree,node,&depth)){
		if(!fdt_getprop(tree,node,"#iommu-cells",NULL)||!fdt_is_enabled(tree,node))continue;
		if(!iommu_provider_ready(device_find_by_node(tree,node)))return fdt_get_name(tree,node,NULL);
	}
	return NULL;
}

static void count_pages(const fmr_run*run,size_t holes[FMR_STATES],size_t pages[FMR_STATES]){
	memset(holes,0,FMR_STATES*sizeof(*holes));
	memset(pages,0,FMR_STATES*sizeof(*pages));
	for(size_t i=0;i<run->count;i++){
		holes[run->holes[i].state]++;
		pages[run->holes[i].state]+=run->holes[i].pages;
	}
}

static int write_states(ipcbus_writer*w,const fmr_run*run){
	size_t holes[FMR_STATES],pages[FMR_STATES];
	int r=0;
	count_pages(run,holes,pages);
	for(unsigned i=0;!r&&i<FMR_STATES;i++){
		if((r=ipcbus_write_key(w,state_name[i])))break;
		if((r=ipcbus_write_map_begin(w)))break;
		if((r=ipcbus_write_key(w,"holes")))break;
		if((r=ipcbus_write_int(w,(int64_t)holes[i])))break;
		if((r=ipcbus_write_key(w,"pages")))break;
		if((r=ipcbus_write_int(w,(int64_t)pages[i])))break;
		r=ipcbus_write_map_end(w);
	}
	return r;
}

static int write_changes(ipcbus_writer*w,const fmr_run*run){
	int r=ipcbus_write_array_begin(w);
	for(size_t i=0;!r&&i<MIN(run->changed,(size_t)FMR_CHANGES);i++){
		char value[19];
		snprintf(value,sizeof(value),"0x%016llx",(unsigned long long)run->changes[i].value);
		if((r=ipcbus_write_map_begin(w)))break;
		if((r=ipcbus_write_key(w,"address")))break;
		if((r=ipcbus_write_int(w,(int64_t)run->changes[i].phys)))break;
		if((r=ipcbus_write_key(w,"value")))break;
		if((r=ipcbus_write_string(w,value)))break;
		if((r=ipcbus_write_key(w,"seconds")))break;
		if((r=ipcbus_write_int(w,(int64_t)run->changes[i].seconds)))break;
		r=ipcbus_write_map_end(w);
	}
	return r?:ipcbus_write_array_end(w);
}

/*
 * The devices behind an IOMMU that none here attached: iommu_drop_previous()
 * cut their streams. A PCI host names the streams of the devices on its bus,
 * which attach themselves once it has started.
 */
static int write_cut(ipcbus_writer*w,fdt tree){
	int depth=0,r=ipcbus_write_array_begin(w);
	for(int node=fdt_next_node(tree,-1,&depth);!r&&node>=0;node=fdt_next_node(tree,node,&depth)){
		bool own=fdt_getprop(tree,node,"iommus",NULL)!=NULL;
		device*dev;
		if((!own&&!fdt_getprop(tree,node,"iommu-map",NULL))||!fdt_is_enabled(tree,node))continue;
		dev=device_find_by_node(tree,node);
		if(!dev||(own?!iommu_device_is_attached(dev):dev->status!=DEVICE_STARTED))
			r=ipcbus_write_string(w,fdt_get_name(tree,node,NULL));
	}
	return r?:ipcbus_write_array_end(w);
}

static int write_unclear(ipcbus_writer*w,fdt tree){
	int depth=0,r=ipcbus_write_array_begin(w);
	for(int node=fdt_next_node(tree,-1,&depth);!r&&node>=0;node=fdt_next_node(tree,node,&depth))
		if(previous_firmware_unclear(tree,node))r=ipcbus_write_string(w,fdt_get_name(tree,node,NULL));
	return r?:ipcbus_write_array_end(w);
}

/* What was given out, to compare the address of a later fault with. */
static int write_taken(ipcbus_writer*w,const fmr_run*run){
	size_t left=FMR_TAKEN_SHOWN;
	int r=ipcbus_write_array_begin(w);
	for(size_t i=0;!r&&left&&i<run->count;i++){
		const fmr_hole*hole=&run->holes[i];
		if(hole->state!=FMR_TAKEN)continue;
		if((r=ipcbus_write_array_begin(w)))break;
		if((r=ipcbus_write_int(w,(int64_t)hole->base)))break;
		if((r=ipcbus_write_int(w,(int64_t)hole->pages)))break;
		r=ipcbus_write_array_end(w);
		left--;
	}
	return r?:ipcbus_write_array_end(w);
}

static int read_state(ipcbus_writer*w,const ipcbus_kread*read,void*private){
	fmr_run*run=private;
	int r;
	(void)read;
	/* a check of every hole takes longer than a reader waits */
	if((r=mutex_trylock(&run_lock))!=0)return r;
	if((r=ipcbus_write_map_begin(w)))goto out;
	if((r=ipcbus_write_key(w,"stopped")))goto out;
	if((r=ipcbus_write_string(w,run->stopped?:run->failed?:"")))goto out;
	if((r=ipcbus_write_key(w,"syndrome")))goto out;
	if((r=ipcbus_write_int(w,(int64_t)run->abort_esr)))goto out;
	if((r=write_states(w,run)))goto out;
	if((r=ipcbus_write_key(w,"changed")))goto out;
	if((r=ipcbus_write_int(w,(int64_t)run->changed)))goto out;
	if((r=ipcbus_write_key(w,"changes")))goto out;
	if((r=write_changes(w,run)))goto out;
	if(run->tried){
		if((r=ipcbus_write_key(w,"cut")))goto out;
		if((r=write_cut(w,fdt_address)))goto out;
		if((r=ipcbus_write_key(w,"unclear")))goto out;
		if((r=write_unclear(w,fdt_address)))goto out;
	}
	r=ipcbus_write_map_end(w);
out:
	mutex_unlock(&run_lock);
	return r;
}

static void report(const fmr_run*run){
	size_t holes[FMR_STATES],pages[FMR_STATES];
	count_pages(run,holes,pages);
	if(run->stopped)log_warn("holes stay out of use: %s (syndrome 0x%llx)",run->stopped,
		(unsigned long long)run->abort_esr);
	log_info("%"FMT_S" small holes: %"FMT_S" pages accessible, %"FMT_S" shared, %"FMT_S" a device's, %"FMT_S" lent, %"FMT_S" read-only, %"FMT_S" not to be run, %"FMT_S" not tried",
		run->count,pages[FMR_HELD],pages[FMR_SHARED],pages[FMR_DEVICE],pages[FMR_LENT],pages[FMR_READ_ONLY],
		pages[FMR_NO_EXECUTE],pages[FMR_UNTRIED]);
}

/* Why a device or an IOMMU may still use the old system's memory, or NULL. */
static const char*still_served(void){
	const char*iommu;
	/* a driver that deferred attaches in the pass this waits for */
	device_schedule_deferred_probe();
	device_flush_deferred_probe();
	if((iommu=fmr_unclaimed_iommu(fdt_address))){
		log_warn("%s is not driven here",iommu);
		return "an IOMMU is not driven here";
	}
	return iommu_drop_previous()?"an IOMMU still serves the old system":NULL;
}

static const char*read_shared(const void**shared,uint32_t*count){
	int len=0,chosen=fdt_path_offset(fdt_address,"/chosen"),r;
	*shared=chosen<0?NULL:fdt_getprop(fdt_address,chosen,FMR_SHARED_PROP,&len);
	if(!(r=fmr_shared_check(*shared,len,count)))return NULL;
	return r==ENOENT?"the old system gave no list of shared memory":"the list of shared memory is damaged";
}

/* The list must still say what it said when the holes were tried. */
static const char*shared_again(const fmr_run*run){
	const void*shared;
	uint32_t count=0;
	const char*why=read_shared(&shared,&count);
	for(size_t i=0;!why&&i<run->count;i++){
		const fmr_hole*hole=&run->holes[i];
		if((hole->state==FMR_SHARED)!=fmr_shared_hit(shared,count,hole->base,(uint64_t)hole->pages*PAGE_SIZE)&&
			(hole->state==FMR_HELD||hole->state==FMR_SHARED))why="the list of shared memory has changed";
	}
	return why;
}

size_t fmr_take_now(void){
	fmr_run*run=fmr_measure_now();
	const char*reason;
	size_t taken=0;
	if(!run)return 0;
	mutex_lock_uninterruptible(&run_lock);
	/* a reason that may pass is not kept: the next call asks again */
	if(!(reason=run->stopped)&&!(reason=still_served())&&!(reason=previous_masters_running())&&!(reason=shared_again(run))){
		/* what the tries let the CPUs fetch ahead is not what the next owner writes there */
		__asm__ volatile("dsb ish\n\tic ialluis\n\tdsb ish\n\tisb":::"memory");
		taken=fmr_take(run);
		reason=run->stopped?:run->failed;
	}
	if(reason)log_warn("holes stay out of use: %s (%"FMT_S" pages changed)",reason,run->changed);
	if(taken)log_info("%"FMT_S" pages of small holes taken back",taken);
	mutex_unlock(&run_lock);
	return taken;
}

static int call_measure(ipcbus_kcall*call,void*priv){
	(void)call;(void)priv;
	(void)fmr_measure_now();
	return 0;
}

static int call_verify(ipcbus_kcall*call,void*priv){
	fmr_run*run=priv;
	size_t found;
	(void)call;
	mutex_lock_uninterruptible(&run_lock);
	if((found=fmr_verify(run)))log_warn("%"FMT_S" pages of small holes were written to",found);
	mutex_unlock(&run_lock);
	return 0;
}

static int call_take(ipcbus_kcall*call,void*priv){
	(void)call;(void)priv;
	(void)fmr_take_now();
	return 0;
}

/* A method, as a property cannot be that long. */
static int call_taken(ipcbus_kcall*call,void*priv){
	ipcbus_writer writer;
	const void*data;
	size_t length;
	int r;
	ipcbus_writer_init(&writer,NULL,0);
	mutex_lock_uninterruptible(&run_lock);
	r=write_taken(&writer,priv);
	mutex_unlock(&run_lock);
	if(!r)r=ipcbus_writer_finish(&writer,&data,&length);
	if(!r)r=ipcbus_kcall_reply(call,data,length);
	ipcbus_writer_fini(&writer);
	return r;
}

static fmr_run*create_run(void){
	ipcbus_kproperty*property;
	ipcbus_kmethod*method;
	fmr_run*run;
	int r;
	if(!fmreclaim_on||!mm_unusable_active()||!fdt_address||fdt_check_header(fdt_address))return NULL;
	if(!(run=zalloc(sizeof(*run))))return NULL;
	run->ops=&hardware;
	run->regions=device_regions;
	run->take=fmreclaim_on>1;
	run->count=fmr_find(fdt_address,NULL,0);
	/* address space only: nothing touches the window but through a hole's mapping */
	if(!(run->window=vmalloc(FMR_WINDOW))||(run->count&&!(run->holes=vzalloc(run->count*sizeof(*run->holes))))){
		vfree(run->window);
		free(run);
		return NULL;
	}
	run->count=MIN(run->count,fmr_find(fdt_address,run->holes,run->count));
	if((r=ipcbus_kproperty_create_lazy("/kernel/mm/reclaim","State",IPCBUS_PROP_READONLY,
		IPCBUS_SYSTEM_ONLY|0400,NULL,read_state,run,&property))||
		(r=ipcbus_kmethod_create_group("/kernel/mm/reclaim","Measure",0,0,0700,call_measure,NULL,&method))||
		(r=ipcbus_kmethod_create_group("/kernel/mm/reclaim","Verify",0,0,0700,call_verify,run,&method))||
		(run->take&&(r=ipcbus_kmethod_create_group("/kernel/mm/reclaim","Take",0,0,0700,call_take,NULL,&method)))||
		(run->take&&(r=ipcbus_kmethod_create_group("/kernel/mm/reclaim","Taken",0,0,0700,call_taken,run,&method))))
		log_error("reclaim state unavailable: %s",strerror(r));
	return run;
}

static void measure(void){
	const void*shared=NULL;
	uint32_t shared_count=0;
	fmr_run*run;
	mutex_lock_uninterruptible(&run_lock);
	if(!current_run)current_run=create_run();
	if(!(run=current_run)||run->tried)goto out;
	/* fmreclaim=1 is there to find a master that still writes; with 2 the pattern is not to meet one */
	if(!(run->stopped=read_shared(&shared,&shared_count))&&!(run->stopped=still_served())&&
		!(run->stopped=previous_regions_find(fdt_address,device_regions,&run->region_count))&&
		!(run->take&&(run->stopped=previous_masters_running()))){
		run->tried=true;
		fmr_try(run,shared,shared_count);
		if(run->stopped)run->abort_esr=arm64_probe_last_esr;
	}
	report(run);
out:
	mutex_unlock(&run_lock);
}

static void measure_work(work_struct*work){
	(void)work;
	measure();
}
static DECLARE_WORK(measure_asked,measure_work);

/*
 * Never in the caller's own context: a task may have an upper page table
 * root that keeps EL0 out of all of the kernel's mappings, and the tries
 * fetch for EL0 through one. A worker has the kernel's root.
 */
fmr_run*fmr_measure_now(void){
	fmr_run*run;
	(void)schedule_work(&measure_asked);
	(void)flush_work(&measure_asked);
	mutex_lock_uninterruptible(&run_lock);
	run=current_run;
	mutex_unlock(&run_lock);
	return run;
}

static void measure_boot_work(work_struct*work){
	(void)work;
	while(kernel_boot_wait_completed(60000)==ETIMEDOUT);
	measure();
}
static DECLARE_WORK(measure_later,measure_boot_work);

static void fmreclaim_init(void){
	if(fmreclaim_on&&mm_unusable_active())schedule_work(&measure_later);
}
REGISTER_PROBE_INIT(fmreclaim_init);
