/*
 *
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * CPU functions
 *
 */

#define TAG "cpu"
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<path.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include<stdio.h>
#include<libfdt.h>
#include<kernel/core/fdt.h>
#include<kernel/core/irq.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/log.h>
#include<kernel/core/of.h>
#include<kernel/mm/cache.h>
#include<kernel/core/spinlock.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/core/kernel.h>
#include<kernel/mm/memory.h>
#include<kernel/time/timer.h>
#include<kernel/task/context.h>
#include<kernel/task/task.h>
#include<kernel/task/workqueue.h>
#if defined(__aarch64__)
#include<mitigations.h>
#include<mmu.h>
#endif
#include<kernel/task/task-api.h>
#include<kernel/core/driver.h>
#include<kernel/soc/cpu.h>
#include<platform.h>

static uint32_t max_boot_cpus=UINT32_MAX;

REGISTER_EARLY_CMDLINE(maxcpus){
	.key="maxcpus=",
	.type=cmd_cb_unsigned,
	.target.uint32=&max_boot_cpus,
	.val_len=sizeof(max_boot_cpus),
	.max.uint32=UINT32_MAX,
};

#if defined(__aarch64__)
#include<cpu-identity.h>
#include<secondary.h>
#endif

cpu*cpus_virt_map[PAGE_SIZE/sizeof(cpu*)] cdecl_attr(aligned(PAGE_SIZE));
cpu*cpus_phys_map[PAGE_SIZE/sizeof(cpu*)] cdecl_attr(aligned(PAGE_SIZE));
static int cpu_errno[PAGE_SIZE/sizeof(cpu*)];
static bool cpu_start_busy;

#if !defined(__aarch64__)
cpu*cpu_get_by_id(uintn_t cpu_id,cpu**map){
	size_t i;
	cpu*c;
	if(unlikely(!map))return NULL;
	cpu_id&=U(0x00FFFFFF);
	for(i=0;i<ARRAYLEN(cpus_virt_map);i++){
		if(!(c=map[i]))continue;
		if(((uintn_t)c->cpu_id&U(0x00FFFFFF))==cpu_id)return c;
	}
	return NULL;
}
#endif

int*__errno_location(void){
	cpu*c=cpu_get_current();
	if(c&&c->task&&!c->irq_frame)return &c->task->errno_value;
	size_t index=c?c->index:0;
	if(unlikely(index>=ARRAYLEN(cpu_errno)))index=0;
	return &cpu_errno[index];
}

cpu*cpu_get_current(void){
	/* Firmware owns the thread pointer until the kernel takes control. */
	if (unlikely(!kernel_running))
		return NULL;
	cpu*c=arch_get_cpu_pointer();
	if(likely(c))return c;
	return cpu_get_by_id(cpu_get_number(),cpus_virt_map);
}

/* Each section opens and closes on one CPU, even across a switch, so the count stays per CPU. */
void cpu_atomic_enter(void){
	cpu*c=cpu_get_current();
	if(likely(c))c->atomic_depth++;
}

void cpu_atomic_exit(void){
	cpu*c=cpu_get_current();
	if(likely(c)&&c->atomic_depth)c->atomic_depth--;
}

static bool check_primary_cpu(){
	cpu*c;
	return !(c=cpu_get_current())||c->index==0;
}

int cpu_set_stack(cpu*cpu,void*stack,size_t length){
	uintn_t phys;
	memory_map_flags flags={.num=MEM_FLAG_RW};
	if(unlikely(!cpu||cpu->status==CPU_INVALID))RET(EINVAL);
	if(unlikely(!check_primary_cpu()))RET(EPERM);
	if(unlikely((stack==NULL)==(length>0)))RET(EINVAL);
	if(unlikely((uintn_t)stack%PAGE_SIZE!=0))RET(EINVAL);
	if(unlikely(length%PAGE_SIZE!=0))RET(EINVAL);
	if(cpu->stack_virt_mem)kvfree(cpu->stack_virt_mem);
	if(stack){
		phys=mm_virt_to_phys((uintn_t)stack);
		if(phys==UINTN_MAX)phys=mm_map_kernel_phy_block(
			(uintn_t)stack,length,MEM_KERNEL,flags
		);
		if(phys==0)phys=(uintn_t)stack;
		cpu->stack_size=length;
		cpu->stack_virt_mem=(void*)stack;
		cpu->stack_virt_start=cpu->stack_virt_mem+cpu->stack_size;
		cpu->stack_phys_mem=(void*)phys;
		/* The pages may be apart: a CPU starts on the top one. */
		uintn_t top=mm_virt_to_phys((uintn_t)stack+length-PAGE_SIZE);
		cpu->stack_phys_start=top==UINTN_MAX?
			cpu->stack_phys_mem+cpu->stack_size:(void*)(uintn_t)(top+(uintn_t)PAGE_SIZE);
	}else{
		cpu->stack_size=0;
		cpu->stack_virt_mem=NULL;
		cpu->stack_virt_start=NULL;
		cpu->stack_phys_mem=NULL;
		cpu->stack_phys_start=NULL;
	}
	RET(0);
}

