/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * A rename which waits for a FUSE server keeps only its own paths waiting: the
 * server may rename elsewhere to answer, or never answer at all.
 */
#define FUSE_USE_VERSION 31
#include<tests/wait.h>
#include<fuse3/fuse.h>
#include<errno.h>
#include<fcntl.h>
#include<poll.h>
#include<sched.h>
#include<signal.h>
#include<stdbool.h>
#include<stdio.h>
#include<string.h>
#include<time.h>
#include<unistd.h>
#include<sys/mount.h>
#include<sys/pidfd.h>
#include<sys/stat.h>
#include<sys/syscall.h>
#include<sys/wait.h>

extern void ktest_check(bool ok,const char*what);
#define check ktest_check

#define ROOT   "/tmp/mount-lock"
#define MNT    ROOT "/fuse"
#define BACK   ROOT "/back"
#define LOCAL  ROOT "/local"
#define SPARE  ROOT "/spare"
/* The server's mount in one namespace and another file system in a second. */
#define SAME   ROOT "/same"
/* Only ends a wait which would have none of its own. */
#define GUARD_MS 20000

static bool stuck,renamed;
/* The server has both folders, and lets one be renamed over the other. */
static bool both;
static int entered=-1,never=-1;

static int peer_getattr(const char*path,struct stat*st,struct fuse_file_info*fi){
	(void)fi;
	memset(st,0,sizeof(*st));
	if(both&&!renamed&&(!strcmp(path,"/dir")||!strcmp(path,"/dir/inner")||
		!strcmp(path,"/d2")||!strcmp(path,"/d2/inner")))
		// the second folder is told from the first, which may take its name
		st->st_mode=S_IFDIR|(strncmp(path,"/d2",3)?0755:0700),st->st_nlink=2;
	else if(!strcmp(path,"/")||!strcmp(path,renamed?"/d2":"/dir")||
		!strcmp(path,renamed?"/d2/inner":"/dir/inner"))st->st_mode=S_IFDIR|0755,st->st_nlink=2;
	else if(!strcmp(path,"/a"))st->st_mode=S_IFREG|0644,st->st_nlink=1;
	else return -ENOENT;
	return 0;
}
static int peer_rename(const char*from,const char*to,unsigned flags){
	char byte;
	(void)from,(void)to,(void)flags;
	if(!stuck)return both?0:rename(BACK "/x",BACK "/y")?-errno:0;
	(void)write(entered,"r",1);
	// a byte lets the rename go through
	// and an 'f' has it fail, with the server still there
	if(read(never,&byte,1)!=1||byte=='f')return -EIO;
	renamed=true;
	return 0;
}
static const struct fuse_operations peer_operations={.getattr=peer_getattr,.rename=peer_rename};

typedef struct peer{
	pid_t pid;
	int entered,never;
}peer;

static bool peer_start_at(peer*p,bool holds,const char*at){
	int ready[2],note[2],hold[2];
	char byte;
	if(pipe(ready)||pipe(note)||pipe(hold))return false;
	if(!(p->pid=fork())){
		struct fuse_args args=FUSE_ARGS_INIT(0,NULL);
		stuck=holds,entered=note[1],never=hold[0];
		struct fuse*f=fuse_new(&args,&peer_operations,sizeof(peer_operations),NULL);
		close(hold[1]);
		if(!f||fuse_mount(f,at)||write(ready[1],"m",1)!=1)_exit(1);
		(void)fuse_loop(f);
		_exit(0);
	}
	close(ready[1]);close(note[1]);close(hold[0]);
	const bool mounted=p->pid>0&&read(ready[0],&byte,1)==1;
	close(ready[0]);
	p->entered=note[0],p->never=hold[1];
	return mounted;
}

static bool peer_start(peer*p,bool holds){
	return peer_start_at(p,holds,MNT);
}

/* Whether child ended with status 0 before the guard; one which did not is killed. */
static bool ends(pid_t child,int*result){
	int status=0;
	struct pollfd ended={.fd=child>0?pidfd_open(child,0):-1,.events=POLLIN};
	const bool done=ended.fd>=0&&poll(&ended,1,GUARD_MS)==1;
	if(ended.fd>=0)close(ended.fd);
	if(child<=0)return false;
	if(!done)(void)kill(child,SIGKILL);
	// one stuck in the kernel is left behind rather than waited for
	if(waitpid(child,&status,done?0:WNOHANG)!=child)return false;
	if(result)*result=status;
	return done&&WIFEXITED(status)&&!WEXITSTATUS(status);
}

/* Renames in the mount; its exit status is the errno. */
static pid_t renamer(void){
	const pid_t child=fork();
	if(!child)_exit(rename(MNT "/a",MNT "/b")?errno:0);
	return child;
}

static bool touch(const char*path){
	const int fd=open(path,O_WRONLY|O_CREAT|O_CLOEXEC,0600);
	if(fd<0)return false;
	close(fd);
	return true;
}

/* What has nothing to do with the server: a rename, a mount and an unmount. */
static bool others_work(void){
	const pid_t child=fork();
	if(!child){
		if(!touch(LOCAL "/one")||rename(LOCAL "/one",LOCAL "/two")||rename(LOCAL "/two",LOCAL "/one"))_exit(1);
		if(mount("tmpfs",SPARE,"tmpfs",0,"size=64k"))_exit(2);
		if(!touch(SPARE "/s")||rename(SPARE "/s",SPARE "/t")||unlink(SPARE "/t"))_exit(3);
		_exit(umount(SPARE)?4:0);
	}
	return ends(child,NULL);
}

