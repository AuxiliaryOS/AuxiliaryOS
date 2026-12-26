/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * One user's request which never ends must not keep the others waiting. Nothing
 * here measures time: what is checked is who was answered while a file system
 * still holds another one's request.
 */
#include<tests/wait.h>
#include"../portal.h"
#include"async.h"
#include"fuse-store.h"
#include<errno.h>
#include<fcntl.h>
#include<lvgl.h>
#include<poll.h>
#include<signal.h>
#include<stdio.h>
#include<string.h>
#include<sys/mman.h>
#include<sys/mount.h>
#include<sys/pidfd.h>
#include<sys/socket.h>
#include<sys/stat.h>
#include<sys/wait.h>
#include<unistd.h>

#define STUCK "/tmp/portal-stuck"
#define OTHER "/tmp/portal-other"
/* Ends a file system which a portal that cannot go on never lets the test end. */
#define STUCK_GUARD_MS 90000

typedef struct stuck_fs{pid_t server,guard;int hung;}stuck_fs;
typedef struct peer_answer{int result,error;}peer_answer;
typedef struct peer{pid_t pid;int fd;bool done;peer_answer answer;}peer;

static portal*service;
static void(*check)(bool,const char*);

static pid_t fs_guard(pid_t server){
	struct pollfd ended={.events=POLLIN};
	const pid_t guard=fork();
	if(guard)return guard;
	if((ended.fd=pidfd_open(server,0))>=0&&!poll(&ended,1,STUCK_GUARD_MS))
		(void)pidfd_send_signal(ended.fd,SIGKILL,NULL,0);
	_exit(0);
}

static bool fs_start(stuck_fs*fs,uid_t uid,gid_t gid){
	int ready[2],hung[2];
	char answer=0;
	*fs=(stuck_fs){.server=-1,.guard=-1,.hung=-1};
	mkdir(STUCK,0755);
	if(pipe(ready))return false;
	if(pipe(hung)){close(ready[0]);close(ready[1]);return false;}
	if(!(fs->server=fork())){
		close(ready[0]);close(hung[0]);
		if(setresgid(gid,0,0)||setresuid(uid,0,0))_exit(2);
		_exit(portal_test_fuse_serve(STUCK,ready[1],hung[1]));
	}
	close(ready[1]);close(hung[1]);
	if(fs->server>0)fs->guard=fs_guard(fs->server);
	fs->hung=hung[0];
	const bool mounted=fs->server>0&&read(ready[0],&answer,1)==1;
	close(ready[0]);
	return mounted;
}

/* Whether it has started to hold a request; the portal is run meanwhile. */
static bool fs_holds(const stuck_fs*fs){
	struct pollfd poller={.fd=fs->hung,.events=POLLIN};
	test_wait_while(poll(&poller,1,0)==0){
		if(portal_step(service,20)<0)break;
	}
	return (poller.revents&POLLIN)!=0;
}

/* What is left of the file system, unmounted or not: whatever it holds fails. */
static void fs_stop(stuck_fs*fs){
	if(fs->server>0){
		(void)kill(fs->server,SIGKILL);
		while(waitpid(fs->server,NULL,0)<0&&errno==EINTR){}
	}
	if(fs->guard>0)while(waitpid(fs->guard,NULL,0)<0&&errno==EINTR){}
	if(fs->hung>=0)close(fs->hung);
	(void)umount2(STUCK,MNT_DETACH);
	(void)rmdir(STUCK);
	*fs=(stuck_fs){.server=-1,.guard=-1,.hung=-1};
}

