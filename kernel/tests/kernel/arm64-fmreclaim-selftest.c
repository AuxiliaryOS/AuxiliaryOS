/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "fmreclaim-test"
#include<crc.h>
#include<defines.h>
#include<errno.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<mmu.h>
#include<irqflags.h>
#include<platform.h>
#include<libfdt.h>
#include<kernel/core/driver.h>
#include<kernel/core/fdt.h>
#include<kernel/core/kexec.h>
#include<kernel/core/log.h>
#include<kernel/soc/cpu.h>
#include<kernel/soc/iommu.h>
#include<kernel/task/handoff.h>
#include<kernel/task/sync.h>
#include<kernel/task/task-api.h>
#include<kernel/time/timer.h>
#include<kernel/core/sections.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/page.h>
#include<kernel/mm/cache.h>
#include<kernel/mm/fault.h>
#include<kernel/mm/tlb.h>
#include<kernel/mm/unusable.h>
#include<kernel/tests/selftest.h>
#include<fetch-handoff.h>
#include"../../arch/arm64/cpu/fmreclaim-internal.h"
#include"../../arch/arm64/cpu/fetch-scan.h"
#include"../../arch/arm64/cpu/previous-masters.h"

#define FAKE_BASE UINT64_C(0x90000000)
#define FAKE_PAGES 32U
#define WORDS (PAGE_SIZE/sizeof(uint64_t))

/* Memory behind the window: mapping copies it in, unmapping writes it back. */
static uint64_t*fake_memory;
static uint8_t*fake_window;
static uint64_t fake_mapped;
static unsigned fake_maps,fake_fail_map;
static enum{PAGE_FINE,PAGE_LENT,PAGE_READ_ONLY,PAGE_NO_EXECUTE,PAGE_ODD_FETCH,PAGE_ODD}fake_page[FAKE_PAGES];
static bool fake_odd;
static unsigned passed,failed;

static void check(bool ok,const char*what){
	if(ok)passed++;
	else failed++,log_error("FAIL: %s",what);
}

static unsigned fake_spoil;	/* at which mapping someone writes to page 7 */

static int fake_map(void*window,uint64_t phys,size_t len,bool device){
	(void)device;
	fake_maps++;
	if(fake_fail_map&&fake_maps==fake_fail_map)return ENOMEM;
	if(fake_spoil&&fake_maps==fake_spoil)fake_memory[7*WORDS]=1;
	fake_mapped=phys;
	memcpy(window,(uint8_t*)fake_memory+(phys-FAKE_BASE),len);
	return 0;
}

static void fake_unmap(void*window,size_t len){
	memcpy((uint8_t*)fake_memory+(fake_mapped-FAKE_BASE),window,len);
}

static unsigned fake_index(const volatile uint64_t*addr){
	return (unsigned)((fake_mapped-FAKE_BASE+((uintptr_t)addr-(uintptr_t)fake_window))/PAGE_SIZE);
}

static int fake_read(const volatile uint64_t*addr,uint64_t*out){
	unsigned page=fake_index(addr);
	fake_odd=fake_page[page]==PAGE_ODD;
	if(fake_page[page]==PAGE_LENT||fake_odd)return 1;
	*out=*addr;
	return 0;
}

static unsigned fake_writes;

static int fake_write(volatile uint64_t*addr,uint64_t value){
	fake_writes++;
	if(fake_page[fake_index(addr)]==PAGE_READ_ONLY)return 1;
	*addr=value;
	return 0;
}

static bool fake_expected(const volatile uint64_t*addr){
	(void)addr;
	return !fake_odd;
}

static void fake_clean(void*window,size_t len){
	(void)window;(void)len;
}

static size_t fake_taken;
static bool fake_taken_dirty;
static int fake_fail_take;	/* what every hole from this page on gets */
static unsigned fake_fail_page;

static int fake_take(uint64_t phys,size_t len){
	if(fake_fail_take&&phys>=FAKE_BASE+fake_fail_page*PAGE_SIZE)return fake_fail_take;
	fake_taken+=len/PAGE_SIZE;
	for(size_t i=0;i<len/sizeof(uint64_t);i++)
		fake_taken_dirty|=fake_memory[(phys-FAKE_BASE)/sizeof(uint64_t)+i]!=0;
	return 0;
}

static const char*fake_no_fetch;

static const char*fake_fetch_ready(void*window){
	(void)window;
	return fake_no_fetch;
}

static fetch_result fake_fetch(void*window,uint64_t phys){
	(void)window;
	unsigned page=(unsigned)((phys-FAKE_BASE)/PAGE_SIZE);
	return fake_page[page]==PAGE_NO_EXECUTE?FETCH_REFUSED:fake_page[page]==PAGE_ODD_FETCH?FETCH_UNKNOWN:FETCH_RUNS;
}

static const fmr_ops fake_ops={
	.take=fake_take,
	.fetch_ready=fake_fetch_ready,.fetch=fake_fetch,
	.map=fake_map,.unmap=fake_unmap,.read=fake_read,.write=fake_write,
	.expected_abort=fake_expected,.clean_invalidate=fake_clean,
};

static void put32(uint8_t*p,uint32_t v){
	p[0]=(uint8_t)(v>>24),p[1]=(uint8_t)(v>>16),p[2]=(uint8_t)(v>>8),p[3]=(uint8_t)v;
}

static void put64(uint8_t*p,uint64_t v){
	put32(p,(uint32_t)(v>>32)),put32(p+4,(uint32_t)v);
}

/* Where an entry of a list is, and the checksum of a list of len bytes. */
#define ENTRY(_i) (FMR_SHARED_HEADER+(_i)*16U)

static int seal(uint8_t*list,size_t len){
	put32(list+8,0);
	put32(list+8,crc32_update(0,list,len));
	return (int)len;
}

/* A list of count entries at base and len each; gives its length. */
static int make_list(uint8_t*list,uint32_t version,uint32_t count,uint64_t base,uint64_t len){
	put32(list,version),put32(list+4,count);
	for(uint32_t i=0;i<count;i++)put64(list+ENTRY(i),base+i*2U*PAGE_SIZE),put64(list+ENTRY(i)+8,len);
	return seal(list,ENTRY(count));
}

