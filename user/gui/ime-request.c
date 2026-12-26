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
	/* Without a manager there is nothing to say; its return is heard. */
	if(error!=ENOENT&&error!=ECANCELED)fprintf(stderr,"gui: input method for window %u at %s: %s\n",
		request->window,request->path,strerror(error));
}

static void gui_ime_request_done(int bus,int call,const ipcbus_message*message,void*opaque){
	gui_ime_request*request=opaque;
	int error=message->error?message->error:message->status<0?-message->status:0;
	(void)bus;
	if(call!=request->call)return;
	/* The bus lets go of an answered call itself. */
	request->call=-1;
	if(error){
		gui_ime_request_failed(request,error);
		return;
	}
	request->known=true;
	request->shown=request->asked;
}

static void gui_ime_request_manager(int bus,int watch,const ipcbus_message*message,void*opaque){
	gui_ime_request*request=opaque;
	(void)bus,(void)watch;
	if(message->type==IPCBUS_MSG_HANGUP){
		request->gone=true;
		request->known=request->shown=false;
	}
	/* The first word is of a manager that was there all the time, which may have been asked already. */
	if(message->type!=IPCBUS_MSG_UP||(!request->gone&&(request->known||request->call>=0)))return;
	request->gone=false;
	if(request->wanted)gui_ime_request_send(request);
}

/* The later of two calls is the one that counts, so an earlier one is not waited for any more. */
static void gui_ime_request_send(gui_ime_request*request){
	int bus=gui_bus(),call;
	gui_ime_request_end(&request->call);
	request->known=false;
	if(bus<0)return;
	if(request->watch<0)request->watch=ipcbus_watch_method(
		bus,request->path,"ImeShow",gui_ime_request_manager,request
	);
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
	request->wanted=shown;
	if(!again&&(request->call>=0?request->asked==shown:request->known&&request->shown==shown))return;
	gui_ime_request_send(request);
}

void gui_ime_request_retry(gui_ime_request*request){
	if(request->path[0]&&!request->known&&request->call<0)gui_ime_request_send(request);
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
