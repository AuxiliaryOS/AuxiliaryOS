/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* What a terminal makes of its input: lines, ends of file and switches of mode. As measured on Linux 6.18. */
#include<errno.h>
#include<fcntl.h>
#include<pty.h>
#include<signal.h>
#include<stdbool.h>
#include<stdio.h>
#include<string.h>
#include<termios.h>
#include<unistd.h>
#include<sys/ioctl.h>
#include<sys/wait.h>

extern void ktest_check(bool ok,const char*what);

typedef struct pty_ends{int master,slave;}pty_ends;

static bool lines_mode(const pty_ends*t,bool canonical,cc_t eol,cc_t eol2,bool extended){
	struct termios mode;
	if(tcgetattr(t->slave,&mode)<0)return false;
	mode.c_lflag&=~(tcflag_t)(ECHO|ICANON|IEXTEN);
	if(canonical)mode.c_lflag|=ICANON;
	if(extended)mode.c_lflag|=IEXTEN;
	mode.c_cc[VEOL]=eol,mode.c_cc[VEOL2]=eol2;
	return tcsetattr(t->slave,TCSANOW,&mode)==0;
}

static bool lines_canonical(const pty_ends*t,bool canonical){
	return lines_mode(t,canonical,0,0,true);
}

// in canonical mode, without echo; no read of it waits
static bool lines_open(pty_ends*t){
	t->master=t->slave=-1;
	if(openpty(&t->master,&t->slave,NULL,NULL,NULL)<0)return false;
	int flags=fcntl(t->slave,F_GETFL);
	return flags>=0&&fcntl(t->slave,F_SETFL,flags|O_NONBLOCK)==0&&lines_canonical(t,true);
}

static void lines_close(pty_ends*t){
	if(t->slave>=0)close(t->slave);
	if(t->master>=0)close(t->master);
}

static bool lines_put(const pty_ends*t,const char*data,size_t size){
	return write(t->master,data,size)==(ssize_t)size;
}

static bool lines_waiting(const pty_ends*t,int want){
	int waiting=-1;
	return ioctl(t->slave,FIONREAD,&waiting)==0&&waiting==want;
}

static bool lines_read(const pty_ends*t,const char*want,size_t size){
	char data[32];
	ssize_t got=read(t->slave,data,sizeof(data));
	return got==(ssize_t)size&&!memcmp(data,want,size);
}

static bool lines_none(const pty_ends*t){
	char data;
	errno=0;
	return read(t->slave,&data,1)<0&&errno==EAGAIN;
}

#define PUT(_t,_s) lines_put(_t,_s,sizeof(_s)-1)
#define READ(_t,_s) lines_read(_t,_s,sizeof(_s)-1)

static void lines_ends(void){
	pty_ends t;
	bool ok=lines_open(&t)&&lines_mode(&t,true,0,':',true)&&PUT(&t,"a:b");
	ktest_check(ok&&lines_waiting(&t,2)&&READ(&t,"a:")&&lines_none(&t),"VEOL2 ends a line, and is part of it");
	lines_close(&t);
	ok=lines_open(&t)&&lines_mode(&t,true,0,':',false)&&PUT(&t,"a:b");
	ktest_check(ok&&lines_waiting(&t,0)&&lines_none(&t)&&PUT(&t,"\n")&&READ(&t,"a:b\n"),"without IEXTEN VEOL2 ends none");
	lines_close(&t);
	ok=lines_open(&t)&&lines_mode(&t,true,';',0,false)&&PUT(&t,"a;b\177\177\177\n");
	ktest_check(ok&&READ(&t,"a;")&&READ(&t,"\n"),"VEOL ends a line without IEXTEN, and nothing before it is erased");
	lines_close(&t);
	ok=lines_open(&t)&&PUT(&t,"a\0b");
	ktest_check(ok&&lines_waiting(&t,0)&&lines_none(&t)&&PUT(&t,"\n")&&READ(&t,"a\0b\n"),"a NUL ends no line when VEOL and VEOL2 are off");
	lines_close(&t);
}

