/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * The first step of docs/design/adsp-sensor-files.md: what the sensors of an
 * ADSP ask for, and how they take a refusal. It gives out nothing of any file,
 * and opens none but the node. To be started once in a boot, by hand, by its
 * unit alone. The last line says how it ended, and so does the exit code: 0
 * after the whole time or number of requests.
 */
#include<errno.h>
#include<fcntl.h>
#include<signal.h>
#include<stdarg.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<syscall.h>
#include<unistd.h>
#include<endian.h>
#include<sys/ioctl.h>
#include<sys/syscall.h>
#include<sys/time.h>
#include<kernel/uapi/fastrpc.h>
#include"refuse.h"

#define NODE "/dev/fastrpc-adsp-secure"
#define LISTENER 3U
#define INIT2 0x03000000U
#define NEXT2 0x04020200U
#define SECONDS_MAX 60
#define REQUESTS_MAX 2000U
#define LINES_MAX 500U

/* A of next2: how the last request went, and what there is room for. */
typedef struct probe_reply{
	uint32_t context,result,length,room;
}probe_reply;

static uint8_t request_room[DSPFILES_ROOM] __attribute__((aligned(8)));
static uint8_t answer_room[DSPFILES_ROOM] __attribute__((aligned(8)));
static volatile sig_atomic_t over;

static void say(const char*format,...){
	va_list args;
	va_start(args,format);
	vprintf(format,args);
	va_end(args);
	putchar('\n');
	fflush(stdout);
}

static void on_alarm(int sig){
	(void)sig;
	over=1;
}

/* Ends a call that waits. It comes again, for a call that only began after the first one. */
static bool start_clock(void){
	/* struct itimerval of Linux; 0 is ITIMER_REAL. */
	const struct{
		struct timeval interval,value;
	}clock={.interval={.tv_sec=1},.value={.tv_sec=SECONDS_MAX}};
	struct sigaction action;
	memset(&action,0,sizeof(action));
	action.sa_handler=on_alarm;
	return sigaction(SIGALRM,&action,NULL)>=0&&!syscall(SYS_setitimer,0,(uintptr_t)&clock,0,0,0,0);
}

/* 0, or what the DSP or the kernel said, as it came. */
static int invoke(int node,uint32_t scalars,struct fastrpc_invoke_args*args,const char*what){
	struct fastrpc_invoke call={.handle=LISTENER,.sc=scalars,.args=(uintptr_t)args};
	int r=ioctl(node,FASTRPC_IOCTL_INVOKE,&call);
	if(!r)return 0;
	if(r<0&&errno==EINTR&&over)return EINTR;
	if(r<0)say("%s failed: error %d, %s",what,errno,strerror(errno));
	else say("%s failed: the DSP says %#x",what,(unsigned)r);
	return r<0?errno:EIO;
}

/* The request in request_room for the answer of the one before it. */
static int next(int node,const probe_reply*reply,dspfiles_head*head){
	const uint32_t a[]={htole32(reply->context),htole32(reply->result),htole32(reply->length),htole32(reply->room)};
	uint32_t c[4]={0};
	struct fastrpc_invoke_args args[]={
		{.ptr=(uintptr_t)a,.length=sizeof(a),.fd=-1},
		{.ptr=reply->length?(uintptr_t)answer_room:0,.length=reply->length,.fd=-1},
		{.ptr=(uintptr_t)c,.length=sizeof(c),.fd=-1},
		{.ptr=(uintptr_t)request_room,.length=sizeof(request_room),.fd=-1},
	};
	int r=invoke(node,NEXT2,args,"next2");
	*head=(dspfiles_head){le32toh(c[0]),le32toh(c[1]),le32toh(c[2]),le32toh(c[3])};
	return r;
}

/* The names of a DSP are no text of ours: nothing but what can be printed goes to the log. */
static void tell(unsigned int number,const dspfiles_request*request,uint32_t result){
	char name[DSPFILES_STRING_MAX]="";
	if(request->name){
		size_t n=strlen(request->name);
		for(size_t i=0;i<=n;i++){
			char c=request->name[i];
			name[i]=!c||(c>=' '&&c<='~')?c:'?';
		}
	}
	if(number==LINES_MAX)say("more requests are only counted");
	if(number>=LINES_MAX)return;
	say("%u: handle %u method %u %s \"%s\" in %u %u %u out %u %u: %#x",number,request->handle,request->method,
		dspfiles_op_name(request->op),name,request->input_length[0],request->input_length[1],
		request->input_length[2],request->output_length[0],request->output_length[1],result);
}

static int serve(int node){
	probe_reply reply={.room=sizeof(request_room)};
	dspfiles_session session={0};
	unsigned int count;
	for(count=0;count<REQUESTS_MAX&&!over;count++){
		dspfiles_head head;
		dspfiles_request request;
		const char*wrong;
		int r=next(node,&reply,&head);
		if(r==EINTR&&over)break;
		if(r){
			say("end: next2 failed after %u requests",count);
			return 3;
		}
		wrong=dspfiles_parse(&head,request_room,sizeof(request_room),&request);
		if(!wrong)reply.result=dspfiles_refuse(&session,&request,answer_room,sizeof(answer_room),&reply.length,&wrong);
		if(wrong){
			say("context %#x handle %#x scalars %#x length %u",head.context,head.handle,head.scalars,head.length);
			say("end: %s, after %u requests",wrong,count);
			return 4;
		}
		reply.context=request.context;
		tell(count,&request,reply.result);
	}
	say("end: clean, %u requests, %s",count,over?"the time is over":"as many as there may be");
	return 0;
}

int main(int argc,char**argv){
	int node,r;
	(void)argv;
	if(argc!=1||!getenv("ESYSMGR_UNIT")){
		fprintf(stderr,"dspfiles-probe is started by its unit alone\n");
		return 2;
	}
	if((node=open(NODE,O_RDWR|O_CLOEXEC))<0){
		say("end: open %s: %s",NODE,strerror(errno));
		return 1;
	}
	if(!start_clock()){
		say("end: no clock");
		return 1;
	}
	r=ioctl(node,FASTRPC_IOCTL_INIT_ATTACH_SNS);
	if(r){
		if(r<0)say("end: attach failed: error %d, %s",errno,strerror(errno));
		else say("end: attach failed: the DSP says %#x",(unsigned)r);
		return 1;
	}
	say("attached to the domain of the sensors");
	if(invoke(node,INIT2,NULL,"init2")){
		say("end: init2 failed");
		r=3;
	}else r=serve(node);
	/* That releases the domain; the kernel tells of it if the DSP does not. */
	if(close(node)<0){
		say("close failed: %s",strerror(errno));
		if(!r)r=5;
	}
	return r;
}