static void lists(void){
	uint8_t list[ENTRY(2)+64]={0};
	uint32_t count=7;
	int len;
	check(fmr_shared_check(NULL,0,&count)==ENOENT,"no list says nothing about shared memory");
	len=make_list(list,FMR_SHARED_VERSION,0,0,0);
	check(!fmr_shared_check(list,len,&count)&&!count,"an empty list says there is none");
	len=make_list(list,FMR_SHARED_VERSION+1,1,FAKE_BASE,PAGE_SIZE);
	check(fmr_shared_check(list,len,&count)==ENOENT,"a list of an unknown version is no list");
	len=make_list(list,FMR_SHARED_VERSION,2,FAKE_BASE,PAGE_SIZE);
	check(!fmr_shared_check(list,len,&count)&&count==2,"a list that is whole is read");
	for(int at=0;at<len;at++){
		list[at]^=0x10;
		check(fmr_shared_check(list,len,&count)!=0,"one changed bit anywhere is found");
		list[at]^=0x10;
	}
	check(fmr_shared_check(list,7,&count)==EBADMSG&&fmr_shared_check(list,seal(list,(size_t)len-1),&count)==EBADMSG,
		"a list shorter than it says is damaged");
	check(!fmr_shared_check(list,seal(list,(size_t)len+64),&count)&&count==2,"room after the entries is allowed");
	put64(list+ENTRY(1),FAKE_BASE+PAGE_SIZE-1);
	check(fmr_shared_check(list,seal(list,(size_t)len),&count)==EBADMSG,"two entries that overlap make the list damaged");
	put64(list+ENTRY(1),FAKE_BASE+PAGE_SIZE);
	check(!fmr_shared_check(list,seal(list,(size_t)len),&count),"two that only touch do not");
	put64(list+ENTRY(1),FAKE_BASE),put64(list+ENTRY(0)+8,0),put64(list+ENTRY(1)+8,0);
	check(fmr_shared_check(list,seal(list,(size_t)len),&count)==EBADMSG,"nor may an address without a length come twice");
	len=make_list(list,FMR_SHARED_VERSION,1,UINT64_MAX-1,PAGE_SIZE);
	check(fmr_shared_check(list,len,&count)==EBADMSG,"an entry past the address space is damaged");
	make_list(list,FMR_SHARED_VERSION,1,FAKE_BASE+PAGE_SIZE+8,0);
	check(!fmr_shared_hit(list,1,FAKE_BASE,PAGE_SIZE)&&fmr_shared_hit(list,1,FAKE_BASE,2*PAGE_SIZE)&&
		!fmr_shared_hit(list,1,FAKE_BASE+2*PAGE_SIZE,PAGE_SIZE),"an address without a length hits the page it lies in");
	make_list(list,FMR_SHARED_VERSION,1,FAKE_BASE+PAGE_SIZE,3*PAGE_SIZE);
	check(!fmr_shared_hit(list,1,FAKE_BASE,PAGE_SIZE)&&fmr_shared_hit(list,1,FAKE_BASE+3*PAGE_SIZE,PAGE_SIZE)&&
		!fmr_shared_hit(list,1,FAKE_BASE+4*PAGE_SIZE,PAGE_SIZE),"an entry hits each page it covers and no other");
}

static void fresh(fmr_run*run,fmr_hole*holes,size_t count){
	*run=(fmr_run){.ops=&fake_ops,.window=fake_window,.holes=holes,.count=count};
	for(size_t i=0;i<FAKE_PAGES*WORDS;i++)fake_memory[i]=~(uint64_t)i;
	memzero(fake_page,sizeof(fake_page));
	fake_maps=fake_fail_map=0;
	fake_taken=0;
	fake_taken_dirty=false;
	fake_fail_take=0;
	fake_fail_page=0;
	fake_spoil=0;
}

static bool is_pattern(unsigned page){
	for(size_t i=0;i<WORDS;i++)
		if(fake_memory[page*WORDS+i]!=fmr_pattern(FAKE_BASE+(uint64_t)page*PAGE_SIZE+i*8U))return false;
	return true;
}

static bool is_untouched(unsigned page){
	for(size_t i=0;i<WORDS;i++)
		if(fake_memory[page*WORDS+i]!=~(uint64_t)(page*WORDS+i))return false;
	return true;
}

#define HOLE(_page,_pages) {.base=FAKE_BASE+(_page)*PAGE_SIZE,.pages=(_pages),.state=FMR_UNTRIED}

static void outcomes(void){
	fmr_hole holes[]={HOLE(0,3),HOLE(4,2),HOLE(7,1),HOLE(9,4),HOLE(14,1),HOLE(17,2),HOLE(20,1)};
	const previous_region region={.base=FAKE_BASE+18*PAGE_SIZE,.size=2*PAGE_SIZE};
	uint8_t list[ENTRY(1)];
	fmr_run run;
	fresh(&run,holes,ARRAY_SIZE(holes));
	run.regions=&region,run.region_count=1;
	fake_page[5]=PAGE_LENT,fake_page[7]=PAGE_READ_ONLY;
	make_list(list,FMR_SHARED_VERSION,1,FAKE_BASE+11*PAGE_SIZE+64,0);
	fmr_try(&run,list,1);
	check(!run.stopped&&holes[0].state==FMR_HELD&&is_pattern(0)&&is_pattern(1)&&is_pattern(2),
		"an accessible hole is held, with the pattern in every page");
	check(holes[1].state==FMR_LENT&&is_untouched(4)&&is_untouched(5),
		"one lent page keeps its whole hole out, and nothing in it changes");
	check(holes[2].state==FMR_READ_ONLY&&is_untouched(7),"a page we may only read is kept out");
	check(holes[3].state==FMR_SHARED&&is_untouched(9)&&is_untouched(11),"a listed hole is kept out whole");
	check(holes[4].state==FMR_HELD&&is_pattern(14)&&is_untouched(3)&&is_untouched(8)&&is_untouched(15),
		"the holes after it are tried, the pages between them left alone");
	check(holes[5].state==FMR_DEVICE&&is_untouched(17)&&is_untouched(18)&&holes[6].state==FMR_HELD&&is_pattern(20),
		"a hole that reaches into a device's region is kept out whole, one right after it is not");
	check(!fmr_verify(&run)&&!run.changed,"an unchanged pattern is no change");
	fake_memory[1*WORDS+5]=0x1234,fake_memory[1*WORDS+9]=0x5678;
	check(fmr_verify(&run)==1&&run.changed==1&&holes[0].state==FMR_WRITTEN&&
		run.changes[0].phys==FAKE_BASE+PAGE_SIZE+5*8&&run.changes[0].value==0x1234,
		"a page someone wrote is found once, with its address and value");
	check(!fmr_verify(&run)&&run.changed==1&&holes[4].state==FMR_HELD,"and its hole stays out for good");
}

