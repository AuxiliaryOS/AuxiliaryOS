/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * RLIMIT_NPROC: fork of a user at it is EAGAIN and works again once a task
 * of it is gone, root is not held to it, and set*uid() beyond it succeeds
 * while the execve after it is EAGAIN. pids.max: the same for a group.
 */
#include<defines.h>
#include<errno.h>
#include<fcntl.h>
#include<signal.h>
#include<stdbool.h>
#include<string.h>
#include<unistd.h>
#include<sys/resource.h>
#include<sys/stat.h>
#include<sys/wait.h>

extern void ktest_check(bool ok,const char*what);

#define TEST_UID 65519

static pid_t paused_fork(void){
	const pid_t pid=fork();
	if(!pid){
		for(;;)pause();
	}
	return pid;
}

static void reap(pid_t pid){
	if(pid<=0)return;
	kill(pid,SIGKILL);
	waitpid(pid,NULL,0);
}

static int limit_set(unsigned tasks){
	const struct rlimit limit={tasks,tasks};
	return setrlimit(RLIMIT_NPROC,&limit);
}

// runs as TEST_UID with a limit of two tasks, itself one of them
static int child_fork_limit(void){
	if(limit_set(2)||setuid(TEST_UID))return 1;
	const pid_t one=paused_fork();
	if(one<0)return 2;
	const pid_t two=paused_fork();
	const int error=errno;
	reap(one);
	if(two>=0){
		reap(two);
		return 3;
	}
	if(error!=EAGAIN)return 4;
	const pid_t again=paused_fork();
	if(again<0)return 5;
	reap(again);
	return 0;
}

// a second task of TEST_UID under a limit of one
static int child_exec_limit(void){
	char*argv[]={"true",NULL};
	if(limit_set(1)||setuid(TEST_UID))return 1;
	execve("/bin/true",argv,NULL);
	return errno==EAGAIN?0:2;
}

static int child_root(void){
	if(limit_set(0))return 1;
	const pid_t pid=paused_fork();
	if(pid<0)return 2;
	reap(pid);
	return 0;
}

static int run(int(*body)(void)){
	int status=0;
	const pid_t pid=fork();
	if(!pid)_exit(body());
	if(pid<0||waitpid(pid,&status,0)!=pid||!WIFEXITED(status))return -1;
	return WEXITSTATUS(status);
}

#define PIDS_GROUP "/sys/fs/cgroup/ktest-pids"

static bool write_text(const char*path,const char*text){
	const int fd=open(path,O_WRONLY);
	if(fd<0)return false;
	const bool done=write(fd,text,strlen(text))==(ssize_t)strlen(text);
	close(fd);
	return done;
}

static bool reads(const char*path,const char*want){
	char text[64]={0};
	const int fd=open(path,O_RDONLY);
	if(fd<0)return false;
	const ssize_t got=read(fd,text,sizeof(text)-1);
	close(fd);
	return got>0&&!strcmp(text,want);
}

// in a group of two tasks at most, itself one of them
static int child_pids_max(void){
	if(!write_text(PIDS_GROUP "/cgroup.procs","0"))return 1;
	if(!reads(PIDS_GROUP "/pids.current","1\n"))return 2;
	const pid_t one=paused_fork();
	if(one<0)return 3;
	const pid_t two=paused_fork();
	const int error=errno;
	reap(one);
	if(two>=0){
		reap(two);
		return 4;
	}
	if(error!=EAGAIN)return 5;
	const pid_t again=paused_fork();
	if(again<0)return 6;
	reap(again);
	return 0;
}

static void test_pids_max(void){
	ktest_check(write_text("/sys/fs/cgroup/cgroup.subtree_control","+pids")&&
		!mkdir(PIDS_GROUP,0755)&&write_text(PIDS_GROUP "/pids.max","2"),"pids: make a limited group");
	ktest_check(!run(child_pids_max),"pids: fork at pids.max is EAGAIN until a task goes");
	ktest_check(reads(PIDS_GROUP "/pids.current","0\n")&&reads(PIDS_GROUP "/pids.events","max 1\n"),
		"pids: the count goes back to zero and the refusal is recorded");
	ktest_check(!rmdir(PIDS_GROUP),"pids: remove the group");
}

void test_user_limits(void){
	test_pids_max();
	ktest_check(!run(child_fork_limit),"nproc: fork at the limit is EAGAIN until a task goes");
	ktest_check(!run(child_root),"nproc: root is not limited");
	// a task of TEST_UID to stand beside the one which calls execve
	int ready[2];
	if(pipe(ready)){
		ktest_check(false,"nproc: pipe");
		return;
	}
	const pid_t holder=fork();
	if(!holder){
		if(setuid(TEST_UID)||write(ready[1],"r",1)!=1)_exit(1);
		for(;;)pause();
	}
	close(ready[1]);
	char byte;
	const bool held=holder>0&&read(ready[0],&byte,1)==1;
	ktest_check(held&&!run(child_exec_limit),"nproc: execve after setuid beyond the limit is EAGAIN");
	reap(holder);
	close(ready[0]);
}
