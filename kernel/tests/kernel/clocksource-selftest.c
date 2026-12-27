/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include<defines.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<string.h>
#include<kernel/tests/selftest.h>
#include<kernel/time/clocksource.h>
#include<kernel/time/timer.h>
#include<kernel/time/clockevent.h>
#include<kernel/core/irq.h>
#include<kernel/core/log.h>
#include<kernel/core/kernel.h>
#include<kernel/soc/cpu.h>
#include<kernel/task/cpumask.h>
#include<kernel/task/task-api.h>
#include<platform.h>
#include"clocksource-checks.h"

extern bool clockevent_test_snapshot(uint64_t*,uint64_t*,uint64_t*);

static uint64_t fake_raw;
static clocksource*source_before_fake;
static clocksource test_source;

typedef struct clocksource_read_race{
	bool started;
	bool stop;
	bool failed;
}clocksource_read_race;

static uint64_t fake_read(clocksource*source){
	(void)source;
	return __atomic_load_n(&fake_raw,__ATOMIC_RELAXED);
}

/*
 * One that moves by itself: where it stood still just before a tick, the
 * interrupt for the rest of the way came again and again, with nothing else
 * run in between.
 */
static uint64_t fake_read_moving(clocksource*source){
	(void)source;
	return __atomic_add_fetch(&fake_raw,1000,__ATOMIC_RELAXED);
}

static uint64_t reference_milliseconds(uint64_t start,uint64_t end){
	uint64_t ticks=(end-start)&source_before_fake->mask;
	uint64_t frequency=source_before_fake->frequency;
	return ticks/frequency*1000+(ticks%frequency)*1000/frequency;
}

static uint64_t observed_ns(void){
	timespec ts;
	if(!timer_read_timespec(&ts))
		panic("selftest clocksource observation failed: last state=no timespec");
	return (uint64_t)ts.tv_sec*1000000000+(uint64_t)ts.tv_nsec;
}

static int clocksource_read_worker(void*arg){
	clocksource_read_race*race=arg;
	uint64_t reference=source_before_fake->read(source_before_fake);
	uint64_t previous=timer_read_milliseconds();
	timespec previous_ts,now_ts;
	bool have_ts=timer_read_timespec(&previous_ts);
	selftest_wait wait=selftest_wait_begin("clocksource reader stop",__FILE__,__LINE__);
	if(!have_ts)
		__atomic_store_n(&race->failed,true,__ATOMIC_RELEASE);
	__atomic_store_n(&race->started,true,__ATOMIC_RELEASE);
	while(!__atomic_load_n(&race->stop,__ATOMIC_ACQUIRE)){
		uint64_t reference_before=source_before_fake->read(source_before_fake);
		uint64_t now=timer_read_milliseconds();
		uint64_t reference_after=source_before_fake->read(source_before_fake);
		if(now<previous||now-previous>reference_milliseconds(reference,reference_after)+4296)
			__atomic_store_n(&race->failed,true,__ATOMIC_RELEASE);
		previous=now;
		reference=reference_before;
		if(!timer_read_timespec(&now_ts))
			__atomic_store_n(&race->failed,true,__ATOMIC_RELEASE);
		else{
			if(have_ts&&(now_ts.tv_sec<previous_ts.tv_sec||
				(now_ts.tv_sec==previous_ts.tv_sec&&
				now_ts.tv_nsec<previous_ts.tv_nsec)))
				__atomic_store_n(&race->failed,true,__ATOMIC_RELEASE);
			previous_ts=now_ts;
			have_ts=true;
		}
		selftest_wait_check(&wait,true,"stop=%u failed=%u last_ms=%llu",
			__atomic_load_n(&race->stop,__ATOMIC_ACQUIRE),
			__atomic_load_n(&race->failed,__ATOMIC_ACQUIRE),(unsigned long long)now);
		task_yield();
	}
	return 0;
}