static peer peer_start(uid_t uid,gid_t gid,bool save,const char*path){
	peer p={.pid=-1,.fd=-1};
	int pipes[2];
	if(pipe(pipes))return p;
	if(!(p.pid=fork())){
		peer_answer answer={.result=-1};
		int client;
		close(pipes[0]);
		if(uid&&(setgroups(0,NULL)<0||setgid(gid)<0||setuid(uid)<0))answer.error=errno;
		else if((client=ipcbus_create())<0)answer.error=errno;
		else{
			ipcbus_set_timeout(client,TEST_WAIT_MS);
			answer.result=save?gui_file_chooser_save_path(client,path,"data",4):
				gui_file_chooser_open_path(client,path);
			answer.error=answer.result<0?errno:0;
		}
		(void)write(pipes[1],&answer,sizeof(answer));
		_exit(0);
	}
	close(pipes[1]);
	p.fd=pipes[0];
	return p;
}

static bool peer_done(peer*p){
	struct pollfd poller={.fd=p->fd,.events=POLLIN};
	if(p->done)return true;
	if(poll(&poller,1,0)<=0)return false;
	if(read(p->fd,&p->answer,sizeof(p->answer))!=(ssize_t)sizeof(p->answer))
		p->answer=(peer_answer){.result=-1,.error=EPROTO};
	return p->done=true;
}

static void peer_wait(peer*p){
	test_wait_while(!peer_done(p)){
		if(portal_step(service,20)<0)break;
	}
}

static void peer_end(peer*p){
	if(p->pid>0){
		(void)kill(p->pid,SIGKILL);
		while(waitpid(p->pid,NULL,0)<0&&errno==EINTR){}
	}
	if(p->fd>=0)close(p->fd);
	*p=(peer){.pid=-1,.fd=-1};
}

static void other_served(peer*stuck,size_t count,bool saves,const char*what){
	peer open_peer=peer_start(0,0,false,OTHER),save_peer;
	bool waiting=true;
	peer_wait(&open_peer);
	for(size_t i=0;i<count;i++)waiting&=!peer_done(&stuck[i])||stuck[i].answer.error==EAGAIN;
	check(open_peer.done&&open_peer.answer.result>=0&&waiting,what);
	peer_end(&open_peer);
	if(!saves)return;
	save_peer=peer_start(0,0,true,OTHER "-saved");
	peer_wait(&save_peer);
	for(size_t i=0;i<count;i++)waiting&=!peer_done(&stuck[i])||stuck[i].answer.error==EAGAIN;
	check(save_peer.done&&!save_peer.answer.result&&waiting,"and saves too");
	peer_end(&save_peer);
	(void)unlink(OTHER "-saved");
}

static void stuck_open(uid_t uid,gid_t gid){
	stuck_fs fs;
	peer stuck;
	if(!fs_start(&fs,uid,gid)){check(false,"mount a file system which holds requests");fs_stop(&fs);return;}
	stuck=peer_start(uid,gid,false,STUCK "/hang-open");
	check(fs_holds(&fs),"the user's open is held by the user's file system");
	other_served(&stuck,1,true,"another user opens while it is held");
	fs_stop(&fs);
	peer_wait(&stuck);
	check(stuck.answer.result<0,"the held open fails when its file system goes");
	peer_end(&stuck);
}

static void stuck_quota(uid_t uid,gid_t gid){
	stuck_fs fs;
	peer stuck[PORTAL_TEST_STUCK];
	size_t refused=0,answered=0;
	if(!fs_start(&fs,uid,gid)){check(false,"mount a file system which holds requests");fs_stop(&fs);return;}
	for(size_t i=0;i<PORTAL_TEST_STUCK;i++)stuck[i]=peer_start(uid,gid,false,STUCK "/hang-open");
	test_wait_while(!answered){
		if(portal_step(service,20)<0)break;
		for(size_t i=0;i<PORTAL_TEST_STUCK;i++)answered+=peer_done(&stuck[i]);
	}
	for(size_t i=0;i<PORTAL_TEST_STUCK;i++)refused+=peer_done(&stuck[i])&&stuck[i].answer.error==EAGAIN;
	check(refused==1,"one request more than a user may have at once is refused");
	other_served(stuck,PORTAL_TEST_STUCK,true,"and another user is still served");
	fs_stop(&fs);
	for(size_t i=0;i<PORTAL_TEST_STUCK;i++){
		peer_wait(&stuck[i]);
		peer_end(&stuck[i]);
	}
}

