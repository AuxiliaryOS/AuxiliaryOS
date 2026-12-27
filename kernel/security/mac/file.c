/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include <defines.h>
#include <sys/types.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <kernel/core/log.h>
#include <kernel/fs/dentry.h>
#include <kernel/fs/filesystem.h>
#include <kernel/mm/memory.h>
#include <kernel/task/perm.h>
#include "mac-private.h"

#define MAC_XATTR "security.auxlabel"

const char *mac_file_class(const struct file *file)
{
	if(!file)return "file";
	switch(file->type){
	case FILE_FOLDER:return "dir";
	case FILE_SYMLINK:return "lnk_file";
	case FILE_CHAR:return "chr_file";
	case FILE_BLOCK:return "blk_file";
	case FILE_SOCKET:return "sock_file";
	case FILE_PIPE:return "fifo_file";
	default:return "file";
	}
}

static int xattr_sid(struct file *file,uint32_t *sid,uint32_t fallback,bool xattrs)
{
	*sid=fallback;
	if(!xattrs)return 0;
	char text[MAC_CONTEXT_MAX];
	size_t length=0;
	int error=file->fs->drv->fs_getxattr(file,MAC_XATTR,text,sizeof(text)-1,&length);
	if(error==ENODATA||error==EOPNOTSUPP)return 0;
	if(error==ERANGE){*sid=MAC_SID_UNLABELED;return 0;}
	if(error)return error;
	if(!length||length>=sizeof(text)||memchr(text,0,length)){*sid=MAC_SID_UNLABELED;return 0;}
	text[length]=0;
	if(mac_context_to_sid(text,sid))*sid=MAC_SID_UNLABELED;
	return 0;
}

/* The key a path label of file is matched with, as its name is now. */
static int label_key(struct file *file,char key[FILE_PATH_MAX])
{
	struct filesystem *fs=file->fs;
	char path[FILE_PATH_MAX];
	/* genfs keys are relative to the filesystem root, independent of mounts. */
	size_t offset=sizeof(path)-1;
	path[offset]=0;
	// the name as it is now, which the handles opened through may not have
	if(file->dentry){
		int error=dentry_prepend(file->dentry,NULL,NULL,path,&offset,0,NULL);
		if(error)return error;
	}else for(struct file *node=file;node&&node->fs==fs&&node->parent&&node->parent->fs==fs;node=node->parent){
		size_t length=strlen(node->name);
		if(length+1>offset)return ENAMETOOLONG;
		offset-=length;memcpy(path+offset,node->name,length);path[--offset]='/';
	}
	if(!path[offset])path[--offset]='/';
	int n=snprintf(key,FILE_PATH_MAX,"%s:%s",fs->drv->name,path+offset);
	return n<0||n>=FILE_PATH_MAX?ENAMETOOLONG:0;
}

int mac_file_label_key(struct file *file,char *key)
{
	struct mac_file *opened=security_blob_get(file->security,SECURITY_BLOB_FILE,&mac_operations);
	const char *pinned=opened?__atomic_load_n(&opened->key,__ATOMIC_ACQUIRE):NULL;
	while(file->alias_of)file=file->alias_of;
	if(!file->fs||!file->fs->drv)return ENOENT;
	if(!pinned)return label_key(file,key);
	strlcpy(key,pinned,FILE_PATH_MAX);
	return 0;
}

static int pin_string(char **at,const char *value)
{
	char *copy=strdup(value),*expected=NULL;
	if(!copy)return ENOMEM;
	if(!__atomic_compare_exchange_n(at,&expected,copy,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED))free(copy);
	return 0;
}

/* Whether the label of file, which is not an alias, comes from its path. */
static bool path_labelled(struct file *file)
{
	struct filesystem *fs=file->fs;
	if(!fs||!fs->drv)return false;
	struct mac_superblock *sb=security_blob_get(fs->security,SECURITY_BLOB_SUPERBLOCK,&mac_operations);
	if(sb&&sb->context)return false;
	if(file->type==FILE_CHAR||file->type==FILE_BLOCK)return true;
	return mac_match_label(4,fs->drv->name,MAC_NONE)==MAC_NONE||!fs->drv->fs_getxattr;
}

