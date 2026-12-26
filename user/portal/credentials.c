/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"portal.h"
#include<errno.h>
#include<fcntl.h>
#include<signal.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<sys/capability.h>
#include<sys/mman.h>
#include<sys/prctl.h>
#include<sys/random.h>
#include<sys/syscall.h>
#include<unistd.h>
#include<sys/stat.h>
#include<sys/wait.h>

static int portal_credential_number(const char*text,uint32_t*number){
	char*end;
	unsigned long value;
	if(!text||!*text)return -1;
	errno=0;value=strtoul(text,&end,10);
	if(errno||*end||value>UINT32_MAX)return -1;
	*number=(uint32_t)value;
	return 0;
}

static int portal_credential_user(uid_t uid,portal_user_credential*credential){
	FILE*file=fopen("/etc/passwd","r");
	char*line=NULL;
	size_t capacity=0;
	int result=-1;
	if(!file)return -1;
	errno=0;
	while(getline(&line,&capacity,file)>=0){
		char*fields[7],*at=line;
		uint32_t user,group;
		for(unsigned i=0;i<7;i++){
			fields[i]=at;
			char*colon=strchr(at,':');
			if(i<6){if(!colon)goto next;*colon=0;at=colon+1;}
			else if(colon)*colon=0;
		}
		if(portal_credential_number(fields[2],&user)<0||
			portal_credential_number(fields[3],&group)<0||user!=uid)goto next;
		if(strlen(fields[0])>=sizeof(credential->name)||
			strlen(fields[5])>=sizeof(credential->home)){errno=ERANGE;break;}
		strcpy(credential->name,fields[0]);
		strcpy(credential->home,fields[5]);
		credential->uid=uid,credential->gid=(gid_t)group;
		result=0;break;
next:
		continue;
	}
	if(result<0&&errno==0)errno=ENOENT;
	free(line);fclose(file);
	return result;
}

int portal_credential_resolve_groups(uid_t uid,gid_t gid,const gid_t*groups,
	size_t group_count,portal_user_credential*credential){
	if(!credential||group_count>PORTAL_USER_GROUPS_MAX||
		(group_count&&!groups)){errno=EINVAL;return -1;}
	memset(credential,0,sizeof(*credential));
	if(portal_credential_user(uid,credential)<0)return -1;
	credential->gid=gid;
	credential->group_count=group_count;
	if(group_count)memcpy(credential->groups,groups,group_count*sizeof(*groups));
	return 0;
}

/* What a job left for one who waits for it here. */
typedef struct portal_credential_sync{
	int error,fd;
	uint32_t stage;
}portal_credential_sync;

static void portal_credential_sync_done(portal_job*job,portal_result*result){
	portal_credential_sync*sync=job->opaque;
	sync->error=result->error;
	sync->stage=result->stage;
	if(result->count){sync->fd=result->fds[0];result->fds[0]=-1;}
}

/* Returns the descriptor the job answered with, 0 when it has none. */
static int portal_credential_sync_wait(portal_job*job,uint32_t*stage){
	portal_credential_sync sync={.error=EPROTO,.fd=-1};
	job->done=portal_credential_sync_done;
	job->opaque=&sync;
	portal_job_wait(job);
	/* The job goes with this frame; a child which would not end is still reaped. */
	portal_job_forsake(job);
	if(stage)*stage=sync.stage;
	if(sync.error){
		if(sync.fd>=0)close(sync.fd);
		errno=sync.error;
		return -1;
	}
	return sync.fd>=0?sync.fd:0;
}

/* Credential changes zero revoked IPCBUS pool mappings. Every pool pointer
 * passed to a child action must be copied into private memory before the fork. */
static int portal_credential_run(const portal_user_credential*credential,
	const portal_job_spec*spec){
	portal_job job;
	if(portal_job_start(&job,credential,spec)<0)return -1;
	return portal_credential_sync_wait(&job,NULL);
}