static int open_fds(void){
	int count=0,saved=errno;
	for(int fd=0;fd<1024;fd++)count+=fcntl(fd,F_GETFD)>=0;
	errno=saved;
	return count;
}

static void jobs_end(void){
	test_wait_while(portal_jobs_test_count(service)){
		if(portal_step(service,20)<0)break;
	}
}

/* Given up at once, without waiting for the time it is given. */
static void stuck_expiry(uid_t uid,gid_t gid,bool save){
	stuck_fs fs;
	peer stuck;
	if(!fs_start(&fs,uid,gid)){check(false,"mount a file system which holds requests");fs_stop(&fs);return;}
	stuck=peer_start(uid,gid,save,save?STUCK "/hang-rename":STUCK "/hang-open");
	check(fs_holds(&fs),"the request is held");
	portal_jobs_test_expire(service);
	peer_wait(&stuck);
	if(save)check(stuck.answer.result<0&&stuck.answer.error==EINPROGRESS,
		"a save given up during its rename reports an unknown result");
	else check(stuck.answer.result<0&&stuck.answer.error==ETIMEDOUT,"a held open times out");
	check(portal_jobs_test_count(service)==1,"a child which cannot be killed stays counted");
	peer_end(&stuck);
	fs_stop(&fs);
	jobs_end();
}

static void stuck_left(uid_t uid,gid_t gid,bool save){
	stuck_fs fs;
	peer stuck;
	if(!fs_start(&fs,uid,gid)){check(false,"mount a file system which holds requests");fs_stop(&fs);return;}
	stuck=peer_start(uid,gid,save,save?STUCK "/hang-rename":STUCK "/hang-open");
	check(fs_holds(&fs),"the request of a caller about to leave is held");
	peer_end(&stuck);
	/* The kernel holds every rename while one is at a file system, so no save here. */
	other_served(NULL,0,!save,"others are served after a caller left");
	check(portal_jobs_test_count(service)==1,"the child of a caller which left is not forgotten");
	fs_stop(&fs);
	jobs_end();
}

static void listing_done(void*opaque,int error,const gui_file_chooser_result*result){
	peer_answer*answer=opaque;
	(void)result;
	answer->result=error?-1:0;
	answer->error=error;
}

/* A user with a dialog open on a folder of the user's own. */
static peer chooser_start(uid_t uid,gid_t gid,const char*folder){
	peer p={.pid=-1,.fd=-1};
	int pipes[2];
	if(pipe(pipes))return p;
	if(!(p.pid=fork())){
		const struct gui_file_chooser_options options={
			.mode=GUI_FILE_CHOOSER_OPEN,.title="Choose fixture",.current_folder=folder,
		};
		peer_answer answer={.result=1};
		int client;
		close(pipes[0]);
		if(setgroups(0,NULL)<0||setgid(gid)<0||setuid(uid)<0||(client=ipcbus_create())<0||
			!gui_file_chooser_request(client,&options,listing_done,&answer))answer.result=-1,answer.error=errno;
		else while(answer.result>0){
			if(ipcbus_poll(client,-1)<0&&errno!=EINTR)break;
		}
		(void)write(pipes[1],&answer,sizeof(answer));
		_exit(0);
	}
	close(pipes[1]);
	p.fd=pipes[0];
	return p;
}

/* The button with this text on it, anywhere under parent. */
static lv_obj_t*button_labelled(lv_obj_t*parent,const char*text){
	if(lv_obj_check_type(parent,&lv_label_class)&&!strcmp(lv_label_get_text(parent),text))
		return lv_obj_get_parent(parent);
	for(uint32_t i=0;i<lv_obj_get_child_count(parent);i++){
		lv_obj_t*found=button_labelled(lv_obj_get_child(parent,(int32_t)i),text);
		if(found)return found;
	}
	return NULL;
}

