/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"windows.h"
#include<aux-log.h>
#include<errno.h>
#include<limits.h>
#include<poll.h>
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

/* A number alone may be another program's by now, so that one not held counts as over. */
static bool session_window_ended(const desktop_session_window*window){
	struct pollfd program={.fd=window->pidfd,.events=POLLIN};
	return window->pidfd<0||poll(&program,1,0)!=0;
}

static int session_window_hold(const desktop_session_window*window){
	const int pidfd=pidfd_open(window->owner,0);
	if(pidfd<0&&errno!=ESRCH)aux_log(AUX_LOG_WARN,"desktop-session",
		"window %u of pid %d is not remembered: %s",window->id,(int)window->owner,strerror(errno));
	return pidfd;
}

bool desktop_session_windows_owned(const desktop_session_window*window,pid_t owner){
	return window->owner==owner&&!session_window_ended(window);
}

void desktop_session_windows_remove(desktop_session_windows*windows,size_t index){
	if(index>=windows->count)return;
	if(windows->items[index].pidfd>=0)(void)close(windows->items[index].pidfd);
	windows->items[index]=windows->items[--windows->count];
}

void desktop_session_windows_clear(desktop_session_windows*windows){
	while(windows->count)desktop_session_windows_remove(windows,windows->count-1U);
	windows->output_count=0;
}

const desktop_session_windows_output*desktop_session_windows_output_of(
	const desktop_session_windows*windows,uint32_t display
){
	for(size_t index=0;index<windows->output_count;index++)
		if(windows->outputs[index].display==display)return &windows->outputs[index];
	return NULL;
}

void desktop_session_windows_unknown(desktop_session_windows*windows,uint32_t display){
	for(size_t index=windows->output_count;index;index--)
		if(windows->outputs[index-1U].display==display)
			windows->outputs[index-1U]=windows->outputs[--windows->output_count];
}

/*
 * now is window as its manager tells of it, or open where window went away from
 * another display: it knows where it was at first.
 */
static void session_window_from(desktop_session_window*now,const desktop_session_window*window){
	now->home=window->home;
	if(!window->away){
		now->seat=window->seat;
		now->released=window->released;
		now->leaving=window->leaving;
		now->refocus=window->refocus;
	}else{
		if(!now->home.placement[0]){
			now->home.display=window->display;
			now->home.rect=window->rect;
			now->home.focused=window->focused;
			strcpy(now->home.placement,window->placement);
		}
		/* A lock screen has the focus of its own, and gives it back as it sees fit. */
		if(!window->locked&&!now->locked)now->refocus=now->display==window->display?
			window->focused:now->display==now->home.display&&now->home.focused;
	}
	if(now->home.display==now->display)now->home.placement[0]=0;
}

int desktop_session_windows_became(
	desktop_session_windows*windows,uint64_t birth,uint64_t now,pid_t owner
){
	desktop_session_window*window=desktop_session_windows_find(windows,birth),*known;
	if(!window){errno=ENOENT;return -1;}
	if(!desktop_session_windows_owned(window,owner)){errno=EACCES;return -1;}
	if(!window->away||!now||now==birth){errno=EINVAL;return -1;}
	if(!(known=desktop_session_windows_find(windows,now))){
		/* It is not told of before it shows, which a lock can keep it from, and may go again until then. */
		window->birth=now;
		window->away_since=0;
		return 0;
	}
	if(!desktop_session_windows_owned(known,owner)){errno=EACCES;return -1;}
	session_window_from(known,window);
	desktop_session_windows_remove(windows,(size_t)(window-windows->items));
	return 0;
}

int desktop_session_windows_forget(
	desktop_session_windows*windows,uint64_t birth,pid_t owner
){
	desktop_session_window*window=desktop_session_windows_find(windows,birth);
	if(!window)return 0;
	if(!desktop_session_windows_owned(window,owner)){errno=EACCES;return -1;}
	if(window->away||window->missing)
		desktop_session_windows_remove(windows,(size_t)(window-windows->items));
	return 0;
}

static bool session_window_number(ipcbus_view map,const char*key,int64_t least,int64_t most,int64_t*number){
	return ipcbus_view_int(ipcbus_view_get(map,key),number)&&*number>=least&&*number<=most;
}

