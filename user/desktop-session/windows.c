/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"windows.h"
#include<aux-log.h>
#include<errno.h>
#include<limits.h>
#include<stdio.h>
#include<string.h>
#include<sys/pidfd.h>
#include<unistd.h>

desktop_session_window*desktop_session_windows_find(
	desktop_session_windows*windows,uint64_t birth
){
	for(size_t index=0;index<windows->count;index++)
		if(windows->items[index].birth==birth)return &windows->items[index];
	return NULL;
}

void desktop_session_windows_remove(desktop_session_windows*windows,size_t index){
	if(index>=windows->count)return;
	if(windows->items[index].pidfd>=0)(void)close(windows->items[index].pidfd);
	windows->items[index]=windows->items[--windows->count];
}

void desktop_session_windows_clear(desktop_session_windows*windows){
	while(windows->count)desktop_session_windows_remove(windows,windows->count-1U);
}

static bool session_window_number(ipcbus_view map,const char*key,int64_t least,int64_t most,int64_t*number){
	return ipcbus_view_int(ipcbus_view_get(map,key),number)&&*number>=least&&*number<=most;
}

static bool session_window_read(ipcbus_view entry,uint32_t display,desktop_session_window*window){
	int64_t birth,id,owner,desktop,x,y,width,height;
	ipcbus_view rect=ipcbus_view_get(entry,"rect");
	const char*placement=ipcbus_view_string(ipcbus_view_get(entry,"placement"),NULL);
	*window=(desktop_session_window){.display=display,.pidfd=-1};
	if(!session_window_number(entry,"birth",1,INT64_MAX,&birth)||
		!session_window_number(entry,"id",1,UINT32_MAX,&id)||
		!session_window_number(entry,"tgid",1,INT32_MAX,&owner)||
		!session_window_number(entry,"desktop",0,UINT32_MAX,&desktop)||
		!session_window_number(rect,"x",INT32_MIN,INT32_MAX,&x)||
		!session_window_number(rect,"y",INT32_MIN,INT32_MAX,&y)||
		!session_window_number(rect,"width",1,UINT32_MAX,&width)||
		!session_window_number(rect,"height",1,UINT32_MAX,&height)||
		!placement||strlen(placement)>=sizeof(window->placement)||
		!ipcbus_view_bool(ipcbus_view_get(entry,"minimized"),&window->minimized))return false;
	window->birth=(uint64_t)birth;
	window->id=(uint32_t)id;
	window->owner=(pid_t)owner;
	window->desktop=(uint32_t)desktop;
	window->rect=(desktop_multimon_rect){
		.x=x,.y=y,.width=(uint32_t)width,.height=(uint32_t)height,
	};
	strcpy(window->placement,placement);
	return true;
}

int desktop_session_windows_told(
	desktop_session_windows*windows,uint32_t display,ipcbus_view value
){
	ipcbus_view list=ipcbus_view_get(value,"windows");
	desktop_session_window told,*known;
	size_t count;
	bool truncated=false;
	int missing=0;
	if(ipcbus_view_type(list)!=IPCBUS_TYPE_ARRAY){errno=EPROTO;return -1;}
	count=ipcbus_view_count(list);
	/* All of it is believed, or none. */
	for(size_t index=0;index<count;index++)
		if(!session_window_read(ipcbus_view_at(list,index),display,&told)){errno=EPROTO;return -1;}
	(void)ipcbus_view_bool(ipcbus_view_get(value,"truncated"),&truncated);
	for(size_t index=0;index<windows->count&&!truncated;index++)
		if(windows->items[index].display==display&&!windows->items[index].away)
			windows->items[index].missing=true;
	for(size_t index=0;index<count;index++){
		(void)session_window_read(ipcbus_view_at(list,index),display,&told);
		if((known=desktop_session_windows_find(windows,told.birth))){
			if(known->pidfd>=0)(void)close(known->pidfd);
			*known=told;
		}else if(windows->count<DESKTOP_SESSION_WINDOWS_MAX)windows->items[windows->count++]=told;
		else aux_log(AUX_LOG_WARN,"desktop-session","window %u of pid %d is not remembered: %u are",
			told.id,(int)told.owner,DESKTOP_SESSION_WINDOWS_MAX);
	}
	for(size_t index=0;index<windows->count;index++)
		if(windows->items[index].display==display&&windows->items[index].missing)missing=1;
	return missing;
}

/* Whether it is remembered: a program that has ended has no use for it. */
static bool session_window_set_away(desktop_session_window*window){
	window->missing=false;
	if(window->away)return true;
	if((window->pidfd=pidfd_open(window->owner,0))<0){
		if(errno!=ESRCH)aux_log(AUX_LOG_WARN,"desktop-session","window %u of pid %d: %s",
			window->id,(int)window->owner,strerror(errno));
		return false;
	}
	return window->away=true;
}

void desktop_session_windows_settle(
	desktop_session_windows*windows,uint32_t display,bool attached
){
	for(size_t index=windows->count;index;index--){
		desktop_session_window*window=&windows->items[index-1U];
		if(window->display!=display||!window->missing)continue;
		if(attached||!session_window_set_away(window))desktop_session_windows_remove(windows,index-1U);
	}
}

void desktop_session_windows_lost(desktop_session_windows*windows,uint32_t display){
	for(size_t index=windows->count;index;index--)
		if(windows->items[index-1U].display==display&&!session_window_set_away(&windows->items[index-1U]))
			desktop_session_windows_remove(windows,index-1U);
}