static int without_path(const struct file *file,const char *operation,int error);

/*
 * A label which comes from the path is that of the name the file was opened
 * by, so a rename leaves it alone. One which comes from the inode is read each
 * time, as a relabel must reach open files.
 */
static int file_pin(struct file *file)
{
	struct mac_file *blob=security_blob_get(file->security,SECURITY_BLOB_FILE,&mac_operations);
	if(!blob)return 0;
	struct file *source=file;
	while(source->alias_of)source=source->alias_of;
	if(!path_labelled(source))return 0;
	bool device=source->type==FILE_CHAR||source->type==FILE_BLOCK;
	char path[FILE_PATH_MAX];
	int error=label_key(source,path);
	if(error)return without_path(source,"open",error);
	error=pin_string(&blob->key,path);
	if(!error&&device&&file_get_path(source,path,sizeof(path)))error=pin_string(&blob->node_path,path);
	return error;
}

void mac_file_free(struct file *file)
{
	struct mac_file *blob=security_blob_get(file->security,SECURITY_BLOB_FILE,&mac_operations);
	if(!blob)return;
	free(blob->key);free(blob->node_path);
	blob->key=blob->node_path=NULL;
}

/*
 * What was settled when old was opened holds for next too. Its path may have
 * changed since, so nothing is looked up again. The opener is whoever made next.
 */
int mac_file_clone(struct file *next,struct file *old)
{
	struct mac_file *to=security_blob_get(next->security,SECURITY_BLOB_FILE,&mac_operations);
	struct mac_file *from=security_blob_get(old->security,SECURITY_BLOB_FILE,&mac_operations);
	if(!to||!from)return 0;
	const char *key=__atomic_load_n(&from->key,__ATOMIC_ACQUIRE);
	const char *node=__atomic_load_n(&from->node_path,__ATOMIC_ACQUIRE);
	to->device=from->device;
	int error=key?pin_string(&to->key,key):0;
	if(!error&&node)error=pin_string(&to->node_path,node);
	return error;
}

/*
 * Rules which go by the whole path, as those of device nodes, cannot be passed
 * over for a file which has none. Nothing is refused while nothing is enforced.
 */
static int without_path(const struct file *file,const char *operation,int error)
{
	static bool warned;
	if(!__atomic_exchange_n(&warned,true,__ATOMIC_RELAXED))
		log_warn("mac: no path for a %s, device %u:%u%s, to check %s by: %s",
			mac_file_class(file),major(file->rdev),minor(file->rdev),
			// renamed out of what the mount it was reached through shows
			error==ENOENT?", not within this mount":"",operation,strerror(error));
	return mac_get_mode()==2||mac_policy_locked()?error:0;
}

static int file_sid(struct file *file,uint32_t *sid,bool xattrs,const char *operation)
{
	*sid=MAC_SID_FILE;
	if(!file)return 0;
	struct mac_file *opened=security_blob_get(file->security,SECURITY_BLOB_FILE,&mac_operations);
	if(opened&&opened->device){*sid=opened->device;return 0;}
	while(file->alias_of)file=file->alias_of;
	struct filesystem *fs=file->fs;
	if(!fs||!fs->drv)return 0;
	struct mac_superblock *sb=security_blob_get(fs->security,SECURITY_BLOB_SUPERBLOCK,&mac_operations);
	if(sb&&sb->context){*sid=sb->context;return 0;}
	uint32_t fallback=mac_match_label(4,fs->drv->name,MAC_NONE);
	if(file->type!=FILE_CHAR&&file->type!=FILE_BLOCK&&fallback!=MAC_NONE&&fs->drv->fs_getxattr)
		return xattr_sid(file,sid,fallback,xattrs);
	char key[FILE_PATH_MAX];
	const char *pinned=opened?__atomic_load_n(&opened->key,__ATOMIC_ACQUIRE):NULL;
	if(!pinned){
		int error=label_key(file,key);
		if(error){
			if(file->type==FILE_CHAR||file->type==FILE_BLOCK)*sid=MAC_SID_DEVICE;
			return without_path(file,operation,error);
		}
		pinned=key;
	}
	*sid=mac_match_label(3,pinned,MAC_SID_FILE);
	if(file->type==FILE_CHAR||file->type==FILE_BLOCK){
		const char *node=opened?__atomic_load_n(&opened->node_path,__ATOMIC_ACQUIRE):NULL;
		if(!node){
			if(!file_get_path(file,key,sizeof(key)))
				return without_path(file,operation,errno?:ENAMETOOLONG);
			node=key;
		}
		*sid=mac_match_label(2,node,MAC_SID_DEVICE);
		return 0;
	}
	return 0;
}

