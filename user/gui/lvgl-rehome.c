/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include<gui/lvgl-rehome.h>
#include<gui/bus.h>
#include<gui/lvgl-app-host.h>
#include<gui/session.h>
#include<gui/shell-prefs.h>
#include<gui/window-client.h>
#include<gui/wm-client.h>
#include<errno.h>
#include<limits.h>
#include<stdio.h>
#include<string.h>
#include<time.h>

#define AUX_LV_REHOME_RETRY_MAX_MS 30000U
/* A session that does not even refuse is gone for good after so many tries, half a minute in all. */
#define AUX_LV_REHOME_UNANSWERED 5U
/* So often a window is refused where it went, in half a minute as well. What waits for an unlock is not. */
#define AUX_LV_REHOME_SHOW_FAILURES 6U

/* Where the session serves; a test has one of its own. */
extern const char*aux_lv_rehome_path;
const char*aux_lv_rehome_path=GUI_SESSION_PATH;
/* The first wait after a failure, which a test has no time for either. */
extern unsigned aux_lv_rehome_retry_ms;
unsigned aux_lv_rehome_retry_ms=1000U;

static uint64_t rehome_now_ms(void){
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC,&now);
	return (uint64_t)now.tv_sec*1000U+(uint64_t)now.tv_nsec/1000000U;
}

static void rehome_later(aux_lv_rehome*rehome){
	rehome->delay_ms=!rehome->delay_ms?aux_lv_rehome_retry_ms:
		rehome->delay_ms<AUX_LV_REHOME_RETRY_MAX_MS/2U?rehome->delay_ms*2U:AUX_LV_REHOME_RETRY_MAX_MS;
	rehome->retry_at_ms=rehome_now_ms()+rehome->delay_ms;
}

/* No answer came, of whatever kind: another session may give one. */
static void rehome_unanswered(aux_lv_rehome*rehome,int error){
	/* Nobody serves it, or not to this program: nothing to wait for. */
	if(error==ENOENT||error==EACCES||error==EPERM||++rehome->unanswered>AUX_LV_REHOME_UNANSWERED)
		rehome->refused=true;
	else rehome_later(rehome);
}

static bool rehome_number(ipcbus_view value,const char*key,int64_t least,int64_t most,int64_t*number){
	return ipcbus_view_int(ipcbus_view_get(value,key),number)&&*number>=least&&*number<=most;
}

static bool rehome_read(aux_lv_rehome*rehome,ipcbus_view value){
	const char*placement=ipcbus_view_string(ipcbus_view_get(value,"placement"),NULL);
	int64_t display,x,y,width,height;
	if(!rehome_number(value,"display",0,WINDOW_OUTPUT_INDEX_MAX,&display)||
		!rehome_number(value,"x",INT32_MIN,INT32_MAX,&x)||!rehome_number(value,"y",INT32_MIN,INT32_MAX,&y)||
		!rehome_number(value,"width",1,INT32_MAX,&width)||!rehome_number(value,"height",1,INT32_MAX,&height)||
		!placement||strlen(placement)>=sizeof(rehome->placement))return false;
	rehome->place=(struct aux_lv_window_place){
		.output=(unsigned)display,.x=x,.y=y,.width=(uint32_t)width,.height=(uint32_t)height,
	};
	strcpy(rehome->placement,placement);
	return true;
}

static void rehome_answered(int bus,int call,const ipcbus_message*message,void*userdata){
	aux_lv_rehome*rehome=userdata;
	const char*error=ipcbus_error_name(message->value,message->flags,NULL),*dot;
	(void)bus,(void)call;
	rehome->asking=false;
	gui_window_interrupt();
	if(error){
		dot=strrchr(error,'.');
		/* Canceled is a question that was asked again; all else that has a name is a no. */
		if(dot&&!strcmp(dot,".Canceled"))rehome_unanswered(rehome,ECANCELED);
		else rehome->refused=true;
	}else if(message->error)rehome_unanswered(rehome,message->error);
	else if(message->status<0)rehome_unanswered(rehome,-message->status);
	else if(!rehome_read(rehome,message->value))rehome_unanswered(rehome,EPROTO);
	else rehome->placed=true,rehome->unanswered=0;
}

static void rehome_args(ipcbus_writer*writer,uint64_t birth,uint64_t now){
	ipcbus_writer_init(writer,NULL,0);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"birth");ipcbus_write_int(writer,(int64_t)birth);
	if(now){
		ipcbus_write_key(writer,"now");ipcbus_write_int(writer,(int64_t)now);
	}
	ipcbus_write_map_end(writer);
}

static void rehome_tell(const char*method,uint64_t birth,uint64_t now){
	ipcbus_writer writer;
	int bus=gui_bus();
	if(bus<0)return;
	rehome_args(&writer,birth,now);
	if((writer.error||ipcbus_call_method_oneway_writer(bus,aux_lv_rehome_path,method,&writer)<0)&&errno!=ENOENT)
		fprintf(stderr,"gui: cannot tell the session of a moved window: %s: %s\n",method,strerror(errno));
	ipcbus_writer_fini(&writer);
}