static bool time_advances(void){
	uint64_t before=timer_read_milliseconds();
	selftest_wait wait=selftest_wait_begin("clocksource milliseconds advance",__FILE__,__LINE__);
	uint64_t now;
	while((now=timer_read_milliseconds())<=before){
		selftest_wait_check(&wait,true,"before_ms=%llu now_ms=%llu",
			(unsigned long long)before,(unsigned long long)now);
		task_yield();
	}
	return true;
}

static uint64_t deadline_ns(uint64_t cycles,uint64_t frequency){
	return cycles/frequency*1000000000+(cycles%frequency)*1000000000/frequency;
}

static uint64_t monotonic_ns(void){
	timespec ts;
	return timer_read_timespec(&ts)?(uint64_t)ts.tv_sec*1000000000+ts.tv_nsec:0;
}

static bool pending_period_test(void){
	clockevent_device*event=clockevent_get_current();
	uint64_t frequency,tick,armed,before=monotonic_ns();
	if(!event||clockevent_start_current_cpu())return false;
	uint64_t after=monotonic_ns(),period=deadline_ns(event->tick_cycles,event->frequency);
	if(!clockevent_test_snapshot(&frequency,&tick,&armed))return false;
	tick=deadline_ns(tick,frequency);
	armed=deadline_ns(armed,frequency);
	return tick+1>=before+period&&tick<=after+period+1&&armed==tick;
}

static bool pending_deadline_test(void){
	clocksource source={
		.name="clocksource-pending-deadline",.read=fake_read,
		.frequency=1000000000,.rating=UINT32_MAX,.mask_bits=32,
	};
	uint64_t before_freq,before_tick,before_armed,after_freq,after_tick,after_armed;
	uintn_t flags=irq_save();
	bool success=true,registered=false;
	if(!clockevent_test_snapshot(&before_freq,&before_tick,&before_armed))goto out;
	success=pending_period_test();
	if(!success)goto out;
	clockevent_test_snapshot(&before_freq,&before_tick,&before_armed);
	__atomic_store_n(&fake_raw,1,__ATOMIC_RELAXED);
	registered=!clocksource_register(&source);
	success=registered&&clockevent_test_snapshot(&after_freq,&after_tick,&after_armed);
	if(success){
		uint64_t tick=deadline_ns(before_tick,before_freq),armed=deadline_ns(before_armed,before_freq);
		uint64_t next_tick=deadline_ns(after_tick,after_freq),next_armed=deadline_ns(after_armed,after_freq);
		success=next_tick>=tick-1&&next_tick<=tick+1&&next_armed>=armed-1&&next_armed<=armed+1;
	}
	if(success)success=pending_period_test();
	if(registered&&clocksource_unregister(&source))success=false;
	if(registered)clockevent_start_current_cpu();
out:
	irq_restore(flags);
	if(!success)log_error("FAIL: clocksource switch preserves pending tick and wake deadlines");
	return success;
}

/*
 * Every CPU reads while the source changes, between one that is read without a
 * lock and one that is not. No reader may see the time go back, or leap.
 */
