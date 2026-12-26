/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * What it costs to open a file, in time and in kernel memory. Only run by
 * name (ktest --only open-bench): it judges nothing but that the calls work,
 * and its numbers are for comparing two builds on one machine.
 */
#include<tests/wait.h>
#include<errno.h>
#include<fcntl.h>
#include<stdbool.h>
#include<stdint.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<time.h>
#include<unistd.h>
#include<sys/mount.h>
#include<sys/stat.h>
#include<sys/wait.h>

extern void ktest_check(bool ok,const char*what);
#define check ktest_check

#define SAMPLES  9
#define OPENS    20000
/* A task has at most 512 descriptors, so many files take many tasks. */
#define HOLDERS  25
#define HELD     400
#define ROUNDS   3
/* The third partition of the tests' own disk, see utils/ext-test-image.sh */
#define EXT4_DEV "/dev/vda3"
#define EXT4_DIR "/tmp/open-bench-ext4"

static uint64_t now(void){
	struct timespec value={0};
	clock_gettime(CLOCK_MONOTONIC,&value);
	return (uint64_t)value.tv_sec*1000000000ULL+(uint64_t)value.tv_nsec;
}

static void time_opens(const char*what,const char*path){
	uint64_t values[SAMPLES];
	unsigned errors=0;
	for(unsigned sample=0;sample<SAMPLES;sample++){
		uint64_t start=now();
		for(unsigned i=0;i<OPENS;i++){
			int fd=open(path,O_RDONLY);
			if(fd<0)errors++;
			else close(fd);
		}
		uint64_t value=now()-start;
		unsigned at=sample;
		while(at&&values[at-1]>value)values[at]=values[at-1],at--;
		values[at]=value;
	}
	check(!errors,"open bench: every open of a timed file works");
	printf("open bench: %s %s open+close median=%llu ns min=%llu ns max=%llu ns\n",what,path,
		(unsigned long long)(values[SAMPLES/2]/OPENS),(unsigned long long)(values[0]/OPENS),
		(unsigned long long)(values[SAMPLES-1]/OPENS));
}

static void time_new_file(const char*what,const char*dir){
	char path[128];
	snprintf(path,sizeof(path),"%s/open-bench-%d",dir,(int)getpid());
	int fd=open(path,O_CREAT|O_EXCL|O_RDWR,0600);
	check(fd>=0,"open bench: make the file to time");
	if(fd<0)return;
	close(fd);
	time_opens(what,path);
	unlink(path);
}

typedef struct memory{
	long long free_kb,slab_kb;
}memory;

static bool read_memory(memory*out){
	char text[4096];
	size_t used=0;
	ssize_t got;
	int fd=open("/proc/meminfo",O_RDONLY);
	if(fd<0)return false;
	while(used<sizeof(text)-1&&(got=read(fd,text+used,sizeof(text)-1-used))>0)used+=(size_t)got;
	close(fd);
	text[used]=0;
	const char*free_at=strstr(text,"MemFree:"),*slab_at=strstr(text,"\nSlab:");
	if(!free_at||!slab_at)return false;
	out->free_kb=strtoll(free_at+strlen("MemFree:"),NULL,10);
	out->slab_kb=strtoll(slab_at+strlen("\nSlab:"),NULL,10);
	return true;
}

/* The names in /proc/self of files which this task can read. */
static unsigned own_files(char names[][32],unsigned most){
	struct entry{uint64_t inode;int64_t offset;uint16_t length;uint8_t type;char name[];}*e;
	_Alignas(8) char entries[4096];
	unsigned count=0;
	ssize_t length;
	int dir=open("/proc/self",O_RDONLY|O_DIRECTORY);
	while(dir>=0&&(length=getdents64(dir,entries,sizeof(entries)))>0){
		for(ssize_t at=0;at<length&&count<most;at+=e->length){
			struct stat st;
			int fd;
			e=(struct entry*)(entries+at);
			if(strlen(e->name)>=32||(fd=openat(dir,e->name,O_RDONLY|O_NOFOLLOW))<0)continue;
			if(!fstat(fd,&st)&&S_ISREG(st.st_mode))strcpy(names[count++],e->name);
			close(fd);
		}
	}
	if(dir>=0)close(dir);
	return count;
}

