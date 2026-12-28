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

/* Bytes at text that would break the line or turn the order of what is shown, 0 for any other character. */
static size_t bootmenu_control(const unsigned char*text){
	if(text[0]<0x20U||text[0]==0x7fU)return text[0]?1:0;
	if(text[0]==0xc2U&&text[1]>=0x80U&&text[1]<=0x9fU)return 2;	/* C1 */
	if(text[0]==0xd8U&&text[1]==0x9cU)return 2;			/* U+061C */
	if(text[0]!=0xe2U)return 0;
	if(text[1]==0x80U&&(text[2]==0x8eU||text[2]==0x8fU||(text[2]>=0xa8U&&text[2]<=0xaeU)))return 3;
	return text[1]==0x81U&&text[2]>=0xa6U&&text[2]<=0xa9U?3:0;	/* U+2066 to U+2069 */
}

/* A name comes from a file or a partition table, which anyone may have written. */
static void bootmenu_clean(char*name){
	char*out=name;
	while(*name){
		size_t skip=bootmenu_control((const unsigned char*)name);
		*out++=skip?'?':*name;
		name+=skip?skip:1;
	}
	*out=0;
}

/* What tells an entry apart: nothing, the name of its volume, or its device, which no other has. */
typedef enum bootmenu_apart{
	BOOTMENU_APART_TITLE,
	BOOTMENU_APART_NAME,
	BOOTMENU_APART_DEVICE,
}bootmenu_apart;

static void bootmenu_shown(char*out,const char*title,const bootmenu_volume*volume,bootmenu_apart apart){
	char start[BOOTMENU_TEXT_MAX],name[BOOTMENU_TITLE_NAME_MAX+1U];
	size_t used=strlen(title)+sizeof(" ()"),device;
	if(apart==BOOTMENU_APART_TITLE){
		strlcpy(out,title,BOOTMENU_TEXT_MAX);
		return;
	}
	if(apart==BOOTMENU_APART_NAME&&used+BOOTMENU_DEVICE_MAX<=BOOTMENU_TEXT_MAX){
		size_t room=BOOTMENU_TEXT_MAX-used;
		bootmenu_shorten(name,room<BOOTMENU_TITLE_NAME_MAX?room:BOOTMENU_TITLE_NAME_MAX,bootmenu_volume_name(volume));
		bootmenu_clean(name);
		snprintf(out,BOOTMENU_TEXT_MAX,"%s (%s)",title,name);
		return;
	}
	/* A title that leaves no room for the device gets shorter itself. */
	device=strlen(volume->device);
	bootmenu_shorten(start,BOOTMENU_TEXT_MAX-sizeof(" ()")-device,title);
	snprintf(out,BOOTMENU_TEXT_MAX,"%s (%s)",start,volume->device);
}

/*
 * Entries of different volumes must not look the same. Compared is what will be shown, with all others: a name added
 * may give the title of a third one. Each round takes those that do a step further, so there are few.
 */
void bootmenu_tell_apart(bootmenu_list*list,const bootmenu_volume*volumes,size_t count){
	const bootmenu_volume*from[BOOTMENU_ENTRY_MAX]={0};
	bootmenu_apart apart[BOOTMENU_ENTRY_MAX]={0};
	bool further[BOOTMENU_ENTRY_MAX],changed=true;
	size_t entries=list->count<BOOTMENU_ENTRY_MAX?list->count:BOOTMENU_ENTRY_MAX;
	char(*shown)[BOOTMENU_TEXT_MAX]=calloc(entries?entries:1U,sizeof(*shown));
	if(!shown)return;
	for(size_t at=0;at<entries;at++){
		from[at]=bootmenu_entry_volume(&list->entries[at],volumes,count);
		bootmenu_shown(shown[at],list->entries[at].title,from[at],apart[at]);
	}
	while(changed){
		changed=false;
		for(size_t at=0;at<entries;at++){
			further[at]=false;
			if(!from[at]||apart[at]==BOOTMENU_APART_DEVICE)continue;
			/* Several of one volume, such as kernels of different versions, are not told apart by it. */
			for(size_t other=0;!further[at]&&other<entries;other++)
				further[at]=from[other]!=from[at]&&!strcmp(shown[at],shown[other]);
		}
		for(size_t at=0;at<entries;at++){
			if(!further[at])continue;
			apart[at]++;
			bootmenu_shown(shown[at],list->entries[at].title,from[at],apart[at]);
			changed=true;
		}
	}
	for(size_t at=0;at<entries;at++)strlcpy(list->entries[at].title,shown[at],sizeof(list->entries[at].title));
	free(shown);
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
