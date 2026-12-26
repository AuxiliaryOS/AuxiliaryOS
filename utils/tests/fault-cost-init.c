// SPDX-License-Identifier: LGPL-3.0-or-later
/*
 * Guest half of the fault cost measurement: an empty system call, anonymous and
 * file page faults, and fork plus exec. The numbers are printed, not judged;
 * only the fault counts of getrusage are checked.
 */

#define _GNU_SOURCE
#include<fcntl.h>
#include<linux/reboot.h>
#include<stdint.h>
#include<stdio.h>
#include<sys/mman.h>
#include<sys/mount.h>
#include<sys/resource.h>
#include<sys/stat.h>
#include<sys/syscall.h>
#include<sys/wait.h>
#include<time.h>
#include<unistd.h>

#define PAGES 1000
#define EXECS 300

static uint64_t now(void){
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC,&t);
	return (uint64_t)t.tv_sec*1000000000U+(uint64_t)t.tv_nsec;
}

static long minor_faults(void){
	struct rusage usage={0};
	getrusage(RUSAGE_SELF,&usage);
	return usage.ru_minflt;
}

static uint64_t touch(int fd,int flags,long*faults){
	volatile char*map=mmap(NULL,PAGES*4096,PROT_READ,flags,fd,0);
	if(map==MAP_FAILED)return 0;
	long before=minor_faults();
	uint64_t start=now();
	for(int i=0;i<PAGES;i++)(void)map[i*4096];
	uint64_t spent=now()-start;
	*faults=minor_faults()-before;
	munmap((void*)map,PAGES*4096);
	return spent;
}

/*
 * One process for each CPU faulting anonymous pages in and giving them back at
 * the same time: what the page allocator's locks cost when shared.
 */
static void contention(unsigned cpus){
	enum{ROUNDS=50};
	for(int repeat=0;repeat<3;repeat++){
		uint64_t start=now();
		for(unsigned i=0;i<cpus;i++){
			pid_t child=fork();
			if(child)continue;
			long faults=0;
			for(int round=0;round<ROUNDS;round++)
				if(!touch(-1,MAP_PRIVATE|MAP_ANONYMOUS,&faults))_exit(1);
			_exit(0);
		}
		for(unsigned i=0;i<cpus;i++){
			int status=0;
			if(wait(&status)<0||status)printf("FAULT-COST-FAIL: a faulting process\n");
		}
		/* each process reads PAGES pages ROUNDS times over */
		printf("FAULT-COST cpus=%u contended_ns=%llu\n",cpus,
			(unsigned long long)((now()-start)/(ROUNDS*PAGES)));
	}
}

int main(int argc,char**argv){
	static char page[4096];
	(void)argv;
	if(argc>1)return 0;
	long cpus=sysconf(_SC_NPROCESSORS_ONLN);
	if(cpus>1){
		contention((unsigned)cpus);
		printf("FAULT-COST-DONE\n");
		fflush(stdout);
		syscall(SYS_reboot,LINUX_REBOOT_MAGIC1,LINUX_REBOOT_MAGIC2,LINUX_REBOOT_CMD_POWER_OFF,NULL);
		_exit(1);
	}
	mkdir("/tmp",0755);
	mount("tmpfs","/tmp","tmpfs",0,NULL);
	int fd=open("/tmp/file",O_CREAT|O_RDWR,0644);
	for(int i=0;i<PAGES;i++){
		page[0]=(char)i;
		if(write(fd,page,4096)!=4096)printf("FAULT-COST-FAIL: write\n");
	}
	for(int round=0;round<7;round++){
		long file_faults=0,anon_faults=0;
		uint64_t file=touch(fd,MAP_PRIVATE,&file_faults),anon=touch(-1,MAP_PRIVATE|MAP_ANONYMOUS,&anon_faults);
		uint64_t start=now();
		for(int i=0;i<PAGES;i++)syscall(SYS_getppid);
		uint64_t calls=now()-start;
		printf("FAULT-COST file_ns=%llu anon_ns=%llu syscall_ns=%llu file_faults=%ld anon_faults=%ld\n",
			(unsigned long long)(file/PAGES),(unsigned long long)(anon/PAGES),(unsigned long long)(calls/PAGES),
			file_faults,anon_faults);
		if(file_faults<PAGES||anon_faults<PAGES)printf("FAULT-COST-FAIL: faults not counted\n");
	}
	for(int round=0;round<5;round++){
		uint64_t begin=now();
		for(int i=0;i<EXECS;i++){
			pid_t child=fork();
			if(!child){
				execl("/init","init","x",(char*)NULL);
				_exit(1);
			}
			waitpid(child,NULL,0);
		}
		printf("FAULT-COST fork_exec_us=%.1f\n",(now()-begin)/EXECS/1e3);
	}
	printf("FAULT-COST-DONE\n");
	fflush(stdout);
	syscall(SYS_reboot,LINUX_REBOOT_MAGIC1,LINUX_REBOOT_MAGIC2,LINUX_REBOOT_CMD_POWER_OFF,NULL);
	_exit(1);
}
