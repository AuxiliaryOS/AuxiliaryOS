/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"home.h"
#include<aux-log.h>
#include<errno.h>
#include<stdio.h>
#include<string.h>

static void rehome_end(
	desktop_session_rehomes*rehomes,size_t index,int error,const desktop_session_rehome_place*place
){
	void*call=rehomes->items[index].call;
	rehomes->items[index]=rehomes->items[--rehomes->count];
	rehomes->ops->answer(rehomes->opaque,call,error,place);
}

int desktop_session_rehome_ask(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	uint64_t birth,pid_t owner,const char*name,void*call
){
	const desktop_session_window*window=desktop_session_windows_find(windows,birth);
	if(!birth||!window)return ENOENT;
	if(!desktop_session_windows_owned(window,owner))return EACCES;
	if(window->kiosk)return ENOENT;
	desktop_session_home_drop(rehomes,birth,ECANCELED);
	for(size_t index=rehomes->count;index;index--)
		if(rehomes->items[index-1U].birth==birth)rehome_end(rehomes,index-1U,ECANCELED,NULL);
	if(rehomes->count>=DESKTOP_SESSION_WINDOWS_MAX)return ENOSPC;
	rehomes->items[rehomes->count]=(desktop_session_rehome){.birth=birth,.call=call};
	snprintf(rehomes->items[rehomes->count].name,DESKTOP_SESSION_REHOME_NAME_MAX,"%s",name);
	rehomes->count++;
	return 0;
}

void desktop_session_rehome_cancel(desktop_session_rehomes*rehomes,const void*call){
	for(size_t index=0;index<rehomes->count;index++)
		if(rehomes->items[index].call==call){
			rehome_end(rehomes,index,ECANCELED,NULL);
			return;
		}
	for(size_t index=0;index<rehomes->home_count;index++)
		if(rehomes->homes[index].call==call){
			desktop_session_home_drop(rehomes,rehomes->homes[index].birth,ECANCELED);
			return;
		}
}

void desktop_session_rehome_clear(desktop_session_rehomes*rehomes){
	while(rehomes->count)rehome_end(rehomes,rehomes->count-1U,ECANCELED,NULL);
	while(rehomes->home_count)
		desktop_session_home_drop(rehomes,rehomes->homes[rehomes->home_count-1U].birth,ECANCELED);
}

void desktop_session_rehome_moved(desktop_session_rehomes*rehomes,uint64_t ticket,int error){
	for(size_t index=0;index<rehomes->count&&ticket;index++)
		if(rehomes->items[index].ticket==ticket){
			rehomes->items[index].done=true;
			rehomes->items[index].error=error;
			return;
		}
}

static uint64_t rehome_earlier(uint64_t wake,uint64_t when){
	return when<wake?when:wake;
}

static bool rehome_asked(const desktop_session_rehomes*rehomes,uint64_t birth){
	for(size_t index=0;index<rehomes->count;index++)
		if(rehomes->items[index].birth==birth)return true;
	return false;
}

bool desktop_session_rehome_admits(
	const desktop_session_rehomes*rehomes,const desktop_session_windows*windows,
	const desktop_session_display*display
){
	const desktop_session_windows_output*output=desktop_session_windows_output_of(windows,display->id);
	return display->present&&!display->relayout&&output&&!output->kiosk&&
		rehomes->ops->ready(rehomes->opaque,display);
}

/* Whether display is the one window was on, listed as it was then: that it is gone has yet to be heard. */
static bool rehome_stale(const desktop_session_window*window,const desktop_session_display*display){
	return display->id==window->display&&!window->returning&&window->attachment&&
		display->attachment==window->attachment;
}

/*
 * The display a window goes to, NULL for none now: home if its program was told
 * to go there, where that was moved to already with another window, its own if
 * that is back, the built-in one, or the one of the lowest number. scope is the
 * output its program belongs to.
 */
static const desktop_session_display*rehome_choose(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	const desktop_session_options*options,const desktop_session_window*window,
	unsigned scope,uint64_t now,uint64_t*wake
){
	const desktop_session_display*best=NULL;
	uint64_t others=window->away_since+DESKTOP_SESSION_REHOME_RETURN_MS;
	int home=desktop_session_home_way(rehomes,windows,options,window,scope,now,wake,&best);
	if(home>=0)return home?best:NULL;
	best=NULL;
	for(size_t index=0;index<options->display_count;index++){
		const desktop_session_display*display=&options->displays[index];
		if(!display->present||display->transport_index!=scope||scope==window->transport)continue;
		return desktop_session_rehome_admits(rehomes,windows,display)?display:NULL;
	}
	for(size_t index=0;index<options->display_count;index++){
		const desktop_session_display*display=&options->displays[index];
		if(!display->present||display->id!=window->display||rehome_stale(window,display))continue;
		if(desktop_session_rehome_admits(rehomes,windows,display))return display;
		/* Its manager has yet to start. */
		others+=DESKTOP_SESSION_WM_WAIT_MS;
	}
	if(now<others){
		*wake=rehome_earlier(*wake,others);
		return NULL;
	}
	for(size_t index=0;index<options->display_count;index++){
		const desktop_session_display*display=&options->displays[index];
		if(!desktop_session_rehome_admits(rehomes,windows,display)||rehome_stale(window,display))continue;
		if(!best||(display->internal&&!best->internal)||
			(display->internal==best->internal&&display->transport_index<best->transport_index))
			best=display;
	}
	return best;
}