static void backing_case(void){
	peer p;
	if(!peer_start(&p,false)){check(false,"mount a server which renames while it renames");return;}
	check(touch(BACK "/x"),"a file for the server to rename");
	check(ends(renamer(),NULL),"a server renames below a rename it serves");
	check(access(BACK "/y",F_OK)==0,"and did rename");
	check(!umount(MNT),"unmount it");
	check(ends(p.pid,NULL),"the server leaves");
	close(p.entered);close(p.never);
	unlink(BACK "/y");
}

/* A lazy unmount waits for the rename, and with force cuts the connection first. */
static void detach_case(bool force){
	peer p;
	char byte;
	int status=0;
	if(!peer_start(&p,true)){check(false,"mount a server which never answers a rename");return;}
	const pid_t child=renamer();
	check(child>0&&read(p.entered,&byte,1)==1,"the server has the rename");
	const pid_t lazy=fork();
	if(!lazy)_exit(umount2(MNT,MNT_DETACH|(force?MNT_FORCE:0))?errno:0);
	if(force)check(ends(lazy,NULL),"a forced lazy unmount cuts the connection and detaches");
	else{
		check(others_work(),"renames and mounts elsewhere go on meanwhile");
		struct pollfd waiting={.fd=lazy>0?pidfd_open(lazy,0):-1,.events=POLLIN};
		check(waiting.fd>=0&&!poll(&waiting,1,0),"a lazy unmount waits for the rename");
		if(waiting.fd>=0)close(waiting.fd);
		check(!kill(p.pid,SIGKILL),"kill the server");
		check(ends(lazy,NULL),"and detaches once the rename is over");
	}
	(void)ends(child,&status);
	check(WIFEXITED(status)&&WEXITSTATUS(status),"the rename ends in an error");
	if(force)(void)kill(p.pid,SIGKILL);
	int gone=0;
	(void)ends(p.pid,&gone);
	check(umount(MNT)<0&&errno==EINVAL,"nothing is mounted there any more");
	close(p.entered);close(p.never);
}

static void stuck_case(bool force){
	peer p;
	char byte;
	int status=0;
	if(!peer_start(&p,true)){check(false,"mount a server which never answers a rename");return;}
	const pid_t child=renamer();
	check(child>0&&read(p.entered,&byte,1)==1,"the server has the rename");
	check(others_work(),"renames and mounts elsewhere do not wait for it");
	check(umount(MNT)<0&&errno==EBUSY,"unmounting what is being renamed in is busy");
	/* A mount over a folder above waits, with nothing held, and can be killed. */
	const pid_t over=fork();
	if(!over)_exit(mount("tmpfs",ROOT,"tmpfs",0,"size=64k")?1:0);
	if(over>0){
		(void)kill(over,SIGKILL);
		int killed=0;
		(void)ends(over,&killed);
		check(WIFSIGNALED(killed)&&WTERMSIG(killed)==SIGKILL,"a mount waiting for the rename can be killed");
	}
	check(others_work(),"and leaves nothing held behind");
	if(force){
		const pid_t forced=fork();
		if(!forced){
			(void)umount2(MNT,MNT_FORCE);
			_exit(0);
		}
		check(ends(forced,NULL),"a forced unmount cuts the connection");
	}else check(!kill(p.pid,SIGKILL),"kill the server");
	(void)ends(child,&status);
	check(WIFEXITED(status)&&WEXITSTATUS(status),"the rename ends in an error");
	if(force)(void)kill(p.pid,SIGKILL);
	int gone=0;
	(void)ends(p.pid,&gone);
	// a forced unmount may have met the renamer's last references
	check(!umount(MNT)||errno==EINVAL,"the mount can be taken down");
	close(p.entered);close(p.never);
}

/* A task in a mount namespace of its own, which runs work when told to. */
typedef struct side{
	pid_t pid;
	int go;
}side;

static bool side_start(side*s,bool(*setup)(void),int(*work)(void)){
	int ready[2],go[2];
	char byte;
	if(pipe(ready)||pipe(go))return false;
	if(!(s->pid=fork())){
		close(go[1]);
		if(unshare(CLONE_NEWNS)||!setup()||write(ready[1],"u",1)!=1||read(go[0],&byte,1)!=1)_exit(100);
		_exit(work());
	}
	close(ready[1]);close(go[0]);
	const bool started=s->pid>0&&read(ready[0],&byte,1)==1;
	close(ready[0]);
	s->go=go[1];
	return started;
}

/* Lets the side run; whether it has not ended half a second later. */
static bool side_waits(side*s){
	struct pollfd ended={.fd=s->pid>0?pidfd_open(s->pid,0):-1,.events=POLLIN};
	const bool waits=ended.fd>=0&&write(s->go,"g",1)==1&&!poll(&ended,1,500);
	if(ended.fd>=0)close(ended.fd);
	return waits;
}

/* Puts a file system of its own on SAME, with folders of the names in the server's. */
static bool own_file_system(void){
	return !mount("tmpfs",SAME,"tmpfs",0,"size=1m")&&!mkdir(SAME "/a",0755)&&
		!mkdir(SAME "/a/sub",0755)&&!mkdir(SAME "/dir",0755)&&!mkdir(SAME "/dir/inner",0755)&&
		!mount("tmpfs",SAME "/dir/inner","tmpfs",0,"size=64k")&&touch(SAME "/dir/inner/marker");
}

static int own_changes(void){
	if(mount("tmpfs",SAME "/a/sub","tmpfs",0,"size=64k"))return 1;
	if(umount(SAME "/a/sub"))return 2;
	if(rename(SAME "/a",SAME "/c"))return 3;
	if(rename(SAME "/c",SAME "/a"))return 4;
	if(rmdir(SAME "/a/sub"))return 5;
	if(rmdir(SAME "/a"))return 6;
	return unshare(CLONE_NEWNS)?7:0;
}

