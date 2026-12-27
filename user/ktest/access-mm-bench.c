/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <syscall.h>
#include <time.h>
#include <unistd.h>
#include "access.h"

extern void ktest_check(bool ok,const char *what);

#define BENCH_SAMPLES 9U
#define BENCH_FAULT_BYTES (32U*1024U*1024U)
#define BENCH_EXECS 100U

static uint64_t bench_now(void)
{
	struct timespec value;
	clock_gettime(CLOCK_MONOTONIC,&value);
	return (uint64_t)value.tv_sec*1000000000ULL+value.tv_nsec;
}

static void bench_report(const char *name,uint64_t values[BENCH_SAMPLES],unsigned long units)
{
	for(unsigned i=1;i<BENCH_SAMPLES;i++){
		uint64_t value=values[i];unsigned at=i;
		while(at&&values[at-1]>value){values[at]=values[at-1];at--;}
		values[at]=value;
	}
	printf("MM bench: %s median=%llu ns min=%llu ns max=%llu ns\n",name,
		(unsigned long long)(values[BENCH_SAMPLES/2]/units),(unsigned long long)(values[0]/units),
		(unsigned long long)(values[BENCH_SAMPLES-1]/units));
}

/* Touch every page of a fresh mapping once: one fault each. */
static bool bench_faults(long page)
{
	volatile char *at=mmap(NULL,BENCH_FAULT_BYTES,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
	if(at==MAP_FAILED)return false;
	for(size_t offset=0;offset<BENCH_FAULT_BYTES;offset+=(size_t)page)at[offset]=1;
	return !munmap((void*)at,BENCH_FAULT_BYTES);
}

/* Each of count processes does the faults at once. */
static bool bench_parallel(long page,unsigned count)
{
	bool fine=true;
	for(unsigned i=0;i<count;i++){
		pid_t child=fork();
		if(!child)_exit(bench_faults(page)?0:1);
		if(child<0)fine=false;
	}
	int status=0;
	while(wait(&status)>0)if(status)fine=false;
	return fine;
}

static void mm_bench(void)
{
	char commandline[1024]={0};
	int command=open("/proc/cmdline",O_RDONLY);
	if(command<0)return;
	ssize_t bytes=read(command,commandline,sizeof(commandline)-1);
	close(command);
	if(bytes<=0||!strstr(commandline,"ktest_only=mm-bench"))return;
	/* The step of the touches and the unit of the report, not asked of the kernel. */
	long page=4096,cpus=0;
	cpu_set_t set;
	CPU_ZERO(&set);
	/* The bytes of the mask written, or a negative errno. */
	if(syscall(SYS_sched_getaffinity,(uintn_t)0,sizeof(set),(uintn_t)&set,0,0,0)>0)
		for(unsigned cpu=0;cpu<CPU_SETSIZE;cpu++)cpus+=CPU_ISSET(cpu,&set);
	uint64_t faults[BENCH_SAMPLES],parallel[BENCH_SAMPLES],execs[BENCH_SAMPLES];
	bool valid=cpus>0;
	for(unsigned sample=0;valid&&sample<BENCH_SAMPLES;sample++){
		uint64_t start=bench_now();
		valid=bench_faults(page);
		faults[sample]=bench_now()-start;
		start=bench_now();
		valid=valid&&bench_parallel(page,(unsigned)cpus);
		parallel[sample]=bench_now()-start;
		start=bench_now();
		for(unsigned i=0;valid&&i<BENCH_EXECS;i++){
			int status=0;
			pid_t child=fork();
			if(!child){
				char*const argv[]={"true",NULL};
				execv("/bin/true",argv);
				_exit(127);
			}
			valid=child>0&&waitpid(child,&status,0)==child&&!status;
		}
		execs[sample]=bench_now()-start;
	}
	if(valid){
		unsigned long pages=BENCH_FAULT_BYTES/(unsigned long)page;
		printf("MM bench: cpus=%ld\n",cpus);
		bench_report("fault-per-page",faults,pages);
		bench_report("parallel-fault-per-page",parallel,pages);
		bench_report("fork-exec",execs,BENCH_EXECS);
	}
	ktest_check(valid,"memory benchmark operations complete without errors");
}

KTEST_ACCESS(mm_bench_test,"mm-bench",mm_bench);