static uint32_t rehome_scale(uint32_t size,uint32_t from,uint32_t to,uint32_t most){
	uint64_t scaled=from&&to?((uint64_t)size*to+from/2U)/from:size;
	if(!scaled)scaled=1;
	return most&&scaled>most?most:(uint32_t)scaled;
}

/* As far between the edges as it was, all of it on the output. */
static int64_t rehome_offset(
	int64_t at,uint32_t size,int64_t from,uint32_t from_size,int64_t to,uint32_t to_size,uint32_t scaled
){
	int64_t before=(int64_t)from_size-size,after=(int64_t)to_size-scaled,offset=at-from;
	if(before<=0||after<=0||offset<=0)return to;
	return to+(offset>=before?after:offset*after/before);
}

/* The same size to the eye, as far as the output has room for it. */
static desktop_multimon_rect rehome_rect(
	const desktop_session_options*options,const desktop_session_window*window,
	const desktop_session_display*target
){
	const desktop_multimon_rect*to=&target->workarea,*from=to;
	desktop_multimon_rect rect=window->rect;
	uint32_t dpi=target->logical_dpi;
	if(target->id==window->display)return rect;
	for(size_t index=0;index<options->display_count;index++)
		if(options->displays[index].id==window->display){
			from=&options->displays[index].workarea;
			dpi=options->displays[index].logical_dpi;
		}
	rect.width=rehome_scale(window->rect.width,dpi,target->logical_dpi,to->width);
	rect.height=rehome_scale(window->rect.height,dpi,target->logical_dpi,to->height);
	rect.x=rehome_offset(window->rect.x,window->rect.width,from->x,from->width,to->x,to->width,rect.width);
	rect.y=rehome_offset(window->rect.y,window->rect.height,from->y,from->height,to->y,to->height,rect.height);
	return rect;
}

/*
 * What was behind a lock screen is shown behind one only, and an output that is
 * locked takes no window before its lock screen covers it. Whether window may go
 * to target now; if not, that one is asked to lock.
 */
static bool rehome_covered(
	desktop_session_rehomes*rehomes,desktop_session_rehome*rehome,
	const desktop_session_windows*windows,const desktop_session_window*window,
	const desktop_session_display*target,uint64_t now,uint64_t*wake
){
	const desktop_session_windows_output*output=desktop_session_windows_output_of(windows,target->id);
	if(output&&(output->lock_shown||(!output->locked&&!window->locked)))return true;
	if(!rehome->lock_asked||rehome->lock_display!=target->id){
		rehome->lock_asked=true;
		rehome->lock_display=target->id;
		rehome->lock_until=now+DESKTOP_SESSION_REHOME_LOCK_MS;
		if(rehomes->ops->lock(rehomes->opaque,target)<0)
			aux_log(AUX_LOG_WARN,"desktop-session","lock output %u: %s",
				target->transport_index,strerror(errno));
	}
	if(now<rehome->lock_until){
		*wake=rehome_earlier(*wake,rehome->lock_until);
		return false;
	}
	/* It is asked again with the next thing that happens. */
	rehome->lock_asked=false;
	if(!rehome->told){
		rehome->told=true;
		aux_log(AUX_LOG_WARN,"desktop-session","%s waits: output %u shows no lock screen",
			rehome->name,target->transport_index);
		rehomes->ops->notify(rehomes->opaque,rehome->name,target->transport_index,
			DESKTOP_SESSION_REHOME_WAITS);
	}
	return false;
}

static bool rehome_error_passes(int error){
	switch(error){
	/* Too many processes to stop now, or one of them moved meanwhile. */
	case EAGAIN:case ESTALE:
	/* No manager there yet, or no answer: one that was moved after all is found there. */
	case ENODEV:case ETIMEDOUT:case ECANCELED:case EPIPE:return true;
	default:return false;
	}
}

/* Whether the move is tried again. If not, the call has been answered. */
static bool rehome_failed(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,size_t index,
	unsigned transport,int error,uint64_t now,uint64_t*wake
){
	desktop_session_rehome*rehome=&rehomes->items[index];
	desktop_session_window*window=desktop_session_windows_find(windows,rehome->birth);
	if(rehome_error_passes(error)&&rehome->retries<DESKTOP_SESSION_REHOME_RETRIES){
		rehome->retry_at=now+((uint64_t)DESKTOP_SESSION_REHOME_RETRY_MS<<rehome->retries++);
		*wake=rehome_earlier(*wake,rehome->retry_at);
		return true;
	}
	/* One that has ended needs no telling. */
	if(error!=ESRCH){
		aux_log(AUX_LOG_ERR,"desktop-session","%s was not moved to another output: %s",
			rehome->name,strerror(error));
		rehomes->ops->notify(rehomes->opaque,rehome->name,transport,DESKTOP_SESSION_REHOME_CLOSED);
	}
	if(window)desktop_session_windows_remove(windows,(size_t)(window-windows->items));
	rehome_end(rehomes,index,ENOENT,NULL);
	return false;
}

