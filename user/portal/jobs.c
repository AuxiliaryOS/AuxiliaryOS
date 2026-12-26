/* SPDX-License-Identifier: LGPL-3.0-or-later */

/*
 * What is done with a user's files is done by a child which is wholly that user,
 * and the portal does not wait for it: the child's socket and its end are polled
 * with everything else.
 */

#include"portal.h"
#include<errno.h>
#include<poll.h>
#include<signal.h>
#include<string.h>
#include<sys/capability.h>
#include<sys/mman.h>
#include<sys/pidfd.h>
#include<sys/prctl.h>
#include<sys/socket.h>
#include<sys/wait.h>
#include<unistd.h>

/* How long one request's child may take: it may be starved or stuck in a file system. */
#define PORTAL_JOB_TIMEOUT_MS 30000
/* How long one who waits for a killed child gives it to go. */
#define PORTAL_JOB_KILL_MS 1000
#define PORTAL_JOB_STAGE_SIZE 4096U

typedef struct portal_job_reply{int error;}portal_job_reply;

static int portal_job_timeout_ms=PORTAL_JOB_TIMEOUT_MS;
/* Children with no job which had not ended when they were left, all of them. */
static pid_t portal_job_lost[PORTAL_JOBS_MAX];
/* Test-only: no child can be waited for. */
static bool portal_job_no_pidfd;
/* Test-only: how many have been started. */
static size_t portal_job_started;

void portal_job_test_timeout(int timeout_ms){
	portal_job_timeout_ms=timeout_ms?:PORTAL_JOB_TIMEOUT_MS;
}

void portal_job_test_no_pidfd(bool failed){
	portal_job_no_pidfd=failed;
}

size_t portal_job_test_lost(void){
	size_t count=0;
	for(size_t i=0;i<PORTAL_JOBS_MAX;i++)count+=portal_job_lost[i]!=0;
	return count;
}

static void portal_job_reap_lost(void){
	for(size_t i=0;i<PORTAL_JOBS_MAX;i++)
		if(portal_job_lost[i]&&waitpid(portal_job_lost[i],NULL,WNOHANG))portal_job_lost[i]=0;
}

/* portal_job_start makes sure that there is room for one. */
static void portal_job_lose(pid_t pid){
	for(size_t i=0;i<PORTAL_JOBS_MAX;i++)if(!portal_job_lost[i]){portal_job_lost[i]=pid;return;}
}

static int portal_job_harden(void){
	struct __user_cap_header_struct header={_LINUX_CAPABILITY_VERSION_3,0};
	struct __user_cap_data_struct caps[2]={{0}};
	if(capset(&header,caps)<0)return -1;
	return prctl(PR_SET_NO_NEW_PRIVS,1UL,0UL,0UL,0UL)<0?-1:0;
}

/* The range is left early when a file cannot be flushed, so go on past it. */
static void portal_job_close_range(unsigned first,unsigned last){
	for(unsigned i=0;i<1024U&&close_range(first,last,0)<0;i++){}
}

/* The child has no use for anything of the portal's but what its request names. */
static void portal_job_close_others(int sock,const int*keep,size_t count){
	unsigned first=3;
	for(;;){
		unsigned next=(unsigned)-1;
		if(sock>=(int)first)next=(unsigned)sock;
		for(size_t i=0;i<count;i++)if(keep[i]>=(int)first&&(unsigned)keep[i]<next)next=(unsigned)keep[i];
		if(next==(unsigned)-1)break;
		if(next>first)portal_job_close_range(first,next-1U);
		first=next+1U;
	}
	portal_job_close_range(first,(unsigned)-1);
}