static void stops(void){
	fmr_hole holes[]={HOLE(0,1),HOLE(2,2),HOLE(5,1)};
	uint8_t list[ENTRY(0)];
	fmr_run run;
	make_list(list,FMR_SHARED_VERSION,0,0,0);
	fresh(&run,holes,ARRAY_SIZE(holes));
	fake_page[3]=PAGE_ODD;
	fmr_try(&run,list,0);
	check(run.stopped&&holes[0].state==FMR_HELD&&holes[1].state==FMR_UNTRIED&&holes[2].state==FMR_UNTRIED&&
		is_untouched(2)&&is_untouched(3)&&is_untouched(5),"an abort of any other kind ends the run");
	for(size_t i=0;i<ARRAY_SIZE(holes);i++)holes[i].state=FMR_UNTRIED;
	fresh(&run,holes,ARRAY_SIZE(holes));
	fake_fail_map=3;	/* the first hole's pattern */
	fmr_try(&run,list,0);
	check(run.stopped&&holes[0].state==FMR_UNTRIED&&is_untouched(0),"a hole without its pattern is not held");
}

/* A page that reads and writes, but does not run. */
static void not_run(void){
	fmr_hole holes[]={HOLE(0,1),HOLE(2,3),HOLE(6,1)};
	uint8_t list[ENTRY(0)];
	fmr_run run;
	make_list(list,FMR_SHARED_VERSION,0,0,0);
	fresh(&run,holes,ARRAY_SIZE(holes));
	fake_page[4]=PAGE_NO_EXECUTE;
	fake_writes=0;
	fmr_try(&run,list,0);
	check(!run.stopped&&holes[1].state==FMR_NO_EXECUTE&&is_untouched(2)&&is_untouched(3)&&is_untouched(4),
		"one page that cannot be run keeps its whole hole out");
	check(fake_writes==2,"and none of it is written, not even with what it held");
	check(holes[0].state==FMR_HELD&&holes[2].state==FMR_HELD&&fmr_take(&run)==2&&holes[1].state==FMR_NO_EXECUTE&&
		is_untouched(4),"the holes around it are taken back, it is not");
	for(size_t i=0;i<ARRAY_SIZE(holes);i++)holes[i].state=FMR_UNTRIED;
	fresh(&run,holes,ARRAY_SIZE(holes));
	fake_page[2]=PAGE_ODD_FETCH;
	fmr_try(&run,list,0);
	check(run.stopped&&holes[1].state==FMR_UNTRIED&&holes[2].state==FMR_UNTRIED&&is_untouched(2)&&is_untouched(6)&&
		!fmr_take(&run),"a fetch that tells nothing ends the run");
	for(size_t i=0;i<ARRAY_SIZE(holes);i++)holes[i].state=FMR_UNTRIED;
	fresh(&run,holes,ARRAY_SIZE(holes));
	fake_no_fetch="none here",fake_writes=0;
	fmr_try(&run,list,0);
	fake_no_fetch=NULL;
	check(run.stopped&&!fake_maps&&!fake_writes&&holes[0].state==FMR_UNTRIED&&!fmr_take(&run),
		"where fetches cannot be tried nothing is touched");
}

/* What the exception that ended a fetch from 0x1234 of a page says. */
static void fetch_results(void){
	const uint64_t at=0x40001234,start=0x40001000;
#define ENDED(_class,_elr,_stage) (&(fetch_probe){.esr=UINT64_C(_class)<<26,.elr=(_elr),.stage=(_stage)})
	check(fetch_probe_result(ENDED(0x31,at,4),at,false)==FETCH_RUNS&&fetch_probe_result(ENDED(0x30,at,4),at,true)==FETCH_RUNS,
		"stopped where it was sent, it may run");
	check(fetch_probe_result(ENDED(0x21,at,4),at,false)==FETCH_REFUSED&&fetch_probe_result(ENDED(0x20,at,4),at,true)==FETCH_REFUSED,
		"a fetch that aborts may not");
	check(fetch_probe_result(ENDED(0x31,start,4),at,false)==FETCH_REFUSED&&fetch_probe_result(ENDED(0x30,start,4),at,true)==FETCH_REFUSED,
		"nor one that was sent on to the start of the page");
	check(fetch_probe_result(ENDED(0x31,at+4,4),at,false)==FETCH_UNKNOWN&&fetch_probe_result(ENDED(0x3c,at,4),at,false)==FETCH_UNKNOWN&&
		fetch_probe_result(ENDED(0x30,at,4),at,false)==FETCH_UNKNOWN&&fetch_probe_result(ENDED(0x31,at,4),at,true)==FETCH_UNKNOWN,
		"any other place, exception or level tells nothing");
	check(fetch_probe_result(ENDED(0x21,at,3),at,false)==FETCH_UNKNOWN,"nor does one before the fetch");
#undef ENDED
}

static uint64_t debug_registers(void){
	uint64_t control,values[4],flags;
	__asm__ volatile("mrs %0, mdscr_el1\n\tmrs %1, dbgbvr0_el1\n\tmrs %2, dbgbcr0_el1\n\tmrs %3, dbgbvr1_el1\n\tmrs %4, dbgbcr1_el1\n\tmrs %5, daif":
		"=r"(control),"=r"(values[0]),"=r"(values[1]),"=r"(values[2]),"=r"(values[3]),"=r"(flags));
	return control^values[0]<<1^values[1]<<17^values[2]<<3^values[3]<<29^flags<<40;
}

