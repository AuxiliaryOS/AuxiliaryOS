/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "audit-drain-test"
#include<errno.h>
#include<stdint.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/core/log.h>
#include<kernel/security/security.h>
#include<kernel/security/audit.h>
#include<kernel/task/sync.h>
#include<kernel/task/task-api.h>
#include<kernel/task/workqueue.h>
#include<kernel/tests/selftest.h>
#include<kernel/time/timer.h>

/* More than the audit ring holds, in domains few enough to each be logged. */
#define FLOOD_DOMAINS 200U
#define FLOOD_EACH 5U
#define LINE_BYTES 1024U

static unsigned passed,failed,hold_point,armed;
static completion held=completion_initiator("audit-drain-held");
static completion released=completion_initiator("audit-drain-released");

static void check(bool ok,const char*what){
	if(ok)passed++;
	else{
		failed++;
		log_error("FAIL: %s",what);
	}
}

static void hold_worker(unsigned point){
	if(point!=hold_point||!__atomic_exchange_n(&armed,0,__ATOMIC_ACQ_REL))return;
	complete(&held);
	(void)wait_for_completion_uninterruptible_timeout(&released,10000);
}

static void release_worker(work_struct*work){
	(void)work;
	complete(&released);
}
static DECLARE_DELAYED_WORK(release_work,release_worker);

static void deny(const char*tag,unsigned index){
	struct security_audit_record record={.result=-EACCES};
	strlcpy(record.type,"AVC_DENIED",sizeof(record.type));
	snprintf(record.scontext,sizeof(record.scontext),"%s_%u",tag,index);
	strlcpy(record.tcontext,"drain_target",sizeof(record.tcontext));
	strlcpy(record.tclass,"file",sizeof(record.tclass));
	strlcpy(record.perms,"read",sizeof(record.perms));
	security_audit_record(&record);
}

/* Occupies the worker at point with one denial of tag, named 0. */
static bool hold(unsigned point,const char*tag){
	completion_reinit(&held);
	completion_reinit(&released);
	hold_point=point;
	__atomic_store_n(&armed,1,__ATOMIC_RELEASE);
	deny(tag,0);
	security_audit_flush();
	return !wait_for_completion_uninterruptible_timeout(&held,5000);
}

/* The lines of the kernel log with needle in them, and the number the last one starts its message with. */
static unsigned logged(const char*needle,unsigned long long*number){
	static char line[LINE_BYTES];
	uint64_t cursor=0;
	size_t length=0;
	unsigned found=0;
	while(!log_read(&cursor,line,sizeof(line)-1,&length)){
		const char*at;
		line[length<sizeof(line)?length:sizeof(line)-1]=0;
		if(!(at=strstr(line,needle)))continue;
		found++;
		if(number&&(at=strstr(line,"audit: ")))*number=strtoull(at+7,NULL,10);
	}
	return found;
}

static uint64_t drain(uint64_t ms){
	const uint64_t start=timer_read_milliseconds();
	security_audit_drain(ms);
	return timer_read_milliseconds()-start;
}

static int audit_drain_selftest(void){
	static unsigned run;
	char tag[4][32];
	passed=failed=0;
	run++;
	for(unsigned i=0;i<4;i++)snprintf(tag[i],sizeof(tag[i]),"drain_%u_%u",run,i);
	(void)drain(1000);
	security_audit_test_hook(hold_worker);

	check(hold(0,tag[0]),"the worker is held before it takes a record");
	for(unsigned i=1;i<8;i++)deny(tag[0],i);
	uint64_t elapsed=drain(50);
	check(elapsed<150,"a held worker does not keep the drain past its time");
	check(logged(tag[0],NULL)==8,"every denial is logged once, without the worker");
	complete(&released);
	(void)drain(1000);
	check(logged(tag[0],NULL)==8,"and not again by it");

	const unsigned before=logged("did not reach the log",NULL);
	unsigned long long missing=0;
	check(hold(1,tag[1]),"the worker is held with a record not yet logged");
	for(unsigned i=1;i<4;i++)deny(tag[1],i);
	elapsed=drain(100);
	check(elapsed>=100&&elapsed<200,"the drain waits for that record, and no longer than asked");
	check(logged(tag[1],NULL)==3,"the others are logged");
	check(logged("did not reach the log",&missing)==before+1&&missing==1,"the one missing is told");
	complete(&released);
	(void)drain(1000);
	check(logged(tag[1],NULL)==4,"the worker logs its own once it goes on");

	check(hold(1,tag[2]),"the worker is held again");
	queue_delayed_work(system_wq,&release_work,50);
	(void)drain(2000);
	check(logged(tag[2],NULL)==1,"the drain returns with what the worker had");
	check(logged("did not reach the log",NULL)==before+1,"and tells of nothing missing");

	/* Rate windows of the denials above are over. */
	task_msleep(1100);
	check(hold(0,tag[3]),"the worker is held for a flood");
	for(unsigned i=1;i<FLOOD_DOMAINS*FLOOD_EACH;i++)deny(tag[3],i%FLOOD_DOMAINS);
	(void)drain(5000);
	const unsigned kept=logged(tag[3],NULL);
	check(logged("did not reach the log",&missing)==before+2&&missing&&
		kept+missing==FLOOD_DOMAINS*FLOOD_EACH,"what the ring overwrote is told, to the record");
	complete(&released);
	(void)drain(1000);
	security_audit_test_hook(NULL);
	log_info("audit drain self test done: %u passed, %u failed",passed,failed);
	return failed?-EIO:0;
}

REGISTER_DRIVER_SELFTEST(audit_drain,"audit-drain","the last audit records before a stop",
	audit_drain_selftest,SELFTEST_DEFAULT);