static _Noreturn void portal_job_child(
	const portal_user_credential*credential,const portal_job_spec*spec,
	uint32_t*stage,int sock
){
	portal_job_reply reply={0};
	struct iovec vector={.iov_base=&reply,.iov_len=sizeof(reply)};
	union{struct cmsghdr align;char bytes[CMSG_SPACE(sizeof(int)*PORTAL_JOB_FDS_MAX)];}control;
	struct msghdr message={.msg_iov=&vector,.msg_iovlen=1};
	int fds[GUI_FILE_CHOOSER_FILES_MAX],count=0;
	char start;
	ssize_t started;
	/* Nothing is done, or flushed, before the portal can wait for the child. */
	do started=recv(sock,&start,sizeof(start),0);
	while(started<0&&errno==EINTR);
	if(started!=(ssize_t)sizeof(start))_exit(1);
	portal_job_close_others(sock,spec->keep,spec->keep_count);
	if(setgroups(credential->group_count,credential->groups)<0||
		setresgid(credential->gid,credential->gid,credential->gid)<0||
		setresuid(credential->uid,credential->uid,credential->uid)<0||
		portal_job_harden()<0||
		(count=spec->action(credential,spec->opaque,fds,stage))<0)
		reply.error=errno?:EIO,count=0;
	if(count){
		memset(&control,0,sizeof(control));
		message.msg_control=control.bytes;
		message.msg_controllen=CMSG_SPACE(sizeof(int)*(size_t)count);
		struct cmsghdr*header=CMSG_FIRSTHDR(&message);
		header->cmsg_level=SOL_SOCKET;
		header->cmsg_type=SCM_RIGHTS;
		header->cmsg_len=CMSG_LEN(sizeof(int)*(size_t)count);
		memcpy(CMSG_DATA(header),fds,sizeof(int)*(size_t)count);
	}
	(void)sendmsg(sock,&message,0);
	_exit(reply.error?1:0);
}

int portal_job_start(portal_job*job,const portal_user_credential*credential,
	const portal_job_spec*spec
){
	uint32_t stage_unused=0,*stage=&stage_unused;
	int pair[2],pidfd,saved;
	pid_t child;
	if(!job||!credential||!spec||!spec->action||spec->fds>GUI_FILE_CHOOSER_FILES_MAX){
		errno=EINVAL;return -1;
	}
	portal_job_reap_lost();
	if(portal_job_test_lost()==PORTAL_JOBS_MAX){errno=EAGAIN;return -1;}
	memset(job,0,sizeof(*job));
	if(spec->staged){
		void*page=mmap(NULL,PORTAL_JOB_STAGE_SIZE,PROT_READ|PROT_WRITE,
			MAP_SHARED|MAP_ANONYMOUS,-1,0);
		if(page==MAP_FAILED)return -1;
		job->stage=stage=page;
	}
	if(socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,pair)<0)goto unmap;
	child=fork();
	if(child<0){saved=errno;close(pair[0]);close(pair[1]);errno=saved;goto unmap;}
	if(!child){
		/* Else the end of the portal's side would not be seen. */
		close(pair[0]);
		portal_job_child(credential,spec,stage,pair[1]);
	}
	close(pair[1]);
	if(portal_job_no_pidfd)errno=EMFILE,pidfd=-1;
	else pidfd=pidfd_open(child,0);
	if(pidfd<0){
		saved=errno;
		close(pair[0]);
		(void)kill(child,SIGKILL);
		/* The service stops for no child, so one not gone yet is reaped later. */
		if(!waitpid(child,NULL,WNOHANG))portal_job_lose(child);
		errno=saved;
		goto unmap;
	}
	(void)send(pair[0],"",1,MSG_NOSIGNAL);
	job->pid=child,job->pidfd=pidfd,job->sock=pair[0];
	job->expected=spec->fds;
	job->deadline=portal_now()+(uint64_t)portal_job_timeout_ms;
	portal_job_started++;
	return 0;
unmap:
	saved=errno;
	if(job->stage)(void)munmap(job->stage,PORTAL_JOB_STAGE_SIZE);
	job->stage=NULL;
	errno=saved;
	return -1;
}

static void portal_job_close_fds(const int*fds,size_t count){
	for(size_t i=0;i<count;i++)if(fds[i]>=0)close(fds[i]);
}

