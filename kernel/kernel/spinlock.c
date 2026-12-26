//
// Created by bigfoot on 2023/10/11.
//

#include<assert.h>
#include<defines.h>
#include<stddef.h>
#include<stdint.h>
#include<limits.h>
#include<stdbool.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/debugging.h>
#include<kernel/core/initdata.h>
#include<kernel/core/kernel.h>
#include<kernel/core/log.h>
#include<kernel/core/panic.h>
#include<kernel/core/sections.h>
#include<kernel/core/spinlock.h>
#include<kernel/core/irq.h>
#include<kernel/core/lockcheck.h>
#include<kernel/soc/cpu.h>
#include<platform.h>

static bool lock_enabled=false;

void spinlock_set_enabled(bool en){
	lock_enabled=en;
}

// parenthesised: with DEBUG_LOCKCHECK the name is also a macro
void (spinlock_init)(spinlock*s){
	s->val=0;
	s->cpu=UINTN_MAX;
#ifdef CONFIG_DEBUG_LOCKCHECK
	s->site=NULL;
#endif
	mem_barrier();
}

#ifdef CONFIG_DEBUG_LOCKCHECK
void spinlock_init_at(spinlock*s,const char*site){
	(spinlock_init)(s);
	s->site=site;
}
#endif

int spinlock_locked(spinlock*s){
	if(!lock_enabled)return 0;
	mem_barrier();
	return s->val;
}

int spinlock_trylock(spinlock*s){
	/*
	 * A lock is a real no-op before the scheduler/interrupt machinery is
	 * enabled.  Keep trylock's normal contract (zero means acquired) in
	 * that phase as well; callers must not silently skip protected work
	 * during early boot.
	 */
	if(!lock_enabled)return 0;
	cpu_atomic_enter();
	mem_barrier();
	int r=arch_spin_trylock(s);
	mem_barrier();
	if(!r){
#ifdef CONFIG_DEBUG_LOCKCHECK
		lockcheck_acquire(s,true,__builtin_return_address(0));
#endif
		s->cpu=(uintn_t)__builtin_return_address(0);
		if(cpu_get_current())cpu_get_current()->spinlock_depth++;
	}else cpu_atomic_exit();
	return r;
}

unsigned lock_progress_count;

#if defined(__aarch64__)
/*
 * CPUs that wait for each other's locks stop the whole system without a word,
 * and at best a watchdog resets it. So one that has waited for longer than any
 * lock is ever kept ends in a panic that names it, and any panic tells what
 * the other CPUs were waiting for. Who keeps a lock for output that is slow
 * by nature says so with lock_progress(), and the time begins anew: but that
 * may be anyone, not only who has this lock, so there is an end to it.
 */
#define LOCK_WAIT_DEPTH 4U
#define LOCK_STALL_MOST 6U	/* times the limit, progress or not */
/* EVNTEN, and an event at every 65536th count of CNTVCT_EL0 */
#define CNTKCTL_EVENTS UINT64_C(0xf4)
static uint32_t lock_stall_seconds=CONFIG_LOCK_STALL_SECONDS;
REGISTER_CMDLINE(lock_stall_timeout){
	.key="lock_stall_timeout=",	/* 0: wait for ever */
	.type=cmd_cb_unsigned,
	.target.uint32=&lock_stall_seconds,
	.val_len=sizeof(lock_stall_seconds),
	.max.uint32=3600,
};
/* What each CPU waits for: an interrupt may stop one as it waits, and want a lock too. */
static struct{
	unsigned depth;
	struct{spinlock*lock;uintn_t wanted;}at[LOCK_WAIT_DEPTH];
}lock_waits[CPU_MAX_COUNT];
#ifdef CONFIG_SCHED_SELFTEST
static unsigned lock_stall_test_ms;
static void(*lock_stall_test)(const spinlock_stall*stall);

void spinlock_test_set_stall(unsigned ms,void(*report)(const spinlock_stall*stall)){
	__atomic_store_n(&lock_stall_test,report,__ATOMIC_RELEASE);
	__atomic_store_n(&lock_stall_test_ms,ms,__ATOMIC_RELEASE);
}
#endif

static const char*lock_holder(const spinlock*s,char*buffer,size_t size){
	uintn_t held=s->cpu;
	if(held==UINTN_MAX)return "nobody";
	address_stringify(held,buffer,size);
	return buffer;
}

static void lock_waits_print(void*data,unsigned event){
	char lock[128],wanted[128],held[128];
	(void)data;
	if(event!=KERN_PANIC_EVENT_PANICKED)return;
	for(unsigned i=0;i<CPU_MAX_COUNT;i++){
		unsigned depth=MIN(__atomic_load_n(&lock_waits[i].depth,__ATOMIC_ACQUIRE),LOCK_WAIT_DEPTH);
		while(depth--){
			spinlock*s=lock_waits[i].at[depth].lock;
			if(!s)continue;
			address_stringify((uintn_t)s,lock,sizeof(lock));
			address_stringify(lock_waits[i].at[depth].wanted,wanted,sizeof(wanted));
			log_emerg("CPU %u waits for lock %s at %s, taken at %s",i,lock,wanted,lock_holder(s,held,sizeof(held)));
		}
	}
}

static void lock_waits_init(void){
	(void)kern_panic_notify_register(lock_waits_print,NULL);
}
REGISTER_TASK_INIT(lock_waits_init);

