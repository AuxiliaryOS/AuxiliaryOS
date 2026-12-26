/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "lockcheck-test"
#include<defines.h>
#include<errno.h>
#include<stdint.h>
#include<stdbool.h>
#include<kernel/core/irq.h>
#include<kernel/core/log.h>
#include<kernel/core/spinlock.h>
#include<kernel/core/lockcheck.h>
#include<kernel/soc/cpu.h>
#include<kernel/tests/selftest.h>
#include<platform.h>

// a line each, as the line is the class
static spinlock irq_lock=spinlock_initiator;
static spinlock handlers_lock=spinlock_initiator;
static spinlock first_lock=spinlock_initiator;
static spinlock second_lock=spinlock_initiator;

// take and give back s as an interrupt handler would
static void in_interrupt(spinlock*s){
	cpu_context frame={0};
	uintn_t flags=irq_save();
	cpu*c=cpu_get_current();
	cpu_context*outer=c->irq_frame;
	c->irq_frame=&frame;
	spinlock_lock(s);
	spinlock_unlock(s);
	c->irq_frame=outer;
	irq_restore(flags);
}

static void nested(spinlock*outer,spinlock*inner){
	uintn_t flags=spinlock_lock_irqsave(outer);
	spinlock_lock(inner);
	spinlock_unlock(inner);
	spinlock_unlock_irqrestore(outer,flags);
}

/*
 * The deadlock between execve and the timer: a lock taken with interrupts on
 * here, and there with one held which the timer takes.
 */
static int lockcheck_test(void){
	unsigned failed=0;
	lockcheck_test_quiet(&irq_lock);
	lockcheck_test_quiet(&handlers_lock);
	lockcheck_test_quiet(&first_lock);
	lockcheck_test_quiet(&second_lock);
	unsigned before=lockcheck_test_reports();
	spinlock_lock(&handlers_lock);
	spinlock_unlock(&handlers_lock);
	nested(&irq_lock,&handlers_lock);
	if(lockcheck_test_reports()!=before){
		log_error("FAIL: reported before any interrupt took a lock");
		failed++;
	}
	in_interrupt(&irq_lock);
	if(lockcheck_test_reports()!=before+1){
		log_error("FAIL: a lock an interrupt's holder takes, taken with interrupts on");
		failed++;
	}
	before=lockcheck_test_reports();
	nested(&first_lock,&second_lock);
	if(lockcheck_test_reports()!=before){
		log_error("FAIL: one order alone reported");
		failed++;
	}
	nested(&second_lock,&first_lock);
	if(lockcheck_test_reports()!=before+1){
		log_error("FAIL: two locks taken in both orders");
		failed++;
	}
	log_info("=== Lock check self test: %u passed, %u failed ===",4U-failed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(lockcheck,"lockcheck","Spinlock order and interrupt use check",lockcheck_test,SELFTEST_DEFAULT);