/* The CPU itself: a page that would leave a mark if one instruction of it ran. */
static void real_fetches(void){
	uint8_t*window=vmalloc(PAGE_SIZE);
	page*own=alloc_page();
	uint32_t*code=own?page_to_virt(own):NULL;
	unsigned runs=0,refused=0,changed=0;
	uint64_t before;
	check(window&&own,"a page and a window for it");
	if(!window||!own)goto out;
	/* str x9, [x2]: x2 is the answer of the probe, which has to stay what the exception wrote */
	for(size_t i=0;i<PAGE_SIZE/sizeof(*code);i++)code[i]=0xf9000049U;
	cache_inv_ins(code,PAGE_SIZE);
	before=debug_registers();
	for(unsigned el0=0;el0<2;el0++)for(unsigned allowed=0;allowed<2;allowed++)for(unsigned at=0;at<PAGE_SIZE;at+=508U){
		memory_map_flags flags={.num=allowed?MEM_FLAG_ROX:MEM_FLAG_RO};
		fetch_probe probe={0};
		if(mm_map_virt_to_phy((uintn_t)window,page_to_phys(own),PAGE_SIZE,el0?MEM_USER_CODE:MEM_KERNEL,flags))continue;
		uintn_t irqs=arch_local_irq_save();
		arm64_fetch_probe((uintn_t)window+at,el0,&probe);
		changed+=debug_registers()!=(before^(uint64_t)(arm_read_daif()^irqs)<<40);
		arch_local_irq_restore(irqs);
		mm_unmap_virt((uintn_t)window,PAGE_SIZE);
		arch_flush_tlb_all();
		fetch_result result=fetch_probe_result(&probe,(uint64_t)(uintptr_t)window+at,el0);
		runs+=allowed&&result==FETCH_RUNS,refused+=!allowed&&result==FETCH_REFUSED;
	}
	check(runs==2U*9U,"a fetch from a page that may run stops at each place, for EL1 and EL0");
	check(refused==2U*9U,"and is refused from one that may not");
	check(!changed,"the debug registers and the masks are as before each time");
	for(size_t i=0;i<PAGE_SIZE/sizeof(*code);i++)changed+=code[i]!=0xf9000049U;
	check(!changed,"and so is the page");
out:
	if(own)free_page(own);
	vfree(window);
}

static kexec_reserved_range withheld[FETCH_WITHHOLD_RANGES+1U];
static unsigned withheld_count;

static int fake_reserve(uint64_t base,uint64_t size){
	if(withheld_count==ARRAY_SIZE(withheld))return ENOSPC;
	withheld[withheld_count++]=(kexec_reserved_range){.base=base,.size=size};
	return size>PAGE_SIZE*UINT64_C(1000000)?ENOSPC:0;
}

static int full_reserve(uint64_t base,uint64_t size){
	(void)base;
	(void)size;
	return ENOSPC;
}

/* The loader has the one page that context names. */
static bool fake_owned(uint64_t base,uint64_t size,void*context){
	uint64_t page=*(const uint64_t*)context;
	return base<=page&&page<base+size;
}

static void withholds(void){
	static fetch_scan found;
	const uint64_t base=UINT64_C(0x880000000);
	const unsigned last=FETCH_WITHHOLD_RANGES-1U;
	uint64_t loader=0;
	memzero(&found,sizeof(found));
	withheld_count=0;
	check(!fetch_scan_withhold(&found,fake_reserve,fake_owned,&loader)&&!withheld_count,"nothing is withheld when all may be run");
	for(unsigned i=0;i<3;i++)fetch_scan_add(&found,base+i*PAGE_SIZE,i<2?FETCH_REFUSED:FETCH_UNKNOWN);
	check(!fetch_scan_withhold(&found,fake_reserve,fake_owned,&loader)&&withheld_count==2&&withheld[0].base==base&&
		withheld[0].size==2*PAGE_SIZE&&withheld[1].base==base+2*PAGE_SIZE&&withheld[1].size==PAGE_SIZE,
		"what may not be run is withheld, and so is what cannot be told");
	withheld_count=0;
	for(unsigned i=1;i<3;i++){
		loader=base+i*PAGE_SIZE;
		check(fetch_scan_withhold(&found,fake_reserve,fake_owned,&loader)==EBUSY&&!withheld_count,
			i==1?"a page of the loader that may not be run cannot be withheld":"nor can one that cannot be told");
	}
	loader=0;
	check(fetch_scan_withhold(&found,full_reserve,fake_owned,&loader)==ENOSPC,"no room to reserve a page is an error");
	memzero(&found,sizeof(found));
	for(unsigned i=0;i<100;i++)fetch_scan_add(&found,base+2*i*PAGE_SIZE,FETCH_REFUSED);
	check(!fetch_scan_withhold(&found,fake_reserve,fake_owned,&loader)&&withheld_count==FETCH_WITHHOLD_RANGES&&
		withheld[last].base==base+2*last*PAGE_SIZE&&withheld[last].base+withheld[last].size==base+199*PAGE_SIZE,
		"the last of few ranges goes over all the others");
	found.dropped=1;
	withheld_count=0;
	check(fetch_scan_withhold(&found,fake_reserve,fake_owned,&loader)==E2BIG,"more than can be named is an error");
	memzero(&found,sizeof(found));
	found.error=ENOTSUP;
	check(!fetch_scan_withhold(&found,fake_reserve,fake_owned,&loader),"a scan that cannot be done knows of no such page");
}