static int own_walks(void){
	struct timespec from,to;
	struct stat st;
	clock_gettime(CLOCK_MONOTONIC,&from);
	if(stat(SAME "/dir/inner/marker",&st))return 1;
	if(!touch(SAME "/dir/inner/new"))return 2;
	if(mkdir(SAME "/dir/new",0755))return 3;
	clock_gettime(CLOCK_MONOTONIC,&to);
	// a walk held by a mark gives up only after a second
	const long ms=(to.tv_sec-from.tv_sec)*1000+(to.tv_nsec-from.tv_nsec)/1000000;
	return ms<500?0:4;
}

/* The server's rename is nothing to a namespace which has other files at those paths. */
static void unrelated_case(bool walks){
	peer p;
	side other;
	char byte;
	if(!side_start(&other,own_file_system,walks?own_walks:own_changes)){
		check(false,"a namespace with a file system of its own");
		return;
	}
	if(!peer_start_at(&p,true,SAME)){check(false,"mount a server which never answers a rename");return;}
	// a mount below the renamed folder, so that paths are marked while it moves
	if(walks)check(!mount("tmpfs",SAME "/dir/inner","tmpfs",0,"size=64k"),"a mount below the folder");
	const pid_t child=fork();
	if(!child)_exit(rename(walks?SAME "/dir":SAME "/a",walks?SAME "/d2":SAME "/b")?errno:0);
	check(child>0&&read(p.entered,&byte,1)==1,"the server has the rename");
	check(write(other.go,"g",1)==1&&ends(other.pid,NULL),walks?
		"walks of the same paths elsewhere do not wait":
		"mounts, renames and removals of the same paths elsewhere do not wait");
	close(other.go);
	check(write(p.never,"g",1)==1&&ends(child,NULL),"the rename goes through");
	if(walks)check(!umount(SAME "/d2/inner"),"what was mounted below has moved");
	check(!umount(SAME),"the mount can be taken down");
	(void)ends(p.pid,NULL);
	close(p.entered);close(p.never);
}

/*
 * Mounts on the working folder, which after the rename either succeeds or finds
 * the folder gone: either way a mount is then found, or made, at the new name.
 */
static int settled(const char*renamed_to){
	const bool made=!mount("tmpfs",".","tmpfs",0,"size=64k");
	if(!made&&errno!=ENOENT)return errno;
	if(chdir("/"))return errno;
	if(!made&&mount("tmpfs",renamed_to,"tmpfs",0,"size=64k"))return 100+errno;
	return umount(renamed_to)?150+errno:0;
}

/* The targets are held as the working folder: a walk by name would find the new one. */
static bool shared_setup(void){
	return !chdir(SAME "/dir/inner");
}

static int shared_mount(void){
	return settled(SAME "/d2/inner");
}

static bool nested_setup(void){
	return !mount("tmpfs",SAME "/dir/inner","tmpfs",0,"size=64k")&&!mkdir(SAME "/dir/inner/y",0755)&&
		!chdir(SAME "/dir/inner/y");
}

static int nested_mount(void){
	const int r=settled(SAME "/d2/inner/y");
	// the one mounted before has moved along
	return r?r:umount(SAME "/d2/inner")?200+errno:0;
}

/*
 * A namespace which sees the server's files waits, and what it has mounted
 * below them moves with the folder; nested has one on a file system of its own.
 */
static void shared_case(bool nested){
	peer p;
	side other;
	char byte;
	if(!peer_start_at(&p,true,SAME)){check(false,"mount a server which holds a rename");return;}
	if(!side_start(&other,nested?nested_setup:shared_setup,nested?nested_mount:shared_mount)){
		check(false,"a namespace which shares the mount");
		return;
	}
	const pid_t child=fork();
	if(!child)_exit(rename(SAME "/dir",SAME "/d2")?errno:0);
	check(child>0&&read(p.entered,&byte,1)==1,"the server has the rename");
	check(side_waits(&other),nested?
		"a mount on a file system under the folder waits for the rename":
		"a mount below the folder in another namespace waits for the rename");
	check(write(p.never,"g",1)==1&&ends(child,NULL),"the rename goes through");
	int ended=0;
	const bool moved=ends(other.pid,&ended);
	if(!moved)printf("  side status %d\n",ended);
	check(moved,"and then the mount is where the folder is");
	close(other.go);
	check(!umount(SAME),"unmount it");
	(void)ends(p.pid,NULL);
	close(p.entered);close(p.never);
}

/* Unshares once told to, and then finds its copy where the rename left it. */
static pid_t cloner(const int go[2],int done){
	const pid_t child=fork();
	char byte;
	if(child)return child;
	if(read(go[0],&byte,1)!=1)_exit(100);
	if(unshare(CLONE_NEWNS))_exit(errno);
	if(write(done,"u",1)!=1)_exit(101);
	_exit(umount(SAME "/d2/inner")?150+errno:0);
}

/* Whether no unshare has returned half a second from now. */
static bool none_copied(int done){
	struct pollfd copied={.fd=done,.events=POLLIN};
	return !poll(&copied,1,500);
}

/* Changes of names which need no mount: no unshare is to stand in their way. */
static bool local_changes(void){
	const pid_t child=fork();
	if(!child){
		if(!touch(LOCAL "/one")||rename(LOCAL "/one",LOCAL "/two"))_exit(1);
		if(mkdir(LOCAL "/folder",0755)||rmdir(LOCAL "/folder"))_exit(2);
		_exit(unlink(LOCAL "/two")?3:0);
	}
	return ends(child,NULL);
}