int cpu_alloc_stack(cpu*cpu,size_t length){
	int r;
	void*stack;
	if(unlikely(!check_primary_cpu()))RET(EPERM);
	if(unlikely(length%PAGE_SIZE!=0))RET(EINVAL);
	stack=mm_stack_alloc(length);
	if(!stack)RET(ENOMEM);
	memset(stack,0xCC,length);
	r=cpu_set_stack(cpu,stack,length);
	if(unlikely(r!=0))kvfree(stack);
	return r;
}

cpu*cpus_alloc_cpu(uintn_t cpu_id){
	cpu*c;
	size_t i,index=SIZE_MAX;
	if(unlikely(!check_primary_cpu()))EPRET(EPERM);
	for(i=0;i<ARRAYLEN(cpus_virt_map);i++){
		if(!cpus_virt_map[i]){
			if(index==SIZE_MAX)index=i;
			continue;
		}
		if(cpus_virt_map[i]->cpu_id==cpu_id)
			EPRET(EALREADY);
	}
	if(index==SIZE_MAX)EPRET(ENOSPC);
	PANIC_IF(index>=CPU_MAX_COUNT,
		"CPU count exceeds %u-bit IPI mask",CPU_MAX_COUNT);
	if(!(c=zalloc(sizeof(cpu))))EPRET(ENOMEM);
	c->index=index;
	c->cpu_id=cpu_id;
	c->status=CPU_STOPPED;
	c->numa_nid=-1;
	uintn_t phys=mm_virt_to_phys((uintn_t)c);
	if(unlikely(phys==UINTN_MAX))phys=(uintn_t)c;
	cpus_virt_map[index]=c;
	cpus_phys_map[index]=(void*)phys;
	return c;
}

void cpus_init_boot(void){
	cpu*c;
	uintn_t cpu_id=cpu_get_id();
	uintn_t cpu_num=cpu_get_number();
	/* The reset value is architecturally unknown; establish the fallback. */
	arch_set_cpu_pointer(NULL);
	memzero(cpus_phys_map,sizeof(cpus_phys_map));
	memzero(cpus_virt_map,sizeof(cpus_virt_map));
	log_printf(LOG_INFO,"Booting kernel on CPU 0x%010"FMT_HN" [CPUID: %"FMT_HN"]",cpu_num,cpu_id);
	c=cpus_alloc_cpu(cpu_num);
	PANIC_IF(!c,"Allocate Boot CPU failed");
	arch_set_cpu_pointer(c);
	cpu_set_stack(c,&setupstack_start,KERNEL_STACK_SIZE);
	c->stack_limit=c->stack_virt_mem;
	c->status=CPU_RUNNING;
}

#if defined(__aarch64__)
/* The CPU this runs on cannot join the others. */
static noreturn void cpu_refuse(cpu*c){
	cpu_ops*ops=cpu_ops_lookup(c->ops);
	__atomic_store_n(&c->status,CPU_FAILED,__ATOMIC_RELEASE);
	if(ops&&ops->cpu_off)ops->cpu_off(c);
	cpu_freeze();
}
#endif

void cpus_init_secondary(cpu*cpu){
	uintn_t cpu_id=cpu_get_id();
	uintn_t cpu_num=cpu_get_number();
	/* It may have stopped on the stack of a task; it runs on its own again. */
	cpu->stack_limit=cpu->stack_virt_mem;
	/* Do this before any helper asks which CPU is executing. */
	arch_set_cpu_pointer(cpu);
	#if defined(__aarch64__)
	/* Cache maintenance strides by the smallest line any CPU has, programs get what every CPU has. */
	if(!arm_cache_type_note())cpu_refuse(cpu);
	arm_hwcap_note();
	arm_cpu_identity_note();
	arm64_mmu_note_cpu();
	arm64_mitigations_cpu_init();
	#endif
	log_printf(LOG_INFO,"Booting secondary CPU 0x%010"FMT_HN" [CPUID: %"FMT_HN"]",cpu_num,cpu_id);
	__atomic_store_n(&cpu->status,CPU_RUNNING,__ATOMIC_SEQ_CST);
}