static bool click(const char*text){
	lv_obj_t*button=service->window?button_labelled(aux_lv_window_screen(service->window),text):NULL;
	if(button)(void)lv_obj_send_event(button,LV_EVENT_CLICKED,NULL);
	return button!=NULL;
}

/* While a listing is on its way, clicks which would list again do nothing. */
static void clicks_wait(void){
	static const char*const relisting[]={"Hidden files","List","Name A-Z","Up","Home","Root"};
	bool found=true;
	/* The other user's children may still be on their way out. */
	test_wait_while(portal_jobs_test_count(service)>1){
		if(portal_step(service,20)<0)break;
	}
	const size_t started=portal_jobs_test_started();
	for(size_t i=0;i<sizeof(relisting)/sizeof(*relisting);i++)found&=click(relisting[i]);
	check(found&&portal_jobs_test_started()==started&&portal_jobs_test_count(service)==1,
		"clicks during a listing start no other");
	check(click("Cancel")&&service->answer,"and Cancel still answers");
}

#define VOLUME_NAME "portal-volume"
#define VOLUME "/mnt/" VOLUME_NAME

static void failed_volumes(uid_t uid,gid_t gid){
	(void)mkdir("/mnt",0755);
	(void)mkdir(VOLUME,0755);
	/* Listed as a volume for the name of what is mounted. */
	if(mount("/dev/portal-test",VOLUME,"tmpfs",0,NULL)){check(false,"mount a volume");return;}
	for(unsigned pass=0;pass<2;pass++){
		const bool failing=!pass;
		portal_chooser_test_volumes_fail(failing);
		peer asking=chooser_start(uid,gid,"/tmp");
		test_wait_while(!service->window){
			if(portal_step(service,20)<0)break;
		}
		jobs_end();
		const bool shown=service->window&&
			button_labelled(aux_lv_window_screen(service->window),VOLUME_NAME)!=NULL;
		check(service->window&&shown!=failing,failing?"a probe which failed adds no volume":
			"a volume the user may look into is offered");
		peer_end(&asking);
		test_wait_while(service->count){
			if(portal_step(service,20)<0)break;
		}
		jobs_end();
	}
	portal_chooser_test_volumes_fail(false);
	(void)umount2(VOLUME,MNT_DETACH);
	(void)rmdir(VOLUME);
}

static void lost_end(void){
	test_wait_while(portal_job_test_lost()){
		if(portal_step(service,20)<0)break;
	}
}

/* Two children which cannot be killed, each waited for where no job stays. */
static void lost_children(uid_t uid,gid_t gid){
	static portal_user_credential credential;
	stuck_fs fs;
	credential=(portal_user_credential){.uid=uid,.gid=gid};
	if(!fs_start(&fs,uid,gid)){check(false,"mount a file system which holds requests");fs_stop(&fs);return;}
	portal_job_test_timeout(2000);
	for(unsigned i=0;i<2;i++)check(portal_credential_open(&credential,STUCK "/hang-open",O_RDONLY,0)<0&&
		errno==ETIMEDOUT,"a held open is given up");
	portal_job_test_timeout(0);
	fs_stop(&fs);
	/* Every one is reaped, which the check for children at the end sees. */
	lost_end();
}

static int mark_action(const portal_user_credential*credential,void*opaque,int*fds,uint32_t*stage){
	(void)credential,(void)fds,(void)stage;
	__atomic_store_n((uint32_t*)opaque,1U,__ATOMIC_RELEASE);
	return 0;
}

