/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * A FUSE file system of a few small files in memory. It renames by itself: a
 * server which asks the kernel to rename while serving a rename waits for itself.
 */
#define FUSE_USE_VERSION 31
#include"fuse-store.h"
#include<fuse3/fuse.h>
#include<errno.h>
#include<fcntl.h>
#include<stdbool.h>
#include<string.h>
#include<sys/stat.h>
#include<unistd.h>

static struct store_file{
	bool used;
	char name[64],data[64];
	size_t size;
}store_files[4]={{.used=true,.name="doc",.data="fuse",.size=4}};
/* Where to tell that a request is being held, or -1 when none are. */
static int store_hung=-1;

/* Never answered: whoever asked stays until the file system is gone. */
static void store_hang(const char*path){
	if(store_hung<0||strncmp(path,"/hang",5))return;
	(void)write(store_hung,path+6,1);
	for(;;)pause();
}

static struct store_file*store_find(const char*path){
	for(size_t i=0;i<sizeof(store_files)/sizeof(*store_files);i++)
		if(store_files[i].used&&!strcmp(store_files[i].name,path+1))return &store_files[i];
	return NULL;
}
static int store_getattr(const char*path,struct stat*st,struct fuse_file_info*fi){
	const struct store_file*file=store_find(path);
	(void)fi;
	memset(st,0,sizeof(*st));
	if(!strcmp(path,"/")||(store_hung>=0&&!strcmp(path,"/hang-dir")))st->st_mode=S_IFDIR|0755,st->st_nlink=2;
	else if(store_hung>=0&&!strcmp(path,"/hang-open"))st->st_mode=S_IFREG|0644,st->st_nlink=1;
	else if(file)st->st_mode=S_IFREG|0644,st->st_nlink=1,st->st_size=file->size;
	else return -ENOENT;
	return 0;
}
static int store_open(const char*path,struct fuse_file_info*fi){
	if(!strcmp(path,"/")||!strcmp(path,"/hang-dir"))return 0;
	store_hang(path);
	struct store_file*file=store_find(path);
	if(!file)return -ENOENT;
	if(fi->flags&O_TRUNC)file->size=0;
	return 0;
}
static int store_create(const char*path,mode_t mode,struct fuse_file_info*fi){
	struct store_file*file=store_find(path);
	(void)mode,(void)fi;
	for(size_t i=0;!file&&i<sizeof(store_files)/sizeof(*store_files);i++)
		if(!store_files[i].used)file=&store_files[i];
	if(!file||strlen(path+1)>=sizeof(file->name))return -ENOSPC;
	strcpy(file->name,path+1);
	file->used=true,file->size=0;
	return 0;
}
static int store_read(const char*path,char*buffer,size_t size,off_t offset,struct fuse_file_info*fi){
	const struct store_file*file=store_find(path);
	(void)fi;
	if(!file)return -ENOENT;
	if(offset<0||(size_t)offset>=file->size)return 0;
	if(size>file->size-(size_t)offset)size=file->size-(size_t)offset;
	memcpy(buffer,file->data+offset,size);
	return (int)size;
}
static int store_write(const char*path,const char*buffer,size_t size,off_t offset,struct fuse_file_info*fi){
	struct store_file*file=store_find(path);
	(void)fi;
	if(!file)return -ENOENT;
	if(offset<0||(size_t)offset>sizeof(file->data)||size>sizeof(file->data)-(size_t)offset)return -ENOSPC;
	memcpy(file->data+offset,buffer,size);
	if((size_t)offset+size>file->size)file->size=(size_t)offset+size;
	return (int)size;
}
static int store_unlink(const char*path){
	struct store_file*file=store_find(path);
	if(!file)return -ENOENT;
	file->used=false;
	return 0;
}
static int store_rename(const char*from,const char*to,unsigned flags){
	struct store_file*file=store_find(from),*target=store_find(to);
	if(flags)return -EINVAL;
	if(!file)return -ENOENT;
	store_hang(to);
	if(strlen(to+1)>=sizeof(file->name))return -ENAMETOOLONG;
	if(target&&target!=file)target->used=false;
	strcpy(file->name,to+1);
	return 0;
}
static int store_fsync(const char*path,int data,struct fuse_file_info*fi){
	(void)path,(void)data,(void)fi;
	return 0;
}
static int store_readdir(const char*path,void*buffer,fuse_fill_dir_t filler,off_t offset,
	struct fuse_file_info*fi,enum fuse_readdir_flags flags
){
	(void)offset,(void)fi,(void)flags;
	store_hang(path);
	filler(buffer,".",NULL,0,0);
	filler(buffer,"..",NULL,0,0);
	return 0;
}
static const struct fuse_operations store_operations={
	.getattr=store_getattr,.open=store_open,.create=store_create,.read=store_read,.write=store_write,
	.unlink=store_unlink,.rename=store_rename,.fsync=store_fsync,.opendir=store_open,
	.readdir=store_readdir,
};

int portal_test_fuse_serve(const char*target,int ready,int hung){
	char*argv[]={"store","-oallow_other",NULL};
	struct fuse_args args=FUSE_ARGS_INIT(2,argv);
	store_hung=hung;
	struct fuse*f=fuse_new(&args,&store_operations,sizeof(store_operations),NULL);
	int r=1;
	if(f&&!fuse_mount(f,target)){
		if(write(ready,"m",1)==1){
			close(ready);
			r=fuse_loop(f)?1:0;
		}
		fuse_unmount(f);
	}
	if(f)fuse_destroy(f);
	return r;
}