static void scans(void){
	static fetch_scan found;
	static fetch_window window;
	static uint8_t record[FETCH_HANDOFF_SIZE];
	page*tried=alloc_pages(1);
	const uint64_t base=UINT64_C(0x880000000);
	for(unsigned i=0;i<6;i++)fetch_scan_add(&found,base+i*PAGE_SIZE,i==1||i==2||i==5?FETCH_REFUSED:i==3?FETCH_UNKNOWN:FETCH_RUNS);
	check(found.pages==6&&found.refused==3&&found.unknown==1&&found.run_count==3&&found.runs[0].base==base+PAGE_SIZE&&
		found.runs[0].pages==2&&found.runs[1].result==FETCH_UNKNOWN&&found.runs[1].pages==1&&
		found.runs[2].base==base+5*PAGE_SIZE,"pages that may not be run are told as runs, apart from those that cannot be told");
	for(unsigned i=0;i<FETCH_SCAN_RUNS;i++)fetch_scan_add(&found,2*base+2*i*PAGE_SIZE,FETCH_REFUSED);
	check(found.run_count==FETCH_SCAN_RUNS&&found.dropped==3&&found.refused==3+FETCH_SCAN_RUNS,"a full list still counts");
	fetch_scan_encode(&found,record);
	check(!memcmp(record,"AXFS\1\0\x78",8)&&*(uint64_t*)(record+16)==found.refused&&*(uint32_t*)(record+40)==FETCH_SCAN_RUNS+3-FETCH_HANDOFF_RUNS&&
		*(uint64_t*)(record+64)==base+PAGE_SIZE&&*(uint32_t*)(record+72)==2&&*(uint32_t*)(record+76)==1&&*(uint32_t*)(record+92)==2,
		"and what does not fit in the record of the next system is counted there");
	int r=fetch_window_open(&window);
	bool opened=!r;
	check(opened&&tried,"pages and a window for a scan");
	if(opened&&tried){
		uint32_t*data=page_to_virt(tried);
		uint32_t users=tried->user_mappings,kernel=tried->kernel_executable_mappings;
		for(size_t i=0;i<2U*PAGE_SIZE/sizeof(*data);i++)data[i]=0xf9000049U;
		check(!fetch_scan_begin(&found,&window)&&(found.levels&1U),"fetches can be asked about here");
		r=fetch_scan_range(&found,&window,page_to_phys(tried),2U*PAGE_SIZE);
		check(!r&&found.pages==2&&!found.refused&&!found.unknown,"pages of ours may be run");
		for(size_t i=0;i<2U*PAGE_SIZE/sizeof(*data);i++)r+=data[i]!=0xf9000049U;
		check(!r&&tried->user_mappings==users&&tried->kernel_executable_mappings==kernel,"and are neither run, written nor counted to find out");
		/* pages that may not be run, one after the other at the same address */
		unsigned refused=0,asked=0;
		uint64_t before=debug_registers();
		for(unsigned el0=0;el0<2;el0++){
			uintn_t at=(uintn_t)window.at+el0*(FETCH_WINDOW/2U)+0x7f8U,irqs;
			table_desc first=window.own_entry[el0];
			if(!(found.levels&(1U<<el0)))continue;
			first.page=ADDR_TO_PAGE(page_to_phys(tried));
			first.block.priv_noexec=first.block.unpriv_noexec=true;
			memzero(window.probes,sizeof(window.probes));
			irqs=arch_local_irq_save();
			arm64_fetch_probe_pages(at,el0,window.probes,&window.entry[el0]->value,first.value,2);
			arch_local_irq_restore(irqs);
			for(unsigned i=0;i<2;i++,asked++)refused+=fetch_probe_result(&window.probes[i],at,el0)==FETCH_REFUSED;
			check(!window.probes[2].stage&&window.entry[el0]->page==ADDR_TO_PAGE(page_to_phys(tried)+PAGE_SIZE),"as many are asked about as were named");
		}
		check(asked&&refused==asked,"those that may not be run are refused");
		check(debug_registers()==before,"the debug registers are as before");
		check(!fetch_scan_begin(&found,&window),"the window can be used again");
		r=fetch_scan_range(&found,&window,page_to_phys(tried),2U*PAGE_SIZE);
		check(!r&&found.pages==2&&!found.refused&&!found.unknown,"and the next look starts anew");
	}
	if(opened)fetch_window_close(&window);
	if(tried)free_pages(tried,1);
}

static void takes(void){
	fmr_hole holes[]={HOLE(0,3),HOLE(4,2),HOLE(7,1)};
	uint8_t list[ENTRY(0)];
	fmr_run run;
	make_list(list,FMR_SHARED_VERSION,0,0,0);
	fresh(&run,holes,ARRAY_SIZE(holes));
	fake_page[5]=PAGE_LENT;
	fmr_try(&run,list,0);
	check(fmr_take(&run)==4&&fake_taken==4&&!fake_taken_dirty&&holes[0].state==FMR_TAKEN&&holes[2].state==FMR_TAKEN,
		"held holes are taken back, zeroed");
	check(holes[1].state==FMR_LENT&&is_untouched(4)&&is_untouched(5),"a lent one is not");
	check(!fmr_take(&run)&&!fmr_verify(&run)&&fake_taken==4,"and that happens once");
	for(size_t i=0;i<ARRAY_SIZE(holes);i++)holes[i].state=FMR_UNTRIED;
	fresh(&run,holes,ARRAY_SIZE(holes));
	fmr_try(&run,list,0);
	fake_memory[7*WORDS+1]=1;
	check(!fmr_take(&run)&&!fake_taken&&run.stopped&&is_pattern(0)&&is_pattern(4),
		"one changed word keeps every hole out");
	for(size_t i=0;i<ARRAY_SIZE(holes);i++)holes[i].state=FMR_UNTRIED;
	fresh(&run,holes,ARRAY_SIZE(holes));
	fmr_try(&run,list,0);
	fake_fail_take=ENOMEM;
	check(!fmr_take(&run)&&!run.stopped&&run.failed&&holes[0].state==FMR_HELD&&holes[1].state==FMR_HELD,
		"a hole that cannot be taken back yet ends this try only");
	check(!fmr_verify(&run)&&(fake_memory[7*WORDS]=1)&&fmr_verify(&run)==1,"all of them are cleared, and still checked");
	holes[2].state=FMR_UNTRIED,run.changed=0,fake_fail_take=0;
	check(fmr_take(&run)==5&&fake_taken==5&&!fake_taken_dirty&&!run.failed,"the next try takes them, that one too");
	for(size_t i=0;i<ARRAY_SIZE(holes);i++)holes[i].state=FMR_UNTRIED;
	fresh(&run,holes,ARRAY_SIZE(holes));
	fmr_try(&run,list,0);
	fake_fail_take=EBUSY,fake_fail_page=4;
	check(fmr_take(&run)==3&&!run.stopped&&run.failed&&holes[0].state==FMR_TAKEN&&holes[1].state==FMR_DEVICE&&
		holes[2].state==FMR_HELD,"a hole that became something else ends the try, and is out for good");
	fake_fail_take=0;
	check(fmr_take(&run)==1&&fake_taken==4&&holes[1].state==FMR_DEVICE&&!run.failed,"the one after it is taken by the next");
	/* trying and filling took nine mappings; checking takes one each, twice */
	for(unsigned bad=10;bad<16;bad++){
		for(size_t i=0;i<ARRAY_SIZE(holes);i++)holes[i].state=FMR_UNTRIED;
		fresh(&run,holes,ARRAY_SIZE(holes));
		fmr_try(&run,list,0);
		fake_fail_map=bad;
		check(!fmr_take(&run)&&!fake_taken&&run.stopped&&!run.changed,"one hole that cannot be checked again keeps every other out");
	}
	for(size_t i=0;i<ARRAY_SIZE(holes);i++)holes[i].state=FMR_UNTRIED;
	fresh(&run,holes,ARRAY_SIZE(holes));
	fmr_try(&run,list,0);
	fake_spoil=14;	/* every hole was checked once, and the first is cleared */
	check(!fmr_take(&run)&&!fake_taken&&run.stopped&&run.changed==1&&holes[0].state==FMR_UNTRIED&&
		holes[1].state==FMR_UNTRIED&&holes[2].state==FMR_WRITTEN,"a write while the holes are cleared keeps them all out");
	check(!fmr_verify(&run),"and what has no pattern left is not checked for one");
	for(size_t i=0;i<ARRAY_SIZE(holes);i++)holes[i].state=FMR_UNTRIED;
	fresh(&run,holes,ARRAY_SIZE(holes));
	fake_page[4]=PAGE_ODD;
	fmr_try(&run,list,0);
	check(run.stopped&&!fmr_take(&run)&&!fake_taken&&is_pattern(0),"a run that ended early takes nothing back");
}