/* A rename with no mount below it leaves a copy nothing to miss. */
static void plain_clone_case(void){
	peer p;
	char byte;
	if(!peer_start_at(&p,true,SAME)){check(false,"mount a server which holds a rename");return;}
	const pid_t child=fork();
	if(!child)_exit(rename(SAME "/dir",SAME "/d2")?errno:0);
	check(child>0&&read(p.entered,&byte,1)==1,"the server has the rename");
	const pid_t copy=fork();
	if(!copy)_exit(unshare(CLONE_NEWNS)?errno:0);
	check(ends(copy,NULL),"unsharing does not wait for a rename with nothing mounted below");
	check(write(p.never,"g",1)==1&&ends(child,NULL),"the rename goes through");
	check(!umount(SAME),"unmount it");
	(void)ends(p.pid,NULL);
	close(p.entered);close(p.never);
}

/* A namespace copied during a rename would keep the old paths, so the copy waits. */
static void clone_case(void){
	peer p;
	char byte;
	int status=0,go[2],done[2];
	if(!peer_start_at(&p,true,SAME)){check(false,"mount a server which holds a rename");return;}
	check(!mount("tmpfs",SAME "/dir/inner","tmpfs",0,"size=64k"),"a mount below the folder");
	const pid_t child=fork();
	if(!child)_exit(rename(SAME "/dir",SAME "/d2")?errno:0);
	check(child>0&&read(p.entered,&byte,1)==1,"the server has the rename");
	if(pipe(go)||pipe(done)){check(false,"two pipes");return;}
	const pid_t killed=cloner(go,done[1]);
	check(write(go[1],"g",1)==1&&none_copied(done[0]),"unsharing waits for the rename");
	check(local_changes(),"renames and removals elsewhere go on while it does");
	if(killed>0)(void)kill(killed,SIGKILL);
	(void)ends(killed,&status);
	check(WIFSIGNALED(status)&&WTERMSIG(status)==SIGKILL,"and can be killed while it does");
	const pid_t copy=cloner(go,done[1]);
	check(write(go[1],"g",1)==1&&none_copied(done[0]),"another waits as well");
	check(write(p.never,"g",1)==1&&ends(child,NULL),"the rename goes through");
	check(ends(copy,NULL),"and the copy has the mount at its new path");
	close(go[0]);close(go[1]);close(done[0]);close(done[1]);
	check(!umount(SAME "/d2/inner"),"unmount below");
	check(!umount(SAME),"unmount it");
	(void)ends(p.pid,NULL);
	close(p.entered);close(p.never);
}

/* One file system at two paths, A and B, and a folder of it at S. */
#define A      ROOT "/a"
#define B      ROOT "/b"
#define S      ROOT "/s"

/* A mount with a file which tells it from the folder it covers. */
static bool marked(const char*at){
	char path[256];
	snprintf(path,sizeof(path),"%s/marker",at);
	return !mount("tmpfs",at,"tmpfs",0,"size=64k")&&touch(path);
}

static bool seen(const char*at){
	char path[256];
	snprintf(path,sizeof(path),"%s/marker",at);
	return !access(path,F_OK);
}

static bool two_paths(void){
	return !mount("tmpfs",A,"tmpfs",0,"size=1m")&&!mount(A,B,NULL,MS_BIND,NULL);
}

/* A failed case leaves nothing for the next. */
static void two_paths_end(void){
	const bool down=!umount(B)&&!umount(A);
	check(down,"take both down");
	if(!down){(void)umount2(B,MNT_DETACH);(void)umount2(A,MNT_DETACH);}
}

/* A mount put on by one path stays on the folder when that is renamed by another. */
static void alias_case(const char*on,const char*by){
	char from[128],to[128],point[128],moved[128],other[128];
	if(!two_paths()){check(false,"one file system at two paths");return;}
	snprintf(from,sizeof(from),"%s/up",by);
	snprintf(to,sizeof(to),"%s/up2",by);
	snprintf(point,sizeof(point),"%s/up/dir",on);
	snprintf(moved,sizeof(moved),"%s/up2/dir",on);
	snprintf(other,sizeof(other),"%s/up2/dir/y",on);
	check(!mkdir(A "/up",0755)&&!mkdir(A "/up/dir",0755)&&marked(point),"mount below a folder");
	char inner[128];
	snprintf(inner,sizeof(inner),"%s/y",point);
	check(!mkdir(inner,0755)&&marked(inner),"and another on that");
	check(!rename(from,to),"rename the folder by the other path");
	check(seen(moved)&&seen(other),"both are found where the folder went");
	check(!mkdir(from,0755)&&!mkdir(strcat(from,"/dir"),0755),"a new folder of the old name");
	snprintf(from,sizeof(from),"%s/up/dir",on);
	check(!seen(from),"has nothing mounted on it");
	check(!umount(other)&&!umount(moved),"and both unmount at the new path");
	two_paths_end();
}

/* Whether the table says that what is mounted on at shows its file system from root on. */
static bool shows(const char*at,const char*root){
	char line[1024],from[256],target[256];
	bool same=false;
	FILE*table=fopen("/proc/self/mountinfo","r");
	while(table&&fgets(line,sizeof(line),table))
		if(sscanf(line,"%*s %*s %*s %255s %255s",from,target)==2&&!strcmp(target,at))same=!strcmp(from,root);
	if(table)fclose(table);
	return same;
}