int mac_file_sid(struct file *file,uint32_t *sid) { return file_sid(file,sid,true,"its label"); }
int mac_file_default_sid(struct file *file,uint32_t *sid) { return file_sid(file,sid,false,"its label"); }

int mac_getsecurity(struct file *file,const char *name,void *value,size_t capacity,size_t *length)
{
	if(strcmp(name,MAC_XATTR))return EOPNOTSUPP;
	uint32_t sid;
	int error=mac_file_sid(file,&sid);
	char context[MAC_CONTEXT_MAX];size_t size=sizeof(context);
	if(!error)error=mac_sid_to_context(sid,context,&size);
	if(error)return error;
	*length=size-1;
	if(!capacity)return 0;
	if(capacity<*length)return ERANGE;
	memcpy(value,context,*length);
	return 0;
}

static int file_check_as(struct file *file,uint32_t subject,const char *permission)
{
	uint32_t sid;
	int error=file_sid(file,&sid,true,permission);
	return error?error:mac_check(subject,sid,mac_file_class(file),permission);
}

static int file_check(struct file *file,const char *permission)
{
	return file_check_as(file,mac_task_sid(task_current()),permission);
}

int mac_file_alloc(struct file *file)
{
	struct mac_file *blob=security_blob_get(file->security,SECURITY_BLOB_FILE,&mac_operations);
	if(blob)blob->opener=mac_task_sid(task_current());
	return 0;
}

int mac_file_open(struct file *file,unsigned flags)
{
	int error=file_pin(file);
	if(!error)error=file_check(file,"open");
	if(!error)error=mac_file_permission(file,flags&FILE_ACCESS);
	return error;
}

int mac_file_permission(struct file *file,unsigned mask)
{
	int error=0;
	if(mask&FILE_READ)error=file_check(file,"read");
	if(!error&&(mask&FILE_WRITE))error=file_check(file,"write");
	if(!error&&(mask&FILE_EXEC))error=file_check(file,"execute");
	return error;
}

int mac_inode_permission(struct file *file,const struct perm_cred *cred,unsigned mask)
{
	uint32_t subject=cred?security_identity_value(&cred->security,&mac_operations):mac_task_sid(task_current());
	if(!subject)subject=MAC_SID_UNLABELED;
	int error=0;
	if(mask&PERM_READ)error=file_check_as(file,subject,"read");
	if(!error&&(mask&PERM_WRITE))error=file_check_as(file,subject,"write");
	if(!error&&(mask&PERM_EXEC))error=file_check_as(file,subject,file->type==FILE_FOLDER?"search":"execute");
	return error;
}

int mac_inode_readlink(struct file *file) { return file_check(file,"read"); }
int mac_inode_getattr(struct file *file) { return file_check(file,"getattr"); }
int mac_inode_setattr(struct file *file,unsigned fields) { (void)fields;return file_check(file,"setattr"); }
int mac_file_ioctl(struct file *file,uint64_t command,uint64_t arg) { (void)command;(void)arg;return file_check(file,"ioctl"); }
int mac_file_fcntl(struct file *file,unsigned command,uintptr_t arg) { (void)command;(void)arg;return file_check(file,"ioctl"); }
int mac_file_lock(struct file *file,unsigned operation) { (void)operation;return file_check(file,"lock"); }

