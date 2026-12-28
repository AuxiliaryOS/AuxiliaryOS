/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Whether all of our memory may be run. A page that was lent away and came
 * back without that right reads and writes like any other, and a hypervisor
 * need not report a fetch from it: Gunyah goes on with the next instruction,
 * so a program with such a page loses all of its code there. Nobody who is
 * handed the page can tell, but fetch-probe.S can.
 *
 * Scan on /kernel/mm/fetch looks at every page and names the ones that may
 * not be run. fetch_scan=1 does so once after the boot, 2 when the devices
 * have stopped for the next EFI system, which finds the answer in a variable
 * (fetch-handoff.h). These only report. 4 also keeps such memory from that
 * system: it is reserved when the loader exits the boot services, which then
 * has to read the memory map again, and nothing is started when that cannot
 * be done. The numbers add up. Nothing is looked at unless asked for, as it
 * takes seconds.
 */
#define TAG "fetch-scan"
#include<defines.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<irqflags.h>
#include<mmu.h>
#include<fetch-handoff.h>
#include<kernel/core/boot.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/initdata.h>
#include<kernel/core/kernel.h>
#include<kernel/core/kexec.h>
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

#define SCAN_AFTER_BOOT 1U
#define SCAN_AT_HANDOFF 2U
#define SCAN_WITHHOLD 4U
#define SCAN_FETCH_AT 0x7f8U
#define SCAN_LOG_RUNS 32U
#define SCAN_BRK 0xd4200000U

static uint32_t scan_when;
static mutex scan_lock=mutex_initiator("fetch-scan");
static fetch_scan scan;
/* Opened when first needed, and kept: a handoff cannot allocate. */
static fetch_window scan_window;