#define PORTAL_PTRACE_ATTACH 16
#define PORTAL_PTRACE_DETACH 17

#define PORTAL_PROBE_SIGNAL 1
#define PORTAL_PROBE_TRACE  2
#define PORTAL_PROBE_UNSURE 4

/* Run by a process of the user's own: what it can do to its parent. */
static int portal_credential_probe_parent(void){
	char path[32];
	const pid_t parent=getppid();
	int memory,can=0;
	if(!kill(parent,0))can|=PORTAL_PROBE_SIGNAL;
	else if(errno!=EPERM)return PORTAL_PROBE_UNSURE;
	/* The C library's syscall() gives the kernel's own result, not errno. */
	const long traced=syscall(SYS_ptrace,PORTAL_PTRACE_ATTACH,parent,0,0,0,0);
	if(!traced){
		(void)waitpid(parent,NULL,0);
		(void)syscall(SYS_ptrace,PORTAL_PTRACE_DETACH,parent,0,0,0,0);
		return can|PORTAL_PROBE_TRACE;
	}
	if(traced!=-EPERM)return PORTAL_PROBE_UNSURE;
	snprintf(path,sizeof(path),"/proc/%d/mem",(int)parent);
	if((memory=open(path,O_RDWR|O_CLOEXEC))>=0){
		close(memory);
		return can|PORTAL_PROBE_TRACE;
	}
	return errno==EACCES||errno==EPERM?can:PORTAL_PROBE_UNSURE;
}

static int portal_credential_capture_state(
	const portal_user_credential*credential,void*opaque,int*fds,uint32_t*stage
){
	portal_credential_test_caps*state=opaque;
	struct __user_cap_header_struct header={_LINUX_CAPABILITY_VERSION_3,0};
	struct __user_cap_data_struct caps[2]={{0}};
	int no_new_privs,status;
	pid_t probe;
	(void)fds;
	(void)stage;
	/* Asked by one who is the user through and through. */
	if((probe=fork())<0)return -1;
	if(!probe){
		if(setresuid(credential->uid,credential->uid,credential->uid)<0)_exit(2);
		_exit(portal_credential_probe_parent());
	}
	while(waitpid(probe,&status,0)<0)if(errno!=EINTR)return -1;
	if(!WIFEXITED(status)||WEXITSTATUS(status)>=PORTAL_PROBE_UNSURE){errno=EIO;return -1;}
	state->user_may_signal=WEXITSTATUS(status)&PORTAL_PROBE_SIGNAL;
	state->user_may_trace=WEXITSTATUS(status)&PORTAL_PROBE_TRACE;
	const int dumpable=prctl(PR_GET_DUMPABLE,0UL,0UL,0UL,0UL);
	if(dumpable<0)return -1;
	state->dumpable=dumpable!=0;
	if(capget(&header,caps)<0)return -1;
	if((no_new_privs=prctl(PR_GET_NO_NEW_PRIVS,0UL,0UL,0UL,0UL))<0)return -1;
	for(unsigned i=0;i<2;i++){
		state->effective[i]=caps[i].effective;
		state->permitted[i]=caps[i].permitted;
		state->inheritable[i]=caps[i].inheritable;
	}
	state->no_new_privs=no_new_privs!=0;
	return 0;
}

int portal_credential_test_state(const portal_user_credential*credential,
	portal_credential_test_caps*state
){
	portal_credential_test_caps*shared;
	void*mapping;
	int r;
	if(!credential||!state){errno=EINVAL;return -1;}
	mapping=mmap(NULL,sizeof(*shared),PROT_READ|PROT_WRITE,
		MAP_SHARED|MAP_ANONYMOUS,-1,0);
	if(mapping==MAP_FAILED)return -1;
	shared=mapping;
	memset(shared,0,sizeof(*shared));
	const portal_job_spec spec={.action=portal_credential_capture_state,.opaque=shared};
	r=portal_credential_run(credential,&spec);
	if(!r)memcpy(state,shared,sizeof(*shared));
	munmap(shared,sizeof(*shared));
	return r;
}