bool desktop_session_rehome_floats(
	const desktop_session_options*options,const desktop_session_display*display
){
	const char*mode=display->mode?:options->mode;
	return !mode[0]||!strcmp(mode,"auto")||!strcmp(mode,"desktop");
}

/*
 * A window that went home, or was to, counts as on the display it is opened on
 * from here, should that go before the new one is told of.
 */
static void rehome_returned(desktop_session_window*window,const desktop_session_display*target){
	if(!window->returning)return;
	window->returning=false;
	if(window->home.placement[0]&&window->home.display==target->id){
		window->rect=window->home.rect;
		window->focused=window->home.focused;
		strcpy(window->placement,window->home.placement);
		window->home.placement[0]=0;
		window->display=target->id;
		window->transport=target->transport_index;
	}
	/* It is there as it was, and that does not tell of a loss. */
	if(window->display==target->id)window->attachment=0;
}

static void rehome_try(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	const desktop_session_options*options,size_t index,uint64_t now,uint64_t*wake
){
	desktop_session_rehome*rehome=&rehomes->items[index];
	desktop_session_window*window=desktop_session_windows_find(windows,rehome->birth);
	const desktop_session_windows_output*output;
	const desktop_session_display*target;
	desktop_session_rehome_place place;
	unsigned scope;
	uint64_t app;
	/* Closed after all, forgotten, or its program has ended. */
	if(!window||window->kiosk){rehome_end(rehomes,index,ENOENT,NULL);return;}
	if(rehome->ticket&&!rehome->done)return;
	if(rehome->ticket){
		int error=rehome->error;
		rehome->ticket=0,rehome->done=false;
		if(error){
			(void)rehome_failed(rehomes,windows,index,DESKTOP_SESSION_REHOME_ANYWHERE,error,now,wake);
			return;
		}
	}
	if(!window->away)return;
	if(now<rehome->retry_at){
		*wake=rehome_earlier(*wake,rehome->retry_at);
		return;
	}
	if(rehomes->ops->where(rehomes->opaque,window,&scope,&app)<0){
		(void)rehome_failed(rehomes,windows,index,DESKTOP_SESSION_REHOME_ANYWHERE,errno,now,wake);
		return;
	}
	if(!(target=rehome_choose(rehomes,windows,options,window,scope,now,wake))||
		!rehome_covered(rehomes,rehome,windows,window,target,now,wake))return;
	if(target->transport_index!=scope){
		if(rehome->moves++>=DESKTOP_SESSION_REHOME_MOVES)errno=EIO;
		else{
			/* None is 0, however long the session runs. */
			if(!++rehomes->tickets)rehomes->tickets++;
			rehome->ticket=rehomes->tickets;
			if(!rehomes->ops->move(rehomes->opaque,window,scope,target->transport_index,rehome->ticket))
				return;
			rehome->ticket=0;
		}
		(void)rehome_failed(rehomes,windows,index,target->transport_index,errno,now,wake);
		return;
	}
	rehome_returned(window,target);
	place=(desktop_session_rehome_place){
		.transport=target->transport_index,
		.rect=rehome_rect(options,window,target),
		.placement=desktop_session_rehome_floats(options,target)?window->placement:"normal",
	};
	/* Should that output go before its manager tells of the window, it was behind this lock too. */
	if((output=desktop_session_windows_output_of(windows,target->id))&&output->locked)window->locked=true;
	rehome_end(rehomes,index,0,&place);
}

uint64_t desktop_session_rehome_step(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	const desktop_session_options*options,uint64_t now
){
	uint64_t wake=UINT64_MAX;
	for(size_t index=windows->count;index;index--){
		desktop_session_window*window=&windows->items[index-1U];
		if(window->away&&!window->away_since)window->away_since=now?now:1U;
		if(!window->away||!window->returning||rehome_asked(rehomes,window->birth))continue;
		/* It was closed for good, only just when its program was told to go home. */
		if(now>=window->away_since+DESKTOP_SESSION_HOME_LEAVE_MS)
			desktop_session_windows_remove(windows,index-1U);
		else wake=rehome_earlier(wake,window->away_since+DESKTOP_SESSION_HOME_LEAVE_MS);
	}
	wake=rehome_earlier(wake,desktop_session_home_step(rehomes,windows,options,now));
	/* The last takes the place of one that is over, and has been seen to. */
	for(size_t index=rehomes->count;index;index--)
		rehome_try(rehomes,windows,options,index-1U,now,&wake);
	return wake;
}