REGISTER_CMDLINE(fetch_scan){
	.key="fetch_scan=",.type=cmd_cb_unsigned,
	.target.uint32=&scan_when,.val_len=sizeof(scan_when),
	.min.uint32=0,.max.uint32=SCAN_AFTER_BOOT|SCAN_AT_HANDOFF|SCAN_WITHHOLD,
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

static void put(uint8_t*at,uint64_t value,unsigned bytes){
	for(unsigned i=0;i<bytes;i++)at[i]=(uint8_t)(value>>(8U*i));
}

void fetch_scan_encode(const fetch_scan*from,uint8_t*record){
	unsigned count=MIN(from->run_count,FETCH_HANDOFF_RUNS);
	memzero(record,FETCH_HANDOFF_SIZE);
	put(record,FETCH_HANDOFF_MAGIC,4);
	put(record+4,1,2);
	put(record+6,count,2);
	put(record+8,from->pages,8);
	put(record+16,from->refused,8);
	put(record+24,from->unknown,8);
	put(record+32,from->milliseconds,4);
	put(record+36,(uint32_t)from->error,4);
	put(record+40,from->dropped+from->run_count-count,4);
	put(record+44,from->levels,4);
	for(unsigned i=0;i<count;i++){
		uint8_t*at=record+64U+i*16U;
		put(at,from->runs[i].base,8);
		put(at+8,from->runs[i].pages,4);
		put(at+12,from->runs[i].result,4);
	}
}

void fetch_window_close(fetch_window*window){
	if(window->mapped)(void)mm_unmap_virt((uintn_t)window->at,window->mapped);
	arch_flush_tlb_all();
	if(window->own)free_page(window->own);
	vfree(window->area);
	memzero(window,sizeof(*window));
}

int fetch_window_open(fetch_window*window){
	const memory_map_flags flags={.num=MEM_FLAG_ROX};
	uint32_t*code;
	int r=0;
	memzero(window,sizeof(*window));
	window->area=vmalloc(FETCH_WINDOW+PAGE_SIZE);
	window->own=alloc_page();
	if(!window->area||!window->own){
		fetch_window_close(window);
		return ENOMEM;
	}
	window->at=(uint8_t*)round_up((uintn_t)window->area,2U*PAGE_SIZE);
	code=page_to_virt(window->own);
	for(size_t i=0;i<PAGE_SIZE/sizeof(*code);i++)code[i]=SCAN_BRK;
	cache_inv_ins(code,PAGE_SIZE);
	for(;window->mapped<FETCH_WINDOW;window->mapped+=PAGE_SIZE){
		mem_type type=window->mapped<FETCH_WINDOW/2U?MEM_KERNEL:MEM_USER_CODE;
		if((r=mm_map_virt_to_phy((uintn_t)window->at+window->mapped,page_to_phys(window->own),PAGE_SIZE,type,flags)))break;
	}
	for(unsigned el0=0;!r&&el0<2;el0++){
		uint8_t level;
		table_desc*entry=mmu_lookup_map((uintn_t)window->at+el0*FETCH_WINDOW/2U,&level);
		if(!entry||level!=3)r=EFAULT;
		else window->entry[el0]=entry,window->own_entry[el0]=*entry;
	}
	if(r)fetch_window_close(window);
	return r;
}

/*
 * Only the entry of the window changes. Mapping each page the usual way would
 * count it as used by the kernel, while it may be freed and given to someone
 * else at any time.
 *
 * Our own page, all BRK should a breakpoint not stop what it is set on, is
 * tried first on the same CPU each time: without breakpoints the memory would
 * run.
 */
static int scan_batch(fetch_window*window,table_desc first,size_t pages,bool el0){
	uintn_t at=(uintn_t)window->at+(el0?FETCH_WINDOW/2U:0)+SCAN_FETCH_AT,irqs;
	uint64_t*entry=&window->entry[el0]->value;
	int r=0;
	memzero(window->probes,pages*sizeof(window->probes[0]));
	irqs=arch_local_irq_save();
	arm64_fetch_probe_pages(at,el0,window->probes,entry,window->own_entry[el0].value,1);
	if(fetch_probe_result(window->probes,at,el0)!=FETCH_RUNS)r=ENOTSUP;
	else{
		memzero(window->probes,sizeof(window->probes[0]));
		arm64_fetch_probe_pages(at,el0,window->probes,entry,first.value,pages);
	}
	arch_local_irq_restore(irqs);
	return r;
}

/* Nothing of the last page may stay behind, here or on another CPU that guessed at the address. */
static void window_reset(fetch_window*window,bool el0){
	window->entry[el0]->value=0;
	mem_barrier();
	arch_flush_tlb_all();
	window->entry[el0]->value=window->own_entry[el0].value;
	mem_barrier();
}

int fetch_scan_begin(fetch_scan*to,fetch_window*window){
	memzero(to,sizeof(*to));
	/* EL0 is kept out of our addresses in some tables */
	for(unsigned el0=0;el0<2;el0++)
		if(!scan_batch(window,window->own_entry[el0],1,el0))to->levels|=1U<<el0;
	if(!to->levels)to->error=ENOTSUP;
	return to->error;
}

int fetch_scan_range(fetch_scan*to,fetch_window*window,uint64_t base,uint64_t size){
	uintn_t at=(uintn_t)base,end=(uintn_t)(base+size);
	size_t length;
	/* What the old system kept is mapped nowhere, and goes to nobody. */
	while(!to->error&&at<end&&(length=mm_usable_next(&at,end))){
		for(size_t off=0,pages;!to->error&&off<length;off+=pages*PAGE_SIZE){
			fetch_result results[FETCH_WINDOW_BATCH]={0};
			pages=MIN((length-off)/PAGE_SIZE,FETCH_WINDOW_BATCH);
			/* Both levels may be refused apart. */
			for(unsigned el0=0;!to->error&&el0<2;el0++){
				uintn_t fetch=(uintn_t)window->at+(el0?FETCH_WINDOW/2U:0)+SCAN_FETCH_AT;
				table_desc first=window->own_entry[el0];
				if(!(to->levels&(1U<<el0)))continue;
				first.page=ADDR_TO_PAGE(at+off);
				to->error=scan_batch(window,first,pages,el0);
				for(size_t i=0;!to->error&&i<pages;i++){
					fetch_result result=fetch_probe_result(&window->probes[i],fetch,el0);
					if(result!=FETCH_RUNS&&results[i]!=FETCH_REFUSED)results[i]=result;
				}
			}
			for(size_t i=0;!to->error&&i<pages;i++)fetch_scan_add(to,at+off+i*PAGE_SIZE,results[i]);
		}
		at+=length;
	}
	for(unsigned el0=0;el0<2;el0++)window_reset(window,el0);
	return to->error;
}

static void scan_all(void){
	static const mem_type types[]={MEM_HEAP,MEM_KERNEL};
	uint64_t start=timer_read_milliseconds();
	memory_map item;
	(void)fetch_scan_begin(&scan,&scan_window);
	for(unsigned type=0;type<ARRAY_SIZE(types);type++)
		for(size_t id=0;!scan.error&&mm_get_phy_map_item(&item,types[type],id);id++)
			(void)fetch_scan_range(&scan,&scan_window,item.base,item.size);
	scan.milliseconds=timer_read_milliseconds()-start;
}

static void scan_report(void){
	if(scan.error){
		log_warn("cannot tell whether memory may be run: %s",strerror(scan.error));
		return;
	}
	log_info("%llu pages looked at for%s%s in %llu ms: %llu may not be run, %llu unknown, in %u runs%s",(unsigned long long)scan.pages,
		scan.levels&1U?" EL1":"",scan.levels&2U?" EL0":"",(unsigned long long)scan.milliseconds,(unsigned long long)scan.refused,
		(unsigned long long)scan.unknown,scan.run_count,scan.dropped?" and more":"");
	for(unsigned i=0;i<MIN(scan.run_count,SCAN_LOG_RUNS);i++)log_warn("0x%llx: %llu pages %s",(unsigned long long)scan.runs[i].base,
		(unsigned long long)scan.runs[i].pages,scan.runs[i].result==FETCH_REFUSED?"may not be run":"cannot be told");
}

/* There is room for few ranges: the last one goes over all that is left, good memory in between included. */
int fetch_scan_withhold(const fetch_scan*from,int(*reserve)(uint64_t base,uint64_t size),fetch_scan_owned owned,void*context){
	int first=0;
	/* The memory map tells what the loader has as the loader's, reserved or not. */
	for(unsigned i=0;i<from->run_count;i++)
		if(owned(from->runs[i].base,from->runs[i].pages*PAGE_SIZE,context))return EBUSY;
	for(unsigned i=0;i<from->run_count;i++){
		const fetch_scan_run*run=&from->runs[i],*last=run;
		int r;
		if(i==FETCH_WITHHOLD_RANGES-1U)last=&from->runs[from->run_count-1U];
		if((r=reserve(run->base,last->base+last->pages*PAGE_SIZE-run->base))&&!first)first=r;
		if(last!=run)break;
	}
	return !first&&from->dropped?E2BIG:first;
}

static int scan_open(void){
	return scan_window.at?0:fetch_window_open(&scan_window);
}

/* A worker has the kernel's root; a task's may keep EL0 out of the window (see fmr_measure_now()). */
static void scan_work_fn(work_struct*work){
	int r=scan_open();
	(void)work;
	if(!r)scan_all();
	else{
		memzero(&scan,sizeof(scan));
		scan.error=r;
	}
	scan_report();
}
static DECLARE_WORK(scan_work,scan_work_fn);

bool arm64_fetch_scan_at_handoff(void){
	return scan_when&SCAN_AT_HANDOFF;
}

void arm64_fetch_scan_handoff(uint8_t*record){
	if(scan_window.at)scan_all();
	else{
		memzero(&scan,sizeof(scan));
		scan.error=ENODEV;
	}
	scan_report();
	fetch_scan_encode(&scan,record);
}

int arm64_fetch_scan_withhold(fetch_scan_owned owned,void*context){
	int r;
	if(!(scan_when&SCAN_WITHHOLD))return 0;
	if(!scan_window.at){
		log_warn("cannot tell whether memory may be run: %s",strerror(ENODEV));
		return 0;
	}
	scan_all();
	scan_report();
	if((r=fetch_scan_withhold(&scan,kexec_reserve_physical,owned,context)))
		log_error("memory that may not be run cannot be kept from the next OS: %s",strerror(r));
	return r;
}

static int scan_write(ipcbus_writer*w){
	ipcbus_write_map_begin(w);
	ipcbus_write_key(w,"pages");ipcbus_write_int(w,scan.pages);
	ipcbus_write_key(w,"refused");ipcbus_write_int(w,scan.refused);
	ipcbus_write_key(w,"unknown");ipcbus_write_int(w,scan.unknown);
	ipcbus_write_key(w,"milliseconds");ipcbus_write_int(w,scan.milliseconds);
	ipcbus_write_key(w,"error");ipcbus_write_int(w,scan.error);
	ipcbus_write_key(w,"levels");ipcbus_write_int(w,scan.levels);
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
	int r;
	(void)work;
	mutex_lock_uninterruptible(&scan_lock);
	if((r=scan_open()))log_error("no window to look at memory through: %s",strerror(r));
	mutex_unlock(&scan_lock);
	if(!(scan_when&SCAN_AFTER_BOOT))return;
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
	if(scan_when)(void)schedule_work(&scan_boot);
}
REGISTER_PROBE_INIT(fetch_scan_init);