bool portal_job_rights(struct msghdr*message,int*fds,size_t max,size_t*count){
	const char*end=(const char*)message->msg_control+message->msg_controllen;
	size_t headers=0;
	/* Cut short, something is missing; what did arrive is still taken, to be closed. */
	bool valid=!(message->msg_flags&MSG_CTRUNC);
	*count=0;
	if(message->msg_controllen&&!CMSG_FIRSTHDR(message))valid=false;
	for(struct cmsghdr*header=CMSG_FIRSTHDR(message);header;header=CMSG_NXTHDR(message,header)){
		const size_t room=(size_t)(end-(const char*)header);
		/* Not a whole header, or too short to have data or to tell where the next one is. */
		if(room<CMSG_LEN(0)||header->cmsg_len<CMSG_LEN(0)){valid=false;break;}
		size_t length=header->cmsg_len;
		/* Nothing outside the buffer is read, whatever the header claims. */
		if(length>room)length=room,valid=false;
		if(header->cmsg_level!=SOL_SOCKET||header->cmsg_type!=SCM_RIGHTS){valid=false;continue;}
		const size_t bytes=length-CMSG_LEN(0);
		size_t passed=bytes/sizeof(int);
		if(bytes%sizeof(int))valid=false;
		if(passed>max-*count)passed=max-*count,valid=false;
		/* Every whole one is taken, so that the caller can close it. */
		memcpy(fds+*count,CMSG_DATA(header),passed*sizeof(int));
		*count+=passed,headers++;
	}
	return valid&&headers<=1;
}

/* The one answer, or false while there is none. Anything unexpected fails it. */
static bool portal_job_receive(portal_job*job,portal_result*result){
	portal_job_reply reply={0};
	struct iovec vector={.iov_base=&reply,.iov_len=sizeof(reply)};
	union{struct cmsghdr align;char bytes[CMSG_SPACE(sizeof(int)*PORTAL_JOB_FDS_MAX)];}control;
	struct msghdr message={.msg_iov=&vector,.msg_iovlen=1,
		.msg_control=control.bytes,.msg_controllen=sizeof(control.bytes)};
	int fds[PORTAL_JOB_FDS_MAX];
	size_t count=0;
	ssize_t length;
	memset(&control,0,sizeof(control));
	do length=recvmsg(job->sock,&message,MSG_CMSG_CLOEXEC|MSG_DONTWAIT);
	while(length<0&&errno==EINTR);
	if(length<0){
		if(errno==EAGAIN)return false;
		result->error=errno;
		return true;
	}
	const bool valid=portal_job_rights(&message,fds,PORTAL_JOB_FDS_MAX,&count);
	if(!valid||length!=(ssize_t)sizeof(reply)||(message.msg_flags&MSG_TRUNC)||
		count!=(reply.error?0:job->expected)){
		portal_job_close_fds(fds,count);
		result->error=EPROTO;
		return true;
	}
	result->error=reply.error;
	result->count=count;
	memcpy(result->fds,fds,count*sizeof(int));
	return true;
}

/* Hand the result to whoever still wants it, once. */
static void portal_job_deliver(portal_job*job,portal_result*result){
	const portal_job_done_fn done=job->done;
	if(job->stage)result->stage=__atomic_load_n(job->stage,__ATOMIC_ACQUIRE);
	close(job->sock);
	job->sock=-1;
	job->done=NULL;
	if(done){
		job->delivering=true;
		done(job,result);
		job->delivering=false;
	}
	portal_job_close_fds(result->fds,result->count);
}

/* No answer is wanted any more; it stays until it is gone and reaped. */
static void portal_job_kill(portal_job*job){
	(void)kill(job->pid,SIGKILL);
	job->deadline=UINT64_MAX;
}

static void portal_job_free(portal_job*job){
	close(job->pidfd);
	if(job->sock>=0)close(job->sock);
	if(job->stage)(void)munmap(job->stage,PORTAL_JOB_STAGE_SIZE);
	memset(job,0,sizeof(*job));
}