/* The two roots differ: S is A/sub, and follows that folder when it is renamed. */
static void subtree_case(void){
	if(mount("tmpfs",A,"tmpfs",0,"size=1m")||mkdir(A "/sub",0755)||mkdir(A "/sub/dir",0755)||
		mkdir(A "/sub/dir/x",0755)||mount(A "/sub",S,NULL,MS_BIND,NULL)){
		check(false,"bind a folder of a file system");
		return;
	}
	check(shows(A,"/")&&shows(S,"/sub"),"the table tells the folder that a bind shows");
	check(marked(S "/dir/x"),"mount by the folder's own path");
	check(!rename(A "/sub/dir",A "/sub/d2")&&seen(S "/d2/x"),"it follows a rename by the whole one");
	check(!umount(S "/d2/x"),"unmount it");
	check(marked(A "/sub/d2/x"),"mount by the whole path");
	check(!rename(S "/d2",S "/d3")&&seen(A "/sub/d3/x"),"it follows a rename by the folder's");
	check(!rename(A "/sub",A "/sub2")&&seen(A "/sub2/d3/x"),"the bound folder itself moves");
	check(shows(S,"/sub2"),"and the table tells its new name");
	check(marked(S "/d3/x")&&!rename(A "/sub2/d3",A "/sub2/d4")&&seen(S "/d4/x"),
		"and what is mounted under its bind still follows");
	check(!umount(S "/d4/x")&&!umount(A "/sub2/d4/x"),"unmount both");
	check(marked(S "/d4/x"),"mount again");
	check(rename(A "/sub2/d4",A "/out")&&errno==EBUSY&&seen(S "/d4/x"),
		"a mount point does not leave what is bound");
	const bool down=!umount(S "/d4/x")&&!umount(S)&&!umount(A);
	check(down,"take them down");
	if(!down){(void)umount2(S,MNT_DETACH);(void)umount2(A,MNT_DETACH);}
}

static void refused_case(void){
	if(!two_paths()||mkdir(A "/dir",0755)||mkdir(A "/dir/x",0755)||mkdir(A "/full",0755)||
		mkdir(A "/full/x",0755)){check(false,"folders at two paths");return;}
	check(marked(B "/dir/x"),"mount by one path");
	check(rename(A "/dir/x",A "/dir/z")&&errno==EBUSY,"a mount point by another path is busy");
	check(rename(A "/full",A "/dir/x")&&errno==EBUSY,"as is a rename over it");
	check(rename(A "/dir",A "/full")&&errno==ENOTEMPTY&&seen(B "/dir/x"),
		"a rename which fails moves nothing");
	check(marked(A "/full/x"),"mount below the other folder too");
	check(rename(A "/dir",A "/full")&&errno==EBUSY&&seen(B "/dir/x")&&seen(A "/full/x"),
		"a rename does not replace a folder with a mount below");
	check(!syscall(SYS_renameat2,AT_FDCWD,A "/dir",AT_FDCWD,A "/full",RENAME_EXCHANGE)&&
		seen(B "/full/x")&&seen(A "/dir/x"),"but the two folders change places");
	check(!umount(B "/full/x")&&!umount(A "/dir/x"),"unmount both");
	two_paths_end();
}

static bool alias_setup(void){
	return marked(B "/dir/x");
}

static int alias_work(void){
	if(!seen(B "/d2/x"))return 1;
	return umount(B "/d2/x")?2:0;
}

static void alias_namespace_case(void){
	side other;
	if(!two_paths()||mkdir(A "/dir",0755)||mkdir(A "/dir/x",0755)){check(false,"folders at two paths");return;}
	if(!side_start(&other,alias_setup,alias_work)){check(false,"a namespace with a mount there");return;}
	check(!rename(A "/dir",A "/d2"),"rename while another namespace has a mount");
	check(write(other.go,"g",1)==1&&ends(other.pid,NULL),"which follows in that namespace");
	close(other.go);
	two_paths_end();
}

/*
 * Through a bind of a deep folder, a mount point's path is short but its name in
 * the file system is longer than a path can be: only the paths have to fit.
 */
static void long_case(void){
	char name[201],deep[1024],point[240];
	memset(name,'n',sizeof(name)-1);
	name[sizeof(name)-1]=0;
	if(mount("tmpfs",A,"tmpfs",0,"size=1m")||mkdir(A "/top",0755)||mkdir(A "/other",0755)){
		check(false,"a file system for a deep folder");
		return;
	}
	strcpy(deep,A "/top");
	bool made=true;
	for(int i=0;i<5;i++){
		strcat(deep,"/");
		// the last one is shorter, to keep the folder itself in reach
		strcat(deep,i<4?name:name+110);
		made=made&&!mkdir(deep,0755);
	}
	snprintf(point,sizeof(point),"%s/%s",S,name);
	if(!made||mount(deep,S,NULL,MS_BIND,NULL)||mkdir(point,0755)||!marked(point)){
		check(false,"mount deep through a bind");
		(void)umount2(A,MNT_DETACH);
		return;
	}
	check(!rename(A "/other",A "/other2"),"rename what has nothing to do with it");
	check(!rename(A "/top",A "/top2")&&seen(point),"rename the top, far above what is mounted");
	char other[201],file[240],to[240],folder[240],below[240];
	snprintf(to,sizeof(to),"%s/%s",A,name);
	check(rename(A "/top2",to)&&errno==ENAMETOOLONG&&seen(point),
		"but not to where the path of the bound folder would not fit");
	memset(other,'f',sizeof(other)-1);
	other[sizeof(other)-1]=0;
	snprintf(file,sizeof(file),"%s/%s",S,other);
	check(touch(file)&&!rename(file,S "/short")&&!rename(S "/short",file),
		"rename a file to and from a name too long to record");
	memset(other,'g',sizeof(other)-1);
	snprintf(to,sizeof(to),"%s/%s",S,other);
	check(!rename(file,to),"and between two such names");
	memset(other,'d',sizeof(other)-1);
	snprintf(folder,sizeof(folder),"%s/%s",S,other);
	strcpy(below,folder);
	strcat(below,"/m");
	check(!mkdir(folder,0755)&&!mkdir(below,0755)&&marked(below),"mount below such a folder");
	memset(other,'e',sizeof(other)-1);
	snprintf(to,sizeof(to),"%s/%s",S,other);
	check(!rename(folder,to)&&!seen(below),"which moves to another such name");
	strcpy(below,to);
	strcat(below,"/m");
	check(seen(below),"with the mount");
	check(!rename(to,S "/short-folder")&&seen(S "/short-folder/m"),"and to a short one");
	check(!umount(S "/short-folder/m"),"unmount it");
	const bool down=!umount(point)&&!umount(S)&&!umount(A);
	check(down,"take them down");
	if(!down){(void)umount2(S,MNT_DETACH);(void)umount2(A,MNT_DETACH);}
}