static int portal_credential_stall(
	const portal_user_credential*credential,void*opaque,int*fds,uint32_t*stage
){
	(void)credential;
	(void)opaque;
	(void)fds;
	(void)stage;
	return raise(SIGSTOP);
}

int portal_credential_test_stall(const portal_user_credential*credential,int timeout_ms){
	const portal_job_spec spec={.action=portal_credential_stall};
	portal_job_test_timeout(timeout_ms);
	const int r=portal_credential_run(credential,&spec);
	const int saved=errno;
	portal_job_test_timeout(0);
	errno=saved;
	return r;
}

typedef struct portal_credential_path{
	const char*path;
	int flags;
	mode_t mode;
	/* Anything but a regular file is EINVAL. */
	bool regular;
}portal_credential_path;

int portal_credential_walk(const char*path,int flags,mode_t mode){
	char component[GUI_FILE_MANAGER_NAME_MAX];
	int dir=-1,next=-1;
	if(!path||path[0]!='/'){errno=EINVAL;return -1;}
	if((dir=open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC))<0)return -1;
	for(;;){
		size_t length;
		while(*path=='/')path++;
		if(!*path)return next>=0?next:dir;
		length=strcspn(path,"/");
		if(length>=sizeof(component)||(length==1&&path[0]=='.')||
			(length==2&&path[0]=='.'&&path[1]=='.')){errno=EINVAL;goto fail;}
		memcpy(component,path,length);component[length]=0;
		path+=length;
		if(*path){
			if((next=openat(dir,component,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW))<0)
				goto fail;
			close(dir);dir=next;next=-1;
		}else{
			next=openat(dir,component,flags|O_CLOEXEC|O_NOFOLLOW,mode);
			if(next<0)goto fail;
			close(dir);
			return next;
		}
	}
fail:
	{int saved=errno;if(next>=0)close(next);if(dir>=0)close(dir);errno=saved;return -1;}
}

/* Closes fd and fails unless it is a regular file. */
static int portal_credential_regular(int fd){
	struct stat status;
	int error=0;
	if(fstat(fd,&status)<0)error=errno;
	else if(!S_ISREG(status.st_mode))error=EINVAL;
	if(error){close(fd);errno=error;return -1;}
	return 0;
}

static int portal_credential_path_open(
	const portal_user_credential*credential,void*opaque,int*fds,uint32_t*stage
){
	const portal_credential_path*request=opaque;
	(void)credential;
	(void)stage;
	const int fd=portal_credential_walk(request->path,request->flags,request->mode);
	if(fd<0||(request->regular&&portal_credential_regular(fd)<0))return -1;
	fds[0]=fd;
	return 1;
}

static int portal_credential_copy_string(const char*source,size_t capacity,
	char**copy){
	size_t length;
	char*buffer;
	if(!source||!copy){errno=EINVAL;return -1;}
	length=strnlen(source,capacity);
	if(length>=capacity){errno=ENAMETOOLONG;return -1;}
	if(!(buffer=malloc(length+1U))){errno=ENOMEM;return -1;}
	memcpy(buffer,source,length+1U);
	*copy=buffer;
	return 0;
}

int portal_credential_open_start(portal_job*job,
	const portal_user_credential*credential,const char*path){
	char*path_copy;
	int r,saved;
	if(!path||!path[0]){errno=EINVAL;return -1;}
	if(portal_credential_copy_string(path,GUI_FILE_CHOOSER_PATH_MAX,&path_copy)<0)
		return -1;
	portal_credential_path request={.path=path_copy,.flags=O_RDONLY|O_NONBLOCK,.regular=true};
	const portal_job_spec spec={.action=portal_credential_path_open,.opaque=&request,.fds=1};
	r=portal_job_start(job,credential,&spec);
	saved=errno;free(path_copy);errno=saved;
	return r;
}