/* The list of shared memory names another page once the holes were tried, or is spoiled: nothing is given then. */
static void list_changes(fmr_run*run){
	uint8_t kept[ENTRY(1)];
	size_t size=fdt_totalsize(fdt_address);
	/* the tree itself is read-only, and between so many holes no run is free for its copy */
	fdt real=fdt_address,copy=kvmalloc(size);
	int len=0,chosen=fdt_path_offset(real,"/chosen");
	uint8_t*list;
	fmr_hole*hole=run->holes;
	if(copy)memcpy(copy,real,size);
	list=!copy||chosen<0?NULL:fdt_getprop_w(copy,chosen,FMR_SHARED_PROP,&len);
	check(list&&len==(int)sizeof(kept),"find the list of the handover");
	if(!list||len!=(int)sizeof(kept)){
		kvfree(copy);
		return;
	}
	fdt_address=copy;
	memcpy(kept,list,sizeof(kept));
	while(hole->state!=FMR_HELD)hole++;
	put64(list+ENTRY(0),hole->base);
	seal(list,sizeof(kept));
	check(!fmr_take_now()&&hole->state==FMR_HELD,"a list that now names a held hole lets nothing be taken");
	memcpy(list,kept,sizeof(kept));
	list[ENTRY(0)+7]^=1;
	check(!fmr_take_now()&&hole->state==FMR_HELD,"nor does one that was spoiled since");
	fdt_address=real;
	kvfree(copy);
	check(!run->stopped&&!run->changed,"and neither ends the run for good");
}

#ifdef CONFIG_FULL_SELFTEST
static uint64_t late_base;
static bool late_running,late_go,late_entered,late_reserved,late_overtook;
static int late_error,late_binding;
static completion late_done;

/* A device's memory, to be entered in the physical map as the hole that has it is taken. */
static int late_reservation(void*arg){
	(void)arg;
	__atomic_store_n(&late_running,true,__ATOMIC_RELEASE);
	/* Yielding: the take first asks every CPU about itself, this one too. */
	while(!__atomic_load_n(&late_go,__ATOMIC_ACQUIRE))task_yield();
	__atomic_store_n(&late_entered,true,__ATOMIC_RELEASE);
	late_error=mm_add_phy_mem_simple("fmreclaim-test",MEM_RESERVED,late_base,PAGE_SIZE,MEM_FLAG_RW);
	__atomic_store_n(&late_reserved,true,__ATOMIC_RELEASE);
	complete(&late_done);
	return 0;
}

/* In the middle of the take: whether another CPU gets its entry in, and that mapped, before it is over. */
static void late_wait(void){
	uint64_t until=timer_read_milliseconds()+2000U;
	fmr_test_in_take=NULL;
	__atomic_store_n(&late_go,true,__ATOMIC_RELEASE);
	while(!__atomic_load_n(&late_entered,__ATOMIC_ACQUIRE)&&timer_read_milliseconds()<until)cpu_relax();
	until=timer_read_milliseconds()+20U;
	while(timer_read_milliseconds()<until)cpu_relax();
	late_overtook=__atomic_load_n(&late_reserved,__ATOMIC_ACQUIRE);
}

/*
 * Starts the reservation on another CPU, where it spins until the take calls
 * for it. This task stays on its own CPU meanwhile: a spinner would keep it
 * from one they shared. False, with nothing started, if there is no other.
 */
static bool late_start(void){
	completion_init(&late_done,"fmreclaim-late");
	late_running=late_go=late_entered=late_reserved=late_overtook=false;
	late_binding=-1;
	(void)task_get_cpu_binding(task_current(),&late_binding);
	if(task_bind_cpu(task_current(),(int)cpu_get_current()->index))return false;
	for(size_t i=0;i<ARRAYLEN(cpus_virt_map);i++){
		task*one;
		if(!cpus_virt_map[i]||cpus_virt_map[i]->status!=CPU_RUNNING||i==cpu_get_current()->index)continue;
		one=task_create_kernel("fmreclaim-late",late_reservation,NULL);
		if(!one)continue;
		if(!task_bind_cpu(one,(int)i)&&!task_start(one)){
			/* The take calls for it with interrupts off, and does not wait long. */
			uint64_t until=timer_read_milliseconds()+2000U;
			while(!__atomic_load_n(&late_running,__ATOMIC_ACQUIRE)&&timer_read_milliseconds()<until)task_msleep(1);
			return true;
		}
		task_free(one);
	}
	return false;
}