static void no_pidfd(uid_t uid,gid_t gid){
	static portal_user_credential credential;
	portal_job job;
	credential=(portal_user_credential){.uid=uid,.gid=gid};
	uint32_t*ran=mmap(NULL,sizeof(*ran),PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
	if(ran==MAP_FAILED){check(false,"map a page");return;}
	const int before=open_fds();
	const portal_job_spec spec={.action=mark_action,.opaque=ran};
	portal_job_test_no_pidfd(true);
	const int r=portal_job_start(&job,&credential,&spec);
	const int error=errno;
	portal_job_test_no_pidfd(false);
	check(r<0&&error==EMFILE&&!job.pid,"a child which cannot be waited for is not started");
	lost_end();
	check(!__atomic_load_n(ran,__ATOMIC_ACQUIRE)&&open_fds()==before,"it did nothing and left nothing");
	(void)munmap(ran,sizeof(*ran));
}

static void malformed_rights(void){
	static const struct{size_t length,buffer;int flags;bool valid;size_t count;}cases[]={
		{CMSG_LEN(sizeof(int)),CMSG_SPACE(sizeof(int)*2),0,true,1},
		{CMSG_LEN(0)-1U,CMSG_SPACE(sizeof(int)*2),0,false,0},
		{CMSG_LEN(sizeof(int)+2U),CMSG_SPACE(sizeof(int)*2),0,false,1},
		/* Data, then the header itself, reaching past the buffer. */
		{CMSG_LEN(sizeof(int)*2),CMSG_LEN(sizeof(int)),0,false,1},
		{CMSG_LEN(sizeof(int)),CMSG_LEN(0)-1U,0,false,0},
		{CMSG_LEN(sizeof(int)),CMSG_SPACE(sizeof(int)*2),MSG_CTRUNC,false,1},
	};
	for(size_t i=0;i<sizeof(cases)/sizeof(*cases);i++){
		union{struct cmsghdr align;char bytes[CMSG_SPACE(sizeof(int)*2)];}control={0};
		struct msghdr message={.msg_control=control.bytes,.msg_controllen=sizeof(control.bytes)};
		struct cmsghdr*header=CMSG_FIRSTHDR(&message);
		message.msg_controllen=cases[i].buffer;
		message.msg_flags=cases[i].flags;
		int fds[2];
		size_t count=0;
		header->cmsg_level=SOL_SOCKET;
		header->cmsg_type=SCM_RIGHTS;
		header->cmsg_len=cases[i].length;
		check(portal_job_rights(&message,fds,2,&count)==cases[i].valid&&count==cases[i].count,
			"the length of passed descriptors is checked");
	}
}

static void stuck_listing(uid_t uid,gid_t gid){
	stuck_fs fs;
	peer stuck;
	if(!fs_start(&fs,uid,gid)){check(false,"mount a file system which holds requests");fs_stop(&fs);return;}
	stuck=chooser_start(uid,gid,STUCK "/hang-dir");
	check(fs_holds(&fs)&&service->window,"a chooser is up while the listing of its folder is held");
	other_served(&stuck,1,true,"another user is served meanwhile");
	clicks_wait();
	peer_end(&stuck);
	test_wait_while(service->count){
		if(portal_step(service,20)<0)break;
	}
	check(!service->window&&portal_jobs_test_count(service)==1,
		"the dialog closes when its caller leaves, and the held child stays counted");
	fs_stop(&fs);
	jobs_end();
}

/* The child's end of the socket, the one thing it has besides what it opens. */
static int reply_socket(void){
	for(int fd=3;fd<1024;fd++){
		int type=0;
		socklen_t length=sizeof(type);
		if(!getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&length)&&type==SOCK_SEQPACKET)return fd;
	}
	return -1;
}

typedef enum bad_reply{BAD_LONG,BAD_TWO,BAD_NONE,BAD_UNASKED,BAD_MANY}bad_reply;
/* More than the portal has room for, which the kernel cuts short. */
#define BAD_MANY_FDS (PORTAL_JOB_FDS_MAX+8U)

