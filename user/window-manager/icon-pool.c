/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"wm-private.h"
#include<gui/image.h>
#include<gui/image-client.h>
#include<errno.h>
#include<ipcbus.h>
#include<stdlib.h>
#include<string.h>
#include<unistd.h>
#include<sys/mman.h>

/*
 * The manager's view of every icon it draws. imaged decodes the icon and the
 * manager maps imaged's shared pixels, so its titlebars read the same pages
 * as the shell and the applications. Without imaged it decodes locally.
 *
 * Clients that still ask the manager (Icon) receive a memfd copy, made the
 * first time one of them asks for that icon.
 */

/* One pool per manager process, kept out of wm_state so it stays stack sized. */
static wm_icon_pool wm_icons;

static wm_icon_entry*wm_icon_find(
	wm_icon_pool*pool,const char*name,uint32_t size
){
	for(wm_icon_entry*entry=pool->entries;entry;entry=entry->next){
		if(entry->size!=size||strcmp(entry->name,name))continue;
		return entry;
	}
	return NULL;
}

static void wm_icon_free(wm_icon_entry*entry){
	if(entry->fd>=0)(void)close(entry->fd);
	if(entry->image)gui_image_put(entry->image);
	else gui_image_client_detach(&entry->view);
	free(entry);
}

/*
 * What the manager draws stays, as LVGL keeps the descriptor, and is no more than the theme has. Of what only
 * clients asked for, in any size they like, the oldest goes: they hold its pixels themselves.
 */
static void wm_icon_drop_old(wm_icon_pool*pool){
	wm_icon_entry**oldest=NULL,*entry;
	size_t count=0;
	for(wm_icon_entry**at=&pool->entries;*at;at=&(*at)->next)if(!(*at)->drawn)oldest=at,count++;
	if(count<WM_ICON_POOL_CLIENT_ENTRIES)return;
	entry=*oldest;
	*oldest=entry->next;
	wm_icon_free(entry);
}

/* A sealed memfd, as the bus shares only memory that cannot shrink under its readers. */
static int wm_icon_store(const void*pixels,size_t total){
	void*target;
	int fd;
	if((fd=ipcbus_shm_create("wm-icon",total,&target))<0)return -1;
	memcpy(target,pixels,total);
	(void)munmap(target,total);
	return fd;
}

static wm_icon_entry*wm_icon_load(const char*name,uint32_t size){
	wm_icon_pool*pool=&wm_icons;
	wm_icon_entry*entry;
	const uint32_t*pixels;
	uint32_t width,height;
	size_t stride,bytes;
	if((entry=wm_icon_find(pool,name,size)))return entry;
	if(!(entry=calloc(1,sizeof(*entry))))return NULL;
	entry->fd=-1;
	if(gui_image_client_attach(NULL,IMAGED_REQUEST_ICON,name,size,&entry->view)==0){
		pixels=entry->view.pixels;
		width=entry->view.width,height=entry->view.height;
		stride=entry->view.stride,bytes=entry->view.bytes;
	}else if((entry->image=gui_icon_get(name,size))){
		pixels=entry->image->pixels;
		width=entry->image->width,height=entry->image->height;
		stride=entry->image->stride,bytes=entry->image->stride*entry->image->height;
	}else{
		int saved=errno;
		free(entry);
		errno=saved;
		return NULL;
	}
	strlcpy(entry->name,name,sizeof(entry->name));
	entry->size=size;
	entry->info=(struct wm_icon_info){
		.width=width,
		.height=height,
		.stride=(uint32_t)stride,
		.format=WM_ICON_FORMAT_ARGB8888,
		.bytes=bytes,
	};
	entry->descriptor=(lv_image_dsc_t){
		.header={
			.magic=LV_IMAGE_HEADER_MAGIC,
			.cf=LV_COLOR_FORMAT_ARGB8888,
			.flags=0,
			.w=width,
			.h=height,
			.stride=(uint32_t)stride,
			.reserved_2=0,
		},
		.data_size=(uint32_t)bytes,
		.data=(const uint8_t*)pixels,
	};
	wm_icon_drop_old(pool);
	entry->next=pool->entries;
	pool->entries=entry;
	return entry;
}

int wm_icon_pool_get(
	const char*name,uint32_t size,struct wm_icon_info*info,int*fd
){
	wm_icon_entry*entry;
	if(!name||!name[0]||!info||!fd||strlen(name)>=WM_ICON_NAME_MAX){
		errno=EINVAL;
		return -1;
	}
	if(!size)size=WM_ICON_DEFAULT_SIZE;
	if(size>WM_ICON_MAX_SIZE){errno=E2BIG;return -1;}
	if(!(entry=wm_icon_load(name,size)))return -1;
	if(entry->fd<0&&(entry->fd=wm_icon_store(entry->descriptor.data,(size_t)entry->info.bytes))<0)
		return -1;
	*info=entry->info;
	*fd=entry->fd;
	return 0;
}

const lv_image_dsc_t*wm_icon_pool_descriptor(const char*name,uint32_t size){
	wm_icon_entry*entry;
	if(!name||!name[0]||strlen(name)>=WM_ICON_NAME_MAX)return NULL;
	if(!size)size=WM_ICON_DEFAULT_SIZE;
	if(size>WM_ICON_MAX_SIZE)return NULL;
	if(!(entry=wm_icon_load(name,size)))return NULL;
	entry->drawn=true;
	return &entry->descriptor;
}
