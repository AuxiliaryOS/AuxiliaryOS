/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Each unit that starts processes has a control group of its own under
 * /sys/fs/cgroup/system, which its processes join before they exec and
 * cannot leave, so whatever they start is found again however it
 * detached. cgroup.events tells, through the loop, when nothing is left.
 */
#include<errno.h>
#include<fcntl.h>
#include<signal.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<unistd.h>
#include<sys/epoll.h>
#include<sys/pidfd.h>
#include<sys/stat.h>
#include"esysmgr.h"

// a group's path and the name of a file in it, a unit's name being 255 at most
#define CGROUP_PATH_MAX 512
#define CGROUP_PRUNE_DEPTH_MAX 64U
#define CGROUP_MOVE_ROUND 64U
// a test has to go past it, on a machine that has not as many tasks
#ifdef ESYSMGR_TEST_FIXTURES
#define CGROUP_MOVE_ROUNDS 4U
#else
#define CGROUP_MOVE_ROUNDS 64U
#endif
#define CGROUP_MOVE_SLOW_MS 1000U

/*
 * cgroup.events twice over: a read takes what it says as seen by the
 * handle it is read through, so a change looked at through the one the
 * loop waits on would never wake it. Asking what it says now goes through
 * a handle of its own, opened for the asking and closed after it.
 */
struct cgroup_watch{
	char path[CGROUP_PATH_MAX];
	int events;
	watch*w;
	bool populated;
	cgroup_empty_fn empty;
	void*ctx;
};

// what cgroup.events says now, read through fd
static bool read_populated(cgroup_watch*cg,int fd){
	char buf[64];
	ssize_t n;
	if(lseek(fd,0,SEEK_SET)<0||(n=read(fd,buf,sizeof(buf)-1))<0)return cg->populated;
	buf[n]=0;
	return strstr(buf,"populated 1")!=NULL;
}

static void on_events(void*ctx,uint32_t ev){
	cgroup_watch*cg=ctx;
	bool was=cg->populated;
	(void)ev;
	cg->populated=read_populated(cg,cg->events);
	if(was&&!cg->populated&&cg->empty)cg->empty(cg->ctx);
}

cgroup_watch*cgroup_open(const char*name,int*error,cgroup_empty_fn empty,void*ctx){
	cgroup_watch*cg=calloc(1,sizeof(*cg));
	char events[CGROUP_PATH_MAX+32];
	int r=0;
	if(error)*error=0;
	if(!cg)r=ENOMEM;
	else if((size_t)snprintf(cg->path,sizeof(cg->path),ESYSMGR_CGROUP "/%s",name)>=sizeof(cg->path))r=ENAMETOOLONG;
	else r=mkdir_p(cg->path,0755);
	if(r){
		if(error)*error=r;
		errno=r;
		mgr_log(LOG_WARN,"%s: no control group: %s",name,strerror(r));
		free(cg);
		return NULL;
	}
	snprintf(events,sizeof(events),"%s/cgroup.events",cg->path);
	if((cg->events=open(events,O_RDONLY|O_CLOEXEC))<0){
		r=errno;
		if(error)*error=r;
		free(cg);
		return NULL;
	}
	cg->empty=empty;
	cg->ctx=ctx;
	cg->populated=read_populated(cg,cg->events);
	cg->w=watch_fd(cg->events,EPOLLPRI|EPOLLERR,on_events,cg);
	if(!cg->w){
		r=errno?:ENOMEM;
		if(error)*error=r;
		cgroup_close(cg);
		errno=r;
		return NULL;
	}
	return cg;
}

void cgroup_close(cgroup_watch*cg){
	if(!cg)return;
	unwatch(cg->w);
	close(cg->events);
	// a group something is still in stays, and is used again next time
	(void)rmdir(cg->path);
	free(cg);
}

const char*cgroup_path(const cgroup_watch*cg){
	return cg?cg->path:NULL;
}

/*
 * What cgroup.events says now, leaving alone what on_events last saw and
 * what the loop waits on: had a look in between taken the change from
 * populated to empty for its own, on_events would never see it, and nobody
 * would hear the group is empty.
 */
bool cgroup_populated(cgroup_watch*cg){
	char events[CGROUP_PATH_MAX+32];
	int fd;
	bool populated;
	if(!cg)return false;
	snprintf(events,sizeof(events),"%s/cgroup.events",cg->path);
	if((fd=open(events,O_RDONLY|O_CLOEXEC))<0)return cg->populated;
	populated=read_populated(cg,fd);
	close(fd);
	return populated;
}

int cgroup_join(cgroup_watch*cg,pid_t pid){
	char path[CGROUP_PATH_MAX+32],text[32];
	int error;
	if(!cg)return ESRCH;
	if(pid<0)return EINVAL;
	snprintf(path,sizeof(path),"%s/cgroup.procs",cg->path);
	snprintf(text,sizeof(text),"%d",(int)pid);
	error=write_text(path,text);
	if(!error)cg->populated=true;
	return error;
}

void cgroup_note_populated(cgroup_watch*cg){
	if(cg)cg->populated=true;
}