/* An answer which the portal does not expect, in the place of the right one. */
static int bad_action(const portal_user_credential*credential,void*opaque,int*fds,uint32_t*stage){
	const bad_reply kind=*(const bad_reply*)opaque;
	char data[64]={0};
	struct iovec vector={.iov_base=data,.iov_len=kind==BAD_LONG?sizeof(data):sizeof(int)};
	union{struct cmsghdr align;char bytes[CMSG_SPACE(sizeof(int)*BAD_MANY_FDS)];}control={0};
	struct msghdr message={.msg_iov=&vector,.msg_iovlen=1};
	int passed[BAD_MANY_FDS];
	const size_t count=kind==BAD_MANY?BAD_MANY_FDS:kind==BAD_TWO?2:kind==BAD_NONE?0:1;
	(void)credential,(void)fds,(void)stage;
	for(size_t i=0;i<count;i++)passed[i]=1;
	if(count){
		message.msg_control=control.bytes;
		message.msg_controllen=CMSG_SPACE(sizeof(int)*count);
		struct cmsghdr*header=CMSG_FIRSTHDR(&message);
		header->cmsg_level=SOL_SOCKET;
		header->cmsg_type=SCM_RIGHTS;
		header->cmsg_len=CMSG_LEN(sizeof(int)*count);
		memcpy(CMSG_DATA(header),passed,sizeof(int)*count);
	}
	(void)sendmsg(reply_socket(),&message,0);
	_exit(0);
}

typedef struct job_answer{bool done;int error;size_t count;}job_answer;

static void job_answered(portal_job*job,portal_result*result){
	job_answer*answer=job->opaque;
	*answer=(job_answer){.done=true,.error=result->error,.count=result->count};
}

static void bad_replies(uid_t uid,gid_t gid){
	static const struct{bad_reply kind;size_t expected;const char*what;}cases[]={
		{BAD_LONG,1,"an answer which does not fit is refused"},
		{BAD_TWO,1,"more descriptors than asked for are refused"},
		{BAD_NONE,1,"a missing descriptor is refused"},
		{BAD_UNASKED,0,"a descriptor nobody asked for is refused"},
		{BAD_MANY,1,"an answer cut short is refused and what arrived is closed"},
	};
	static portal_user_credential credential;
	credential=(portal_user_credential){.uid=uid,.gid=gid};
	for(size_t i=0;i<sizeof(cases)/sizeof(*cases);i++){
		bad_reply kind=cases[i].kind;
		job_answer answer={0};
		portal_job job;
		const int before=open_fds();
		const portal_job_spec spec={.action=bad_action,.opaque=&kind,.fds=cases[i].expected};
		if(portal_job_start(&job,&credential,&spec)<0){check(false,"start a child");continue;}
		job.done=job_answered;
		job.opaque=&answer;
		portal_job_wait(&job);
		check(answer.done&&answer.error==EPROTO&&!answer.count&&open_fds()==before,cases[i].what);
	}
}

void portal_test_async(portal*s,uid_t uid,gid_t gid,void(*report)(bool,const char*)){
	int fd,before;
	service=s;check=report;
	fd=open(OTHER,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0600);
	check(fd>=0,"create another user's file");
	if(fd>=0)close(fd);
	before=open_fds();
	stuck_open(uid,gid);
	jobs_end();
	stuck_quota(uid,gid);
	jobs_end();
	stuck_expiry(uid,gid,false);
	stuck_expiry(uid,gid,true);
	stuck_left(uid,gid,false);
	stuck_left(uid,gid,true);
	stuck_listing(uid,gid);
	failed_volumes(uid,gid);
	lost_children(uid,gid);
	no_pidfd(uid,gid);
	bad_replies(uid,gid);
	malformed_rights();
	check(open_fds()==before,"no descriptor is left of any request");
	check(waitpid(-1,NULL,WNOHANG)<0&&errno==ECHILD,"and no child, running or dead");
	(void)unlink(OTHER);
}
