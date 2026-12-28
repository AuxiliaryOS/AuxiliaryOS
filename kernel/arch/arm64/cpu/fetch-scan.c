/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Whether all of our memory may be run. A page that was lent away and came
 * back without that right reads and writes like any other, and a hypervisor
 * need not report a fetch from it: Gunyah goes on with the next instruction,
 * so a program with such a page loses all of its code there. Nobody who is
 * handed the page can tell, but fetch-probe.S can.
 *
 * Scan on /kernel/mm/fetch looks at every page and names the ones that may
 * not be run. fetch_scan=1 does so once after the boot. Both only report.
 */
#define TAG "fetch-scan"
#include<defines.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<irqflags.h>
#include<mmu.h>
#include<kernel/core/boot.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/initdata.h>
#include<kernel/core/kernel.h>
#include<kernel/core/log.h>
#include<kernel/ipc/ipcbus.h>
#include<kernel/mm/cache.h>
#include<kernel/mm/fault.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/page.h>
#include<kernel/mm/tlb.h>
#include<kernel/mm/unusable.h>
#include<kernel/task/sync.h>
#include<kernel/task/workqueue.h>
#include<kernel/time/timer.h>
#include"fetch-scan.h"

/* With interrupts masked for so many at a time. */
#define SCAN_BATCH 32U
#define SCAN_FETCH_AT 0x7f8U
#define SCAN_LOG_RUNS 32U
#define SCAN_BRK 0xd4200000U

static uint32_t scan_at_boot;
static mutex scan_lock=mutex_initiator("fetch-scan");
static fetch_scan scan;

REGISTER_CMDLINE(fetch_scan){
	.key="fetch_scan=",.type=cmd_cb_unsigned,
	.target.uint32=&scan_at_boot,.val_len=sizeof(scan_at_boot),
	.min.uint32=0,.max.uint32=1,
};

void fetch_scan_add(fetch_scan*to,uint64_t base,fetch_result result){
	fetch_scan_run*last=to->run_count?&to->runs[to->run_count-1U]:NULL;
	to->pages++;
	if(result==FETCH_RUNS)return;
	if(result==FETCH_REFUSED)to->refused++;
	else to->unknown++;
	if(last&&last->result==result&&last->base+last->pages*PAGE_SIZE==base){
		last->pages++;
		return;
	}
	if(to->run_count==FETCH_SCAN_RUNS){
		to->dropped++;
		return;
	}
	to->runs[to->run_count++]=(fetch_scan_run){.base=base,.pages=1,.result=result};
}

/*
 * The window is mapped to our own page once, and only its addresses change.
 * Mapping each page the usual way would count it as used by the kernel, while
 * it may be freed and given to someone else at any time.
 */
static void window_move(const fetch_window*window,bool el0,uint64_t phys,size_t pages,bool own){
	table_desc**entries=window->entries+(el0?FETCH_WINDOW_PAGES:0);
	for(unsigned stage=0;stage<2;stage++){
		for(size_t i=0;i<pages;i++){
			table_desc want=window->entry[el0];
			if(!own)want.page=ADDR_TO_PAGE(phys+i*PAGE_SIZE);
			entries[i]->value=stage?want.value:0;
			cache_wb_data(entries[i],sizeof(*entries[i]));
		}
		mem_barrier();
		if(!stage)arch_flush_tlb_all();
	}
}

void fetch_window_close(fetch_window*window){
	if(window->mapped)(void)mm_unmap_virt((uintn_t)window->at,window->mapped);
	arch_flush_tlb_all();
	if(window->own)free_page(window->own);
	vfree(window->at);
	free(window->entries);
	memzero(window,sizeof(*window));
}