int portal_credential_open(
	const portal_user_credential*credential,const char*path,int flags,mode_t mode
){
	char*path_copy;
	int r,saved;
	if(!path||!path[0]){errno=EINVAL;return -1;}
	if(portal_credential_copy_string(path,GUI_FILE_CHOOSER_PATH_MAX,&path_copy)<0)
		return -1;
	portal_credential_path request={.path=path_copy,.flags=flags,.mode=mode};
	const portal_job_spec spec={.action=portal_credential_path_open,.opaque=&request,.fds=1};
	r=portal_credential_run(credential,&spec);
	saved=errno;free(path_copy);errno=saved;
	return r;
}

static bool portal_credential_name_valid(const char*name){
	return name&&name[0]&&!strchr(name,'/')&&strcmp(name,".")&&strcmp(name,"..");
}

typedef struct portal_credential_at{
	const int*dirfds;
	const char*const*names;
	size_t count;
	int flags;
}portal_credential_at;

static int portal_credential_open_at(
	const portal_user_credential*credential,void*opaque,int*fds,uint32_t*stage
){
	const portal_credential_at*request=opaque;
	(void)credential;
	(void)stage;
	/* The child ends on a failure, which closes what it had opened. */
	for(size_t i=0;i<request->count;i++){
		if(!portal_credential_name_valid(request->names[i])){errno=EINVAL;return -1;}
		const int fd=openat(request->dirfds[i],request->names[i],
			request->flags|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK,0600);
		if(fd<0||portal_credential_regular(fd)<0)return -1;
		(void)fcntl(fd,F_SETFL,0);
		fds[i]=fd;
	}
	return (int)request->count;
}

int portal_credential_open_at_start(portal_job*job,
	const portal_user_credential*credential,const int*dirfds,
	const char*const*names,size_t count,int flags){
	portal_credential_at request={.dirfds=dirfds,.names=names,.count=count,.flags=flags};
	const portal_job_spec spec={
		.action=portal_credential_open_at,.opaque=&request,
		.keep=dirfds,.keep_count=count,.fds=count,
	};
	return portal_job_start(job,credential,&spec);
}

typedef struct portal_credential_stat{
	int dirfd;
	const char*name;
}portal_credential_stat;

static int portal_credential_stat_at(
	const portal_user_credential*credential,void*opaque,int*fds,uint32_t*stage
){
	const portal_credential_stat*request=opaque;
	struct stat status;
	(void)credential;
	(void)fds;
	if(!portal_credential_name_valid(request->name)){errno=EINVAL;return -1;}
	if(fstatat(request->dirfd,request->name,&status,AT_SYMLINK_NOFOLLOW)<0)return -1;
	__atomic_store_n(stage,(uint32_t)status.st_mode,__ATOMIC_RELEASE);
	return 0;
}

int portal_credential_stat_start(portal_job*job,
	const portal_user_credential*credential,int dirfd,const char*name){
	portal_credential_stat request={.dirfd=dirfd,.name=name};
	const portal_job_spec spec={
		.action=portal_credential_stat_at,.opaque=&request,
		.keep=&dirfd,.keep_count=1,.staged=true,
	};
	return portal_job_start(job,credential,&spec);
}

typedef struct portal_credential_unused{
	int dirfd,fd;
	const char*name;
}portal_credential_unused;

static int portal_credential_remove_unused_at(
	const portal_user_credential*credential,void*opaque,int*fds,uint32_t*stage
){
	portal_credential_unused*request=opaque;
	struct stat held,named;
	(void)credential;
	(void)fds;
	(void)stage;
	if(fstat(request->fd,&held)<0||
		fstatat(request->dirfd,request->name,&named,AT_SYMLINK_NOFOLLOW)<0)return -1;
	if(!S_ISREG(named.st_mode)||named.st_dev!=held.st_dev||named.st_ino!=held.st_ino||named.st_size){
		errno=ESTALE;
		return -1;
	}
	return unlinkat(request->dirfd,request->name,0);
}