int cpus_probe_fdt(void){
	cpu*c;
	uint64_t base;
	int cpus,off,len;
	bool existing;
	const char*str;
	cpus=of_path_offset(fdt_address,"/cpus");
	if(cpus==-FDT_ERR_NOTFOUND)RET(0);
	if(unlikely(cpus<0))r_log_warn(
		cpus,"load cpus from device tree failed: %s",
		fdt_strerror(cpus)
	);
	if((off=fdt_first_subnode(fdt_address,cpus))>=0)do{
		if(!fdt_is_enabled(fdt_address,off))continue;
		str=fdt_stringlist_get(fdt_address,off,"device_type",0,&len);
		if(!str||len<=0||strncmp(str,"cpu",len)!=0)continue;
		if(!fdt_get_reg_with_parent(fdt_address,off,cpus,0,&base,NULL))continue;
		#if defined(__arm__)
		/* ARM32's secondary entry is a holding loop until SMP is implemented. */
		if((uintn_t)base!=cpu_get_number())continue;
		#endif
		existing=(c=cpu_get_by_id((uintn_t)base,cpus_virt_map))!=NULL;
		if(!existing&&!(c=cpus_alloc_cpu(base)))continue;
		if(!(str=fdt_get_name(fdt_address,off,&len)))
			str="unknown",len=strlen(str);
		log_verbose("found cpu %*s with id 0x%010"FMT_H64,len,str,base);
		if((str=fdt_stringlist_get(fdt_address,off,"enable-method",0,&len)))
			strncpy(c->ops,str,MIN(len,sizeof(c->ops)-1));
		#if defined(__riscv)
		else strcpy(c->ops,"riscv-sbi");
		#endif
		c->of.fdt=&fdt_address,c->of.node=off;
		if(!c->stack_virt_mem&&cpu_alloc_stack(c,KERNEL_STACK_SIZE)!=0){
			log_warn("allocate stack for cpu %"FMT_UN" failed",c->index);
			c->status=CPU_FAILED;
		}
	}while((off=fdt_next_subnode(fdt_address,off))>=0);
	RET(0);
}

cpu_ops*cpu_ops_lookup(const char*name){
	FOREACH_INITDATA(INITDATA_CPU_OPS,i){
		cpu_ops*ops=i.data->value;
		if(unlikely(!ops||!ops->name[0]))continue;
		if(strcmp(name,ops->name)==0)return ops;
	}
	return NULL;
}

static int cpus_pre_init(size_t*count,size_t*tostart){
	int r;
	size_t i;
	cpu_ops*ops;
	cpu*c,*current=cpu_get_current();
	if(unlikely(!current))RET(ENETDOWN);
	WARN_IF(current->index!=0,"Can not start all cpu from Non-BootCPU");
	if(count)(*count)=0;
	if(tostart)(*tostart)=0;
	for(i=0;i<ARRAYLEN(cpus_virt_map);i++){
		c=cpus_virt_map[i];
		if(!c||c==current)continue;
		if(c->index>=max_boot_cpus)continue;
		if(c->status==CPU_INVALID)continue;
		if(count)(*count)++;
		WARN_IF(
			c->status==CPU_FAILED,
			"CPU %"FMT_UN" in failed status",
			c->index
		);
		if(c->status!=CPU_STOPPED)continue;
		if(unlikely(!c->ops[0]))EDONE(log_warn(
			"No CPU ops for CPU %"FMT_UN,
			c->index
		));
		if(unlikely(!(ops=cpu_ops_lookup(c->ops))))EDONE(log_warn(
			"CPU ops %s not found for CPU %"FMT_UN,
			c->ops,c->index
		));
		if(unlikely(!ops->cpu_on))EDONE(log_warn(
			"No CPU boot ops in %s for CPU %"FMT_UN,
			c->ops,c->index
		));
		if(ops->cpu_init)r=ops->cpu_init(c);
		else r=0;
		if(unlikely(r!=0))EDONE(log_warn(
			"Initialize CPU %"FMT_UN" failed: %s",
			c->index,strerror(r)
		));
		if(tostart)(*tostart)++;
		continue;
		done:
		c->status=CPU_FAILED;
	}
	RET(0);
}

