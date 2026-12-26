/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"home.h"
#include<aux-log.h>
#include<errno.h>
#include<string.h>

static void home_end(desktop_session_rehomes*rehomes,size_t index,int error){
	void*call=rehomes->homes[index].call;
	rehomes->homes[index]=rehomes->homes[--rehomes->home_count];
	rehomes->ops->answer(rehomes->opaque,call,error,NULL);
}

void desktop_session_home_drop(desktop_session_rehomes*rehomes,uint64_t birth,int error){
	for(size_t index=rehomes->home_count;index;index--)
		if(rehomes->homes[index-1U].birth==birth)home_end(rehomes,index-1U,error);
}

int desktop_session_home_ask(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	uint64_t birth,pid_t owner,void*call
){
	const desktop_session_window*window=desktop_session_windows_find(windows,birth);
	if(!birth||!window)return ENOENT;
	if(!desktop_session_windows_owned(window,owner))return EACCES;
	/* One not told of since it was opened may still turn out to have come from elsewhere. */
	if(window->kiosk||(!window->away&&!window->home.placement[0]))return ENOENT;
	desktop_session_home_drop(rehomes,birth,ECANCELED);
	if(rehomes->home_count>=DESKTOP_SESSION_WINDOWS_MAX)return ENOSPC;
	rehomes->homes[rehomes->home_count++]=(desktop_session_home){.birth=birth,.call=call};
	return 0;
}

static uint64_t home_earlier(uint64_t wake,uint64_t when){
	return when<wake?when:wake;
}

static const desktop_session_display*home_display(const desktop_session_options*options,uint32_t id){
	for(size_t index=0;index<options->display_count;index++)
		if(options->displays[index].id==id)return &options->displays[index];
	return NULL;
}

static bool home_same_rect(const desktop_multimon_rect*rect,const desktop_multimon_rect*other){
	return rect->x==other->x&&rect->y==other->y&&
		rect->width==other->width&&rect->height==other->height;
}

/* Whether window and other can only move together, as windows of one program: 1, 0, or -1 for unknown. */
static int home_together(
	const desktop_session_rehomes*rehomes,const desktop_session_window*window,
	const desktop_session_window*other
){
	const desktop_session_window*both[2]={window,other};
	unsigned transport[2];
	uint64_t app[2];
	if(window->owner==other->owner)return 1;
	for(size_t index=0;index<2U;index++)
		if(rehomes->ops->where(rehomes->opaque,both[index],&transport[index],&app[index])<0)
			/* It has ended, or is no application. */
			return errno==ESRCH||errno==ENOTSUP?0:-1;
	return transport[0]==transport[1]&&app[0]==app[1];
}

/*
 * The program of window goes nowhere any more: where its windows are is their
 * place now. They stay released: the program may close them only now, for having
 * been told to go, and is then to open them again where they are.
 */
static void home_stay(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,const desktop_session_window*window
){
	const uint64_t birth=window->birth;
	for(size_t index=0;index<windows->count;index++){
		desktop_session_window*other=&windows->items[index];
		if(other->birth!=birth&&home_together(rehomes,window,other)<=0)continue;
		other->home.placement[0]=0;
		other->leaving=0;
		desktop_session_home_drop(rehomes,other->birth,ENOENT);
	}
}

/*
 * Finds out whether the user has put window somewhere else. Where a display
 * changed its size its manager moves the windows, before or after that is known
 * here, so that a window counts as moved only when it stays so.
 */
static uint64_t home_look(
	desktop_session_rehomes*rehomes,const desktop_session_options*options,
	desktop_session_window*window,uint64_t now
){
	const desktop_session_display*display=home_display(options,window->display);
	bool floats,same;
	if(!display||!display->present)return UINT64_MAX;
	floats=desktop_session_rehome_floats(options,display);
	if(!window->seat.since||display->relayout||floats!=window->seat.floats||
		!home_same_rect(&display->workarea,&window->seat.workarea)){
		window->seat.since=now?now:1U;
		window->seat.workarea=display->workarea;
		window->seat.floats=floats;
		window->seat.known=false;
		window->seat.changed=0;
	}
	if(!window->seat.known){
		if(now<window->seat.since+DESKTOP_SESSION_HOME_SETTLE_MS)
			return window->seat.since+DESKTOP_SESSION_HOME_SETTLE_MS;
		window->seat.known=true;
		window->seat.rect=window->rect;
		window->seat.desktop=window->desktop;
		strcpy(window->seat.placement,window->placement);
	}
	same=window->desktop==window->seat.desktop&&(!floats||
		(home_same_rect(&window->rect,&window->seat.rect)&&
			!strcmp(window->placement,window->seat.placement)));
	if(same){
		window->seat.changed=0;
		return UINT64_MAX;
	}
	if(!window->seat.changed)window->seat.changed=now?now:1U;
	if(now<window->seat.changed+DESKTOP_SESSION_HOME_SETTLE_MS)
		return window->seat.changed+DESKTOP_SESSION_HOME_SETTLE_MS;
	window->home.placement[0]=0;
	desktop_session_home_drop(rehomes,window->birth,ENOENT);
	return UINT64_MAX;
}

static bool home_asked(const desktop_session_rehomes*rehomes,uint64_t birth){
	for(size_t index=0;index<rehomes->home_count;index++)
		if(rehomes->homes[index].birth==birth)return true;
	return false;
}