void portal_job_step(portal_job*job,uint64_t now){
	portal_result result={0};
	if(!job->pid)return;
	if(job->sock>=0){
		if(portal_job_receive(job,&result))portal_job_deliver(job,&result);
		else if(now>=job->deadline){
			portal_job_kill(job);
			result.error=ETIMEDOUT;
			portal_job_deliver(job,&result);
		}
	}
	const pid_t ended=waitpid(job->pid,NULL,WNOHANG);
	if(ended==job->pid||(ended<0&&errno==ECHILD)){
		/* It may have answered and gone since it was looked at. */
		if(job->sock>=0){
			if(!portal_job_receive(job,&result))result.error=EPROTO;
			portal_job_deliver(job,&result);
		}
		portal_job_free(job);
	}else if(job->sock<0&&now>=job->deadline)portal_job_kill(job);
}

void portal_job_abandon(portal_job*job){
	portal_result result={.error=ECANCELED};
	if(!job->pid)return;
	portal_job_kill(job);
	if(job->sock>=0)portal_job_deliver(job,&result);
}

nfds_t portal_job_poll(const portal_job*job,struct pollfd*fds){
	nfds_t count=0;
	if(!job->pid)return 0;
	if(job->sock>=0)fds[count++]=(struct pollfd){.fd=job->sock,.events=POLLIN};
	fds[count++]=(struct pollfd){.fd=job->pidfd,.events=POLLIN};
	return count;
}

int portal_job_remaining(const portal_job*job,uint64_t now,int timeout){
	if(!job->pid||job->deadline==UINT64_MAX)return timeout;
	const int remain=job->deadline>now?(int)(job->deadline-now):0;
	return timeout<0||remain<timeout?remain:timeout;
}

void portal_job_wait(portal_job*job){
	uint64_t give_up=UINT64_MAX;
	while(job->pid){
		struct pollfd fds[2];
		const nfds_t count=portal_job_poll(job,fds);
		uint64_t now=portal_now();
		int timeout=portal_job_remaining(job,now,-1);
		if(job->deadline==UINT64_MAX){
			if(give_up==UINT64_MAX)give_up=now+PORTAL_JOB_KILL_MS;
			if(now>=give_up)return;
			timeout=(int)(give_up-now);
		}
		if(poll(fds,count,timeout)<0&&errno!=EINTR){
			portal_job_abandon(job);
			continue;
		}
		portal_job_step(job,portal_now());
	}
}

void portal_job_forsake(portal_job*job){
	if(!job->pid)return;
	portal_job_lose(job->pid);
	portal_job_free(job);
}

portal_job*portal_job_slot(portal*s,uid_t uid){
	portal_job*slot=NULL;
	size_t own=0;
	for(size_t i=0;i<PORTAL_JOBS_MAX;i++){
		portal_job*job=&s->jobs[i];
		/* One which has ended is no longer in the way; this calls nobody back. */
		if(job->sock<0&&!job->delivering)portal_job_step(job,portal_now());
		if(!job->pid){if(!slot)slot=job;}
		else if(job->uid==uid)own++;
	}
	if(!slot||own>=PORTAL_JOBS_PER_UID){errno=EAGAIN;return NULL;}
	return slot;
}

void portal_jobs_step(portal*s){
	const uint64_t now=portal_now();
	portal_job_reap_lost();
	for(size_t i=0;i<PORTAL_JOBS_MAX;i++)portal_job_step(&s->jobs[i],now);
}

void portal_jobs_close(portal*s){
	for(size_t i=0;i<PORTAL_JOBS_MAX;i++)portal_job_abandon(&s->jobs[i]);
	/* What can be reaped now is; what cannot be goes to init with the portal. */
	for(size_t i=0;i<PORTAL_JOBS_MAX;i++)portal_job_wait(&s->jobs[i]);
}

size_t portal_jobs_test_started(void){
	return portal_job_started;
}

size_t portal_jobs_test_count(const portal*s){
	size_t count=0;
	for(size_t i=0;i<PORTAL_JOBS_MAX;i++)count+=s->jobs[i].pid!=0;
	return count;
}

void portal_jobs_test_expire(portal*s){
	for(size_t i=0;i<PORTAL_JOBS_MAX;i++)if(s->jobs[i].pid&&s->jobs[i].sock>=0)s->jobs[i].deadline=0;
}