// the processes right in the group at dir
static size_t dir_pids(const char*dir,pid_t*out,size_t cap){
	char path[CGROUP_PATH_MAX+256+32],*text,*at,*end;
	size_t n=0;
	snprintf(path,sizeof(path),"%s/cgroup.procs",dir);
	if(!(text=read_text(path,NULL)))return 0;
	for(at=text;*at&&n<cap;at=end){
		long pid=strtol(at,&end,10);
		if(end==at)break;
		if(pid>0)out[n++]=(pid_t)pid;
		while(*end=='\n')end++;
	}
	free(text);
	return n;
}

size_t cgroup_pids(cgroup_watch*cg,pid_t*out,size_t cap){
	return cg?dir_pids(cg->path,out,cap):0;
}

/*
 * Each process of the group at dir and of those below, however many there are.
 * One group gone meanwhile has none; any other which cannot be gone through is
 * told in the errno returned, the first of them.
 */
static int tree_each(const char*dir,unsigned depth,cgroup_pid_fn each,void*ctx){
	char path[CGROUP_PATH_MAX+256+32],child[CGROUP_PATH_MAX+256];
	char*text,*at,*end,**names;
	int result=0;
	snprintf(path,sizeof(path),"%s/cgroup.procs",dir);
	if((text=read_text(path,NULL))){
		for(at=text;*at;at=end){
			long pid=strtol(at,&end,10);
			if(end==at)break;
			if(pid>0)each(ctx,(pid_t)pid);
			while(*end=='\n')end++;
		}
		free(text);
	}else if(errno!=ENOENT)result=errno;
	if(depth>=CGROUP_PRUNE_DEPTH_MAX)return result?:ELOOP;
	if(!(names=list_dir(dir)))return result?:errno==ENOENT?0:errno;
	for(char**name=names;*name;name++){
		int fd,r;
		if(snprintf(child,sizeof(child),"%s/%s",dir,*name)>=(int)sizeof(child)){
			if(!result)result=ENAMETOOLONG;
			continue;
		}
		if((fd=open(child,O_RDONLY|O_DIRECTORY|O_CLOEXEC))<0){
			if(errno!=ENOTDIR&&errno!=ENOENT&&!result)result=errno;
			continue;
		}
		close(fd);
		if((r=tree_each(child,depth+1,each,ctx))&&!result)result=r;
	}
	strv_free(names);
	return result;
}

int cgroup_each_pid_below(cgroup_watch*cg,cgroup_pid_fn each,void*ctx){
	return cg?tree_each(cg->path,0,each,ctx):ESRCH;
}

int cgroup_kill_all(cgroup_watch*cg){
	char path[CGROUP_PATH_MAX+32];
	if(!cg)return ESRCH;
	snprintf(path,sizeof(path),"%s/cgroup.kill",cg->path);
	return write_text(path,"1");
}

int cgroup_signal(cgroup_watch*cg,int sig){
	char path[CGROUP_PATH_MAX+32],text[16];
	if(!cg)return ESRCH;
	if(sig<=0||sig>64)return EINVAL;
	snprintf(path,sizeof(path),"%s/cgroup.signal",cg->path);
	snprintf(text,sizeof(text),"%d",sig);
	return write_text(path,text);
}

// a listed id may be another process's by now: whether what has it is right in cg
static bool holds(const cgroup_watch*cg,pid_t pid){
	static const char root[]="/sys/fs/cgroup";
	char where[512];
	return !process_cgroup(pid,where,sizeof(where))&&!strcmp(where,cg->path+sizeof(root)-1);
}

// the process that made pid, or 0
static pid_t parent_of(pid_t pid){
	char path[64],*text,*at;
	long parent=0;
	snprintf(path,sizeof(path),"/proc/%d/stat",(int)pid);
	if(!(text=read_text(path,NULL)))return 0;
	// its name, which may have any character, its state, and its parent
	if((at=strrchr(text,')'))&&strlen(at)>4)parent=strtol(at+4,NULL,10);
	free(text);
	return parent>0?(pid_t)parent:0;
}

/*
 * What took the number of a process that ended while it was moved into cg. It was made
 * since, so the group it was taken out of is the one that its parent is in.
 */
static void put_back(cgroup_watch*cg,pid_t pid){
	char where[512],path[CGROUP_PATH_MAX+64],text[16];
	pid_t parent=parent_of(pid);
	int error;
	if(!holds(cg,pid)||(parent>1&&holds(cg,parent)))return;
	if(parent<=1)error=ESRCH;
	else if(!(error=process_cgroup(parent,where,sizeof(where)))){
		snprintf(path,sizeof(path),"/sys/fs/cgroup%s/cgroup.procs",where);
		snprintf(text,sizeof(text),"%d",(int)pid);
		error=write_text(path,text);
	}
	if(error&&holds(cg,pid))
		mgr_log(LOG_ERR,"%s: pid %d does not belong there and cannot be put back: %s",cg->path,(int)pid,strerror(error));
}

