/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"ime-request.h"
#include<gui/bus.h>
#include<errno.h>
#include<ipcbus.h>
#include<stdio.h>
#include<string.h>

/* A manager that is there but does not answer is asked again at the next change. */
#define GUI_IME_REQUEST_TIMEOUT_MS 2000

static void gui_ime_request_send(gui_ime_request*request);

static int gui_ime_request_call(
	const gui_ime_request*request,int bus,bool shown,ipcbus_done_cb done,void*opaque
){
	const char*name=shown?"ImeShow":"ImeHide";
	ipcbus_writer writer;
	int r;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"id");
	ipcbus_write_int(&writer,request->window);
	ipcbus_write_map_end(&writer);
	r=done?ipcbus_call_method_async_writer(
		bus,request->path,name,&writer,GUI_IME_REQUEST_TIMEOUT_MS,done,opaque
	):ipcbus_call_method_oneway_writer(bus,request->path,name,&writer);
	ipcbus_writer_fini(&writer);
	return r;
}

static void gui_ime_request_end(int*handle){
	if(*handle>=0)(void)ipcbus_close(*handle);
	*handle=-1;
}

static void gui_ime_request_failed(gui_ime_request*request,int error){
	request->known=false;
	request->refused=true;
	/* Without a manager there is nothing to say; its return is heard. */
	if(error!=ENOENT&&error!=ECANCELED)fprintf(stderr,"gui: input method for window %u at %s: %s\n",
		request->window,request->path,strerror(error));
}

static void gui_ime_request_manager(int bus,int watch,const ipcbus_message*message,void*opaque){
	(void)bus,(void)watch;
	gui_ime_request_heard(opaque,message->type);
}

static void gui_ime_request_watch(gui_ime_request*request,int bus){
	if(request->watch<0&&(request->watch=ipcbus_watch_method(
		bus,request->path,"ImeShow",gui_ime_request_manager,request
	))<0)fprintf(stderr,"gui: watch the manager at %s: %s\n",request->path,strerror(errno));
}

static void gui_ime_request_done(int bus,int call,const ipcbus_message*message,void*opaque){
	gui_ime_request*request=opaque;
	int error=message->error?message->error:message->status<0?-message->status:0;
	if(call!=request->call)return;
	/* The bus lets go of an answered call itself. */
	request->call=-1;
	/* Once more when it could not be watched before the call, or its next start would not be heard. */
	gui_ime_request_watch(request,bus);
	if(error){
		gui_ime_request_failed(request,error);
		return;
	}
	request->known=true;
	request->shown=request->asked;
}

void gui_ime_request_heard(gui_ime_request*request,uint32_t type){
	switch(type){
	case IPCBUS_MSG_HANGUP:
		request->gone=true;
		request->known=request->shown=false;
		return;
	case IPCBUS_MSG_LOST:
		/* It may have been another manager since, or none: asking tells. */
		request->known=false;
		break;
	case IPCBUS_MSG_UP:
		/* The first word is of a manager that was there all the time, which may have been asked already. */
		if(!request->gone&&(request->known||request->call>=0))return;
		break;
	default:return;
	}
	request->gone=request->refused=false;
	if(request->wanted)gui_ime_request_send(request);
}

/* The later of two calls is the one that counts, so an earlier one is not waited for any more. */
static void gui_ime_request_send(gui_ime_request*request){
	int bus=gui_bus(),call;
	gui_ime_request_end(&request->call);
	request->known=request->refused=false;
	if(bus<0){
		gui_ime_request_failed(request,errno);
		return;
	}
	gui_ime_request_watch(request,bus);
	request->asked=request->wanted;
	if((call=gui_ime_request_call(request,bus,request->wanted,gui_ime_request_done,request))<0)
		gui_ime_request_failed(request,errno);
	else request->call=call;
}

void gui_ime_request_init(gui_ime_request*request){
	/* Nothing is shown before anything is asked. */
	*request=(gui_ime_request){.watch=-1,.call=-1,.known=true};
}

void gui_ime_request_set(
	gui_ime_request*request,const char*path,uint32_t window,bool shown,bool again
){
	if(request->window!=window||strcmp(request->path,path)){
		gui_ime_request_close(request);
		(void)snprintf(request->path,sizeof(request->path),"%s",path);
		request->window=window;
	}
	if(request->wanted!=shown)request->refused=false;
	request->wanted=shown;
	if(!again&&(request->refused||
		(request->call>=0?request->asked==shown:request->known&&request->shown==shown)))return;
	gui_ime_request_send(request);
}

void gui_ime_request_retry(gui_ime_request*request){
	/* Without a watch a manager that started again would not have been heard. */
	if(request->path[0]&&request->call<0&&(!request->known||(request->wanted&&request->watch<0)))
		gui_ime_request_send(request);
}

void gui_ime_request_forget(gui_ime_request*request){
	bool wanted=request->wanted;
	gui_ime_request_end(&request->call);
	gui_ime_request_end(&request->watch);
	gui_ime_request_init(request);
	request->wanted=wanted;
}

void gui_ime_request_close(gui_ime_request*request){
	int bus=gui_bus_current();
	/* What is not known may have been done. */
	if(bus>=0&&request->path[0]&&(request->shown||!request->known))
		(void)gui_ime_request_call(request,bus,false,NULL,NULL);
	gui_ime_request_forget(request);
	request->wanted=false;
}