int portal_credential_remove_unused_start(portal_job*job,
	const portal_user_credential*credential,int dirfd,const char*name,int fd){
	portal_credential_unused request={.dirfd=dirfd,.fd=fd,.name=name};
	const int keep[]={dirfd,fd};
	const portal_job_spec spec={
		.action=portal_credential_remove_unused_at,.opaque=&request,
		.keep=keep,.keep_count=2,
	};
	return portal_job_start(job,credential,&spec);
}

static bool portal_save_fsync_dir_failed;

void portal_credential_save_test_fsync_dir(bool failed){
	portal_save_fsync_dir_failed=failed;
}

static int portal_save_write(int fd,const void*data,size_t size){
	const unsigned char*bytes=data;
	size_t done=0;
	while(done<size){
		ssize_t written=write(fd,bytes+done,size-done);
		if(written<0&&errno==EINTR)continue;
		if(written<=0){if(!written)errno=EIO;return -1;}
		done+=(size_t)written;
	}
	return fsync(fd);
}

static int portal_save_at_fd(int dirfd,const char*name,const void*data,
	size_t size,uint32_t*stage){
	char temporary[40]={0};
	unsigned char random[12];
	struct stat status;
	int fd=-1,r=-1,saved;
	if(dirfd<0||!name||!name[0]||strchr(name,'/')||
		!strcmp(name,".")||!strcmp(name,"..")){errno=EINVAL;return -1;}
	if(fstat(dirfd,&status)<0)return -1;
	if(!S_ISDIR(status.st_mode)){errno=EINVAL;return -1;}
	if(fstatat(dirfd,name,&status,AT_SYMLINK_NOFOLLOW)==0){
		if(S_ISLNK(status.st_mode)){errno=ELOOP;return -1;}
		if(!S_ISREG(status.st_mode)){errno=EINVAL;return -1;}
	}else if(errno!=ENOENT)return -1;
	if(getentropy(random,sizeof(random))<0)return -1;
	strlcpy(temporary,".confmgr-",sizeof(temporary));
	for(size_t i=0;i<sizeof(random);i++)
		snprintf(temporary+9+i*2,3,"%02x",random[i]);
	if((fd=openat(dirfd,temporary,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|
		O_CLOEXEC,0600))<0)goto done;
	if(portal_save_write(fd,data,size)<0)goto done;
	if(close(fd)<0){fd=-1;goto done;}
	fd=-1;
	/* Told before, as one who waits no longer cannot know whether it happened. */
	__atomic_store_n(stage,PORTAL_STAGE_RENAMING,__ATOMIC_RELEASE);
	if(renameat(dirfd,temporary,dirfd,name)<0){
		__atomic_store_n(stage,0U,__ATOMIC_RELEASE);
		goto done;
	}
	temporary[0]=0;
	__atomic_store_n(stage,PORTAL_STAGE_COMMITTED,__ATOMIC_RELEASE);
	if(portal_save_fsync_dir_failed){errno=EIO;goto done;}
	if(fsync(dirfd)<0)goto done;
	r=0;
done:
	saved=errno?:EIO;
	if(fd>=0)close(fd);
	if(temporary[0])unlinkat(dirfd,temporary,0);
	errno=saved;
	return r;
}

typedef struct portal_credential_save{
	const char*path;
	int dirfd;
	const char*name;
	const void*data;
	size_t size;
}portal_credential_save;

