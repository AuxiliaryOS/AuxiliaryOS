#ifndef _KERNEL_SPINLOCK_H
#define _KERNEL_SPINLOCK_H
#ifdef __cplusplus
extern "C"{
#endif
typedef struct spinlock spinlock;
#if defined(HAVE_uintn_t)
/*
 * val: 1 in the low byte while someone has it. The byte above is 0, or one more
 * than the index of a CPU that has waited for long: only that one takes the lock
 * next (arm64). A CPU that takes it again and again could keep it from all others.
 */
#define SPINLOCK_HELD 0xffU
#define SPINLOCK_MARK 0xff00U
struct spinlock{
	volatile uintn_t val;
	volatile uintn_t cpu;
#ifdef CONFIG_DEBUG_LOCKCHECK
	// where it was initialised: its class and name for lockcheck.c
	const char*site;
#endif
};
#if defined(static_assert)&&!defined(CONFIG_DEBUG_LOCKCHECK)
static_assert(sizeof(spinlock)==WORD_SIZE*2,"spinlock size mismatch");
#endif
#define HAVE_spinlock
#endif
#if defined(header_func)
#if defined(HAVE_bool)
extern void spinlock_set_enabled(bool en);
#endif
extern void spinlock_init(spinlock*s);
#ifdef CONFIG_DEBUG_LOCKCHECK
extern void spinlock_init_at(spinlock*s,const char*site);
#endif
extern int spinlock_locked(spinlock*s);
extern int spinlock_trylock(spinlock*s);
extern void spinlock_unlock(spinlock*s);
extern void spinlock_lock(spinlock*s);
#if defined(HAVE_uintn_t)
/*
 * Take a lock with interrupts masked on this cpu, and put the previous mask
 * back on release. A lock that an interrupt handler can also want must be
 * taken this way, or the handler deadlocks against the task it interrupted.
 * The saved value is returned rather than unconditionally unmasking, so
 * nesting inside an already masked region does not enable interrupts early.
 */
extern uintn_t spinlock_lock_irqsave(spinlock*s);
extern void spinlock_unlock_irqrestore(spinlock*s,uintn_t flags);
#ifdef CONFIG_SCHED_SELFTEST
/* A lock not to be had: where it is wanted, where it was taken, and whether someone told of progress of late. */
typedef struct spinlock_stall{
	spinlock*lock;
	uintn_t wanted,held;
	int progress;
}spinlock_stall;
/* test: give stalls after ms to report instead of a panic; 0 and NULL end that */
extern void spinlock_test_set_stall(unsigned ms,void(*report)(const spinlock_stall*stall));
/* test (arm64): every CPU takes locks as one that panicked; keep s for cpu, which need not want it */
extern void spinlock_test_set_panicked(_Bool panicked);
extern void spinlock_test_mark(spinlock*s,unsigned cpu);
#endif
#endif
/*
 * Slow output that a lock is kept for goes on: called for every piece of it, so
 * that a CPU waiting for the lock does not take this for a deadlock (arm64).
 */
extern unsigned lock_progress_count;
header_func void lock_progress(void){__atomic_add_fetch(&lock_progress_count,1U,__ATOMIC_RELAXED);}
#if defined(HAVE_uintn_t)
extern void arch_spin_wait(spinlock*s,uintn_t mark);
#endif
extern void arch_spin_lock(spinlock*s);
extern int arch_spin_trylock(spinlock*s);
extern void arch_spin_unlock(spinlock*s);
#define spinlock_with(_s,_expr...) do{\
	spinlock_lock(_s);\
	_expr;\
	spinlock_unlock(_s);\
}while(0)
#define spinlock_with_val(_s,_type,_expr) ({\
	_type _val;\
	spinlock_with(_s,_val=(_expr));\
	(_val);\
})
#define spinlock_then_return(_s,_type,_expr) do{\
	return spinlock_with_val(_s,_type,_expr);\
}while(0)
#define spinlock_lock_func(_name,_ret,_arg,_val,_lock,_expr,_err,_end...) _ret _name _arg{\
	_ret ret;\
	if(unlikely(!(_expr)))return (_err);\
	spinlock_with(_lock,ret=(_name##_locked _val));\
	_end;\
	return ret;\
}
#define spinlock_lock_func_void(_name,_arg,_val,_lock,_expr,_end...) void _name _arg{\
	if(unlikely(!(_expr)))return;\
	spinlock_with(_lock,_name##_locked _val);\
	_end;\
}
#ifdef CONFIG_DEBUG_LOCKCHECK
#define SPINLOCK_SITE_(_line) __FILE__":"#_line
#define SPINLOCK_SITE(_line) SPINLOCK_SITE_(_line)
#define spinlock_initiator (spinlock){.site=SPINLOCK_SITE(__LINE__)}
#define spinlock_init(_s) spinlock_init_at((_s),SPINLOCK_SITE(__LINE__))
#else
#define spinlock_initiator (spinlock){0}
#endif
#define spinlock_acquire spinlock_lock
#define spinlock_release spinlock_unlock
#endif
#ifdef __cplusplus
}
#endif
#endif