static bool session_window_read(
	ipcbus_view entry,const desktop_session_windows_output*output,desktop_session_window*window
){
	int64_t birth,id,owner,desktop,x,y,width,height;
	ipcbus_view rect=ipcbus_view_get(entry,"rect");
	const char*placement=ipcbus_view_string(ipcbus_view_get(entry,"placement"),NULL);
	*window=(desktop_session_window){
		.display=output->display,.transport=output->transport,.attachment=output->attachment,
		.locked=output->locked,.kiosk=output->kiosk,.pidfd=-1,
	};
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
	(void)ipcbus_view_bool(ipcbus_view_get(entry,"focused"),&window->focused);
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
	desktop_session_windows*windows,const desktop_session_windows_output*from,ipcbus_view value
){
	ipcbus_view list=ipcbus_view_get(value,"windows");
	desktop_session_windows_output output=*from;
	desktop_session_window told,*known;
	size_t count;
	bool truncated=false,lost=false;
	int missing=0;
	if(ipcbus_view_type(list)!=IPCBUS_TYPE_ARRAY||
		!ipcbus_view_bool(ipcbus_view_get(value,"locked"),&output.locked)||
		!ipcbus_view_bool(ipcbus_view_get(value,"lockShown"),&output.lock_shown)||
		!ipcbus_view_bool(ipcbus_view_get(value,"kiosk"),&output.kiosk)){
		errno=EPROTO;
		return -1;
	}
	count=ipcbus_view_count(list);
	/* All of it is believed, or none. */
	for(size_t index=0;index<count;index++)
		if(!session_window_read(ipcbus_view_at(list,index),&output,&told)){errno=EPROTO;return -1;}
	(void)ipcbus_view_bool(ipcbus_view_get(value,"truncated"),&truncated);
	desktop_session_windows_unknown(windows,output.display);
	if(windows->output_count<DESKTOP_MULTIMON_MAX_DISPLAYS)
		windows->outputs[windows->output_count++]=output;
	for(size_t index=0;index<windows->count;index++){
		desktop_session_window*window=&windows->items[index];
		if(window->display!=output.display||window->away)continue;
		/* One missing may have been closed before the lock came or went: it stays as it was. */
		if(!truncated)window->missing=true;
		else if(!window->missing)window->locked=output.locked,window->kiosk=output.kiosk;
	}
	for(size_t index=0;index<count;index++){
		(void)session_window_read(ipcbus_view_at(list,index),&output,&told);
		if((known=desktop_session_windows_find(windows,told.birth))&&!known->away)known->missing=false;
	}
	for(size_t index=0;index<windows->count;index++)
		if(windows->items[index].display==output.display&&windows->items[index].missing&&
			windows->items[index].focused)lost=true;
	for(size_t index=0;index<count;index++){
		(void)session_window_read(ipcbus_view_at(list,index),&output,&told);
		told.heir=told.focused&&lost;
		if((known=desktop_session_windows_find(windows,told.birth))){
			/* None has it behind a lock, where the one that had it before gets it back. */
			if(output.locked&&!known->away)told.focused=known->focused,told.heir=known->heir;
			if(known->owner==told.owner)told.pidfd=known->pidfd;
			else if((told.pidfd=session_window_hold(&told))>=0)(void)close(known->pidfd);
			else{
				desktop_session_windows_remove(windows,(size_t)(known-windows->items));
				continue;
			}
			session_window_from(&told,known);
			*known=told;
		}else if(windows->count<DESKTOP_SESSION_WINDOWS_MAX){
			/* From now on: the number may be another program's before the window is asked for. */
			if((told.pidfd=session_window_hold(&told))<0)continue;
			windows->items[windows->count++]=told;
		}else aux_log(AUX_LOG_WARN,"desktop-session","window %u of pid %d is not remembered: %u are",
			told.id,(int)told.owner,DESKTOP_SESSION_WINDOWS_MAX);
	}
	for(size_t index=0;index<windows->count;index++)
		if(windows->items[index].display==output.display&&windows->items[index].missing)missing=1;
	return missing;
}

/* Whether it is remembered: a program that has ended has no use for it. */
static bool session_window_set_away(desktop_session_window*window){
	window->missing=false;
	if(window->away)return true;
	if(session_window_ended(window))return false;
	if(window->heir)window->focused=window->heir=false;
	return window->away=true;
}

void desktop_session_windows_settle(
	desktop_session_windows*windows,uint32_t display,bool attached
){
	for(size_t index=windows->count;index;index--){
		desktop_session_window*window=&windows->items[index-1U];
		if(window->display!=display||!window->missing)continue;
		if((attached&&!window->released)||!session_window_set_away(window))
			desktop_session_windows_remove(windows,index-1U);
		else if(attached)window->returning=true;
	}
	/* What had the focus before was closed, so that the next has it by right. */
	for(size_t index=0;index<windows->count&&attached;index++)
		if(windows->items[index].display==display)windows->items[index].heir=false;
}

void desktop_session_windows_lost(desktop_session_windows*windows,uint32_t display){
	desktop_session_windows_unknown(windows,display);
	for(size_t index=windows->count;index;index--){
		if(windows->items[index-1U].display!=display)continue;
		windows->items[index-1U].returning=false;
		if(!session_window_set_away(&windows->items[index-1U]))
			desktop_session_windows_remove(windows,index-1U);
	}
}