static int portal_credential_parent(const char*path,char*name,size_t size){
	const char*component,*slash;
	int dir=-1,next=-1,saved;
	size_t length;
	if(!path||path[0]!='/'){errno=EINVAL;return -1;}
	if((dir=open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC))<0)return -1;
	for(component=path+1;;component=slash+1){
		slash=strchr(component,'/');
		length=slash?(size_t)(slash-component):strlen(component);
		if(!length||(length==1U&&component[0]=='.')||
			(length==2U&&component[0]=='.'&&component[1]=='.')){errno=EINVAL;goto fail;}
		if(length>=size){errno=ENAMETOOLONG;goto fail;}
		memcpy(name,component,length);name[length]=0;
		if(!slash)return dir;
		if((next=openat(dir,name,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW))<0)
			goto fail;
		close(dir);dir=next;next=-1;
	}
fail:
	saved=errno;
	if(next>=0)close(next);
	if(dir>=0)close(dir);
	errno=saved;return -1;
}

static int portal_credential_save_action(
	const portal_user_credential*credential,void*opaque,int*fds,uint32_t*stage
){
	portal_credential_save*request=opaque;
	char name[GUI_FILE_CHOOSER_NAME_MAX];
	int dir,r,saved;
	(void)credential;
	(void)fds;
	if(!request->path)
		return portal_save_at_fd(request->dirfd,request->name,request->data,request->size,stage);
	if((dir=portal_credential_parent(request->path,name,sizeof(name)))<0)return -1;
	r=portal_save_at_fd(dir,name,request->data,request->size,stage);
	saved=errno;close(dir);errno=saved;
	return r;
}

int portal_credential_save_start(portal_job*job,
	const portal_user_credential*credential,const char*path,int dirfd,
	const char*name,const void*data,size_t size){
	char*path_copy=NULL,*name_copy=NULL;
	void*data_copy=NULL;
	int r=-1,saved;
	if(size>GUI_FILE_CHOOSER_SAVE_MAX){errno=EFBIG;return -1;}
	if(size&&!data){errno=EINVAL;return -1;}
	if(path){
		if(portal_credential_copy_string(path,GUI_FILE_CHOOSER_PATH_MAX,&path_copy)<0)goto out;
	}else if(portal_credential_copy_string(name,GUI_FILE_CHOOSER_NAME_MAX,&name_copy)<0)goto out;
	if(!(data_copy=malloc(size?size:1U))){errno=ENOMEM;goto out;}
	if(size)memcpy(data_copy,data,size);
	portal_credential_save request={
		.path=path_copy,.dirfd=dirfd,.name=name_copy,.data=data_copy,.size=size,
	};
	const portal_job_spec spec={
		.action=portal_credential_save_action,.opaque=&request,
		.keep=&dirfd,.keep_count=path?0:1,.staged=true,
	};
	r=portal_job_start(job,credential,&spec);
out:
	saved=errno;
	free(data_copy);free(name_copy);free(path_copy);
	errno=saved;
	return r;
}

static int portal_credential_save_sync(const portal_user_credential*credential,
	const char*path,int dirfd,const char*name,const void*data,size_t size,
	bool*committed){
	portal_job job;
	uint32_t stage=0;
	int r;
	if(committed)*committed=false;
	if(portal_credential_save_start(&job,credential,path,dirfd,name,data,size)<0)return -1;
	r=portal_credential_sync_wait(&job,&stage);
	if(committed&&stage==PORTAL_STAGE_COMMITTED)*committed=true;
	return r;
}

int portal_credential_save_path(const portal_user_credential*credential,
	const char*path,const void*data,size_t size,bool*committed){
	if(!path||!path[0]){errno=EINVAL;return -1;}
	return portal_credential_save_sync(credential,path,-1,NULL,data,size,committed);
}

int portal_credential_save_at(const portal_user_credential*credential,
	int dirfd,const char*name,const void*data,size_t size,bool*committed){
	if(!name||!name[0]){errno=EINVAL;return -1;}
	return portal_credential_save_sync(credential,NULL,dirfd,name,data,size,committed);
}