static void rehome_ask(aux_lv_rehome*rehome){
	ipcbus_writer writer;
	int bus=gui_bus();
	rehome->retry_at_ms=0;
	if(bus<0){
		rehome_unanswered(rehome,errno==ENOENT?EIO:errno);
		return;
	}
	rehome_args(&writer,rehome->birth,0);
	/* It may take until somebody plugs a display in: there is no time limit. */
	rehome->asking=true;
	rehome->call=writer.error?-1:ipcbus_call_method_async_writer(
		bus,aux_lv_rehome_path,"Rehome",&writer,-1,rehome_answered,rehome
	);
	if(rehome->call<0){
		rehome->asking=false;
		rehome_unanswered(rehome,writer.error?:errno);
	}
	ipcbus_writer_fini(&writer);
}

static void rehome_home_answered(int bus,int call,const ipcbus_message*message,void*userdata){
	aux_lv_rehome*rehome=userdata;
	(void)bus,(void)call;
	rehome->home_asking=false;
	/* With any error it stays where it is: moved by the user, or not known to a session that is new. */
	if(message->error||message->status<0||ipcbus_error_name(message->value,message->flags,NULL))return;
	rehome->home_ready=true;
	gui_window_interrupt();
}

static void rehome_home_end(aux_lv_rehome*rehome){
	if(rehome->home_asking)(void)ipcbus_close(rehome->home_call);
	rehome->home_asking=rehome->home_ready=false;
}

/* That may be never: there is no time limit, and nothing goes on until then. */
static void rehome_home_ask(aux_lv_rehome*rehome,uint64_t birth){
	ipcbus_writer writer;
	int bus=gui_bus();
	rehome_home_end(rehome);
	if(bus<0)return;
	rehome_args(&writer,birth,0);
	rehome->home_asking=true;
	rehome->home_call=writer.error?-1:ipcbus_call_method_async_writer(
		bus,aux_lv_rehome_path,"Home",&writer,-1,rehome_home_answered,rehome
	);
	if(rehome->home_call<0)rehome->home_asking=false;
	ipcbus_writer_fini(&writer);
}

static void rehome_show_end(aux_lv_rehome*rehome){
	if(rehome->showing)(void)ipcbus_close(rehome->call);
	if(rehome->show_failed)rehome->retry_at_ms=0,rehome->delay_ms=0;
	rehome->showing=rehome->shown=rehome->show_failed=rehome->unmanaged=false;
	rehome->show_failures=0;
}

int aux_lv_rehome_step(aux_lv_rehome*rehome,aux_lv_window*window,uint32_t configured){
	gui_window_caps caps;
	uint32_t old;
	if(!rehome||!window||!aux_lv_window_lost(window)){errno=EINVAL;return -1;}
	/* This output went before it was shown there. */
	rehome_show_end(rehome);
	rehome_home_end(rehome);
	/* One that got lost again before the session was told of it is still the one it knows. */
	if(!rehome->birth&&!(rehome->birth=aux_lv_window_birth(window)))rehome->refused=true;
	if(!rehome->refused&&!rehome->asking&&!rehome->placed&&
		(!rehome->retry_at_ms||rehome_now_ms()>=rehome->retry_at_ms))rehome_ask(rehome);
	if(rehome->refused){
		/* The session has no window of that kind, or keeps none. */
		rehome->birth=0,rehome->refused=false,rehome->unanswered=0;
		if(!rehome->leaving){
			errno=ENODEV;
			return -1;
		}
		/* It was there a moment ago, and only left because it was told to. */
		rehome->place=rehome->left,rehome->placed=true;
		strcpy(rehome->placement,"normal");
	}
	if(!rehome->placed)return 0;
	rehome->placed=rehome->leaving=false;
	old=shell_prefs_ui_dpi();
	rehome->place.dpi=aux_lv_app_output_dpi(rehome->place.output,configured,&caps);
	shell_prefs_set_ui_dpi(rehome->place.dpi);
	if(aux_lv_window_reopen(window,&rehome->place)<0){
		/* That output may be gone as well by now. */
		fprintf(stderr,"gui: cannot open the window on output %u: %s\n",rehome->place.output,strerror(errno));
		shell_prefs_set_ui_dpi(old);
		rehome_later(rehome);
		return 0;
	}
	rehome->rescaled=shell_prefs_ui_dpi()!=old;
	rehome->delay_ms=0;
	return 1;
}