static void lines_switched(void){
	pty_ends t;
	bool ok=lines_open(&t)&&PUT(&t,"ab\4")&&lines_waiting(&t,2)&&lines_canonical(&t,false);
	ktest_check(ok&&lines_waiting(&t,3)&&READ(&t,"ab\0")&&lines_none(&t),"an end of file is a NUL once ICANON is off");
	lines_close(&t);
	ok=lines_open(&t)&&PUT(&t,"ab\4")&&lines_canonical(&t,false)&&lines_canonical(&t,true);
	ktest_check(ok&&lines_waiting(&t,2)&&READ(&t,"ab")&&lines_none(&t),"the last one is an end of file again when ICANON is back");
	lines_close(&t);
	ok=lines_open(&t)&&PUT(&t,"a\4b\n")&&lines_canonical(&t,false)&&lines_canonical(&t,true);
	ktest_check(ok&&lines_waiting(&t,4)&&READ(&t,"a\0b\n")&&lines_none(&t),"one before the last stays a NUL");
	lines_close(&t);
	ok=lines_open(&t)&&PUT(&t,"a\nb\n")&&lines_canonical(&t,false)&&lines_canonical(&t,true);
	ktest_check(ok&&lines_waiting(&t,4)&&READ(&t,"a\nb\n")&&lines_none(&t),"lines from before ICANON was switched are one");
	lines_close(&t);
	ok=lines_open(&t)&&lines_canonical(&t,false)&&PUT(&t,"abc")&&lines_canonical(&t,true)&&lines_waiting(&t,3)&&
		lines_canonical(&t,false)&&PUT(&t,"def")&&lines_canonical(&t,true);
	ktest_check(ok&&lines_waiting(&t,6)&&READ(&t,"abcdef")&&lines_none(&t),"a read does not stop where ICANON was switched before");
	lines_close(&t);
	/* The same mode again is no switch. */
	ok=lines_open(&t)&&PUT(&t,"a\nb\n")&&lines_canonical(&t,true);
	ktest_check(ok&&READ(&t,"a\n")&&READ(&t,"b\n"),"lines stay apart when ICANON is set again");
	lines_close(&t);
}

// it sleeps in a call, or 5 s are over
static bool process_waits(pid_t pid){
	char path[32],data[256];
	snprintf(path,sizeof(path),"/proc/%d/stat",(int)pid);
	for(unsigned i=0;i<500U;i++){
		int fd=open(path,O_RDONLY|O_CLOEXEC);
		ssize_t got=fd<0?-1:read(fd,data,sizeof(data)-1);
		if(fd>=0)close(fd);
		if(got<=0)return false;
		data[got]=0;
		const char*state=strrchr(data,')');
		if(state&&!strncmp(state,") S",3))return true;
		usleep(10000);
	}
	return false;
}

static void lines_closed(void){
	pty_ends t;
	int status=0,ready[2]={-1,-1};
	bool ok=lines_open(&t)&&PUT(&t,"ab");
	if(ok)close(t.master),t.master=-1;
	ktest_check(ok&&lines_waiting(&t,0)&&READ(&t,"")&&READ(&t,""),"an unfinished line is not read once the master is closed");
	lines_close(&t);
	ok=lines_open(&t)&&PUT(&t,"ab\ncd");
	if(ok)close(t.master),t.master=-1;
	ktest_check(ok&&READ(&t,"ab\n")&&READ(&t,""),"a line that was finished still is, and then there is no more");
	lines_close(&t);

	/* The reader has no copy of the master, or closing it here would close nothing. */
	ok=lines_open(&t)&&PUT(&t,"ab")&&pipe(ready)==0;
	pid_t child=ok?fork():-1;
	if(child==0){
		char data[8];
		int flags=fcntl(t.slave,F_GETFL);
		close(t.master);
		if(flags<0||fcntl(t.slave,F_SETFL,flags&~O_NONBLOCK)<0||write(ready[1],"r",1)!=1)_exit(2);
		errno=0;
		_exit(read(t.slave,data,sizeof(data))<0&&errno==EIO?0:1);
	}
	if(child>0){
		char go;
		ok=read(ready[0],&go,1)==1&&process_waits(child);
		close(t.master),t.master=-1;
		pid_t got;
		for(unsigned i=0;(got=waitpid(child,&status,WNOHANG))==0&&i<500U;i++)usleep(10000);
		if(got==0){
			kill(child,SIGKILL);
			(void)waitpid(child,&status,0);
		}
		ok=ok&&got==child&&WIFEXITED(status)&&WEXITSTATUS(status)==0;
	}
	ktest_check(child>0&&ok,"a read that waits for the rest of a line fails with EIO when the master is closed");
	if(ready[0]>=0)close(ready[0]);
	if(ready[1]>=0)close(ready[1]);
	lines_close(&t);
}

void test_pty_lines(void){
	lines_ends();
	lines_switched();
	lines_closed();
}
