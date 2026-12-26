/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "cpu-late-test"
#include<defines.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<string.h>
#include<kernel/core/initdata.h>
#include<kernel/core/log.h>
#include<kernel/soc/cpu.h>
#include<kernel/task/cpumask.h>
#include<kernel/task/sync.h>
#include<kernel/task/task.h>
#include<kernel/task/task-api.h>
#include<kernel/tests/selftest.h>
#include<kernel/time/timer.h>

/*
 * A CPU which is not there, and comes when the test says so. It is not in the
 * map of the CPUs, so nothing else sees it.
 */
#define LATE_LOOKS 600U	/* so that it is asked for twice */
#define LATE_GIVEN_UP UINT32_MAX	/* come once nobody waits any more */
#define LATE_ASKED (UINT32_MAX-1U)	/* come when asked for again */
#define LATE_NEVER (UINT32_MAX-2U)
static cpu late;
static unsigned asks,first_ask,second_ask,told,comes_after;
static completion come,given_up;

static unsigned times_told(void){
	return __atomic_load_n(&told,__ATOMIC_ACQUIRE);
}

static void ask_again(cpu*c,unsigned ms){
	if(!asks)first_ask=ms;
	else if(asks==1U)second_ask=ms;
	asks++;
	if(comes_after==LATE_ASKED)__atomic_store_n(&c->status,CPU_RUNNING,__ATOMIC_SEQ_CST);
}

static const cpu_ops late_ops={.name="cpu-late-test",.cpu_on_again=ask_again};

static void late_online(cpu*c){
	if(c==&late)__atomic_add_fetch(&told,1U,__ATOMIC_ACQ_REL);
}
REGISTER_CPU_ONLINE(late_online);

/* What a CPU does on its way: it says that it runs, and then that it runs tasks. */
static int comer(void*arg){
	(void)arg;
	if(comes_after==LATE_GIVEN_UP)(void)wait_for_completion_timeout(&given_up,60000U);
	else task_msleep(comes_after);
	__atomic_store_n(&late.status,CPU_RUNNING,__ATOMIC_SEQ_CST);
	cpu_joined(&late);
	complete(&come);
	return 0;
}

/* The wait for a CPU keeps this one busy: what comes meanwhile has to run on another, there. */
static int start(unsigned ms,const cpumask_t*there,uint64_t*waited){
	bool alone=ms==LATE_ASKED||ms==LATE_NEVER;
	uint64_t from;
	int r;
	task*t;
	memset(&late,0,sizeof(late));
	late.index=CPU_MAX_COUNT-1U;
	late.status=CPU_STARTING;
	asks=first_ask=second_ask=0,comes_after=ms;
	__atomic_store_n(&told,0,__ATOMIC_RELEASE);
	completion_reinit(&come);
	completion_reinit(&given_up);
	if(!alone){
		if(!(t=task_create_kernel("cpu-late-test",comer,NULL)))return ENOMEM;
		if((there&&(r=sched_task_set_affinity(t,there)))||(r=task_start(t))){task_free(t);return r;}
	}
	from=timer_read_milliseconds();
	r=cpu_test_await(&late,&late_ops,LATE_LOOKS);
	if(waited)*waited=timer_read_milliseconds()-from;
	if(ms==LATE_NEVER)return r;
	complete(&given_up);
	if(alone)cpu_joined(&late);
	else if(wait_for_completion_timeout(&come,60000U))return EIO;
	/* A work of the system tells, if it is not the one who waits. See that none does so twice. */
	for(unsigned i=0;i<500U&&!times_told();i++)task_msleep(10);
	task_msleep(20);
	return r;
}

#define CHECK(x) do{if(!(x)){log_error("line %d: %s (r=%d asks=%u at %u and %u told=%u)",\
	__LINE__,#x,r,asks,first_ask,second_ask,times_told());return EIO;}}while(0)

/* Around the time it is given up one of the two finds the other, whichever is first. */
static int around_the_end(const cpumask_t*there,uint64_t whole){
	unsigned in_time=0,after=0;
	int r=start(5U,there,NULL);
	CHECK(!r&&!asks&&times_told()==1U);
	for(unsigned i=0;i<20U;i++){
		r=start((unsigned)MAX(whole,10U)-10U+i,there,NULL);
		CHECK((!r||r==ETIMEDOUT)&&times_told()==1U);
		if(r)after++;
		else in_time++;
	}
	log_info("around the end of %llu ms: %u in time, %u after",(unsigned long long)whole,in_time,after);
	return 0;
}

static int cpu_late_selftest(void){
	cpumask_t saved,here,there;
	uint64_t whole=0;
	cpu*current,*other=NULL;
	int r;
	completion_init(&come,"cpu-late-test");
	completion_init(&given_up,"cpu-late-given-up");
	r=start(LATE_ASKED,NULL,NULL);
	CHECK(!r&&asks==1U&&first_ask>=50U&&times_told()==1U);
	/* Asked for again after 50 looks and after 550, and used when it comes though given up. */
	r=start(LATE_GIVEN_UP,NULL,&whole);
	CHECK(r==ETIMEDOUT&&asks==2U&&first_ask>=50U&&second_ask>=first_ask+500U&&times_told()==1U);
	/* That it was given up once is nothing to its next start. */
	r=start(LATE_NEVER,NULL,NULL);
	CHECK(r==ETIMEDOUT&&!times_told());
	r=start(LATE_ASKED,NULL,NULL);
	CHECK(!r&&times_told()==1U);
	if((r=sched_task_get_affinity(task_current(),&saved)))return r;
	/* Stay on one CPU before looking which one it is. */
	current=cpu_get_current();
	cpumask_zero(&here);
	cpumask_set(&here,(unsigned)current->index);
	if((r=sched_task_set_affinity(task_current(),&here)))return r;
	for(size_t i=0;i<CPU_MAX_COUNT&&!other;i++){
		cpu*c=cpus_virt_map[i];
		if(c&&c!=current&&__atomic_load_n(&c->status,__ATOMIC_ACQUIRE)==CPU_RUNNING)other=c;
	}
	if(other){
		cpumask_zero(&there);
		cpumask_set(&there,(unsigned)other->index);
		r=around_the_end(&there,whole);
	}else log_info("one CPU only: none can come while it is waited for");
	(void)sched_task_set_affinity(task_current(),&saved);
	return r;
}

REGISTER_DRIVER_SELFTEST(cpu_late,"cpu-late","CPUs that come late or after they were given up",
	cpu_late_selftest,SELFTEST_DEFAULT);