/* Another namespace which has the same folder back through another bind. */
static bool rebound_setup(void){
	return !umount(A)&&!mount(B,A,NULL,MS_BIND,NULL)&&marked(A "/dir/x");
}

static int rebound_work(void){
	if(!seen(A "/d2/x"))return 1;
	return umount(A "/d2/x")?2:0;
}

static void rebound_namespace_case(void){
	side other;
	if(!two_paths()||mkdir(A "/dir",0755)||mkdir(A "/dir/x",0755)){check(false,"folders at two paths");return;}
	if(!side_start(&other,rebound_setup,rebound_work)){
		check(false,"a namespace with another bind at the same path");
		two_paths_end();
		return;
	}
	check(!rename(A "/dir",A "/d2"),"rename while it has a mount there");
	check(write(other.go,"g",1)==1&&ends(other.pid,NULL),"which follows through the other bind");
	close(other.go);
	two_paths_end();
}

/* A server's rename which fails leaves the other path's mounts as they were. */
static void failed_case(void){
	peer p;
	char byte;
	int status=0;
	if(!peer_start_at(&p,true,SAME)){check(false,"mount a server which holds a rename");return;}
	check(!mount(SAME,B,NULL,MS_BIND,NULL)&&marked(B "/dir/inner"),"mount by a second path");
	const pid_t child=fork();
	if(!child)_exit(rename(SAME "/dir",SAME "/d2")?errno:0);
	check(child>0&&read(p.entered,&byte,1)==1,"the server has the rename");
	check(write(p.never,"f",1)==1,"let it fail");
	(void)ends(child,&status);
	check(WIFEXITED(status)&&WEXITSTATUS(status)==EIO,"the rename fails");
	check(seen(B "/dir/inner")&&!umount(B "/dir/inner"),"and the mount is where it was");
	const bool down=!umount(B)&&!umount(SAME);
	check(down,"take them down");
	if(!down){(void)umount2(B,MNT_DETACH);(void)umount2(SAME,MNT_DETACH);}
	(void)ends(p.pid,NULL);
	close(p.entered);close(p.never);
}

static bool both_start(peer*p,bool holds){
	both=true;
	const bool started=peer_start_at(p,holds,SAME);
	both=false;
	if(started&&!mount(SAME,B,NULL,MS_BIND,NULL))return true;
	check(false,"a server with two folders, at two paths");
	return false;
}

static void both_end(peer*p){
	const bool down=!umount(B)&&!umount(SAME);
	check(down,"take them down");
	if(!down){(void)umount2(B,MNT_DETACH);(void)umount2(SAME,MNT_DETACH);}
	(void)ends(p->pid,NULL);
	close(p->entered);close(p->never);
}

/* Whether the mount table has one on at. */
static bool listed(const char*at){
	char line[512],target[256];
	bool found=false;
	FILE*table=fopen("/proc/self/mounts","r");
	while(table&&!found&&fgets(line,sizeof(line),table))
		found=sscanf(line,"%*s %255s",target)==1&&!strcmp(target,at);
	if(table)fclose(table);
	return found;
}

static bool running(pid_t child){
	struct pollfd ended={.fd=child>0?pidfd_open(child,0):-1,.events=POLLIN};
	const bool still=ended.fd>=0&&!poll(&ended,1,0);
	if(ended.fd>=0)close(ended.fd);
	return still;
}

static pid_t late_mount(const char*at){
	const pid_t child=fork();
	if(!child)_exit(mount("tmpfs",at,"tmpfs",0,"size=64k")?errno:0);
	return child;
}

/* No two mounts end up at one path, whatever a server allows. */
static void collision_case(void){
	peer p;
	struct stat st;
	char byte;
	int status=0;
	if(!both_start(&p,false))return;
	check(marked(SAME "/dir/inner")&&marked(SAME "/d2/inner"),"a mount below each folder");
	check(rename(SAME "/dir",SAME "/d2")&&errno==EBUSY,"one does not replace the other");
	check(seen(SAME "/dir/inner")&&seen(SAME "/d2/inner"),"and both mounts are where they were");
	check(!umount(SAME "/dir/inner")&&!umount(SAME "/d2/inner"),"unmount them");
	both_end(&p);
	if(!both_start(&p,true))return;
	check(marked(B "/dir/inner"),"a mount below the first, by the other path");
	check(!stat(B "/d2/inner",&st),"walk to the second");
	const pid_t child=fork();
	if(!child)_exit(rename(SAME "/dir",SAME "/d2")?errno:0);
	check(child>0&&read(p.entered,&byte,1)==1,"the server has the rename");
	/*
	 * A walk there waits for the namespace lock the rename holds, cached or
	 * not, as in Linux: the mount neither goes there nor returns meanwhile.
	 */
	const pid_t late=late_mount(B "/d2/inner");
	check(others_work(),"mounts elsewhere go on");
	check(running(late)&&!listed(B "/d2/inner"),"nothing is mounted on what it may replace");
	check(write(p.never,"f",1)==1,"let it fail");
	(void)ends(child,&status);
	check(WIFEXITED(status)&&WEXITSTATUS(status)==EIO,"the rename fails");
	check(ends(late,NULL)&&listed(B "/d2/inner")&&touch(B "/d2/inner/marker")&&seen(B "/d2/inner"),
		"and then the mount is there, seen at its path");
	check(!umount(B "/d2/inner"),"unmount it");
	check(!umount(B "/dir/inner"),"unmount the first");
	both_end(&p);
}