/* Opens HELD files: path again and again, or each file of its own /proc/self in turn. */
static bool hold_files(const char*path){
	char names[64][32],file[64];
	unsigned held=0,count=path?0:own_files(names,64);
	if(!path&&!count)return false;
	for(;held<HELD;held++){
		if(!path)snprintf(file,sizeof(file),"/proc/self/%s",names[held%count]);
		if(open(path?path:file,O_RDONLY)<0)return false;
	}
	return true;
}

/* How many of the holders say yes before there is none left to answer. */
static unsigned answers(int from){
	unsigned yes=0;
	char answer;
	for(unsigned i=0;i<HOLDERS;i++){
		ssize_t got;
		while((got=read(from,&answer,1))<0&&errno==EINTR);
		if(got!=1)break;
		yes+=answer=='y';
	}
	return yes;
}

static void wait_closed(int fd){
	char none;
	while(read(fd,&none,1)<0&&errno==EINTR);
}

static void measure_held(const char*what,const char*path){
	int start[2]={-1,-1},leave[2]={-1,-1},said[2]={-1,-1};
	memory before={0},during={0},after={0};
	pid_t holders[HOLDERS];
	unsigned count=0;
	fflush(stdout);
	bool ok=!pipe(start)&&!pipe(leave)&&!pipe(said);
	for(;ok&&count<HOLDERS;count++){
		if((holders[count]=fork())<0)break;
		if(holders[count])continue;
		close(start[1]),close(leave[1]),close(said[0]);
		if(write(said[1],"y",1)!=1)_exit(1);
		wait_closed(start[0]);
		if(write(said[1],hold_files(path)?"y":"n",1)!=1)_exit(1);
		wait_closed(leave[0]);
		_exit(0);
	}
	if(said[1]>=0)close(said[1]);
	ok=ok&&count==HOLDERS&&answers(said[0])==HOLDERS&&read_memory(&before);
	if(start[1]>=0)close(start[1]);
	ok=ok&&answers(said[0])==HOLDERS&&read_memory(&during);
	if(leave[1]>=0)close(leave[1]);
	for(unsigned i=0;i<count;i++)while(waitpid(holders[i],NULL,0)<0&&errno==EINTR);
	ok=read_memory(&after)&&ok;
	if(start[0]>=0)close(start[0]);
	if(leave[0]>=0)close(leave[0]);
	if(said[0]>=0)close(said[0]);
	check(ok,"open bench: hold many files open at once");
	if(!ok)return;
	const long long files=HOLDERS*HELD;
	printf("open bench: %s held=%lld slab=%+lld kB (%lld bytes each) free=%+lld kB (%lld bytes each) "
		"slab after=%+lld kB\n",what,files,
		during.slab_kb-before.slab_kb,(during.slab_kb-before.slab_kb)*1024/files,
		during.free_kb-before.free_kb,(before.free_kb-during.free_kb)*1024/files,
		after.slab_kb-before.slab_kb);
}

void test_open_bench(void){
	struct stat st;
	int r;
	time_new_file("tmpfs","/tmp");
	time_opens("proc","/proc/meminfo");
	time_opens("proc","/proc/self/status");
	if(stat(EXT4_DEV,&st)||(mkdir(EXT4_DIR,0700)&&errno!=EEXIST))
		printf("open bench: no %s, ext4 is not timed\n",EXT4_DEV);
	else{
		test_wait_while((r=mount(EXT4_DEV,EXT4_DIR,"ext4",0,"rw"))!=0&&errno==EBUSY)usleep(10000);
		check(!r,"open bench: mount the ext4 of the test disk");
		if(!r){
			time_new_file("ext4",EXT4_DIR);
			check(!umount(EXT4_DIR),"open bench: unmount it");
		}
		rmdir(EXT4_DIR);
	}
	char path[64];
	snprintf(path,sizeof(path),"/tmp/open-bench-%d",(int)getpid());
	int fd=open(path,O_CREAT|O_EXCL|O_RDWR,0600);
	check(fd>=0,"open bench: make the file to hold");
	if(fd>=0)close(fd);
	// the first round also pays for what stays cached
	for(unsigned round=0;round<ROUNDS;round++){
		if(fd>=0)measure_held("tmpfs, one file",path);
		measure_held("proc, one file","/proc/meminfo");
		measure_held("proc, each task's own files",NULL);
	}
	if(fd>=0)unlink(path);
}