int aux_lv_rehome_wait_ms(const aux_lv_rehome*rehome,const aux_lv_window*window){
	uint64_t now;
	if(!rehome||rehome->asking)return -1;
	if(!aux_lv_window_lost(window)){
		if(rehome->home_ready||rehome->shown||rehome->unmanaged||rehome->show_failures>=AUX_LV_REHOME_SHOW_FAILURES)return 0;
		if(!rehome->show_failed)return -1;
	}else if(rehome->placed||rehome->refused||!rehome->retry_at_ms)return 0;
	now=rehome_now_ms();
	return rehome->retry_at_ms>now?(int)(rehome->retry_at_ms-now):0;
}

static void rehome_show_failed(aux_lv_rehome*rehome,int error){
	if(error==ENOENT){
		rehome->unmanaged=true;
		return;
	}
	/* A manager that starts again is no news. */
	if(error!=ECONNRESET&&error!=ECANCELED)
		fprintf(stderr,"gui: a moved window is not shown yet: %s\n",strerror(error));
	if(++rehome->show_failures==AUX_LV_REHOME_SHOW_FAILURES)
		fprintf(stderr,"gui: a moved window is given up after %u tries: %s\n",
			rehome->show_failures,strerror(error));
	rehome->show_failed=true;
	rehome_later(rehome);
}

static void rehome_show_answered(int bus,int call,const ipcbus_message*message,void*userdata){
	aux_lv_rehome*rehome=userdata;
	int error=message->error?message->error:message->status<0?-message->status:0;
	(void)bus,(void)call;
	rehome->showing=false;
	gui_window_interrupt();
	if(error)rehome_show_failed(rehome,error);
	else rehome->shown=true;
}

static void rehome_show_ask(aux_lv_rehome*rehome,aux_lv_window*window){
	gui_window_client*client=aux_lv_window_client(window);
	char path[GUI_WINDOW_PATH_MAX];
	rehome->show_failed=false,rehome->retry_at_ms=0;
	if(!client->info.birth&&gui_window_client_get_info(client,NULL)<0){
		rehome_show_failed(rehome,errno);
		return;
	}
	if(aux_lv_window_manager_path(window,path,sizeof(path))<0||(rehome->call=gui_wm_client_show_moved(
		path,aux_lv_window_id(window),client->info.birth,rehome->placement,rehome_show_answered,rehome
	))<0)rehome_show_failed(rehome,errno);
	else rehome->showing=true;
}

void aux_lv_rehome_show(aux_lv_rehome*rehome,aux_lv_window*window){
	gui_window_info info;
	if(!rehome||!window||!aux_lv_window_alive(window))return;
	/* At once: should this output go as well, the session knows the window by its new birth. */
	if(rehome->birth&&gui_window_client_get_info(aux_lv_window_client(window),&info)==0&&info.birth){
		rehome_tell("Rehomed",rehome->birth,info.birth);
		rehome->birth=0;
		rehome_home_ask(rehome,info.birth);
	}
	rehome_show_ask(rehome,window);
}

/* Its own output is back: off this one first, as the session can move the program only without a window here. */
static void rehome_leave(aux_lv_rehome*rehome,aux_lv_window*window){
	gui_window_client*client=aux_lv_window_client(window);
	gui_window_info info;
	rehome->home_ready=false;
	if(gui_window_client_get_info(client,&info)<0)return;
	rehome->left=(struct aux_lv_window_place){
		.output=client->caps.output_index,.x=info.x,.y=info.y,.width=info.width,.height=info.height,
	};
	rehome_show_end(rehome);
	rehome->leaving=aux_lv_window_leave(window)==0;
}

int aux_lv_rehome_run(aux_lv_rehome*rehome,aux_lv_window*window){
	if(!rehome||!window||!aux_lv_window_alive(window))return 0;
	if(rehome->home_ready){
		rehome_leave(rehome,window);
		return 0;
	}
	if(rehome->unmanaged){
		/* It shows itself, as it does when it starts. The kernel refuses that once there is a manager. */
		rehome->unmanaged=false;
		if(gui_window_client_set_visible(aux_lv_window_client(window),true,1)==0)rehome->shown=true;
		else rehome_show_failed(rehome,errno==ENOENT?ENODEV:errno);
	}
	if(rehome->show_failures>=AUX_LV_REHOME_SHOW_FAILURES){
		errno=ENODEV;
		return -1;
	}
	if(rehome->shown){
		rehome->shown=false;
		rehome->show_failures=0,rehome->delay_ms=0;
		aux_lv_window_reopen_transients(window);
	}else if(rehome->show_failed&&rehome_now_ms()>=rehome->retry_at_ms)rehome_show_ask(rehome,window);
	return 0;
}

void aux_lv_rehome_end(aux_lv_rehome*rehome){
	if(!rehome)return;
	rehome_show_end(rehome);
	rehome_home_end(rehome);
	if(rehome->asking)(void)ipcbus_close(rehome->call);
	if(rehome->birth)rehome_tell("Forget",rehome->birth,0);
	*rehome=(aux_lv_rehome){0};
}