/* A mount which waited for a rename that goes through lands on what is there now, or fails. */
static void arriving_case(void){
	peer p;
	struct stat dir,other,now,gone;
	char byte;
	int status=0;
	if(!both_start(&p,true))return;
	check(!stat(B "/dir",&dir)&&!stat(B "/d2",&other)&&dir.st_mode!=other.st_mode,"two folders, told apart");
	const pid_t child=fork();
	if(!child)_exit(rename(SAME "/dir",SAME "/d2")?errno:0);
	check(child>0&&read(p.entered,&byte,1)==1,"the server has the rename");
	const pid_t late=late_mount(B "/d2/inner");
	check(others_work(),"mounts elsewhere go on");
	check(running(late)&&!listed(B "/d2/inner"),"the mount waits");
	check(write(p.never,"s",1)==1,"let the rename go through");
	check(ends(child,NULL),"the rename is done");
	status=-1;
	const bool mounted=ends(late,&status);
	check(mounted||(WIFEXITED(status)&&WEXITSTATUS(status)),"the mount ends");
	if(mounted){
		check(listed(B "/d2/inner")&&touch(B "/d2/inner/marker")&&seen(B "/d2/inner"),
			"it is seen at the path the table gives");
		check(!umount(B "/d2/inner"),"and is taken down there");
	}else check(!listed(B "/d2/inner"),"one which failed is not in the table");
	check(!stat(B "/d2",&now)&&now.st_mode==dir.st_mode&&stat(B "/dir",&gone)&&errno==ENOENT,
		"the folder there is the renamed one");
	both_end(&p);
}

/* A walk held by one rename does not go on to wait for another. */
static void own_move_case(void){
	peer hung,held;
	struct stat st;
	char byte;
	int status=0;
	if(!peer_start_at(&hung,true,MNT)||!peer_start_at(&held,true,SAME)){
		check(false,"mount two servers which hold a rename");
		return;
	}
	// mounts below, so that the paths are marked while they move
	check(marked(MNT "/dir/inner")&&marked(SAME "/dir/inner"),"a mount below each folder");
	const pid_t first=fork();
	if(!first)_exit(rename(MNT "/dir",MNT "/d2")?errno:0);
	check(first>0&&read(hung.entered,&byte,1)==1,"one server has its rename");
	// the walk below finds this folder cached, and asks the server nothing
	check(!stat(SAME "/dir/inner/marker",&st),"walk the other");
	const pid_t second=fork();
	if(!second)_exit(rename(SAME "/dir",SAME "/d2")?errno:0);
	check(second>0&&read(held.entered,&byte,1)==1,"and so has the other");
	const pid_t walk=fork();
	if(!walk)_exit(stat(SAME "/dir/inner/marker",&st)?errno:0);
	struct pollfd ended={.fd=walk>0?pidfd_open(walk,0):-1,.events=POLLIN};
	check(ended.fd>=0&&!poll(&ended,1,200),"a walk under the second waits");
	if(ended.fd>=0)close(ended.fd);
	check(write(held.never,"g",1)==1&&ends(second,NULL),"that rename goes through");
	(void)ends(walk,&status);
	check(WIFEXITED(status)&&WEXITSTATUS(status)==ENOENT,
		"and the walk finds the folder gone, with the first still on");
	check(write(hung.never,"g",1)==1&&ends(first,NULL),"the first goes through");
	check(!umount(MNT "/d2/inner")&&!umount(SAME "/d2/inner"),"unmount what was below");
	check(!umount(MNT)&&!umount(SAME),"and the servers");
	(void)ends(hung.pid,NULL);(void)ends(held.pid,NULL);
	close(hung.entered);close(hung.never);
	close(held.entered);close(held.never);
}

/* The working folder is what a mount shows, in a namespace which does not see the rename. */
static bool held_setup(void){
	return !mount("tmpfs",LOCAL "/hold/in","tmpfs",0,"size=64k")&&!chdir(LOCAL "/hold/in");
}

static int held_at(const char*at,const char*above){
	char path[256];
	struct stat up,folder;
	if(!getcwd(path,sizeof(path))||strcmp(path,at))return 1;
	if(stat("..",&up)||stat(above,&folder)||up.st_ino!=folder.st_ino||up.st_dev!=folder.st_dev)return 2;
	if(!listed(at))return 3;
	// not by the name it had when it was mounted
	if(umount2(".",MNT_DETACH))return 4;
	if(listed(at))return 5;
	if(mount("tmpfs",at,"tmpfs",0,"size=64k"))return 6;
	if(!umount2(".",MNT_DETACH)||errno!=EINVAL||!listed(at))return 7;
	return umount(at)?8:0;
}

static int held_point(void){
	return held_at(LOCAL "/held",LOCAL);
}

static int held_folder(void){
	return held_at(LOCAL "/held/in",LOCAL "/held");
}

