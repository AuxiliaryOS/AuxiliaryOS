//
// Created by bigfoot on 2023/10/11.
//

#include<assert.h>
#include<defines.h>
#include<stddef.h>
#include<stdint.h>
#include<limits.h>
#include<stdbool.h>
#include<kernel/core/kernel.h>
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
		if(cpu_get_current())cpu_get_current()->spinlock_depth++;
	}else cpu_atomic_exit();
	return r;
}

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

// at is who takes it, for lockcheck.c
static inline __attribute__((always_inline)) void lock_at(spinlock*s,void*at){
	if(!lock_enabled)return;
	cpu_atomic_enter();
#ifdef CONFIG_DEBUG_LOCKCHECK
	// before the wait, which a deadlock would never end
	lockcheck_acquire(s,false,at);
#else
	(void)at;
#endif
#if defined(__aarch64__)
	arch_spin_lock(s);
	asm volatile("":::"memory");
#else
	mem_barrier();
	arch_spin_lock(s);
	mem_barrier();
#endif
	if(cpu_get_current())cpu_get_current()->spinlock_depth++;
}

void spinlock_lock(spinlock*s){
	lock_at(s,__builtin_return_address(0));
}

/*
 * The interrupt masking has to happen before the lock is taken, not after.
 * Between the two an interrupt could arrive, and a handler that wanted this
 * lock would spin on it forever waiting for a task that cannot run until the
 * handler returns.
 */
uintn_t spinlock_lock_irqsave(spinlock*s){
	uintn_t flags=irq_save();
	lock_at(s,__builtin_return_address(0));
	return flags;
}

void spinlock_unlock_irqrestore(spinlock*s,uintn_t flags){
	spinlock_unlock(s);
	irq_restore(flags);
}
