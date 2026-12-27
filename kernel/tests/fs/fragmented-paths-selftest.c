/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "fragmented-paths-test"
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<sys/mount.h>
#include<kernel/core/log.h>
#include<kernel/fs/filesystem.h>
#include<kernel/fs/inode.h>
#include<kernel/mm/writeback.h>
#include<kernel/task/task.h>
#include<kernel/task/task-api.h>
#include<kernel/tests/selftest.h>

extern void mm_test_set_no_runs(task*t);

static unsigned passed,failed;

static void check(int error,const char*what){
	if(!error){
		passed++;
		return;
	}
	failed++;
	log_error("FAIL: %s with no two free pages side by side: %s",what,strerror(error));
}

/*
 * Names moved, linked and removed by a caller that gets no run of pages, in a
 * file system labelled by path, whose security checks read the paths as well.
 */
static void name_tests(file*root){
	file*first=NULL,*second=NULL,*a=NULL,*b=NULL;
	int error=file_mkdir(root,&first,"first",0755);
	if(!error)error=file_mkdir(root,&second,"second",0755);
	if(!error)error=file_open(first,&a,"a",FILE_CREATE|FILE_READ|FILE_WRITE);
	if(!error)error=file_open(first,&b,"b",FILE_CREATE|FILE_READ|FILE_WRITE);
	check(error,"make the files");
	if(error)goto out;
	mm_test_set_no_runs(task_current());
	void*run=malloc(2*PAGE_SIZE);
	check(run?EEXIST:0,"two pages in a row are refused");
	free(run);
	check(file_rename(a,first,"c"),"rename in a folder");
	check(file_rename(a,second,"a"),"rename to another folder");
	check(file_rename_flags(a,first,"b",FILE_RENAME_EXCHANGE),"exchange two names");
	check(file_link(b,first,"d"),"link");
	check(file_remove(a),"remove a file");
	check(file_rename(second,first,"e"),"rename a folder");
	/* Nothing is mounted here to pivot to, which is only said once the paths are read. */
	int refused=filesystem_pivot_root(first,second);
	check(refused==EINVAL?0:refused?:EEXIST,"pivot_root gets as far as its checks");
	mm_test_set_no_runs(NULL);
out:
	file_unref(a);
	file_unref(b);
	file_unref(first);
	file_unref(second);
}

static int open_folder(const char*path,file**out){
	return file_open(NULL,out,path,FILE_PATH|FILE_DIR);
}

/*
 * A tree of mounts bound and detached, and a mount moved: the tables of what
 * goes with it, and of the paths each mount gets, are of several pages.
 */
static void mount_tests(void){
	static const char*const subs[]={"s1","s2","s3"};
	file*tmp=NULL,*folder=NULL,*from=NULL,*to=NULL,*last=NULL,*top=NULL,*at=NULL;
	int error=open_folder("/tmp",&tmp);
	if(!error)error=file_mkdir(tmp,&folder,"fragmented",0755);
	if(!error)error=file_mkdir(folder,&from,"from",0755);
	if(!error)error=file_mkdir(folder,&to,"to",0755);
	if(!error)error=file_mkdir(folder,&last,"last",0755);
	if(!error)error=filesystem_mount(from,"tmpfs","fragmented",NULL,NULL);
	if(!error)error=open_folder("/tmp/fragmented/from",&top);
	for(size_t i=0;!error&&i<ARRAY_SIZE(subs);i++){
		file*sub=NULL;
		error=file_mkdir(top,&sub,subs[i],0755);
		if(!error)error=filesystem_mount(sub,"tmpfs","fragmented",NULL,NULL);
		file_unref(sub);
	}
	check(error,"make the tree of mounts");
	if(error)goto out;
	mm_test_set_no_runs(task_current());
	check(filesystem_bind(top,to,true),"bind a tree of mounts");
	check(open_folder("/tmp/fragmented/to",&at),"open the bound tree");
	if(at)check(filesystem_umount2(at,MNT_DETACH),"detach a tree of mounts");
	file_unref(at),at=NULL;
	check(filesystem_mount(to,"tmpfs","fragmented",NULL,NULL),"mount one file system");
	check(open_folder("/tmp/fragmented/to",&at),"open it");
	if(at)check(filesystem_move(at,last),"move a mount");
	file_unref(at),at=NULL;
	check(open_folder("/tmp/fragmented/last",&at),"open the moved mount");
	if(at)check(filesystem_umount2(at,MNT_DETACH),"detach the moved mount");
	mm_test_set_no_runs(NULL);
	file_unref(at),at=NULL;
	if(!open_folder("/tmp/fragmented/from",&at))(void)filesystem_umount2(at,MNT_DETACH);
out:
	file_unref(at);
	file_unref(top);
	file_unref(last);
	file_unref(to);
	file_unref(from);
	if(folder){
		/* What the mounts were on goes with the folder's names. */
		file*gone=NULL;
		if(!file_open(folder,&gone,"from",FILE_PATH|FILE_DIR))(void)file_remove(gone);
		file_unref(gone),gone=NULL;
		if(!file_open(folder,&gone,"to",FILE_PATH|FILE_DIR))(void)file_remove(gone);
		file_unref(gone),gone=NULL;
		if(!file_open(folder,&gone,"last",FILE_PATH|FILE_DIR))(void)file_remove(gone);
		file_unref(gone);
		(void)file_remove(folder);
	}
	file_unref(folder);
	file_unref(tmp);
}

static int fragmented_paths_selftest(void){
	static fs_driver labelled;
	passed=failed=0;
	fs_driver*tmpfs=fs_driver_lookup("tmpfs");
	filesystem*fs=filesystem_new();
	file*root=file_new();
	if(!tmpfs||!fs||!root){
		filesystem_unref(fs);
		file_unref(root);
		return -ENOMEM;
	}
	labelled=*tmpfs;
	labelled.fs_getxattr=NULL;
	strlcpy(labelled.name,"kifs",sizeof(labelled.name));
	fs->drv=&labelled;
	fs->anonymous=true;
	root->fs=fs;
	root->type=FILE_FOLDER;
	root->flags=FILE_RW;
	int error=labelled.fs_mount(fs,root);
	check(error,"mount the file system");
	if(!error){
		name_tests(root);
		(void)writeback_global_sync_scope(fs);
	}
	file_unref(root);
	mount_tests();
	log_info("fragmented paths self test done: %u passed, %u failed",passed,failed);
	return failed?-EIO:0;
}

REGISTER_DRIVER_SELFTEST(fragmented_paths,"fragmented-paths","path work without contiguous pages",
	fragmented_paths_selftest,SELFTEST_DEFAULT);