int mac_file_receive(struct file *file)
{
	struct mac_file *blob=security_blob_get(file->security,SECURITY_BLOB_FILE,&mac_operations);
	int error=mac_check(mac_task_sid(task_current()),blob?blob->opener:MAC_SID_UNLABELED,"fd","use");
	return error?error:mac_file_permission(file,file->flags&FILE_ACCESS);
}

int mac_mmap_file(struct file *file,unsigned prot,unsigned flags)
{
	if(!file)return prot&PROT_EXEC?mac_check(mac_task_sid(task_current()),mac_task_sid(task_current()),"process","execmem"):0;
	unsigned mask=(prot&PROT_READ?FILE_READ:0)|(prot&PROT_EXEC?FILE_EXEC:0)|
		((prot&PROT_WRITE)&&(flags&MAP_SHARED)?FILE_WRITE:0);
	return mac_file_permission(file,mask);
}

int mac_inode_create(struct file *parent,const char *name,unsigned mode)
{
	(void)name;(void)mode;
	return file_check(parent,"add_name");
}
int mac_inode_mkdir(struct file *parent,const char *name,unsigned mode) { return mac_inode_create(parent,name,mode); }
int mac_inode_mknod(struct file *parent,const char *name,unsigned mode,uint64_t device) { (void)device;return mac_inode_create(parent,name,mode); }
int mac_inode_symlink(struct file *parent,const char *name,const char *target) { (void)target;return mac_inode_create(parent,name,0); }

int mac_inode_init_security(struct file *file,struct file *parent)
{
	uint32_t parent_sid=MAC_SID_FILE,sid;
	int error=mac_file_sid(parent,&parent_sid);
	if(error)return error;
	struct mac_cred *cred=mac_task_cred(task_current());
	struct mac_superblock *sb=file->fs?security_blob_get(file->fs->security,SECURITY_BLOB_SUPERBLOCK,&mac_operations):NULL;
	if(sb&&sb->context){
		if(cred&&cred->fscreate&&cred->fscreate!=sb->context)return EACCES;
		return mac_check(mac_task_sid(task_current()),sb->context,mac_file_class(file),"create");
	}
	if(cred&&cred->fscreate)sid=cred->fscreate;
	else {
		error=mac_transition(1,mac_task_sid(task_current()),parent_sid,mac_file_class(file),file->name,&sid);
		if(error==ENOENT||!mac_active_serial()){
			sid=parent_sid;error=0;
			if(file->type==FILE_CHAR||file->type==FILE_BLOCK||!file->fs||!file->fs->drv||
				mac_match_label(4,file->fs->drv->name,MAC_NONE)==MAC_NONE)
				error=mac_file_default_sid(file,&sid);
			if(error)return error;
			if(mac_active_serial()&&mac_task_sid(task_current())==MAC_SID_KERNEL){
				char path[FILE_PATH_MAX];
				if(file_get_path(file,path,sizeof(path)))sid=mac_match_label(5,path,sid);
				else error=without_path(file,"create",errno?:ENAMETOOLONG);
			}
		}
		if(error)return error;
	}
	error=mac_check(mac_task_sid(task_current()),sid,mac_file_class(file),"create");
	if(error||!mac_active_serial())return error;
	uint32_t fallback;
	error=file_sid(file,&fallback,false,"create");
	if(error||sid==fallback)return error;
	if(!file->fs||!file->fs->drv||!file->fs->drv->fs_setxattr)return EOPNOTSUPP;
	char text[MAC_CONTEXT_MAX];size_t size=sizeof(text);
	error=mac_sid_to_context(sid,text,&size);
	if(!error)error=file->fs->drv->fs_setxattr(file,MAC_XATTR,text,size-1,0);
	return error;
}