static bool switch_race_test(void){
	enum{READERS=8,ROUNDS=300};
	clocksource source={
		.name="clocksource-switch-race",.read=fake_read_moving,
		.frequency=1000000000,.rating=UINT32_MAX,.mask_bits=32,
	};
	static clocksource_read_race races[READERS];
	task*readers[READERS]={0};
	unsigned on=CPU_MAX_COUNT-1U,cpus=0;
	cpumask_t used;
	bool success=true;
	cpumask_zero(&used);
	memset(races,0,sizeof(races));
	for(unsigned i=0;i<READERS;i++){
		readers[i]=task_create_kernel_ex("clocksource-switch-race",
			clocksource_read_worker,&races[i],TASK_PRIORITY_DEFAULT,false);
		if(!readers[i]){success=false;break;}
		/* One on each CPU in turn, and there it stays. */
		cpumask_t mask;
		cpu*c;
		do{
			on=(on+1U)%CPU_MAX_COUNT;
			c=cpus_virt_map[on];
		}while(!c||__atomic_load_n(&c->status,__ATOMIC_ACQUIRE)!=CPU_RUNNING);
		cpumask_zero(&mask);
		cpumask_set(&mask,(unsigned)c->index);
		if(!cpumask_test(&used,(unsigned)c->index))cpus++;
		cpumask_set(&used,(unsigned)c->index);
		if(sched_task_set_affinity(readers[i],&mask)||task_start(readers[i])){
			task_free(readers[i]);
			readers[i]=NULL;
			success=false;
			break;
		}
		selftest_wait_while_state(!__atomic_load_n(&races[i].started,__ATOMIC_ACQUIRE),
			"reader=%u started=%u",i,__atomic_load_n(&races[i].started,__ATOMIC_ACQUIRE))
			task_yield();
	}
	for(unsigned round=0;success&&round<ROUNDS;round++){
		uint64_t before=observed_ns();
		/* Near the end of its 32 bits every other time, so that it wraps. */
		__atomic_store_n(&fake_raw,round&1U?0xffffff00:round,__ATOMIC_RELAXED);
		if(clocksource_register(&source)){success=false;break;}
		for(unsigned i=0;i<20U;i++)__atomic_add_fetch(&fake_raw,100,__ATOMIC_RELAXED),cpu_relax();
		task_yield();
		if(clocksource_unregister(&source))success=false;
		if(clocksource_get_current()!=source_before_fake||observed_ns()<before)success=false;
		task_yield();
	}
	for(unsigned i=0;i<READERS;i++)__atomic_store_n(&races[i].stop,true,__ATOMIC_RELEASE);
	for(unsigned i=0;i<READERS;i++)if(readers[i]){
		if(selftest_task_join(readers[i],NULL))success=false;
		if(__atomic_load_n(&races[i].failed,__ATOMIC_ACQUIRE)){
			log_error("FAIL: reader %u saw the time go back or leap",i);
			success=false;
		}
	}
	if(!success)log_error("FAIL: readers on all CPUs while the source changes");
	else log_info("readers on %u CPUs, %s a lock, while the source changed",
		cpus,source_before_fake->lockless?"without":"with");
	return success;
}

