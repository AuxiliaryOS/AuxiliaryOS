/*
 *
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Path assembly
 *
 */

#include"fs.h"

static int prepend_name(const char*name,char*out,size_t*at,size_t low){
	const size_t length=strlen(name);
	if(*at<length+1+low)return ENAMETOOLONG;
	*at-=length;
	memcpy(out+*at,name,length);
	out[--*at]='/';
	return 0;
}

file*file_mount_top(file*fo){
	// a chain longer than any path, so one which runs in a circle
	for(unsigned depth=FILE_PATH_MAX/2;depth;depth--){
		if(!fo->parent||file_is_mount_root(fo))return fo;
		fo=fo->parent;
	}
	return NULL;
}

/*
 * Writes the names from root, or from the top, down to fo before *at. Within a
 * mount they are those of the dentries, which follow renames, and so are those
 * a mount is on. Only for a mount which is in no namespace the handle it is
 * reached by names its mount point. reached tells whether they begin at root.
 */
static int prepend_path(file*root,file*fo,char*out,size_t*at,size_t low,bool*reached){
	int r;
	*reached=true;
	for(file*item=fo;item!=root;){
		if(!item){
			*reached=false;
			break;
		}
		if(file_is_mount_root(item)){
			bool done;
			if((r=mount_prepend_path(item,root,out,at,low,&done))||done)return r;
		}
		if(item->dentry&&item->parent&&!file_is_mount_root(item)){
			file*top=file_mount_top(item->parent);
			if(unlikely(!top))return ELOOP;
			struct fs_dentry*anchor=dentry_of(top);
			if(unlikely(!anchor))return ENOMEM;
			struct fs_dentry*stop=NULL;
			// without it the names above the root would be written too
			if(root&&root->fs==item->fs&&!(stop=dentry_of(root)))return ENOMEM;
			bool found;
			if((r=dentry_prepend(item->dentry,anchor,stop,out,at,low,&found)))return r;
			if(found)break;
			item=top;
			continue;
		}
		if(!item->name[0]){
			if(root||item->parent)return ELOOP;
		}else if((r=prepend_name(item->name,out,at,low)))return r;
		item=item->parent;
	}
	return 0;
}

static char*build_path(file*root,file*fo,char*out,size_t len,size_t low){
	size_t at=len-1;
	bool reached;
	int r;
	out[at]=0;
	if((r=prepend_path(root,fo,out,&at,low,&reached)))EPRET(r);
	// no name at all: another handle of root, or of the top, unless it is outside
	if(at==len-1){
		if(unlikely(!reached))EPRET(EINVAL);
		if(unlikely(!at))EPRET(ENAMETOOLONG);
		out[--at]='/';
	}
	memmove(out,out+at,len-at);
	return out;
}

char*file_append_path(file*fo,char*out,size_t len){
	if(unlikely(!fo||!out||len<=0))EPRET(EINVAL);
	const size_t used=strnlen(out,len);
	if(unlikely(!used))EPRET(EINVAL);
	return build_path(NULL,fo,out,len,used);
}

char*file_get_path(file*fo,char*out,size_t len){
	if(unlikely(!fo||!out||len<=0))EPRET(EINVAL);
	memset(out,0,len);
	strlcpy(out,"/",len);
	if(unlikely(!fo->name[0]&&!fo->parent))return out;
	return file_append_path(fo,out,len);
}

char*file_get_path_from_root(file*root,file*fo,char*out,size_t len){
	if(unlikely(!fo||!out||len<=0))EPRET(EINVAL);
	memset(out,0,len);
	if(!root)return file_get_path(fo,out,len);
	if(unlikely(len<2))EPRET(EINVAL);
	if(fo==root){
		strlcpy(out,"/",len);
		return out;
	}
	return build_path(root,fo,out,len,1);
}

/*
 * A reference of the folder fo is in now, or of the one its mount is on; NULL
 * where only the handle tells.
 */
static struct fs_dentry*file_folder_dentry(file*fo){
	if(!file_is_mount_root(fo))return fo->dentry?dentry_ref_parent(fo->dentry):NULL;
	struct fs_dentry*point=file_mount_point(fo);
	if(!point)return NULL;
	struct fs_dentry*folder=dentry_ref_parent(point);
	dentry_put(point);
	return folder;
}

#define PARENT_TRIES 16

static int parent_once(file*fo,file**out){
	int r=0;
	if(!fo->parent){
		*out=file_ref(fo);
		return 0;
	}
	struct fs_dentry*want=file_folder_dentry(fo);
	if(!want){
		*out=file_ref(fo->parent);
		return 0;
	}
	// the handles it was opened through are still right unless a folder moved
	file*top=file_mount_top(fo->parent);
	if(!top){
		dentry_put(want);
		return ELOOP;
	}
	for(file*at=fo->parent;;at=at->parent){
		if(dentry_of(at)==want){
			*out=file_ref(at);
			dentry_put(want);
			return 0;
		}
		if(at==top)break;
	}
	// walk down to it again from where the mount is entered
	char*path=malloc(FILE_PATH_MAX);
	struct fs_dentry*anchor=dentry_of(top);
	size_t at=FILE_PATH_MAX-1;
	if(!path||!anchor)r=ENOMEM;
	else path[at]=0,r=dentry_prepend(want,anchor,NULL,path,&at,0,NULL);
	file*current=r?NULL:file_ref(top);
	for(char*name=r?NULL:path+at;!r&&*name;){
		char*end=strchr(++name,'/');
		if(end)*end=0;
		file*next=NULL;
		r=dcache_lookup(current,&next,name,FILE_PATH);
		file_unref(current);
		current=next;
		name=end?end:name+strlen(name);
		if(end)*end='/';
	}
	// renamed again meanwhile
	if(!r&&current->dentry!=want)r=ESTALE;
	if(r)file_unref(current);
	else *out=current;
	free(path);
	dentry_put(want);
	return r;
}

int file_get_parent(file*fo,file**out){
	if(unlikely(!fo||!out))return EINVAL;
	*out=NULL;
	// a folder renamed on the way down leaves the names collected behind
	int r=ENOENT;
	for(unsigned tries=0;tries<PARENT_TRIES&&(r==ENOENT||r==ESTALE);tries++)
		r=parent_once(fo,out);
	return r==ESTALE?ENOENT:r;
}

/*
 * Where fo is now, which its handle does not say after a rename by another:
 * a reference of its folder, NULL without one, and its name in there. The
 * caller keeps renames away, or the two may not belong together.
 */
int file_get_place(file*fo,file**parent,char name[FILE_NAME_MAX]){
	int r;
	struct fs_dentry*point=NULL;
	*parent=NULL;
	if(fo->parent&&(r=file_get_parent(fo,parent)))return r;
	if(fo->parent&&(file_is_mount_root(fo)?(point=file_mount_point(fo)):fo->dentry))
		dentry_name(point?:fo->dentry,name);
	else strlcpy(name,fo->name,FILE_NAME_MAX);
	dentry_put(point);
	return 0;
}