/* A handle of what is mounted finds the mount where another namespace has renamed that to. */
static void held_case(bool folder){
	side other;
	int status=0;
	if(mkdir(LOCAL "/hold",0755)||mkdir(LOCAL "/hold/in",0755)){check(false,"folders to rename");return;}
	if(!side_start(&other,held_setup,folder?held_folder:held_point)){
		check(false,"a namespace with a mount there");
		return;
	}
	check(!(folder?rename(LOCAL "/hold",LOCAL "/held"):rename(LOCAL "/hold/in",LOCAL "/held")),folder?
		"rename the folder above a mount of another namespace":"rename what another namespace has a mount on");
	check(write(other.go,"g",1)==1,"let it look");
	const bool found=ends(other.pid,&status);
	if(!found)printf("  side status %d\n",status);
	check(found,"it has the new path and is unmounted by its handle, but not another one there");
	close(other.go);
	if(folder)check(!rmdir(LOCAL "/held/in"),"remove the folder it was on");
	check(!rmdir(LOCAL "/held")&&(folder||!rmdir(LOCAL "/hold")),"remove what is left");
}

/* What was mounted below a folder before that got a mount is not on the latter, and stays. */
static void covered_case(void){
	if(mkdir(LOCAL "/low",0755)||mkdir(LOCAL "/low/in",0755)||mkdir(LOCAL "/other",0755)||
		!marked(LOCAL "/low/in")){
		check(false,"a mount below a folder");
		return;
	}
	check(marked(LOCAL "/low")&&!umount(LOCAL "/low")&&seen(LOCAL "/low/in"),
		"a mount on the folder above comes and goes");
	check(marked(LOCAL "/low")&&!umount2(LOCAL "/low",MNT_DETACH)&&!listed(LOCAL "/low")&&
		listed(LOCAL "/low/in")&&seen(LOCAL "/low/in"),"a lazy unmount of it takes only that");
	check(marked(LOCAL "/low")&&!mount(LOCAL "/low",LOCAL "/other",NULL,MS_MOVE,NULL)&&
		listed(LOCAL "/other")&&!listed(LOCAL "/other/in")&&listed(LOCAL "/low/in")&&
		seen(LOCAL "/low/in"),"and a move takes only that");
	check(!umount(LOCAL "/other")&&!umount(LOCAL "/low/in"),"unmount both");
	// one which is on the mount keeps it, and goes along with it
	check(marked(LOCAL "/low")&&!mkdir(LOCAL "/low/in",0755)&&marked(LOCAL "/low/in"),"a mount on a mount");
	check(umount(LOCAL "/low")&&errno==EBUSY,"which keeps that busy");
	check(!mount(LOCAL "/low",LOCAL "/other",NULL,MS_MOVE,NULL)&&seen(LOCAL "/other/in")&&
		!listed(LOCAL "/low/in"),"moves with it");
	check(!umount2(LOCAL "/other",MNT_DETACH)&&!listed(LOCAL "/other/in"),"and is detached with it");
	check(!rmdir(LOCAL "/low/in")&&!rmdir(LOCAL "/low")&&!rmdir(LOCAL "/other"),"remove the folders");
}

static void paths_cases(void){
	covered_case();
	held_case(false);
	held_case(true);
	mkdir(A,0755);mkdir(B,0755);mkdir(S,0755);
	alias_case(B,A);
	alias_case(A,B);
	subtree_case();
	refused_case();
	alias_namespace_case();
	rebound_namespace_case();
	long_case();
	failed_case();
	collision_case();
	arriving_case();
	own_move_case();
	rmdir(A);rmdir(B);rmdir(S);
}

/* Several processors rename on two file systems and devtmpfs, while another mounts. */
static void stress_case(void){
	static const char*const dirs[]={LOCAL,BACK,"/dev/mount-lock"};
	pid_t children[4]={0};
	bool good=true;
	if(mkdir(dirs[2],0700)&&errno!=EEXIST){check(false,"a folder in devtmpfs");return;}
	for(size_t i=0;i<4;i++){
		if((children[i]=fork()))continue;
		if(i==3){
			for(unsigned n=0;n<200;n++)
				if(mount("tmpfs",SPARE,"tmpfs",0,"size=64k")||umount(SPARE))_exit(1);
			_exit(0);
		}
		char a[64],b[64];
		snprintf(a,sizeof(a),"%s/sa",dirs[i]);
		snprintf(b,sizeof(b),"%s/sb",dirs[i]);
		if(mkdir(a,0700))_exit(2);
		for(unsigned n=0;n<400;n++)
			if(rename(a,b)||rename(b,a))_exit(3);
		_exit(rmdir(a)?4:0);
	}
	for(size_t i=0;i<4;i++)good=ends(children[i],NULL)&&good;
	check(good,"renames on tmpfs and devtmpfs run beside mounts and unmounts");
	(void)rmdir(dirs[2]);
}

void test_mount_lock(void){
	mkdir(ROOT,0755);mkdir(MNT,0755);mkdir(BACK,0755);mkdir(LOCAL,0755);mkdir(SPARE,0755);
	// the backing and the local folder are file systems apart from the server's
	check(!mount("tmpfs",BACK,"tmpfs",0,"size=1m")&&!mount("tmpfs",LOCAL,"tmpfs",0,"size=1m"),
		"two file systems to rename on");
	stress_case();
	backing_case();
	stuck_case(false);
	stuck_case(true);
	detach_case(false);
	detach_case(true);
	mkdir(SAME,0755);
	shared_case(false);
	shared_case(true);
	unrelated_case(false);
	unrelated_case(true);
	clone_case();
	plain_clone_case();
	paths_cases();
	(void)umount(LOCAL);(void)umount(BACK);
	rmdir(SAME);rmdir(MNT);rmdir(BACK);rmdir(LOCAL);rmdir(SPARE);rmdir(ROOT);
}