int fetch_window_open(fetch_window*window){
	const memory_map_flags flags={.num=MEM_FLAG_ROX};
	uint32_t*code;
	int r=0;
	memzero(window,sizeof(*window));
	window->at=vmalloc(FETCH_WINDOW);
	window->own=alloc_page();
	window->entries=zalloc(2U*FETCH_WINDOW_PAGES*sizeof(*window->entries));
	if(!window->at||!window->own||!window->entries){
		fetch_window_close(window);
		return ENOMEM;
	}
	code=page_to_virt(window->own);
	for(size_t i=0;i<PAGE_SIZE/sizeof(*code);i++)code[i]=SCAN_BRK;
	cache_inv_ins(code,PAGE_SIZE);
	for(;window->mapped<FETCH_WINDOW;window->mapped+=PAGE_SIZE){
		mem_type type=window->mapped<FETCH_WINDOW/2U?MEM_KERNEL:MEM_USER_CODE;
		if((r=mm_map_virt_to_phy((uintn_t)window->at+window->mapped,page_to_phys(window->own),PAGE_SIZE,type,flags)))break;
	}
	for(size_t i=0;!r&&i<2U*FETCH_WINDOW_PAGES;i++){
		uint8_t level;
		size_t el0=i/FETCH_WINDOW_PAGES;
		table_desc*entry=mmu_lookup_map((uintn_t)window->at+(i+el0)*PAGE_SIZE,&level);
		if(!entry||level!=3)r=EFAULT;
		else window->entries[i]=entry,window->entry[el0]=*entry;
	}
	if(r)fetch_window_close(window);
	return r;
}

static fetch_result scan_one(uintn_t address,bool el0){
	fetch_probe probe={0};
	arm64_fetch_probe(address,el0,&probe);
	return fetch_probe_result(&probe,address,el0);
}

/*
 * Both levels may be refused apart. Our own page, all BRK should a breakpoint
 * not stop what it is set on, is tried first on the same CPU each time:
 * without breakpoints the memory would run.
 */
static int scan_level(const fetch_window*window,uint64_t phys,size_t pages,bool el0,uint8_t*results){
	uintn_t base=(uintn_t)window->at+(el0?FETCH_WINDOW/2U:0),own_at=base+FETCH_WINDOW_PAGES*PAGE_SIZE;
	int r=0;
	window_move(window,el0,phys,pages,false);
	for(size_t i=0;!r&&i<pages;i+=SCAN_BATCH){
		uintn_t irqs=arch_local_irq_save();
		if(scan_one(own_at+SCAN_FETCH_AT,el0)!=FETCH_RUNS)r=ENOTSUP;
		else for(size_t at=i;at<MIN(pages,i+SCAN_BATCH);at++){
			fetch_result result=scan_one(base+at*PAGE_SIZE+SCAN_FETCH_AT,el0);
			if(result!=FETCH_RUNS&&results[at]!=FETCH_REFUSED)results[at]=(uint8_t)result;
		}
		arch_local_irq_restore(irqs);
	}
	window_move(window,el0,0,pages,true);
	return r;
}

int fetch_scan_range(fetch_scan*to,const fetch_window*window,uint64_t base,uint64_t size){
	uintn_t at=(uintn_t)base,end=(uintn_t)(base+size);
	size_t length;
	/* What the old system kept is mapped nowhere, and goes to nobody. */
	while(!to->error&&at<end&&(length=mm_usable_next(&at,end))){
		for(size_t off=0,pages;!to->error&&off<length;off+=pages*PAGE_SIZE){
			uint8_t results[FETCH_WINDOW_PAGES];
			pages=MIN((length-off)/PAGE_SIZE,FETCH_WINDOW_PAGES);
			memset(results,FETCH_RUNS,sizeof(results));
			for(unsigned el0=0;!to->error&&el0<2;el0++)to->error=scan_level(window,at+off,pages,el0,results);
			for(size_t i=0;!to->error&&i<pages;i++)fetch_scan_add(to,at+off+i*PAGE_SIZE,(fetch_result)results[i]);
		}
		at+=length;
	}
	return to->error;
}

static void scan_report(void){
	if(scan.error){
		log_warn("cannot tell whether memory may be run: %s",strerror(scan.error));
		return;
	}
	log_info("%llu pages looked at in %llu ms: %llu may not be run, %llu unknown, in %u runs%s",
		(unsigned long long)scan.pages,(unsigned long long)scan.milliseconds,(unsigned long long)scan.refused,
		(unsigned long long)scan.unknown,scan.run_count,scan.dropped?" and more":"");
	for(unsigned i=0;i<MIN(scan.run_count,SCAN_LOG_RUNS);i++)log_warn("0x%llx: %llu pages %s",(unsigned long long)scan.runs[i].base,
		(unsigned long long)scan.runs[i].pages,scan.runs[i].result==FETCH_REFUSED?"may not be run":"cannot be told");
}