/* The key and the node path which name in folder would be labelled by. */
static int new_name(struct file *folder,const char *name,char *key,char *node)
{
	while(folder->alias_of)folder=folder->alias_of;
	int error=label_key(folder,key);
	if(error)return error;
	if(!file_get_path(folder,node,FILE_PATH_MAX))return errno?:ENAMETOOLONG;
	char *paths[]={key,node};
	for(unsigned i=0;i<2;i++){
		size_t length=strlen(paths[i]);
		const char *slash=paths[i][length-1]=='/'?"":"/";
		if(snprintf(paths[i]+length,FILE_PATH_MAX-length,"%s%s",slash,name)>=(int)(FILE_PATH_MAX-length))
			return ENAMETOOLONG;
	}
	return 0;
}

static uint32_t path_sid(const struct file *file,const char *key,const char *node)
{
	if(file->type==FILE_CHAR||file->type==FILE_BLOCK)
		return mac_match_label(2,node,MAC_SID_DEVICE);
	return mac_match_label(3,key,MAC_SID_FILE);
}

/*
 * Whether something below a folder would be labelled otherwise once the folder
 * is at its new path. Only the rules are looked at, not what is in the folder.
 */
static bool below_moves(bool labelled,const char *key,const char *node,
	const char *next,char *next_node,char *a,char *b)
{
	if(labelled&&mac_label_moves(3,key,next,a,b,FILE_PATH_MAX))return true;
	const char *paths[]={node,next_node};
	for(unsigned i=0;i<2;i++){
		if(snprintf(a,FILE_PATH_MAX,"%s/",paths[i])>=FILE_PATH_MAX||mac_label_below(2,a))return true;
	}
	return false;
}

/*
 * A name is checked by what it says now, whatever the handle was opened by, and
 * one which moves to another label needs the permission on both.
 */
static int name_check(struct file *file,struct file *folder,const char *name,const char *permission)
{
	struct file *source=file;
	while(source->alias_of)source=source->alias_of;
	bool labelled=path_labelled(source);
	bool tree=folder&&source->type==FILE_FOLDER&&(mac_get_mode()==2||mac_policy_locked());
	if(!labelled&&!tree)return 0;
	// the name as it is, the new one, and two more to walk what is below a folder
	// more than a page, and it may be asked for where no two free pages adjoin
	char *keys=kvmalloc((tree?6:folder?4:2)*FILE_PATH_MAX);
	if(!keys)return ENOMEM;
	char *key=keys,*node=keys+FILE_PATH_MAX,*next=keys+2*FILE_PATH_MAX,*next_node=keys+3*FILE_PATH_MAX;
	const uint32_t subject=mac_task_sid(task_current());
	// where a path cannot be had, nothing below may be matched with what is in its buffer
	int error=label_key(source,key);
	if(error){
		error=without_path(source,permission,error);
		goto done;
	}
	// without it the device rules cannot be looked at
	if(!file_get_path(source,node,FILE_PATH_MAX)&&
		(tree||source->type==FILE_CHAR||source->type==FILE_BLOCK)){
		error=without_path(source,permission,errno?:ENAMETOOLONG);
		goto done;
	}
	uint32_t old=path_sid(source,key,node);
	if(labelled&&(error=mac_check(subject,old,mac_file_class(source),permission)))goto done;
	if(!folder)goto done;
	if((error=new_name(folder,name,next,next_node))){
		error=without_path(folder,permission,error);
		goto done;
	}
	if(tree&&below_moves(labelled,key,node,next,next_node,keys+4*FILE_PATH_MAX,keys+5*FILE_PATH_MAX)){
		uint32_t target=MAC_SID_UNLABELED;
		(void)mac_file_sid(source,&target);
		mac_audit_refusal(subject,target,mac_file_class(source),permission);
		error=EACCES;
		goto done;
	}
	uint32_t sid=path_sid(source,next,next_node);
	if(labelled&&sid!=old)error=mac_check(subject,sid,mac_file_class(source),permission);
done:
	kvfree(keys);
	return error;
}