/* Whether all of the program of window go: 1, 0 if that is to be seen, or -1 if one stays. */
static int home_agreed(
	const desktop_session_rehomes*rehomes,const desktop_session_windows*windows,
	const desktop_session_window*window
){
	bool wait=false,stay=false;
	for(size_t index=0;index<windows->count;index++){
		const desktop_session_window*other=&windows->items[index];
		int together=home_together(rehomes,window,other);
		if(!together)continue;
		/* One that is being opened may be listed already, and not known to be that one. */
		if(together<0||other->away||other->missing)return 0;
		if(!other->home.placement[0]||other->home.display!=window->home.display)stay=true;
		else if(!other->seat.known||other->seat.changed||!home_asked(rehomes,other->birth))wait=true;
	}
	return stay?-1:!wait;
}

static void home_leave(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	const desktop_session_window*window,uint64_t now
){
	for(size_t index=0;index<windows->count;index++){
		desktop_session_window*other=&windows->items[index];
		if(home_together(rehomes,window,other)<=0)continue;
		other->released=true;
		other->leaving=now+DESKTOP_SESSION_HOME_LEAVE_MS;
		desktop_session_home_drop(rehomes,other->birth,0);
	}
}

/* Whether the call at index is over, and with it maybe others. */
static bool home_try(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	const desktop_session_options*options,size_t index,uint64_t now
){
	const desktop_session_window*window=desktop_session_windows_find(windows,rehomes->homes[index].birth);
	const desktop_session_windows_output*from,*to;
	const desktop_session_display*target;
	int agreed;
	if(!window||window->leaving||(!window->away&&!window->home.placement[0])){
		home_end(rehomes,index,window&&window->leaving?0:ENOENT);
		return true;
	}
	if(window->away||!(target=home_display(options,window->home.display))||
		!desktop_session_rehome_admits(rehomes,windows,target))return false;
	from=desktop_session_windows_output_of(windows,window->display);
	to=desktop_session_windows_output_of(windows,target->id);
	/* Nothing moves where somebody would find it only after the lock. */
	if(!from||from->locked||from->kiosk||to->locked)return false;
	if(!(agreed=home_agreed(rehomes,windows,window)))return false;
	if(agreed<0)home_stay(rehomes,windows,window);
	else home_leave(rehomes,windows,window,now);
	return true;
}

static void home_refocus(
	desktop_session_rehomes*rehomes,const desktop_session_windows*windows,desktop_session_window*window
){
	const desktop_session_windows_output*output=desktop_session_windows_output_of(windows,window->display);
	window->refocus=false;
	if(output&&!output->locked&&!output->kiosk&&rehomes->ops->focus(rehomes->opaque,window)<0)
		aux_log(AUX_LOG_WARN,"desktop-session","focus window %u of output %u: %s",
			window->id,window->transport,strerror(errno));
}

uint64_t desktop_session_home_step(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	const desktop_session_options*options,uint64_t now
){
	uint64_t wake=UINT64_MAX;
	size_t index;
	for(index=0;index<windows->count;index++){
		desktop_session_window*window=&windows->items[index];
		if(window->away||window->missing)continue;
		if(window->refocus)home_refocus(rehomes,windows,window);
		if(window->leaving&&now>=window->leaving){
			aux_log(AUX_LOG_WARN,"desktop-session","window %u of pid %d was not closed to go home",
				window->id,(int)window->owner);
			home_stay(rehomes,windows,window);
		}else if(!window->leaving&&window->home.placement[0])
			wake=home_earlier(wake,home_look(rehomes,options,window,now));
	}
	for(index=rehomes->home_count;index;)
		if(home_try(rehomes,windows,options,index-1U,now))index=rehomes->home_count;
		else index--;
	for(index=0;index<windows->count;index++)
		if(!windows->items[index].away&&windows->items[index].leaving)
			wake=home_earlier(wake,windows->items[index].leaving);
	return wake;
}

int desktop_session_home_way(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	const desktop_session_options*options,const desktop_session_window*window,
	unsigned scope,uint64_t now,uint64_t*wake,const desktop_session_display**target
){
	bool wait=false;
	if(!window->returning||!window->home.placement[0])return -1;
	*target=home_display(options,window->home.display);
	if(!*target||!desktop_session_rehome_admits(rehomes,windows,*target)){
		home_stay(rehomes,windows,window);
		return -1;
	}
	/* The program went with another window. */
	if((*target)->transport_index==scope)return 1;
	for(size_t index=0;index<windows->count;index++){
		const desktop_session_window*other=&windows->items[index];
		int together;
		if(other->away||!(together=home_together(rehomes,window,other)))continue;
		/* Or it is closed, and that has yet to be told apart from a lost output. */
		if(together<0||(other->missing&&!other->leaving)){
			*wake=home_earlier(*wake,now+DESKTOP_SESSION_REHOME_RETRY_MS);
			wait=true;
		}else if(other->leaving){
			*wake=home_earlier(*wake,other->leaving);
			wait=true;
		}else{
			/* Opened since: it would be left on an output that is not its program's. */
			home_stay(rehomes,windows,window);
			return -1;
		}
	}
	return !wait;
}
