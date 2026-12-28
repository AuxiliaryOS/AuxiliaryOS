/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"backlight.h"
#include<gui/window-client.h>
#include<errno.h>
#include<fcntl.h>
#include<stddef.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<unistd.h>

#define SETTINGS_BACKLIGHT_DIR_BUFFER 2048U

/* The Linux getdents64 record; the libc has no readdir. */
typedef struct settings_backlight_dirent{
	uint64_t inode;
	int64_t offset;
	uint16_t record_length;
	uint8_t type;
	char name[];
}settings_backlight_dirent;

static int settings_backlight_read_long(const char*path,long*out){
	char buffer[32];
	ssize_t length;
	int fd;
	if(!out){errno=EINVAL;return -1;}
	fd=open(path,O_RDONLY|O_CLOEXEC);
	if(fd<0)return -1;
	length=read(fd,buffer,sizeof(buffer)-1U);
	if(length>=0)buffer[length]=0;
	if(close(fd)<0&&length>=0)length=-1;
	if(length<0)return -1;
	*out=strtol(buffer,NULL,10);
	return 0;
}

static int settings_backlight_write_long(const char*path,long value){
	char buffer[32];
	ssize_t length;
	int fd;
	length=snprintf(buffer,sizeof(buffer),"%ld\n",value);
	if(length<0||(size_t)length>=sizeof(buffer)){errno=EINVAL;return -1;}
	fd=open(path,O_WRONLY|O_CLOEXEC);
	if(fd<0)return -1;
	if((ssize_t)write(fd,buffer,(size_t)length)!=(ssize_t)length||fsync(fd)<0){
		(void)close(fd);
		errno=EIO;
		return -1;
	}
	if(close(fd)<0)return -1;
	return 0;
}

static uint32_t settings_backlight_percentage(uint64_t level,uint64_t maximum){
	uint64_t percentage=(level*100ULL+maximum/2U)/maximum;
	return percentage<1U?1U:percentage>100U?100U:(uint32_t)percentage;
}

/* Writes the percentage given, or puts the one there is into now when that is not NULL. */
static int settings_backlight_device(const char*base,uint32_t percentage,uint32_t*now){
	const char*root=base&&base[0]?base:SETTINGS_BACKLIGHT_SYSFS;
	const size_t minimum=offsetof(settings_backlight_dirent,name)+1U;
	char*buffer;
	char max_path[512],bright_path[512];
	ssize_t length;
	int fd,saved,result;
	if(percentage<1U)percentage=1U;
	else if(percentage>100U)percentage=100U;
	fd=open(root,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
	if(fd<0)return -1;
	if(!(buffer=malloc(SETTINGS_BACKLIGHT_DIR_BUFFER))){
		(void)close(fd);
		errno=ENOMEM;
		return -1;
	}
	saved=ENOENT;
	result=-1;
	while((length=getdents64(fd,buffer,SETTINGS_BACKLIGHT_DIR_BUFFER))!=0){
		size_t offset;
		if(length<0){
			if(errno==EINTR)continue;
			saved=errno;
			break;
		}
		offset=0;
		while(offset+minimum<=(size_t)length){
			settings_backlight_dirent*entry=(void*)(buffer+offset);
			size_t space;
			long max_brightness,target,level;
			if(entry->record_length<minimum||
				entry->record_length>(size_t)length-offset){
				saved=EIO;
				break;
			}
			offset+=entry->record_length;
			space=entry->record_length-offsetof(settings_backlight_dirent,name);
			if(!memchr(entry->name,'\0',space)||entry->name[0]=='.')continue;
			(void)snprintf(max_path,sizeof(max_path),"%s/%s/max_brightness",root,entry->name);
			if(settings_backlight_read_long(max_path,&max_brightness)<0||max_brightness<=0L)
				continue;
			target=(long)((uint64_t)max_brightness*(uint64_t)percentage/100ULL);
			if(target<=0L)target=1L;
			(void)snprintf(bright_path,sizeof(bright_path),"%s/%s/brightness",root,entry->name);
			if(now){
				if(settings_backlight_read_long(bright_path,&level)==0&&level>=0L){
					*now=settings_backlight_percentage((uint64_t)level,(uint64_t)max_brightness);
					result=0;
					goto done;
				}
			}else if(settings_backlight_write_long(bright_path,target)==0){
				result=0;
				goto done;
			}
			saved=errno;
		}
		if(saved!=ENOENT&&result<0)break;
	}
done:
	free(buffer);
	(void)close(fd);
	if(result<0)errno=saved;
	return result;
}

int settings_backlight_apply(const char*base,uint32_t percentage){
	return settings_backlight_device(base,percentage,NULL);
}

int settings_backlight_read(const char*base,uint32_t*percentage){
	if(!percentage){errno=EINVAL;return -1;}
	return settings_backlight_device(base,100U,percentage);
}

/* The window's own way is for root only; the files are there for everybody. */
uint32_t settings_backlight_shown(unsigned output,uint32_t setting){
	uint32_t percentage;
	if(setting)return setting;
	if(settings_backlight_read_output(output,&percentage)==0||
		settings_backlight_read(NULL,&percentage)==0)return percentage;
	return 0;
}

void settings_backlight_label(uint32_t percentage,char*text,size_t size){
	if(!text||!size)return;
	if(percentage>100U)percentage=100U;
	if(percentage)snprintf(text,size,"%u%%",(unsigned)percentage);
	else snprintf(text,size,"--");
}

int settings_backlight_apply_output(unsigned output,uint32_t percentage){
	uint32_t level,maximum;
	if(percentage<1U)percentage=1U;
	else if(percentage>100U)percentage=100U;
	if(gui_window_output_panel_brightness(output,&level,&maximum)<0)return -1;
	level=(uint32_t)((uint64_t)maximum*(uint64_t)percentage/100ULL);
	if(!level)level=1U;
	return gui_window_output_set_panel_brightness(output,level);
}

int settings_backlight_read_output(unsigned output,uint32_t*percentage){
	uint32_t level,maximum;
	if(!percentage){errno=EINVAL;return -1;}
	if(gui_window_output_panel_brightness(output,&level,&maximum)<0)return -1;
	*percentage=settings_backlight_percentage(level,maximum);
	return 0;
}