int mac_inode_link(struct file *file,struct file *parent,const char *name)
{
	int error=file_check(parent,"add_name");
	if(!error)error=file_check(file,"link");
	return error?error:name_check(file,parent,name,"link");
}
int mac_inode_unlink(struct file *parent,struct file *file)
{
	int error=file_check(parent,"remove_name");
	if(!error)error=file_check(file,"unlink");
	return error?error:name_check(file,NULL,NULL,"unlink");
}
int mac_inode_rmdir(struct file *parent,struct file *file) { return mac_inode_unlink(parent,file); }
/* From is where the file is now, its parent only where it was opened. */
int mac_inode_rename(struct file *file,struct file *from,const char *from_name,struct file *parent,const char *name)
{
	(void)from_name;
	int error=file_check(from,"remove_name");
	if(!error)error=file_check(parent,"add_name");
	if(!error)error=file_check(file,"rename");
	return error?error:name_check(file,parent,name,"rename");
}

int mac_inode_setxattr(struct file *file,const char *name,const void *value,size_t size,unsigned flags)
{
	(void)flags;
	if(strcmp(name,MAC_XATTR))return file_check(file,"setattr");
	if(!size||size>=MAC_CONTEXT_MAX||memchr(value,0,size))return EINVAL;
	char text[MAC_CONTEXT_MAX];memcpy(text,value,size);text[size]=0;
	uint32_t next,old;
	int error=mac_context_to_sid(text,&next);
	if(!error)error=mac_file_sid(file,&old);
	if(!error)error=mac_check(mac_task_sid(task_current()),old,mac_file_class(file),"relabelfrom");
	if(!error)error=mac_check(mac_task_sid(task_current()),next,mac_file_class(file),"relabelto");
	return error;
}
int mac_inode_getxattr(struct file *file,const char *name) { (void)name;return file_check(file,"getattr"); }
int mac_inode_listxattr(struct file *file) { return file_check(file,"getattr"); }
int mac_inode_removexattr(struct file *file,const char *name)
{
	if(strcmp(name,MAC_XATTR))return file_check(file,"setattr");
	uint32_t old,next;
	int error=mac_file_sid(file,&old);
	if(!error)error=file_sid(file,&next,false,"relabel");
	if(!error)error=mac_check(mac_task_sid(task_current()),old,mac_file_class(file),"relabelfrom");
	return error?error:mac_check(mac_task_sid(task_current()),next,mac_file_class(file),"relabelto");
}
int mac_inode_set_acl(struct file *file,int type) { (void)type;return file_check(file,"setattr"); }
int mac_inode_get_acl(struct file *file,int type) { (void)type;return file_check(file,"getattr"); }

int mac_sb_mount(struct file *at,const char *type,uint64_t flags,const char *options)
{
	(void)type;(void)options;
	// a remount covers nothing new, and the policy has no permission of its own for it
	int error=flags&MS_REMOUNT?0:file_check(at,"mounton");
	return error?error:mac_check(mac_task_sid(task_current()),MAC_SID_FILE,"filesystem","mount");
}
int mac_sb_umount(struct filesystem *fs,unsigned flags)
{
	(void)fs;(void)flags;return mac_check(mac_task_sid(task_current()),MAC_SID_FILE,"filesystem","unmount");
}
int mac_sb_pivotroot(struct file *next,struct file *old)
{
	int error=file_check(next,"mounton");return error?error:file_check(old,"mounton");
}
int mac_sb_set_mnt_opts(struct filesystem *fs,const char *options)
{
	if(!options)return 0;
	struct mac_superblock *blob=security_blob_get(fs->security,SECURITY_BLOB_SUPERBLOCK,&mac_operations);
	for(const char *at=options;*at;){
		const char *end=strchr(at,',');
		size_t length=end?(size_t)(end-at):strlen(at);
		if(length>=8&&!strncmp(at,"context=",8)){
			if(!blob||blob->context||length-8>=MAC_CONTEXT_MAX)return EINVAL;
			char text[MAC_CONTEXT_MAX];memcpy(text,at+8,length-8);text[length-8]=0;
			uint32_t context;
			int error=mac_context_to_sid(text,&context);
			if(!error)error=mac_check(mac_task_sid(task_current()),context,"filesystem","relabel");
			if(error)return error;
			blob->context=context;
		}
		if(!end)break;
		at=end+1;
	}
	return 0;
}