/* cgroup.procs takes a number: only the pidfd tells whether it was still pid's then. */
static int move_one(cgroup_watch*from,cgroup_watch*to,pid_t pid){
	int fd=pidfd_open(pid,0),error;
	bool ended;
	if(fd<0)return errno;
	error=holds(from,pid)?cgroup_join(to,pid):ESRCH;
	// one that waits to be reaped has its number still
	ended=pidfd_send_signal(fd,0,NULL,0)<0&&errno==ESRCH;
	close(fd);
	if(!error&&ended)put_back(to,pid);
	return error;
}

/*
 * One process at a time, each with all its threads. What one forks is in the group
 * that it is in itself by then, so a round leaves fewer, unless they fork faster.
 */
static int move_all(cgroup_watch*from,cgroup_watch*to,unsigned rounds,size_t*moves){
	pid_t pids[CGROUP_MOVE_ROUND];
	for(unsigned round=0;round<rounds;round++){
		size_t count=cgroup_pids(from,pids,CGROUP_MOVE_ROUND);
		// what is still in it then is in a group below
		if(!count)return cgroup_populated(from)?EBUSY:0;
		for(size_t i=0;i<count;i++){
			int error=move_one(from,to,pids[i]);
			++*moves;
			if(error&&error!=ESRCH)return error;
		}
	}
	return EAGAIN;
}

static void keep_first(void*ctx,pid_t pid){
	pid_t*first=ctx;
	if(!*first)*first=pid;
}

/*
 * All of from into to, which is empty: 0, or an errno with all of it in from again.
 * What cannot be taken back either is killed, and *killed set. ESRCH says that all
 * of it has ended, which from tells of as ever. Nothing else is served meanwhile, for
 * 4096 processes there and twice that back at the most, so one that takes long is told.
 */
int cgroup_move(cgroup_watch*from,cgroup_watch*to,bool*killed){
	char path[64],*name;
	pid_t first=0;
	uint64_t started=now_ms(),took;
	size_t moves=0;
	int error,back;
	*killed=false;
	if(!from||!to)return EINVAL;
	if(!cgroup_populated(from))return ESRCH;
	(void)cgroup_each_pid_below(from,keep_first,&first);
	error=move_all(from,to,CGROUP_MOVE_ROUNDS,&moves);
	// as many as went have to come back, and the last round only sees that they have
	back=error?move_all(to,from,2*CGROUP_MOVE_ROUNDS,&moves):0;
	if((took=now_ms()-started)>CGROUP_MOVE_SLOW_MS)
		mgr_log(LOG_WARN,"%s: moving %zu processes to %s%s took %llu ms",
			from->path,moves,to->path,error?" and back":"",(unsigned long long)took);
	if(!error)return cgroup_populated(to)?0:ESRCH;
	if(!back)return error;
	snprintf(path,sizeof(path),"/proc/%d/comm",(int)first);
	if((name=read_text(path,NULL)))name[strcspn(name,"\n")]=0;
	mgr_log(LOG_ERR,"%s (%s, pid %d): cannot move to %s: %s, nor back: %s; it is killed",
		from->path,name?name:"ended",(int)first,to->path,strerror(error),strerror(back));
	free(name);
	*killed=true;
	(void)cgroup_kill_all(from);
	(void)cgroup_kill_all(to);
	return error;
}

static void discarded(void*ctx){
	cgroup_close(ctx);
}

// as cgroup_close, but what is still ending in the group is waited for to remove it
void cgroup_discard(cgroup_watch*cg){
	if(!cg)return;
	if(!cgroup_populated(cg)){
		cgroup_close(cg);
		return;
	}
	cg->empty=discarded;
	cg->ctx=cg;
	cg->populated=true;
}

static int remove_empty_children(const char*path,unsigned depth){
	char child[CGROUP_PATH_MAX+256];
	char**names;
	int result=0;
	if(depth>=CGROUP_PRUNE_DEPTH_MAX)return ELOOP;
	if(!(names=list_dir(path)))return errno==ENOENT?0:errno;
	for(char**name=names;*name;name++){
		int fd,r;
		if(snprintf(child,sizeof(child),"%s/%s",path,*name)>=(int)sizeof(child)){
			result=ENAMETOOLONG;
			continue;
		}
		fd=open(child,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
		if(fd<0){
			if(errno==ENOTDIR||errno==ENOENT)continue;
			if(!result)result=errno;
			continue;
		}
		close(fd);
		r=remove_empty_children(child,depth+1);
		if(r&&r!=EBUSY){
			if(!result)result=r;
			continue;
		}
		if(r==EBUSY){
			result=EBUSY;
			continue;
		}
		if(rmdir(child)<0&&errno!=ENOENT){
			if(errno==EBUSY)result=EBUSY;
			else if(!result)result=errno;
		}
	}
	strv_free(names);
	return result;
}

int cgroup_remove_empty_children(cgroup_watch*cg){
	if(!cg)return ESRCH;
	return remove_empty_children(cg->path,0);
}

int cgroup_remove(cgroup_watch*cg){
	if(!cg)return ESRCH;
	return rmdir(cg->path)?errno:0;
}