/* Whether every page of it is marked, and mapped nowhere. */
static bool left_alone(const fmr_hole*hole){
	bool alone=true;
	for(unsigned p=0;p<hole->pages;p++){
		uintn_t phys=(uintn_t)hole->base+p*PAGE_SIZE;
		alone&=mm_range_marked(phys,PAGE_SIZE)&&!mmu_lookup_map(mm_phys_to_virt(phys),NULL);
	}
	return alone;
}
#endif

/* fmreclaim=2: every hole but the shared one is RAM again, for the allocator and for the next OS's map. */
static void handover_take(fmr_run*run,size_t pages){
	size_t before=mm_page_total_count(),taken,left=1;
	bool mapped=true,marked=false;
	for(size_t i=0;i<run->count;i++)left+=run->holes[i].state==FMR_DEVICE;
#ifdef CONFIG_FULL_SELFTEST
	fmr_hole*first=run->holes;
	while(first->state!=FMR_HELD)first++;
	fmr_test_unmapped=true;
	taken=fmr_take_now();
	fmr_test_unmapped=false;
	check(!taken&&!run->stopped&&run->failed&&first->state==FMR_HELD&&left_alone(first)&&
		mm_page_total_count()==before&&fmr_find(fdt_address,NULL,0)==run->count,
		"a hole that does not get its mapping is marked again, unmapped, and nothing is given out");
	late_base=first->base;
	bool parallel=late_start();
	fmr_test_unmapped=true;
	if(parallel)fmr_test_in_take=late_wait;
	taken=fmr_take_now();
	fmr_test_unmapped=false;
	fmr_test_in_take=NULL;
	check(!taken&&(!parallel||(late_entered&&!late_overtook)),"who reserves a page as it is taken waits until that is over");
	__atomic_store_n(&late_go,true,__ATOMIC_RELEASE);
	/* With one CPU the reservation is made here, after the take. */
	if(!parallel)(void)late_reservation(NULL);
	check(!selftest_wait_completion(&late_done)&&!late_error&&left_alone(first),"and has it then, but no mapping of what is marked");
	(void)task_bind_cpu(task_current(),late_binding);
	taken=fmr_take_now();
	check(!taken&&!run->stopped&&run->failed&&first->state==FMR_DEVICE&&left_alone(first)&&
		mm_page_total_count()==before,"a hole of which a page was reserved is not given out");
	/* it is no small hole in RAM any more, and the others go on without it */
	pages-=first->pages;
#endif
	/* two more are found to be someone else's */
	static const fmr_state others[]={FMR_NO_EXECUTE,FMR_LENT};
	for(size_t i=0,k=0;i<run->count&&k<ARRAY_SIZE(others);i++)if(run->holes[i].state==FMR_HELD){
		run->holes[i].state=others[k++];
		pages-=run->holes[i].pages,left++;
	}
	taken=fmr_take_now();
	check(taken==pages&&!run->stopped&&!run->failed,"every held page of the handover is taken back");
	check(mm_page_total_count()-before==taken,"the allocator has exactly those more");
	/* What the next system is told is RAM comes from the marks, and from which pages the allocator has. */
	bool kept=true;
	unsigned refused=0;
	for(size_t i=0;i<run->count;i++){
		const fmr_hole*hole=&run->holes[i];
		refused+=hole->state==FMR_NO_EXECUTE||hole->state==FMR_LENT;
		for(unsigned p=0;p<hole->pages;p++){
			uintn_t phys=(uintn_t)hole->base+p*PAGE_SIZE;
			bool ours=phys_to_page(phys)->properties&PAGE_PROP_MANAGED;
			if(hole->state!=FMR_TAKEN){
				kept&=mm_range_marked(phys,PAGE_SIZE)&&!ours&&!mmu_lookup_map(mm_phys_to_virt(phys),NULL);
				continue;
			}
			marked|=mm_range_marked(phys,PAGE_SIZE)||!ours;
			mapped&=mm_virt_to_phys(mm_phys_to_virt(phys))==phys&&mmu_lookup_map(mm_phys_to_virt(phys),NULL);
		}
	}
	check(!marked&&mapped,"they are mapped, and marked no more");
	check(kept&&refused==ARRAY_SIZE(others),
		"no page that cannot be run, is lent, shared or a device's is RAM for us or the next system");
	check(fmr_find(fdt_address,NULL,0)==left,"no small hole is left but those");
	check(!fmr_take_now(),"nothing is left to take");
}