static void lock_stalled(spinlock*s,uintn_t wanted,bool progress){
	char lock[128],from[128],held[128];
#ifdef CONFIG_SCHED_SELFTEST
	void(*report)(const spinlock_stall*)=__atomic_load_n(&lock_stall_test,__ATOMIC_ACQUIRE);
	if(report){
		report(&(spinlock_stall){.lock=s,.wanted=wanted,.held=s->cpu,.progress=progress});
		return;
	}
#endif
	address_stringify((uintn_t)s,lock,sizeof(lock));
	address_stringify(wanted,from,sizeof(from));
	panic("lock %s not to be had at %s, taken at %s%s",lock,from,lock_holder(s,held,sizeof(held)),
		progress?", though output went on":"");
}

static uint64_t lock_stall_limit(uint64_t frequency){
#ifdef CONFIG_SCHED_SELFTEST
	unsigned ms=__atomic_load_n(&lock_stall_test_ms,__ATOMIC_ACQUIRE);
	if(ms)return frequency*ms/1000U;
#endif
	return frequency*lock_stall_seconds;
}

/* Someone has it: wait, and count how long. */
static __attribute__((noinline)) void lock_wait(spinlock*s,uintn_t wanted){
	uint64_t frequency=arm_read_cntfrq(),last=arm_read_cntvct(),now,limit=lock_stall_limit(frequency);
	uint64_t step,waited=0,total=0;	/* since the last progress, and in all */
	unsigned progress=__atomic_load_n(&lock_progress_count,__ATOMIC_RELAXED),depth=0,seen;
	uintn_t events=arm_read_cntkctl();
	cpu*c=cpu_get_current();
	unsigned self=c&&c->index<CPU_MAX_COUNT?(unsigned)c->index:CPU_MAX_COUNT;
	if(self<CPU_MAX_COUNT){
		depth=lock_waits[self].depth;
		if(depth<LOCK_WAIT_DEPTH){
			lock_waits[self].at[depth].wanted=wanted;
			lock_waits[self].at[depth].lock=s;
		}
		__atomic_store_n(&lock_waits[self].depth,depth+1U,__ATOMIC_RELEASE);
	}
	/* The timer's events end a wfe that nothing else does. Only here: a parked CPU is to stay asleep. */
	arm_write_cntkctl(events|CNTKCTL_EVENTS);
	do{
		arch_spin_wait(s);
		/* after the wait, or a CPU could take a lock when another has panicked */
		if(__atomic_load_n(&panic_stop,__ATOMIC_ACQUIRE))cpu_freeze();
		if(!limit)continue;
		now=arm_read_cntvct();
		/* a virtual machine that was stopped meanwhile has not waited */
		step=MIN(now-last,frequency/10U);
		waited+=step,total+=step;
		last=now;
		if((seen=__atomic_load_n(&lock_progress_count,__ATOMIC_RELAXED))!=progress)progress=seen,waited=0;
		if(waited<limit&&total<limit*LOCK_STALL_MOST)continue;
		lock_stalled(s,wanted,waited<limit);
		limit=0;
	}while(arch_spin_trylock(s));
	arm_write_cntkctl(events);
	if(self<CPU_MAX_COUNT)__atomic_store_n(&lock_waits[self].depth,depth,__ATOMIC_RELEASE);
}
#endif

/*
 * On arm64 the lock word itself is taken with acquire and given back with
 * release semantics, which is all the ordering a lock needs, so a full
 * DSB and ISB on both sides of every lock and unlock only cost time: they
 * made a syscall four times slower. The one thing kept is a DMB to the
 * outer shareable domain after unlocking. MMIO accessors here carry no
 * barrier of their own, and a driver that fills a DMA descriptor under a
 * lock and rings the device after dropping it must not have the doorbell
 * overtake the descriptor; this is the barrier Linux puts in writel().
 */
void spinlock_unlock(spinlock*s){
	if(!lock_enabled)return;
	s->cpu=UINTN_MAX;
#if defined(__aarch64__)
	arch_spin_unlock(s);
	asm volatile("dmb osh":::"memory");
#else
	mem_barrier();
	arch_spin_unlock(s);
	mem_barrier();
#endif
	cpu*c=cpu_get_current();
	if(c&&c->spinlock_depth)c->spinlock_depth--;
	cpu_atomic_exit();
#ifdef CONFIG_DEBUG_LOCKCHECK
	lockcheck_release(s);
#endif
}

header_func void lock_from(spinlock*s,uintn_t wanted){
	if(!lock_enabled)return;
	cpu_atomic_enter();
#ifdef CONFIG_DEBUG_LOCKCHECK
	// before the wait, which a deadlock would never end
	lockcheck_acquire(s,false,(void*)wanted);
#endif
#if defined(__aarch64__)
	if(unlikely(__atomic_load_n(&panic_stop,__ATOMIC_ACQUIRE)))cpu_freeze();
	if(unlikely(arch_spin_trylock(s)))lock_wait(s,wanted);
	asm volatile("":::"memory");
#else
	mem_barrier();
	arch_spin_lock(s);
	mem_barrier();
#endif
	s->cpu=wanted;
	if(cpu_get_current())cpu_get_current()->spinlock_depth++;
}

void spinlock_lock(spinlock*s){
	lock_from(s,(uintn_t)__builtin_return_address(0));
}

/*
 * The interrupt masking has to happen before the lock is taken, not after.
 * Between the two an interrupt could arrive, and a handler that wanted this
 * lock would spin on it forever waiting for a task that cannot run until the
 * handler returns.
 */
uintn_t spinlock_lock_irqsave(spinlock*s){
	uintn_t flags=irq_save();
	lock_from(s,(uintn_t)__builtin_return_address(0));
	return flags;
}

void spinlock_unlock_irqrestore(spinlock*s,uintn_t flags){
	spinlock_unlock(s);
	irq_restore(flags);
}