static int run(void){
	if(clocksource_wrap_test(0xffffffff,1,0xffffffff)!=
		0x100000001)return EIO;
	if(clocksource_wrap_test(1,0xfffffffe,0xffffffff)!=
		0xfffffffe)return EIO;
	if(timer_timespec_ms(2,500000)!=2001)return EIO;
	if(timer_timespec_ms(INT64_MAX,999999999)!=UINT64_MAX)return EIO;
	if(timer_timeval_ms(INT64_MAX,999999)!=UINT64_MAX)return EIO;
	{
		bool before,active,registered,removed,during;
		int r;
		source_before_fake=clocksource_get_current();
		if(!source_before_fake)return EIO;
		before=time_advances();
		test_source=(clocksource){
			.name="clocksource-1hz-low-rating",.read=fake_read,
			.frequency=1,.rating=0,.mask_bits=32,
		};
		__atomic_store_n(&fake_raw,1,__ATOMIC_RELAXED);
		r=clocksource_register(&test_source);
		registered=!r&&test_source.registered;
		active=clocksource_get_current()==source_before_fake;
		during=time_advances();
		r=registered?clocksource_unregister(&test_source):r;
		removed=!r&&!test_source.registered;
		if(!before||!registered||!active||!during||!removed||
			clocksource_get_current()!=source_before_fake||!time_advances())
			return EIO;
	}
	if(!pending_deadline_test())return EIO;
	if(!switch_race_test())return EIO;
	{
		/* What readers use without a lock is as wide as the time is, and stays. */
		clocksource narrow={.name="clocksource-narrow",.read=fake_read,
			.frequency=1,.rating=0,.mask_bits=32,.lockless=true};
		if(clocksource_register(&narrow)!=EINVAL||narrow.registered)return EIO;
		if(source_before_fake->lockless&&clocksource_unregister(source_before_fake)!=EBUSY)return EIO;
	}
	{
		clocksource source={
		.name="clocksource-32-wrap",.read=fake_read,
			.frequency=1000000000,.rating=UINT32_MAX,.mask_bits=32,
		};
		clocksource_read_race race={0};
		task*reader;
		uint64_t base=0,fake_ms=0;
		int failed=0,joined;
		bool registered=false;
		reader=task_create_kernel_ex("clocksource-read-race",
			clocksource_read_worker,&race,TASK_PRIORITY_DEFAULT,false);
		if(!reader)return ENOMEM;
		if(task_start(reader)){
			task_free(reader);
			return EIO;
		}
		selftest_wait_while_state(!__atomic_load_n(&race.started,__ATOMIC_ACQUIRE),
			"reader_started=%u",__atomic_load_n(&race.started,__ATOMIC_ACQUIRE))
			task_yield();
		task_msleep(1);
		__atomic_store_n(&fake_raw,1,__ATOMIC_RELAXED);
		uint64_t reference=source_before_fake->read(source_before_fake);
		uint64_t before_ns=observed_ns();
		if(clocksource_register(&source))failed=1;
		else{
			registered=true;
			if(clocksource_get_current()!=&source)failed=1;
			base=clocksource_elapsed();
			uint64_t frozen_ns=observed_ns();
			uint64_t native=source_before_fake->read(source_before_fake);
			uint64_t quantum=(1000000000+source_before_fake->frequency-1)/source_before_fake->frequency;
			uint64_t ticks=(native-reference)&source_before_fake->mask;
			if(frozen_ns!=base||!clocksource_test_bracket(before_ns,frozen_ns,
				clocksource_test_nanoseconds(ticks,source_before_fake->frequency),quantum))failed=1;
			__atomic_store_n(&fake_raw,0xffffffff,__ATOMIC_RELAXED);
			if(clocksource_elapsed()!=base+0xfffffffe)failed=1;
			__atomic_store_n(&fake_raw,1,__ATOMIC_RELAXED);
			if(clocksource_elapsed()!=base+0x100000000)failed=1;
			fake_ms=timer_read_milliseconds();
			uint64_t wrapped_ns=observed_ns();
			if(!clocksource_test_wrap(base,wrapped_ns,fake_ms)){
				log_error("FAIL: fake wrap elapsed: base=%llu ns=%llu ms=%llu expected_delta=%llu",
					(unsigned long long)base,(unsigned long long)wrapped_ns,
					(unsigned long long)fake_ms,(unsigned long long)UINT64_C(0x100000000));
				failed=1;
			}
			reference=source_before_fake->read(source_before_fake);
			if(clocksource_unregister(&source))failed=1;
			else registered=false;
			if(clocksource_get_current()!=source_before_fake)failed=1;
			uint64_t restored=observed_ns();
			native=source_before_fake->read(source_before_fake);
			ticks=(native-reference)&source_before_fake->mask;
			if(!clocksource_test_bracket(wrapped_ns,restored,
				clocksource_test_nanoseconds(ticks,source_before_fake->frequency),quantum))failed=1;
		}
		if(registered&&clocksource_unregister(&source))failed=1;
		__atomic_store_n(&race.stop,true,__ATOMIC_RELEASE);
		joined=selftest_task_join(reader,NULL);
		if(failed||joined||__atomic_load_n(&race.failed,__ATOMIC_ACQUIRE))
			return EIO;
	}
	return 0;
}

REGISTER_DRIVER_SELFTEST(clocksource_wrap,"clocksource",
	"clocksource wraparound self test",run,SELFTEST_DEFAULT);