/* A worker has the kernel's root; a task's may keep EL0 out of the window (see fmr_measure_now()). */
static void scan_work_fn(work_struct*work){
	static const mem_type types[]={MEM_HEAP,MEM_KERNEL};
	uint64_t start=timer_read_milliseconds();
	fetch_window window;
	memory_map item;
	(void)work;
	memzero(&scan,sizeof(scan));
	scan.error=fetch_window_open(&window);
	if(!scan.error){
		for(unsigned type=0;type<ARRAY_SIZE(types);type++)
			for(size_t id=0;!scan.error&&mm_get_phy_map_item(&item,types[type],id);id++)
				(void)fetch_scan_range(&scan,&window,item.base,item.size);
		fetch_window_close(&window);
	}
	scan.milliseconds=timer_read_milliseconds()-start;
	scan_report();
}
static DECLARE_WORK(scan_work,scan_work_fn);

static int scan_write(ipcbus_writer*w){
	ipcbus_write_map_begin(w);
	ipcbus_write_key(w,"pages");ipcbus_write_int(w,scan.pages);
	ipcbus_write_key(w,"refused");ipcbus_write_int(w,scan.refused);
	ipcbus_write_key(w,"unknown");ipcbus_write_int(w,scan.unknown);
	ipcbus_write_key(w,"milliseconds");ipcbus_write_int(w,scan.milliseconds);
	ipcbus_write_key(w,"error");ipcbus_write_int(w,scan.error);
	ipcbus_write_key(w,"dropped");ipcbus_write_int(w,scan.dropped);
	ipcbus_write_key(w,"runs");ipcbus_write_array_begin(w);
	for(unsigned i=0;i<scan.run_count;i++){
		ipcbus_write_map_begin(w);
		ipcbus_write_key(w,"base");ipcbus_write_int(w,scan.runs[i].base);
		ipcbus_write_key(w,"pages");ipcbus_write_int(w,scan.runs[i].pages);
		ipcbus_write_key(w,"refused");ipcbus_write_bool(w,scan.runs[i].result==FETCH_REFUSED);
		ipcbus_write_map_end(w);
	}
	ipcbus_write_array_end(w);
	ipcbus_write_map_end(w);
	return w->error;
}

static int scan_call(ipcbus_kcall*call,void*priv){
	ipcbus_writer writer;
	const void*data;
	size_t length;
	int r;
	(void)priv;
	ipcbus_writer_init(&writer,NULL,0);
	mutex_lock_uninterruptible(&scan_lock);
	(void)schedule_work(&scan_work);
	(void)flush_work(&scan_work);
	r=scan_write(&writer);
	mutex_unlock(&scan_lock);
	if(!r)r=ipcbus_writer_finish(&writer,&data,&length);
	if(!r)r=ipcbus_kcall_reply(call,data,length);
	ipcbus_writer_fini(&writer);
	return r;
}

static void scan_boot_fn(work_struct*work){
	(void)work;
	while(kernel_boot_wait_completed(60000)==ETIMEDOUT);
	mutex_lock_uninterruptible(&scan_lock);
	(void)schedule_work(&scan_work);
	(void)flush_work(&scan_work);
	mutex_unlock(&scan_lock);
}
static DECLARE_WORK(scan_boot,scan_boot_fn);

static void fetch_scan_init(void){
	ipcbus_kmethod*method;
	int r=ipcbus_kmethod_create_group("/kernel/mm/fetch","Scan",0,0,0700,scan_call,NULL,&method);
	if(r)log_error("Scan is not available: %s",strerror(r));
	if(scan_at_boot)(void)schedule_work(&scan_boot);
}
REGISTER_PROBE_INIT(fetch_scan_init);
