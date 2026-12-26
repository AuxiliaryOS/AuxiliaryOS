/* SPDX-License-Identifier: LGPL-3.0-or-later */

#define TAG "spinlock-test"
#include<defines.h>
#include<errno.h>
#include<stdint.h>
#include<stdbool.h>
#include<string.h>
#include<kernel/core/debugging.h>
#include<kernel/core/kernel.h>
#include<kernel/core/log.h>
#include<kernel/core/spinlock.h>
#include<kernel/soc/cpu.h>
#include<kernel/task/sync.h>
#include<kernel/task/task-api.h>
#include<kernel/tests/selftest.h>
#include<kernel/time/timer.h>
#include<platform.h>

#define NOINLINE __attribute__((noinline))

static unsigned passed,failed;
static void check(bool success,const char*description){
	if(success)passed++;
	else failed++,log_error("FAIL: %s",description);
}

static spinlock contended;
static completion holder_has,holder_done;
static bool holder_go;
static unsigned holder_ms,progress_ms;
static unsigned stalls;
static uint64_t stalled_at,held_at;
static spinlock_stall seen;

static void stall_seen(const spinlock_stall*stall){
	seen=*stall;
	stalled_at=timer_read_milliseconds();
	__atomic_add_fetch(&stalls,1,__ATOMIC_RELEASE);
	__atomic_store_n(&holder_go,true,__ATOMIC_RELEASE);
}

/* Keeps the lock for holder_ms or until told to give it back, and says that it goes on for the first progress_ms. */
static NOINLINE int spinlock_test_holder(void*data){
	uint64_t passed_ms;
	(void)data;
	spinlock_lock(&contended);
	held_at=timer_read_milliseconds();
	complete(&holder_has);
	while(!__atomic_load_n(&holder_go,__ATOMIC_ACQUIRE)&&
		(passed_ms=timer_read_milliseconds()-held_at)<holder_ms){
		if(passed_ms<progress_ms)lock_progress();
		cpu_relax();
	}
	spinlock_unlock(&contended);
	complete(&holder_done);
	return 0;
}

static NOINLINE void spinlock_test_waiter(void){
	spinlock_lock(&contended);
	spinlock_unlock(&contended);
}

static bool from(uintn_t address,const char*function){
	kern_symbol symbol;
	return lookup_symbol_mem(address,&symbol)&&!strcmp(symbol.name,function);
}

/* A lock another CPU has while this one wants it, which may take limit_ms. */
static bool contend(unsigned limit_ms,unsigned hold_ms,unsigned go_on_ms){
	completion_reinit(&holder_has);
	completion_reinit(&holder_done);
	holder_go=false,holder_ms=hold_ms,progress_ms=go_on_ms,stalls=0;
	memset(&seen,0,sizeof(seen));
	spinlock_test_set_stall(limit_ms,stall_seen);
	task*holder=task_create_kernel("spinlock-holder",spinlock_test_holder,NULL);
	bool good=holder&&!task_start(holder);
	if(holder&&!good)task_free(holder);
	if(good&&(good=!wait_for_completion_timeout(&holder_has,5000U))){
		spinlock_test_waiter();
		good=!wait_for_completion_timeout(&holder_done,5000U);
	}
	spinlock_test_set_stall(0,NULL);
	return good;
}

static int run(void){
	unsigned cpus=0;
	passed=failed=0;
	spinlock_init(&contended);
	completion_init(&holder_has,"spinlock-has");
	completion_init(&holder_done,"spinlock-done");
	for(size_t i=0;i<ARRAYLEN(cpus_virt_map);i++)
		if(cpus_virt_map[i]&&cpus_virt_map[i]->status==CPU_RUNNING)cpus++;
	check(contend(60000U,1U,0U)&&!stalls,"a lock that is soon given back is no stall");
	if(cpus<2U)log_info("one CPU: nobody to wait for");
	else{
		/* its holder is silent, so only the timer's events can end the wait in wfe */
		check(contend(50U,1000U,0U)&&stalls==1U,"one kept too long is reported once");
		check(seen.lock==&contended,"with the lock");
		check(from(seen.wanted,"spinlock_test_waiter"),"with who waits for it");
		check(from(seen.held,"spinlock_test_holder"),"with who took it");
		check(contend(200U,600U,600U)&&!stalls,"three times as long is no stall while the holder goes on");
		check(contend(100U,1500U,400U)&&stalls==1U&&stalled_at-held_at>=400U&&!seen.progress,"but one once it no longer does");
		check(contend(50U,2000U,2000U)&&stalls==1U&&stalled_at-held_at>=250U&&seen.progress,"nor may it go on for ever");
	}
	check(contended.cpu==UINTN_MAX,"a lock given back has no holder");
	check(!arm_read_cntkctl(),"and no CPU gets the timer's events but one that waits");
	log_info("spinlock self test done: %u passed, %u failed",passed,failed);
	return failed?EIO:0;
}

/* Two CPUs that want each other's lock: utils/test-panic-smp.py looks at what the panic says. */
static spinlock crossed;
static bool crossed_go;

static NOINLINE int spinlock_test_peer(void*data){
	(void)data;
	spinlock_lock(&crossed);
	complete(&holder_has);
	while(!__atomic_load_n(&crossed_go,__ATOMIC_ACQUIRE))cpu_relax();
	spinlock_lock(&contended);
	return 0;
}

static NOINLINE int spinlock_test_deadlock(void){
	spinlock_init(&contended);
	spinlock_init(&crossed);
	completion_init(&holder_has,"spinlock-has");
	task*peer=task_create_kernel("spinlock-peer",spinlock_test_peer,NULL);
	if(!peer||task_start(peer))return ENOMEM;
	if(wait_for_completion_timeout(&holder_has,5000U))return ETIMEDOUT;
	spinlock_lock(&contended);
	__atomic_store_n(&crossed_go,true,__ATOMIC_RELEASE);
	spinlock_lock(&crossed);
	log_error("both CPUs got the other's lock");
	return EIO;
}

REGISTER_DRIVER_SELFTEST(spinlock_deadlock,"spinlock-deadlock","panic that names two locks taken crosswise",
	spinlock_test_deadlock,SELFTEST_EXPLICIT);

REGISTER_DRIVER_SELFTEST(spinlock_stall,"spinlock","report of a lock that is kept too long",run,SELFTEST_EXPLICIT);