/* On a handover: the holes of this boot, and the run fmreclaim= made. */
static void handover(void){
	memory_map_flags flags={.num=MEM_FLAG_RW};
	fmr_run*run=fmr_measure_now();
	size_t count,held=0,pages=0,shared=0,device=0,other=0;
	volatile uint64_t*page;
	fmr_hole*holes;
	bool marked=true;
	page=vmalloc(PAGE_SIZE);
	check(page!=NULL,"reserve a window");
	if(!page)return;
	check(mm_map_marked((uintn_t)page,mm_virt_to_phys((uintn_t)fake_memory)&~(uintn_t)(PAGE_SIZE-1),PAGE_SIZE,MEM_MMIO,flags),
		"a page of ours is never mapped as one the old system marked");
	if(!mm_unusable_active())goto out;
	count=fmr_find(fdt_address,NULL,0);
	holes=vmalloc(MAX(count,(size_t)1)*sizeof(*holes));
	check(count&&holes,"a handover has small holes");
	if(!count||!holes)goto out;
	count=MIN(count,fmr_find(fdt_address,holes,count));
	for(size_t i=0;i<count;i++)
		for(unsigned p=0;p<holes[i].pages;p++)marked&=mm_range_marked(holes[i].base+p*PAGE_SIZE,PAGE_SIZE);
	check(marked,"every page of a hole is one the old system marked");
	vfree(holes);
	check(run!=NULL,"fmreclaim=1 left its result");
	if(!run)goto out;
	for(size_t i=0;i<run->count;i++){
		held+=run->holes[i].state==FMR_HELD;
		if(run->holes[i].state==FMR_HELD)pages+=run->holes[i].pages;
		shared+=run->holes[i].state==FMR_SHARED;
		device+=run->holes[i].state==FMR_DEVICE;
		other+=run->holes[i].state!=FMR_HELD&&run->holes[i].state!=FMR_SHARED&&run->holes[i].state!=FMR_DEVICE;
	}
	log_info("%"FMT_S" holes lie in the regions of devices",device);
	check(!run->stopped&&held&&shared==1&&!other,"every hole but the listed one and a device's is accessible");
	check(!fmr_verify(run),"nobody wrote to them since");
	if(run->take){
		list_changes(run);
		handover_take(run,pages);
		goto out;
	}
	for(size_t i=0;i<run->count;i++){
		if(run->holes[i].state!=FMR_HELD)continue;
		flags.num|=MEM_FLAG_UNCACHED;
		check(!mm_map_marked((uintn_t)page,run->holes[i].base,PAGE_SIZE,MEM_RESERVED,flags),"map one held page");
		page[3]=0;
		mm_unmap_virt((uintn_t)page,PAGE_SIZE);
		arch_flush_tlb_all();
		check(fmr_verify(run)==1&&run->holes[i].state==FMR_WRITTEN,"a write to a held page is found");
		break;
	}
	/* a handoff now offers none of them: the next system's map comes from the same marks */
	marked=true;
	for(size_t i=0;i<run->count;i++)for(unsigned p=0;p<run->holes[i].pages;p++)
		marked&=mm_range_marked((uintn_t)run->holes[i].base+p*PAGE_SIZE,PAGE_SIZE);
	check(marked&&fmr_find(fdt_address,NULL,0)==run->count,"measuring takes no page back, whatever it wrote there");
out:
	vfree((void*)page);
}

static iommu_domain*no_domain(iommu_provider*provider,device*consumer,const iommu_fwspec*specs,unsigned count){
	(void)provider,(void)consumer,(void)specs,(void)count;
	return NULL;
}
static void no_domain_free(iommu_domain*domain){(void)domain;}
static int no_attach(iommu_domain*domain,device*consumer,const iommu_fwspec*specs,unsigned count){
	(void)domain,(void)consumer,(void)specs,(void)count;
	return ENODEV;
}
static int no_detach(iommu_domain*domain,device*consumer){(void)domain,(void)consumer;return ENOENT;}
static int no_map(iommu_domain*domain,uint64_t iova,uint64_t paddr,size_t size,unsigned prot){
	(void)domain,(void)iova,(void)paddr,(void)size,(void)prot;
	return ENODEV;
}
static size_t no_unmap(iommu_domain*domain,uint64_t iova,size_t size){(void)domain,(void)iova,(void)size;return 0;}
static const iommu_ops no_iommu={
	.domain_alloc=no_domain,.domain_free=no_domain_free,.attach_dev=no_attach,.detach_dev=no_detach,
	.map=no_map,.unmap=no_unmap,
};

/* An IOMMU whose driver failed, deferred, or has not registered it yet serves nobody. */
static void iommus(void){
	static const driver smmu_driver={.id="fmr-test-smmu",.name="fmreclaim test SMMU",.type=DRIVER_GENERIC};
	static uint64_t storage[64];
	static fdt tree;
	iommu_provider provider={.ops=&no_iommu,.iommu_cells=1};
	device*dev=device_create_by_driver(&smmu_driver);
	int node=-1;
	tree=storage;
	if(!fdt_create_empty_tree(tree,sizeof(storage)))node=fdt_add_subnode(tree,0,"iommu@1000");
	check(dev&&node>=0&&!fmr_unclaimed_iommu(tree),"a tree without an IOMMU has none unclaimed");
	if(!dev||node<0||fdt_setprop_u32(tree,node,"#iommu-cells",1)){check(false,"make a tree with an IOMMU");return;}
	check(fmr_unclaimed_iommu(tree)!=NULL,"one without a device is unclaimed");
	strlcpy(dev->id,"fmr-test-smmu",sizeof(dev->id));
	dev->of=(of_node){.fdt=&tree,.node=node};
	if(device_register(drv_system,dev)){check(false,"register the IOMMU's device");return;}
	dev->status=DEVICE_FAILED;
	check(fmr_unclaimed_iommu(tree)!=NULL,"one whose driver failed is unclaimed");
	dev->status=DEVICE_DEFERRED;
	check(fmr_unclaimed_iommu(tree)!=NULL,"so is one whose driver waits");
	dev->status=DEVICE_STARTED;
	check(fmr_unclaimed_iommu(tree)!=NULL,"and one whose driver serves no streams");
	provider.dev=dev;
	check(!iommu_provider_register(&provider)&&!fmr_unclaimed_iommu(tree),"one that serves here is claimed");
	dev->status=DEVICE_FAILED;
	check(fmr_unclaimed_iommu(tree)!=NULL,"unless it failed later");
	check(!iommu_provider_unregister(&provider),"let go of the IOMMU");
	(void)device_unregister(dev);
}

static int fmreclaim_selftest(void){
	passed=failed=0;
	fake_memory=vmalloc(FAKE_PAGES*PAGE_SIZE);
	fake_window=vmalloc(FMR_HOLE_PAGES*PAGE_SIZE);
	if(!fake_memory||!fake_window)return ENOMEM;
	lists();
	outcomes();
	not_run();
	fetch_results();
	real_fetches();
	scans();
	withholds();
	stops();
	takes();
	/* before the handover's own check, which asks for every IOMMU there is */
	iommus();
	handover();
	vfree(fake_memory),vfree(fake_window);
	log_info("fmreclaim probe: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(fmreclaim,"fmreclaim","small holes a kexec handover leaves",
	fmreclaim_selftest,SELFTEST_DEFAULT);