static void cpus_publish_startup_state(void){
	size_t i;
	cpu*c;
	/*
	 * The secondary entry searches this physical map before enabling its
	 * cache or MMU. Publish every object first and the pointer map last so a
	 * non-coherent observer can never follow a pointer to stale startup data.
	 */
	for(i=0;i<ARRAYLEN(cpus_virt_map);i++){
		c=cpus_virt_map[i];
		if(!c)continue;
		/*
		 * The secondary uses this stack through its physical alias before
		 * enabling coherency. Do not leave the boot CPU's 0xCC stack fill
		 * dirty, or a later eviction can overwrite its early call frames.
		 */
		if(c->stack_virt_mem&&c->stack_size)
			cache_wb_data(c->stack_virt_mem,c->stack_size);
		cache_wb_data(c,sizeof(*c));
	}
	cache_wb_data(cpus_phys_map,sizeof(cpus_phys_map));
}

/* Milliseconds a CPU may take to start before that is told. */
#define CPU_START_SLOW_MS 200U
/* It takes a few. After this many it is asked to again, and then each so many. */
#define CPU_START_LATE_MS 50U
#define CPU_START_ASK_MS 500U
/* One each millisecond, and then the system goes on without it. */
#define CPU_START_LOOKS 5000U

/* The CPUs nobody waits for any more, but which may still come. */
static cpu*cpus_late[CPU_MAX_COUNT];

static void cpu_tell_online(cpu*c){
	FOREACH_INITDATA(INITDATA_CPU_ONLINE,item){
		void(*online)(cpu*)=item.data->value;
		online(c);
	}
}

static void cpus_late_worker(work_struct*work){
	(void)work;
	for(size_t i=0;i<ARRAYLEN(cpus_late);i++){
		cpu*c=__atomic_load_n(&cpus_late[i],__ATOMIC_SEQ_CST);
		if(!c||__atomic_load_n(&c->status,__ATOMIC_SEQ_CST)!=CPU_RUNNING)continue;
		if(!__atomic_exchange_n(&cpus_late[i],NULL,__ATOMIC_SEQ_CST))continue;
		log_warn("cpu %"FMT_UN" came late, and is used from now on",c->index);
		cpu_tell_online(c);
	}
}
static DECLARE_WORK(cpus_late_work,cpus_late_worker);

/* On the CPU itself, once it runs tasks: who started it may have given up. */
void cpu_joined(const cpu*c){
	if(unlikely(__atomic_load_n(&cpus_late[c->index],__ATOMIC_SEQ_CST)))schedule_work(&cpus_late_work);
}

/* It may have been stopped before anyone was told of it: who starts it anew sees to that. */
static void cpu_forget_late(const cpu*c){
	__atomic_store_n(&cpus_late[c->index],NULL,__ATOMIC_SEQ_CST);
}

/* The firmware was asked for it, and answered: wait until it is here, but look no more often than looks. */
static int cpu_await(cpu*c,const cpu_ops*ops,uint64_t asked,uint64_t answered,size_t looks){
	uint64_t looked=answered,longest=0;
	cpu_status status=CPU_STARTING;
	size_t i;
	int r;
	for(i=0;i<looks;i++){
		status=__atomic_load_n(&c->status,__ATOMIC_ACQUIRE);
		if(status==CPU_RUNNING||status==CPU_FAILED)
			break;
		if(unlikely(i%CPU_START_ASK_MS==CPU_START_LATE_MS)&&ops->cpu_on_again)
			ops->cpu_on_again(c,(unsigned)(looked-asked));
		msleep(1);
		uint64_t now=timer_read_milliseconds();
		longest=MAX(longest,now-looked);
		looked=now;
	}
	r=status==CPU_FAILED?ENOTSUP:i==looks?ETIMEDOUT:0;
	if(unlikely(r==ETIMEDOUT)){
		/* It finds this when it comes. If it came just now, one of the two sees to it. */
		__atomic_store_n(&cpus_late[c->index],c,__ATOMIC_SEQ_CST);
		if(__atomic_load_n(&c->status,__ATOMIC_SEQ_CST)==CPU_RUNNING&&
			__atomic_exchange_n(&cpus_late[c->index],NULL,__ATOMIC_SEQ_CST))r=0;
	}
	/* Which of the three it was: the firmware's answer, the CPU's way here, or a wait of ours. */
	if(unlikely(looked-asked>=CPU_START_SLOW_MS))log_warn(
		"cpu %"FMT_UN" took %"FMT_U64" ms to start: %"FMT_U64" ms in the firmware, "
		"then looked for %zu times, at most %"FMT_U64" ms apart",
		c->index,looked-asked,answered-asked,i,longest);
	return r;
}

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
int cpu_test_await(cpu*c,const cpu_ops*ops,size_t looks){
	uint64_t now=timer_read_milliseconds();
	int r;
	cpu_forget_late(c);
	r=cpu_await(c,ops,now,now,looks);
	if(!r)cpu_tell_online(c);
	return r;
}
#endif

