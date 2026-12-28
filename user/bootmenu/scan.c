/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"bootmenu-private.h"
#include<aux-log.h>
#include<errno.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<sys/mount.h>

/* Menu order: a backend with a lower order runs and lists its entries first. */
#define BOOTMENU_BACKEND_LIMIT 8U
static const bootmenu_backend*backends[BOOTMENU_BACKEND_LIMIT];
static size_t backend_count;

int bootmenu_backend_register(const bootmenu_backend*backend){
	if(!backend||!backend->name||!backend->scan)return -1;
	if(backend_count==BOOTMENU_BACKEND_LIMIT){errno=ENOMEM;return -1;}
	size_t at=backend_count;
	while(at&&backends[at-1]->order>backend->order){
		backends[at]=backends[at-1];
		at--;
	}
	backends[at]=backend;
	backend_count++;
	return 0;
}

/* Where the character starts that has the byte at. */
static size_t bootmenu_char_start(const char*text,size_t at){
	while(at&&((unsigned char)text[at]&0xc0U)==0x80U)at--;
	return at;
}

/* name in no more than limit bytes: of a longer one its start and its end, as names of copies often differ there. */
static void bootmenu_shorten(char*out,size_t limit,const char*name){
	static const char dots[]="…";
	size_t length=strlen(name),half,tail;
	if(length<=limit){memcpy(out,name,length+1U);return;}
	half=(limit-(sizeof(dots)-1U))/2U;
	tail=length-half;
	while(tail<length&&((unsigned char)name[tail]&0xc0U)==0x80U)tail++;
	half=bootmenu_char_start(name,half);
	memcpy(out,name,half);
	memcpy(out+half,dots,sizeof(dots)-1U);
	memcpy(out+half+sizeof(dots)-1U,name+tail,length-tail+1U);
}

static const bootmenu_volume*bootmenu_entry_volume(const bootmenu_entry*entry,const bootmenu_volume*volumes,size_t count){
	for(size_t at=0;at<count;at++){
		size_t length=strlen(volumes[at].root);
		if(length&&!strncmp(entry->path,volumes[at].root,length))return &volumes[at];
	}
	return NULL;
}

/* The file of the disk image that it is in, or else its label, or else its device. */
static const char*bootmenu_volume_name(const bootmenu_volume*volume){
	const char*file=volume->image[0]?volume->image:volume->source,*slash=strrchr(file,'/');
	if(slash&&slash[1])return slash+1;
	return volume->label[0]?volume->label:volume->device;
}

/* Bytes for a name after title; 0 when not even a device would fit. */
static size_t bootmenu_title_room(const char*title){
	size_t used=strlen(title)+sizeof(" ()");
	if(used+BOOTMENU_DEVICE_MAX>BOOTMENU_TEXT_MAX)return 0;
	return BOOTMENU_TEXT_MAX-used<BOOTMENU_TITLE_NAME_MAX?BOOTMENU_TEXT_MAX-used:BOOTMENU_TITLE_NAME_MAX;
}

void bootmenu_tell_apart(bootmenu_list*list,const bootmenu_volume*volumes,size_t count){
	const bootmenu_volume*from[BOOTMENU_ENTRY_MAX]={0};
	bool same[BOOTMENU_ENTRY_MAX]={0},again[BOOTMENU_ENTRY_MAX]={0};
	size_t entries=list->count<BOOTMENU_ENTRY_MAX?list->count:BOOTMENU_ENTRY_MAX;
	char name[BOOTMENU_IMAGE_MAX],second[BOOTMENU_IMAGE_MAX];
	for(size_t at=0;at<entries;at++)from[at]=bootmenu_entry_volume(&list->entries[at],volumes,count);
	for(size_t at=0;at<entries;at++)
		for(size_t other=0;from[at]&&other<entries;other++){
			/* Several of one volume, such as kernels of different versions, are not told apart by it. */
			if(!from[other]||from[other]==from[at]||strcmp(list->entries[at].title,list->entries[other].title))continue;
			size_t room=bootmenu_title_room(list->entries[at].title);
			if(!room)break;
			same[at]=true;
			/* As they will be shown: names that differ in the middle only may look the same. */
			bootmenu_shorten(name,room,bootmenu_volume_name(from[at]));
			bootmenu_shorten(second,room,bootmenu_volume_name(from[other]));
			if(!strcmp(name,second))again[at]=true;
		}
	for(size_t at=0;at<entries;at++){
		char*title=list->entries[at].title;
		size_t used=strlen(title);
		if(!same[at])continue;
		bootmenu_shorten(name,bootmenu_title_room(title),again[at]?from[at]->device:bootmenu_volume_name(from[at]));
		snprintf(title+used,sizeof(list->entries[at].title)-used," (%s)",name);
	}
}

int bootmenu_scan(bootmenu_list*list){
	bootmenu_volume*volumes;
	size_t count;
	if(!list){errno=EINVAL;return -1;}
	if(bootmenu_scan_volumes(&volumes,&count)<0)return -1;
	for(size_t index=0;index<backend_count;index++){
		const bootmenu_backend*backend=backends[index];
		size_t before=list->count;
		if(backend->scan(volumes,count,list)<0){
			fprintf(stderr,"bootmenu: %s scan failed: %s\n",backend->name,strerror(errno));
			list->count=before;
		}
	}
	bootmenu_tell_apart(list,volumes,count);
	/*
	 * Looking at a volume through its URL mounts it until it is unmounted.
	 * Every volume is let go again, so a long-lived scanner does not keep a
	 * shared claim that refuses read-write mounts; booting remounts by URL.
	 */
	for(size_t index=0;index<count;index++){
		char root[sizeof(volumes[index].root)+1U];
		snprintf(root,sizeof(root),"%s/",volumes[index].root);
		(void)umount(root);
	}
	aux_log(AUX_LOG_DEBUG,"bootmenu","%zu volumes, %zu entries",count,list->count);
	free(volumes);
	return 0;
}