int cpu_start(cpu*c){
	int r;
	uint64_t asked;
	cpu_ops*ops;
	if(unlikely(!c||!c->ops[0]||!c->stack_size))RET(EINVAL);
	if(unlikely(!(ops=cpu_ops_lookup(c->ops))||!ops->cpu_on))RET(ENOTSUP);
	if(__atomic_exchange_n(&cpu_start_busy,true,__ATOMIC_ACQUIRE))RET(EBUSY);
	cpu_status stopped=CPU_STOPPED;
	r=__atomic_compare_exchange_n(&c->status,&stopped,CPU_STARTING,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)?0:EBUSY;
	if(r){
		r=EBUSY;
		goto out;
	}
	cpu_forget_late(c);
	irq_prepare_cpu((unsigned)c->index);
	/* CPU_STARTING shares a cache line with the physical stack pointer. */
	cache_wb_data(c,sizeof(*c));
	#if defined(__aarch64__)
	arm64_secondary_prepare(c);
	#endif
	asked=timer_read_milliseconds();
	r=ops->cpu_on(c);
	if(unlikely(r!=0)){
		__atomic_store_n(&c->status,CPU_FAILED,__ATOMIC_RELEASE);
		goto out;
	}
	/*
	 * Match Linux ARM64 bring-up ordering: do not issue CPU_ON for another
	 * target until this one has acknowledged that it reached the kernel. This
	 * keeps only one PSCI request and early boot handshake in flight at once.
	 */
	r=cpu_await(c,ops,asked,timer_read_milliseconds(),CPU_START_LOOKS);
out:
	__atomic_store_n(&cpu_start_busy,false,__ATOMIC_RELEASE);
	/* Early providers discover boot CPUs when they probe. Late listeners can sleep. */
	if(!r&&sched_is_enabled())cpu_tell_online(c);
	return r;
}

static int cpus_do_start_all(size_t count,size_t*started){
	int r,last=0;
	size_t i,attempted=0;
	cpu*c,*current=cpu_get_current();
	if(unlikely(!current||!started))RET(ENETDOWN);
	WARN_IF(current->index!=0,"Can not start all cpu from Non-BootCPU");
	*started=0;
	cpus_publish_startup_state();
	for(i=0;i<ARRAYLEN(cpus_virt_map);i++){
		c=cpus_virt_map[i];
		if(attempted>=count)break;
		if(!c||c==current)continue;
		if(c->index>=max_boot_cpus)continue;
		if(c->status!=CPU_STOPPED)continue;
		if(unlikely(!c->ops[0]))continue;
		attempted++;
		r=cpu_start(c);
		if(unlikely(r!=0)){
			log_warn(
				"cpu %"FMT_UN" failed to come online: %s",
				c->index,strerror(r)
			);
			last=r;
			continue;
		}
		(*started)++;
	}
	if(unlikely(*started<count))RET(last?:ETIMEDOUT);
	return 0;
}

int cpus_start_all(void){
	int r;
	size_t count=0,tostart=0,started=0;
	if(max_boot_cpus!=UINT32_MAX)
		log_info("secondary CPU startup limited to %u CPUs",max_boot_cpus);
	if(WARN_WITH(
		!timer_is_initialized(),
		"Can not start all cpu when timer doese not initialized"
	))RET(ENOTSUP);
	r=cpus_pre_init(&count,&tostart);
	if(unlikely(r!=0))WARN_RET(r,"CPUs pre init failed: %s",strerror(r));
	#if defined(__aarch64__)
	/* PSCI has probed SMCCC by now; a missing conduit is final here. */
	arm64_mitigations_init();
	arm64_secondary_init();
	#endif
	tostart=MIN(tostart,max_boot_cpus?max_boot_cpus-1U:0U);
	if(count<=0||tostart<=0)RET(0);
	log_info(
		"starting %"FMT_S"/%"FMT_S" secondary cpus...",
		count,tostart
	);
	r=cpus_do_start_all(tostart,&started);
	log_info(
		"started %"FMT_S"/%"FMT_S" secondary cpus",
		started,tostart
	);
	if(unlikely(r!=0))WARN_RET(r,"CPUs all start failed: %s",strerror(r));
	return 0;
}
