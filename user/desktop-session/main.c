/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"session.h"
#include"rehome.h"
#include"saved-state.h"
#include<gui/app-registry.h>
#include"../desktopd/activity-internal.h"
#include"../notification/protocol.h"
#include<aux-boot-trace.h>
#include<aux-log.h>
#include<gui/image-protocol.h>
#include<gui/app-registry.h>
#include<gui/session.h>
#include<gui/window-client.h>
#include<gui/wm-client.h>
#include<gui/wm-protocol.h>
#include<errno.h>
#include<fcntl.h>
#include<limits.h>
#include<ipcbus.h>
#include<poll.h>
#include<signal.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<time.h>
#include<unistd.h>
#include<sys/prctl.h>
#include<sys/wait.h>
#include<sys/pidfd.h>

#define DESKTOP_SESSION_ERROR "org.auxiliaryos.session.Error."

static volatile sig_atomic_t desktop_session_received_signal;
static desktop_activity_wm_cache desktop_session_wm_cache={
	.bus=-1,.activity_watch=-1,.scene_watch=-1
};
static int desktop_session_main_bus=-1;
static desktop_saved_state_store desktop_session_saved_state={
	.bus=-1,.methods={-1,-1,-1,-1}
};

static void desktop_session_signal_handler(int signal_number){
	desktop_session_received_signal=signal_number;
}

/* A child's end is found by the next step; it only has to end the wait. */
static void desktop_session_child_handler(int signal_number){
	(void)signal_number;
}

/* The mask the session was started with: its waits and its programs have it. */
static sigset_t desktop_session_unblocked;

/* Signals come while the session waits and at no other time, so none is missed just before. */
static int desktop_session_take_signals(void){
	static const int taken[]={SIGTERM,SIGINT,SIGHUP,SIGCHLD};
	sigset_t blocked;
	sigemptyset(&blocked);
	for(size_t index=0;index<sizeof(taken)/sizeof(*taken);index++)sigaddset(&blocked,taken[index]);
	if(sigprocmask(SIG_BLOCK,&blocked,&desktop_session_unblocked)<0)return -1;
	for(size_t index=0;index<sizeof(taken)/sizeof(*taken);index++){
		sigdelset(&desktop_session_unblocked,taken[index]);
		if(signal(taken[index],taken[index]==SIGCHLD?desktop_session_child_handler:
			desktop_session_signal_handler)==SIG_ERR)return -1;
	}
	return 0;
}

static pid_t desktop_session_posix_spawn(
	void*opaque,const char*path,char*const argv[],
	enum desktop_session_service_id service_id
){
	pid_t child;
	int saved,status;
	(void)opaque;
	child=fork();
	if(child<0)return -1;
	if(!child){
		const char*accessibility_log=getenv("AUX_ACCESSIBILITY_LOG");
		const char*session_unit=getenv("AUX_DESKTOP_SESSION_UNIT");
		/* The session's own bus: a program that finds it named takes itself for the service. */
		if(setpgid(0,0)<0||unsetenv("ESYSMGR_BUS_FD")<0||
			sigprocmask(SIG_SETMASK,&desktop_session_unblocked,NULL)<0)_exit(127);
		if(desktop_session_service_is_accessibility(service_id)){
			if(prctl(PR_AUX_SET_EXEC_ROLE,AUX_ROLE_ACCESSIBILITY,0,0,0)<0)
				_exit(127);
			if(accessibility_log&&accessibility_log[0]){
				int output=open(accessibility_log,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0600);
				if(output<0||dup2(output,STDOUT_FILENO)<0||dup2(output,STDERR_FILENO)<0)
					_exit(127);
				close(output);
			}
		}else if(service_id==DESKTOP_SESSION_SERVICE_BOOTMENU){
			gid_t group=900;
			if(setgroups(1,&group)<0||setresgid(group,group,group)<0)_exit(127);
		}else if((service_id==DESKTOP_SESSION_SERVICE_WINDOW_MANAGER||
			service_id==DESKTOP_SESSION_SERVICE_SHELL)&&
			prctl(PR_AUX_SET_EXEC_ROLE,AUX_ROLE_SERVICE,
				session_unit&&session_unit[0]?session_unit:"desktop-session",0,0)<0)
			_exit(127);
		execv(path,argv);
		_exit(127);
	}
	while(setpgid(child,child)<0){
		if(errno==EINTR)continue;
		if(errno==EACCES||errno==ESRCH)break;
		saved=errno;
		(void)kill(child,SIGKILL);
		while(waitpid(child,&status,0)<0&&errno==EINTR){
		}
		errno=saved;
		return -1;
	}
	return child;
}

static pid_t desktop_session_posix_wait(
	void*opaque,pid_t pid,int*status,int options
){
	(void)opaque;
	return waitpid(pid,status,options);
}

static int desktop_session_posix_signal_group(
	void*opaque,pid_t leader,int signal_number
){
	(void)opaque;
	if(leader<=0){errno=EINVAL;return -1;}
	return kill(-leader,signal_number);
}

static int desktop_session_posix_now(void*opaque,uint64_t*value){
	struct timespec time;
	(void)opaque;
	if(!value||clock_gettime(CLOCK_MONOTONIC,&time)<0)return -1;
	if(time.tv_sec<0||(uint64_t)time.tv_sec>UINT64_MAX/1000){errno=EOVERFLOW;return -1;}
	*value=(uint64_t)time.tv_sec*1000+(uint64_t)time.tv_nsec/1000000;
	return 0;
}


static bool desktop_session_authorized(int bus,const ipcbus_message*message,
	ipcbus_call*call,const char*component){
	if(message&&(message->uid==0||message->uid==geteuid()))return true;
	if(!message||!component||!ipcbus_peer_component(bus,message,
		"desktop-session",component)){
		(void)ipcbus_reply_error(call,-EACCES,DESKTOP_SESSION_ERROR "AccessDenied",strerror(EACCES));
		return false;
	}
	return true;
}

/* Only the session's user may change its lifecycle. */
static int32_t desktop_session_on_logout(int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata){
	(void)bus,(void)userdata;
	if(!desktop_session_authorized(bus,message,call,"shell"))return -EACCES;
	desktop_session_received_signal=SIGTERM;
	return 0;
}

static int32_t desktop_session_bus_error(ipcbus_call*call,int error){
	const char*name;
	if(error<=0)error=EIO;
	switch(error){
	case EACCES:case EPERM:name=DESKTOP_SESSION_ERROR "AccessDenied";break;
	case ENOENT:name=DESKTOP_SESSION_ERROR "NotFound";break;
	case ESTALE:name=DESKTOP_SESSION_ERROR "StaleRevision";break;
	case ECANCELED:name=DESKTOP_SESSION_ERROR "Canceled";break;
	default:name=DESKTOP_SESSION_ERROR "InvalidRequest";break;
	}
	(void)ipcbus_reply_error(call,-error,name,strerror(error));
	return -error;
}

static bool desktop_session_bus_authorized(const ipcbus_message*message){
	return message&&(!message->uid||message->uid==geteuid());
}

static pid_t desktop_session_bus_owner(const ipcbus_message*message){
	return message&&message->tgid>0?message->tgid:0;
}

static uint64_t desktop_session_bus_id(const ipcbus_message*message){
	return message&&message->bus?message->bus:0;
}

static int desktop_session_window_geometry(
	desktop_session*session,uint32_t display,uint32_t handle,
	desktop_multimon_rect*pixel_rect,uint64_t*birth
){
	static struct wm_window_info windows[64];
	size_t count=0;
	char path[DESKTOP_SESSION_WM_PATH_MAX];
	const desktop_session_display*entry;
	if(!session||!pixel_rect){errno=EINVAL;return -1;}
	entry=NULL;
	for(size_t index=0;index<session->options->display_count;index++)
		if(session->options->displays[index].id==display){entry=&session->options->displays[index];break;}
	if(!entry||gui_wm_client_path(entry->transport_index,path,sizeof(path))<0)return -1;
	if(gui_wm_client_scene_tasks(path,windows,sizeof(windows)/sizeof(windows[0]),&count)<0)return -1;
	for(size_t index=0;index<count&&index<sizeof(windows)/sizeof(windows[0]);index++)
		if(windows[index].id==handle){
			*pixel_rect=(desktop_multimon_rect){
				.x=windows[index].x,.y=windows[index].y,
				.width=windows[index].width,.height=windows[index].height,
			};
			if(!pixel_rect->width||!pixel_rect->height||!windows[index].birth){errno=EPROTO;return -1;}
			*birth=windows[index].birth;
			return 0;
		}
	errno=ENOENT;
	return -1;
}

/* How long after a failure a display's manager is tried again, doubled each time up to the last. */
#define DESKTOP_SESSION_MANAGER_RETRY_MS 500U
#define DESKTOP_SESSION_MANAGER_RETRY_MAX_MS 64000U

/*
 * What the session hears of a display's manager: that it holds its output,
 * and, while windows are registered there, that one of them is gone. While
 * windows are parked there, any news of it is worth another try.
 */
typedef struct desktop_session_manager_watch{
	desktop_session*session;
	char path[DESKTOP_SESSION_WM_PATH_MAX];
	uint32_t display;
	int ready;
	int scene;
	int windows;
	/* Windows are missing in what it said last: closed, unless its output is gone. */
	bool settle;
	/* A registered window was missing in what it said last: it has to be asked for it. */
	bool check;
	/* Messages were lost; the subscriptions are made anew and tell what is true now. */
	bool renew;
	uint64_t retry_at;
	unsigned retry_ms;
}desktop_session_manager_watch;

static desktop_session_manager_watch desktop_session_managers[DESKTOP_MULTIMON_MAX_DISPLAYS];
static size_t desktop_session_manager_count;

static void desktop_session_manager_failed(
	desktop_session_manager_watch*manager,uint64_t now,const char*what
){
	aux_log(AUX_LOG_WARN,"desktop-session","%s: %s: %s",manager->path,what,strerror(errno));
	manager->retry_ms=!manager->retry_ms?DESKTOP_SESSION_MANAGER_RETRY_MS:
		manager->retry_ms<DESKTOP_SESSION_MANAGER_RETRY_MAX_MS?manager->retry_ms*2U:manager->retry_ms;
	manager->retry_at=now+manager->retry_ms;
	desktop_session_wake_at(manager->session,manager->retry_at);
}

/* Whether a failure is too recent to try again; a step is due when it no longer is. */
static bool desktop_session_manager_backs_off(desktop_session_manager_watch*manager,uint64_t now){
	if(now>=manager->retry_at)return false;
	desktop_session_wake_at(manager->session,manager->retry_at);
	return true;
}

static bool desktop_session_scene_lists(ipcbus_view scene,const desktop_multimon_window*window){
	ipcbus_view tasks=ipcbus_view_get(scene,"tasks"),ref;
	const size_t count=ipcbus_view_type(tasks)==IPCBUS_TYPE_ARRAY?ipcbus_view_count(tasks):0;
	int64_t id,birth;
	for(size_t index=0;index<count;index++){
		ref=ipcbus_view_get(ipcbus_view_at(tasks,index),"ref");
		if(ipcbus_view_int(ipcbus_view_get(ref,"id"),&id)&&id>0&&id<=UINT32_MAX&&
			ipcbus_view_int(ipcbus_view_get(ref,"birth"),&birth)&&birth>0&&
			desktop_multimon_window_is(window,(uint32_t)id,(uint64_t)birth))return true;
	}
	return false;
}

static void desktop_session_manager_scene(
	int bus,int watch,const ipcbus_message*message,void*userdata
){
	desktop_session_manager_watch*manager=userdata;
	desktop_multimon*model=&manager->session->multimon;
	(void)bus,(void)watch;
	if(message->type==IPCBUS_MSG_LOST)manager->renew=true;
	if(message->type!=IPCBUS_MSG_CHANGED)return;
	desktop_multimon_restore_again(model,manager->display);
	for(size_t index=0;index<model->window_count&&!manager->check;index++)
		if(model->windows[index].display==manager->display&&
			!desktop_session_scene_lists(message->value,&model->windows[index]))manager->check=true;
}

static void desktop_session_manager_windows(
	int bus,int watch,const ipcbus_message*message,void*userdata
){
	desktop_session_manager_watch*manager=userdata;
	const desktop_session_options*options=manager->session->options;
	desktop_session_windows_output output={.display=manager->display};
	int missing;
	(void)bus,(void)watch;
	if(message->type==IPCBUS_MSG_LOST)manager->renew=true;
	if(message->type==IPCBUS_MSG_LOST||message->type==IPCBUS_MSG_HANGUP)
		desktop_session_windows_unknown(&manager->session->windows,manager->display);
	if(message->type!=IPCBUS_MSG_CHANGED)return;
	for(size_t index=0;index<options->display_count;index++)
		if(options->displays[index].id==manager->display){
			output.transport=options->displays[index].transport_index;
			output.attachment=options->displays[index].attachment;
		}
	if((missing=desktop_session_windows_told(
		&manager->session->windows,&output,message->value))>0)manager->settle=true;
	else if(missing<0)aux_log(AUX_LOG_WARN,"desktop-session","%s: windows: %s",
		manager->path,strerror(errno));
}

/* That it came is all there is to it: the step it wakes asks whose word it is. */
static void desktop_session_manager_ready(
	int bus,int watch,const ipcbus_message*message,void*userdata
){
	desktop_session_manager_watch*manager=userdata;
	(void)bus,(void)watch;
	if(message->type==IPCBUS_MSG_LOST)manager->renew=true;
}

static void desktop_session_manager_unwatch(desktop_session_manager_watch*manager){
	if(manager->ready>=0)(void)ipcbus_close(manager->ready);
	if(manager->scene>=0)(void)ipcbus_close(manager->scene);
	if(manager->windows>=0){
		(void)ipcbus_close(manager->windows);
		desktop_session_windows_unknown(&manager->session->windows,manager->display);
	}
	manager->ready=manager->scene=manager->windows=-1;
	manager->renew=manager->check=false;
}

/*
 * Listens to the managers of the outputs there are, before each wait. A new
 * subscription is followed by a step at once: what it is about may have come
 * between the last step and it.
 */
static void desktop_session_watch_managers(desktop_session*session){
	const desktop_session_options*options=session->options;
	char path[DESKTOP_SESSION_WM_PATH_MAX+16U];
	uint64_t now;
	if(desktop_session_main_bus<0||desktop_session_posix_now(NULL,&now)<0)return;
	for(size_t index=0;index<options->display_count&&index<DESKTOP_MULTIMON_MAX_DISPLAYS;index++){
		const desktop_session_display*display=&options->displays[index];
		desktop_session_manager_watch*manager=&desktop_session_managers[index];
		bool registered=desktop_multimon_waits_for(&session->multimon,display->id);
		if(index>=desktop_session_manager_count){
			*manager=(desktop_session_manager_watch){
				.session=session,.ready=-1,.scene=-1,.windows=-1,
			};
			desktop_session_manager_count=index+1U;
		}
		if(!display->present||gui_wm_client_path(
			display->transport_index,path,DESKTOP_SESSION_WM_PATH_MAX)<0)path[0]=0;
		if(manager->renew||manager->display!=display->id||strcmp(manager->path,path)){
			desktop_session_manager_unwatch(manager);
			manager->display=display->id;
			memcpy(manager->path,path,strlen(path)+1U);
		}
		if(!path[0])continue;
		for(size_t window=0;window<session->multimon.window_count;window++)
			if(session->multimon.windows[window].display==display->id)registered=true;
		if(!registered&&manager->scene>=0){
			(void)ipcbus_close(manager->scene);
			manager->scene=-1,manager->check=false;
		}
		if((manager->ready>=0&&manager->windows>=0&&(manager->scene>=0||!registered))||
			desktop_session_manager_backs_off(manager,now))continue;
		if(manager->windows<0&&(manager->windows=ipcbus_watch_property(
			desktop_session_main_bus,manager->path,"Windows",desktop_session_manager_windows,manager
		))<0){
			desktop_session_manager_failed(manager,now,"watch windows");
			continue;
		}
		if(registered&&manager->scene<0){
			if((manager->scene=ipcbus_watch_property(desktop_session_main_bus,manager->path,
				"Scene",desktop_session_manager_scene,manager))<0){
				desktop_session_manager_failed(manager,now,"watch scene");
				continue;
			}
			manager->check=true;
		}
		if(manager->ready<0){
			strcat(path,"/" WM_READY_NAME);
			if((manager->ready=ipcbus_watch_property(desktop_session_main_bus,path,
				"State",desktop_session_manager_ready,manager))<0){
				desktop_session_manager_failed(manager,now,"watch ready");
				continue;
			}
		}
		manager->retry_ms=0,manager->retry_at=0;
		desktop_session_wake_at(session,0);
	}
}

/*
 * A display that is unplugged first loses its windows, one after the other,
 * and its manager may tell of that before anybody tells of the output. The
 * kernel does not list the output any more by then, and lists it as another
 * attachment when it is back: one still listed has had its window closed.
 */
static void desktop_session_settle_windows(desktop_session*session,uint64_t now){
	for(size_t index=0;index<desktop_session_manager_count;index++){
		desktop_session_manager_watch*manager=&desktop_session_managers[index];
		const desktop_session_display*display=NULL;
		int attached;
		if(!manager->settle||desktop_session_manager_backs_off(manager,now))continue;
		for(size_t entry=0;entry<session->options->display_count&&!display;entry++)
			if(session->options->displays[entry].id==manager->display)
				display=&session->options->displays[entry];
		attached=display&&display->present?desktop_session_output_attached(display):0;
		if(attached<0){
			desktop_session_manager_failed(manager,now,"look for its output");
			continue;
		}
		manager->settle=false;
		desktop_session_windows_settle(&session->windows,manager->display,attached);
	}
}

static int desktop_session_window_gone(void*opaque,const desktop_multimon_window*window){
	if(!window->birth)return 1;
	if(!gui_wm_client_check_window(opaque,window->handle,window->birth))return 0;
	return errno==ESTALE?1:-1;
}

/*
 * The kernel closes a window client when its IPCBUS owner hangs up, though the
 * process may live on without its bus, so a registration can outlive its window.
 * A window its manager does not list need not be gone: none is listed while
 * locked, nor those of other desktops. The manager is asked for each instead.
 */
size_t desktop_session_release_disconnected_windows(desktop_session*session){
	size_t released=0,count;
	uint64_t now;
	if(!session||desktop_session_posix_now(NULL,&now)<0)return 0;
	desktop_session_settle_windows(session,now);
	for(size_t index=0;index<desktop_session_manager_count;index++){
		desktop_session_manager_watch*manager=&desktop_session_managers[index];
		if(!manager->check||desktop_session_manager_backs_off(manager,now))continue;
		if(desktop_multimon_release_gone(&session->multimon,manager->display,
			desktop_session_window_gone,manager->path,&count)<0){
			released+=count;
			/* Without a manager there is no scene; the next one's comes by itself. */
			if(errno==ENOENT)manager->check=false;
			else desktop_session_manager_failed(manager,now,"check windows");
			continue;
		}
		released+=count;
		manager->check=false,manager->retry_ms=0,manager->retry_at=0;
	}
	return released;
}

static void desktop_session_owner_watch_remove(
	desktop_session*session,size_t index
){
	if(!session||index>=session->owner_watch_count)return;
	(void)close(session->owner_watches[index].pidfd);
	session->owner_watches[index]=session->owner_watches[--session->owner_watch_count];
}

/* The end of the process behind owner_bus is to end a wait. */
static int desktop_session_owner_watch_add(
	desktop_session*session,uint64_t owner_bus,pid_t owner
){
	int pidfd;
	for(size_t index=0;index<session->owner_watch_count;index++)
		if(session->owner_watches[index].owner_bus==owner_bus)return 0;
	if(session->owner_watch_count>=DESKTOP_MULTIMON_MAX_WINDOWS){errno=ENOSPC;return -1;}
	if((pidfd=pidfd_open(owner,0))<0)return -1;
	session->owner_watches[session->owner_watch_count++]=
		(desktop_session_owner_watch){.owner_bus=owner_bus,.pidfd=pidfd};
	return 0;
}

/* Those without a window left, however it went, are watched no more. */
static void desktop_session_owner_watches_prune(desktop_session*session){
	for(size_t index=session->owner_watch_count;index;index--){
		bool used=false;
		for(size_t window=0;window<session->multimon.window_count&&!used;window++)
			used=session->multimon.windows[window].owner_bus==
				session->owner_watches[index-1U].owner_bus;
		if(!used)desktop_session_owner_watch_remove(session,index-1U);
	}
}

void desktop_session_owner_watches_destroy(desktop_session*session){
	if(!session)return;
	while(session->owner_watch_count)
		desktop_session_owner_watch_remove(session,session->owner_watch_count-1U);
}

/* The process is gone, though its parent may not have reaped it: its windows are as well. */
static void desktop_session_owner_gone(desktop_session*session,size_t index){
	const uint64_t owner_bus=session->owner_watches[index].owner_bus;
	desktop_session_owner_watch_remove(session,index);
	if(desktop_multimon_release_owner(&session->multimon,owner_bus))
		(void)desktop_session_publish_multimon(session);
}

static int desktop_session_bus_rect(
	const ipcbus_message*message,const char*key,desktop_multimon_rect*rect
){
	ipcbus_view value;
	int64_t number;
	if(!message||!rect){errno=EINVAL;return -1;}
	value=ipcbus_view_get(message->value,key);
	if(!value.at){*rect=(desktop_multimon_rect){0};return 0;}
	if(!ipcbus_view_int(ipcbus_view_get(value,"x"),&number))return errno=EINVAL,-1;
	rect->x=number;
	if(!ipcbus_view_int(ipcbus_view_get(value,"y"),&number))return errno=EINVAL,-1;
	rect->y=number;
	if(!ipcbus_view_int(ipcbus_view_get(value,"width"),&number)||number<=0||number>UINT32_MAX)return errno=EINVAL,-1;
	rect->width=(uint32_t)number;
	if(!ipcbus_view_int(ipcbus_view_get(value,"height"),&number)||number<=0||number>UINT32_MAX)return errno=EINVAL,-1;
	rect->height=(uint32_t)number;
	return 0;
}

static int desktop_session_bus_u32(
	const ipcbus_message*message,const char*key,uint32_t maximum,uint32_t*value
){
	int64_t number;
	if(!message||!value||!ipcbus_view_int(ipcbus_view_get(message->value,key),&number)||
		number<0||(uint64_t)number>maximum){errno=EINVAL;return -1;}
	*value=(uint32_t)number;
	return 0;
}

static int desktop_session_bus_u64(
	const ipcbus_message*message,const char*key,uint64_t*value,bool optional
){
	int64_t number;
	ipcbus_view field;
	if(!message||!value){errno=EINVAL;return -1;}
	field=ipcbus_view_get(message->value,key);
	if(!field.at&&optional){*value=0;return 0;}
	if(!ipcbus_view_int(field,&number)||number<0){errno=EINVAL;return -1;}
	*value=(uint64_t)number;
	return 0;
}

static int32_t desktop_session_bus_reply_window(
	ipcbus_call*call,const desktop_multimon_window*window,uint64_t revision
){
	ipcbus_writer writer;
	int result;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"window");ipcbus_write_int(&writer,window->id);
	ipcbus_write_key(&writer,"display");ipcbus_write_int(&writer,window->display);
	ipcbus_write_key(&writer,"workspace");ipcbus_write_int(&writer,window->workspace);
	ipcbus_write_key(&writer,"generation");ipcbus_write_int(&writer,window->generation);
	ipcbus_write_key(&writer,"parked");ipcbus_write_bool(&writer,window->parked);
	ipcbus_write_key(&writer,"capability");ipcbus_write_int(&writer,window->capability);
	ipcbus_write_key(&writer,"revision");ipcbus_write_int(&writer,(int64_t)revision);
	ipcbus_write_map_end(&writer);
	result=ipcbus_reply_writer(call,writer.error?-EIO:0,&writer);
	ipcbus_writer_fini(&writer);
	return result<0?-errno:0;
}

static int32_t desktop_session_on_register_window(
	int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata
){
	desktop_session*session=userdata;
	uint32_t window,handle,display,workspace;
	uint64_t owner_bus,capability,birth;
	desktop_multimon_window state;
	desktop_multimon_rect pixel_rect;
	(void)bus;
	if(!desktop_session_bus_authorized(message))return desktop_session_bus_error(call,EACCES);
	owner_bus=desktop_session_bus_id(message);
	if(!owner_bus)return desktop_session_bus_error(call,EACCES);
	if(!session||!session->options||desktop_session_bus_u32(message,"window",UINT32_MAX,&window)<0||
		desktop_session_bus_u32(message,"handle",UINT32_MAX,&handle)<0||
		desktop_session_bus_u32(message,"display",UINT32_MAX-1U,&display)<0||
		desktop_session_bus_u32(message,"workspace",DESKTOP_MULTIMON_MAX_WORKSPACES-1U,&workspace)<0)
		return desktop_session_bus_error(call,EINVAL);
	if(handle!=window)return desktop_session_bus_error(call,EINVAL);
	if(desktop_session_validate_window(session,display,handle,
		desktop_session_bus_owner(message))<0)
		return desktop_session_bus_error(call,errno);
	if(desktop_session_window_geometry(session,display,handle,&pixel_rect,&birth)<0)
		return desktop_session_bus_error(call,ENOTSUP);
	if(desktop_multimon_register_window_connection_rect(
		&session->multimon,window,handle,display,workspace,
		desktop_session_bus_owner(message),owner_bus,0,&pixel_rect,NULL
	)<0)
		return desktop_session_bus_error(call,errno);
	(void)desktop_multimon_set_window_birth(&session->multimon,window,birth);
	if(desktop_multimon_window_capability(&session->multimon,window,owner_bus,&capability)<0)
		return desktop_session_bus_error(call,errno);
	if(desktop_session_owner_watch_add(session,owner_bus,desktop_session_bus_owner(message))<0){
		int saved=errno;
		(void)desktop_multimon_unregister_window_connection(
			&session->multimon,window,owner_bus,capability
		);
		return desktop_session_bus_error(call,saved);
	}
	(void)desktop_session_publish_multimon(session);
	if(desktop_multimon_get_window(&session->multimon,window,&state)<0){
		int saved=errno;
		(void)desktop_multimon_unregister_window_connection(
			&session->multimon,window,owner_bus,capability
		);
		errno=saved;
		return desktop_session_bus_error(call,errno);
	}
	return desktop_session_bus_reply_window(call,&state,session->multimon.revision);
}

static int32_t desktop_session_on_unregister_window(
	int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata
){
	desktop_session*session=userdata;
	uint32_t window;
	uint64_t capability,owner_bus;
	(void)bus;
	if(!desktop_session_bus_authorized(message))return desktop_session_bus_error(call,EACCES);
	owner_bus=desktop_session_bus_id(message);
	if(!owner_bus||!session||desktop_session_bus_u32(message,"window",UINT32_MAX,&window)<0||
		desktop_session_bus_u64(message,"capability",&capability,false)<0)
		return desktop_session_bus_error(call,EINVAL);
	if(desktop_multimon_unregister_window_connection(
		&session->multimon,window,owner_bus,capability
	)<0)return desktop_session_bus_error(call,errno);
	(void)desktop_session_publish_multimon(session);
	return 0;
}

static int32_t desktop_session_on_move_window_prepare(
	int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata
){
	desktop_session*session=userdata;
	desktop_multimon_move move;
	desktop_multimon_window state;
	ipcbus_writer writer;
	uint32_t window,display,workspace;
	uint64_t revision,owner_bus,capability,now_ms;
	desktop_multimon_rect target_rect;
	int result;
	(void)bus;
	if(!desktop_session_bus_authorized(message))return desktop_session_bus_error(call,EACCES);
	owner_bus=desktop_session_bus_id(message);
	if(!session||desktop_session_bus_u32(message,"window",UINT32_MAX,&window)<0||
		desktop_session_bus_u32(message,"display",UINT32_MAX-1U,&display)<0||
		desktop_session_bus_u32(message,"workspace",DESKTOP_MULTIMON_MAX_WORKSPACES-1U,&workspace)<0||
		desktop_session_bus_u64(message,"revision",&revision,false)<0||
		desktop_session_bus_u64(message,"capability",&capability,false)<0||
		desktop_session_bus_rect(message,"rect",&target_rect)<0||!owner_bus||
		desktop_session_posix_now(NULL,&now_ms)<0)
		return desktop_session_bus_error(call,EINVAL);
	if(desktop_multimon_prepare_move_connection(
		&session->multimon,window,display,workspace,
		target_rect.width?&target_rect:NULL,revision,desktop_session_bus_owner(message),
		owner_bus,capability,now_ms,&move
	)<0)return desktop_session_bus_error(call,errno);
	if(desktop_multimon_get_window(&session->multimon,window,&state)<0){
		int saved=errno;
		(void)desktop_multimon_abort_move_connection(&session->multimon,&move,owner_bus,capability);
		errno=saved;
		return desktop_session_bus_error(call,errno);
	}
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"token");ipcbus_write_int(&writer,(int64_t)move.token);
	ipcbus_write_key(&writer,"revision");ipcbus_write_int(&writer,(int64_t)move.revision);
	ipcbus_write_key(&writer,"window");ipcbus_write_int(&writer,state.id);
	ipcbus_write_key(&writer,"display");ipcbus_write_int(&writer,state.display);
	ipcbus_write_key(&writer,"workspace");ipcbus_write_int(&writer,state.workspace);
	ipcbus_write_key(&writer,"status");ipcbus_write_int(&writer,move.operation);
	ipcbus_write_key(&writer,"owner");ipcbus_write_int(&writer,(int64_t)move.owner_bus);
	ipcbus_write_key(&writer,"expiresAt");ipcbus_write_int(&writer,(int64_t)move.expires_at);
	ipcbus_write_key(&writer,"error");ipcbus_write_int(&writer,move.error);
	ipcbus_write_map_end(&writer);
	result=ipcbus_reply_writer(call,writer.error?-EIO:0,&writer);
	ipcbus_writer_fini(&writer);
	if(result<0){
		int saved=errno;
		(void)desktop_multimon_abort_move_connection(&session->multimon,&move,owner_bus,capability);
		errno=saved;
	}
	return result<0?-errno:0;
}

static int32_t desktop_session_on_move_window_commit(
	int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata
){
	desktop_session*session=userdata;
	desktop_multimon_move move={0};
	desktop_multimon_window state;
	uint64_t token,capability,owner_bus;
	(void)bus;
	owner_bus=desktop_session_bus_id(message);
	if(!desktop_session_bus_authorized(message)||!owner_bus||
		desktop_session_bus_u64(message,"token",&token,false)<0||
		desktop_session_bus_u64(message,"capability",&capability,false)<0)
		return desktop_session_bus_error(call,desktop_session_bus_authorized(message)?EINVAL:EACCES);
	move.token=token,move.active=true;
	if(!session||desktop_multimon_commit_move_connection(
		&session->multimon,&move,owner_bus,capability
	)<0)
		return desktop_session_bus_error(call,errno);
	(void)desktop_session_publish_multimon(session);
	if(desktop_multimon_get_window(&session->multimon,move.window_id,&state)<0)
		return desktop_session_bus_error(call,errno);
	return desktop_session_bus_reply_window(call,&state,session->multimon.revision);
}

static int32_t desktop_session_on_move_window_abort(
	int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata
){
	desktop_session*session=userdata;
	desktop_multimon_move move={0};
	uint64_t token,capability,owner_bus;
	(void)bus;
	owner_bus=desktop_session_bus_id(message);
	if(!desktop_session_bus_authorized(message)||!owner_bus||
		desktop_session_bus_u64(message,"token",&token,false)<0||
		desktop_session_bus_u64(message,"capability",&capability,false)<0)
		return desktop_session_bus_error(call,desktop_session_bus_authorized(message)?EINVAL:EACCES);
	move.token=token,move.active=true;
	if(!session||desktop_multimon_abort_move_connection(
		&session->multimon,&move,owner_bus,capability
	)<0)
		return desktop_session_bus_error(call,errno);
	(void)desktop_session_publish_multimon(session);
	return 0;
}

static int32_t desktop_session_on_move_window_status(
	int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata
){
	desktop_session*session=userdata;
	desktop_multimon_move move={0};
	ipcbus_writer writer;
	uint64_t token,capability,owner_bus;
	int result;
	(void)bus;
	owner_bus=desktop_session_bus_id(message);
	if(!desktop_session_bus_authorized(message)||!owner_bus||
		desktop_session_bus_u64(message,"token",&token,false)<0||
		desktop_session_bus_u64(message,"capability",&capability,false)<0||
	!session||desktop_multimon_get_move_connection(
		&session->multimon,token,owner_bus,capability,&move
	)<0)return desktop_session_bus_error(call,desktop_session_bus_authorized(message)?errno:EACCES);
	ipcbus_writer_init(&writer,NULL,0);ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"token");ipcbus_write_int(&writer,(int64_t)move.token);
	ipcbus_write_key(&writer,"revision");ipcbus_write_int(&writer,(int64_t)move.revision);
	ipcbus_write_key(&writer,"owner");ipcbus_write_int(&writer,(int64_t)move.owner_bus);
	ipcbus_write_key(&writer,"status");ipcbus_write_int(&writer,move.operation);
	ipcbus_write_key(&writer,"error");ipcbus_write_int(&writer,move.error);
	ipcbus_write_key(&writer,"expiresAt");ipcbus_write_int(&writer,(int64_t)move.expires_at);
	ipcbus_write_map_end(&writer);
	result=ipcbus_reply_writer(call,writer.error?-EIO:0,&writer);
	ipcbus_writer_fini(&writer);
	return result<0?-errno:0;
}

static int32_t desktop_session_on_workspace(
	int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata
){
	desktop_session*session=userdata;
	ipcbus_writer writer;
	uint32_t display,workspace;
	uint64_t expected,revision;
	int result;
	(void)bus;
	if(!desktop_session_bus_authorized(message))return desktop_session_bus_error(call,EACCES);
	if(!session||desktop_session_bus_u32(message,"display",UINT32_MAX-1U,&display)<0||
		desktop_session_bus_u32(message,"workspace",DESKTOP_MULTIMON_MAX_WORKSPACES-1U,&workspace)<0||
		desktop_session_bus_u64(message,"revision",&expected,true)<0||
		desktop_multimon_set_workspace(&session->multimon,display,workspace,expected,&revision)<0)
		return desktop_session_bus_error(call,errno);
	(void)desktop_session_publish_multimon(session);
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"display");ipcbus_write_int(&writer,display);
	ipcbus_write_key(&writer,"workspace");ipcbus_write_int(&writer,workspace);
	ipcbus_write_key(&writer,"revision");ipcbus_write_int(&writer,(int64_t)revision);
	ipcbus_write_map_end(&writer);
	result=ipcbus_reply_writer(call,writer.error?-EIO:0,&writer);
	ipcbus_writer_fini(&writer);
	return result<0?-errno:0;
}

static volatile sig_atomic_t desktop_session_menu_continued;
static int desktop_session_shown_property=-1;
static gui_activity_catalog desktop_session_catalog;
static gui_activity_session*desktop_session_activity;
static struct desktop_activity_bus desktop_session_activity_bus;
static int desktop_session_identity_bus=-1;
static int desktop_session_topology_property=-1;
static int desktop_session_windows_property=-1;
static int desktop_session_state_channel=-1;

static void desktop_session_write_rect(
	ipcbus_writer*writer,const char*key,const desktop_multimon_rect*rect
){
	ipcbus_write_key(writer,key);
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"x");ipcbus_write_int(writer,rect->x);
	ipcbus_write_key(writer,"y");ipcbus_write_int(writer,rect->y);
	ipcbus_write_key(writer,"width");ipcbus_write_int(writer,rect->width);
	ipcbus_write_key(writer,"height");ipcbus_write_int(writer,rect->height);
	ipcbus_write_map_end(writer);
}

static void desktop_session_write_topology(
	ipcbus_writer*writer,const desktop_multimon*model
){
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"revision");ipcbus_write_int(writer,(int64_t)model->revision);
	ipcbus_write_key(writer,"displays");ipcbus_write_array_begin(writer);
	for(size_t index=0;index<model->display_count;index++){
		const desktop_multimon_display*display=&model->displays[index];
		ipcbus_write_map_begin(writer);
		ipcbus_write_key(writer,"id");ipcbus_write_int(writer,display->id);
		ipcbus_write_key(writer,"key");ipcbus_write_string(writer,display->key);
		ipcbus_write_key(writer,"transportIndex");ipcbus_write_int(writer,display->transport_index);
		ipcbus_write_key(writer,"generation");ipcbus_write_int(writer,display->generation);
		ipcbus_write_key(writer,"present");ipcbus_write_bool(writer,display->present);
		ipcbus_write_key(writer,"workspace");ipcbus_write_int(writer,display->active_workspace);
		ipcbus_write_key(writer,"workspaceCount");ipcbus_write_int(writer,display->workspace_count);
		desktop_session_write_rect(writer,"geometry",&display->geometry);
		desktop_session_write_rect(writer,"workarea",&display->workarea);
		ipcbus_write_key(writer,"logicalDpi");ipcbus_write_int(writer,display->logical_dpi);
		ipcbus_write_key(writer,"physicalDpi");ipcbus_write_int(writer,display->physical_dpi);
		ipcbus_write_key(writer,"uiScale");ipcbus_write_int(writer,display->ui_scale_milli);
		ipcbus_write_key(writer,"fontScale");ipcbus_write_int(writer,display->font_scale_milli);
		ipcbus_write_map_end(writer);
	}
	ipcbus_write_array_end(writer);
	ipcbus_write_map_end(writer);
}

static void desktop_session_write_windows(
	ipcbus_writer*writer,const desktop_multimon*model
){
	ipcbus_write_map_begin(writer);
	ipcbus_write_key(writer,"revision");ipcbus_write_int(writer,(int64_t)model->revision);
	ipcbus_write_key(writer,"windows");ipcbus_write_array_begin(writer);
	for(size_t index=0;index<model->window_count;index++){
		const desktop_multimon_window*window=&model->windows[index];
		ipcbus_write_map_begin(writer);
		ipcbus_write_key(writer,"window");ipcbus_write_int(writer,window->id);
		ipcbus_write_key(writer,"handle");ipcbus_write_int(writer,window->handle);
		ipcbus_write_key(writer,"display");ipcbus_write_int(writer,window->display);
		ipcbus_write_key(writer,"workspace");ipcbus_write_int(writer,window->workspace);
		ipcbus_write_key(writer,"generation");ipcbus_write_int(writer,window->generation);
		ipcbus_write_key(writer,"parked");ipcbus_write_bool(writer,window->parked);
		ipcbus_write_key(writer,"placeholder");ipcbus_write_bool(writer,window->placeholder);
		ipcbus_write_key(writer,"migration");ipcbus_write_int(writer,window->migration);
		ipcbus_write_key(writer,"focusedSeats");ipcbus_write_int(writer,window->focused_seats);
		ipcbus_write_key(writer,"inputSeats");ipcbus_write_int(writer,window->input_seats);
		desktop_session_write_rect(writer,"logicalRect",&window->logical_rect);
		desktop_session_write_rect(writer,"pixelRect",&window->pixel_rect);
		ipcbus_write_map_end(writer);
	}
	ipcbus_write_array_end(writer);
	ipcbus_write_map_end(writer);
}

int desktop_session_publish_multimon(desktop_session*session){
	ipcbus_writer topology,windows;
	ipcbus_value*event;
	int result=0;
	if(!session)return -EINVAL;
	if(desktop_session_topology_property>=0){
		ipcbus_writer_init(&topology,NULL,0);
		desktop_session_write_topology(&topology,&session->multimon);
		if(topology.error)result=-topology.error;
		else if(ipcbus_property_set_writer(desktop_session_topology_property,&topology)<0)result=-errno;
		ipcbus_writer_fini(&topology);
	}
	if(desktop_session_windows_property>=0){
		ipcbus_writer_init(&windows,NULL,0);
		desktop_session_write_windows(&windows,&session->multimon);
		if(windows.error)result=result?:-windows.error;
		else if(ipcbus_property_set_writer(desktop_session_windows_property,&windows)<0)result=result?:-errno;
		ipcbus_writer_fini(&windows);
	}
	if(desktop_session_state_channel>=0&&
		(event=ipcbus_value_map())){
		if(ipcbus_value_set(event,"revision",ipcbus_value_int((int64_t)session->multimon.revision))<0||
			ipcbus_value_set(event,"topology",ipcbus_value_bool(true))<0||
			ipcbus_value_set(event,"windows",ipcbus_value_bool(true))<0)
			ipcbus_value_free(event);
		else{
			(void)ipcbus_send_channel(desktop_session_state_channel,event);
			ipcbus_value_free(event);
		}
	}
	return result;
}

#ifdef CONFIG_SELFTEST
static void desktop_session_test_watch(int bus,int handle,
	const ipcbus_message*message,void*opaque){
	(void)bus;
	(void)handle;
	(void)message;
	(void)opaque;
}

static int32_t desktop_session_on_test_app(int bus,ipcbus_call*call,
	const ipcbus_message*message,void*userdata){
	const char*path=ipcbus_view_string(ipcbus_view_get(message->value,"path"),NULL);
	ipcbus_result result={0};
	int events=-1,watch=-1,error=0;
	(void)call;
	(void)userdata;
	if(message->uid||!path||strncmp(path,"/system/apps/instances/i",24)||
		strchr(path+24,'/'))return -EACCES;
	if(ipcbus_read_property(bus,path,"Process",&result)<0)
		error=errno;
	else if(ipcbus_view_type(result.value)!=IPCBUS_TYPE_MAP)
		error=EPROTO;
	if(!error)
		events=ipcbus_subscribe(bus,path,"Events",desktop_session_test_watch,NULL);
	if(!error&&events<0)
		error=errno;
	if(!error)
		watch=ipcbus_watch_properties(bus,"/system/apps/instances",
			desktop_session_test_watch,NULL);
	if(!error&&watch<0)
		error=errno;
	if(events>=0)ipcbus_close(events);
	if(watch>=0)ipcbus_close(watch);
	ipcbus_result_release(bus,&result);
	return error?-error:0;
}
#endif

static int desktop_session_wm_state(
	void*opaque,pid_t tgid,bool*background,bool*user_interaction
){
	(void)opaque;
	return desktop_activity_wm_state(
		&desktop_session_wm_cache,tgid,background,user_interaction
	);
}

/* The boot menu chose the desktop and stays up until a shell shows, so the screen never goes empty. */
static int32_t desktop_session_on_continue(int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata){
	(void)bus,(void)userdata;
	if(!desktop_session_authorized(bus,message,call,"bootmenu"))return -EACCES;
	desktop_session_menu_continued=1;
	return 0;
}

/* A shell is on the screen: DesktopShown tells whatever waits for it, such as that boot menu. */
static int32_t desktop_session_on_shown(int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata){
	ipcbus_value*shown;
	int r;
	(void)bus,(void)userdata;
	if(!desktop_session_authorized(bus,message,call,"shell"))return -EACCES;
	if(!(shown=ipcbus_value_int(1)))return -errno;
	r=ipcbus_property_set(desktop_session_shown_property,shown);
	ipcbus_value_free(shown);
	return r<0?-errno:0;
}

static int desktop_session_catalog_load(void){
	gui_app_registry registry={0};
	int result=-1,saved=0;
	if(gui_app_registry_query(&registry)<0&&
		gui_app_registry_load_dir(&registry,GUI_APP_REGISTRY_DIRECTORY)<0){
		saved=errno;
		goto done;
	}
	for(size_t i=0;i<registry.count;i++){
		if(gui_activity_catalog_import_entry(&desktop_session_catalog,
			&registry.items[i])<0){
			saved=errno;
			gui_activity_catalog_clear(&desktop_session_catalog);
			gui_activity_catalog_init(&desktop_session_catalog);
			goto done;
		}
	}
	result=0;
done:
	gui_app_registry_clear(&registry);
	if(result<0)errno=saved;
	return result;
}

static bool desktop_session_rehome_ready(void*opaque,const desktop_session_display*display){
	const desktop_session*session=opaque;
	for(size_t index=0;index<session->service_count;index++){
		const desktop_session_service*manager=&session->services[index];
		if(manager->id!=DESKTOP_SESSION_SERVICE_WINDOW_MANAGER||
			manager->display_index>=session->options->display_count||
			&session->options->displays[manager->display_index]!=display)continue;
		return manager->running&&!manager->retired&&(manager->ready||!session->process->wm_ready||
			session->process->wm_ready(session->backend_opaque,manager->wm_path,manager->pid));
	}
	return false;
}

/* By the group of its program, which alone says what the kernel lets it open. */
static int desktop_session_rehome_where(
	void*opaque,const desktop_session_window*window,unsigned*transport,uint64_t*app
){
	static const char unit[]="/system/desktop-session/",apps[]="/apps/";
	struct pollfd program={.fd=window->pidfd,.events=POLLIN};
	char text[512],*group,*end;
	unsigned long number;
	ssize_t length;
	int fd,saved,ended;
	(void)opaque;
	snprintf(text,sizeof(text),"/proc/%d/cgroup",(int)window->owner);
	if((fd=open(text,O_RDONLY|O_CLOEXEC))<0){
		if(errno==ENOENT)errno=ESRCH;
		return -1;
	}
	length=read(fd,text,sizeof(text)-1U);
	saved=errno;
	(void)close(fd);
	if(length<0){errno=saved;return -1;}
	text[length]=0;
	/* While that one is still there no other has its number, and what was read is of it. */
	if((ended=poll(&program,1,0))<0)return -1;
	if(ended){errno=ESRCH;return -1;}
	group=strstr(text,"\n0::");
	group=group?group+1:text;
	if(strncmp(group,"0::",3)||strncmp(group+3,unit,sizeof(unit)-1U)){errno=ENOTSUP;return -1;}
	group+=3U+sizeof(unit)-1U;
	errno=0;
	number=strtoul(group,&end,10);
	if(*group<'0'||*group>'9'||errno||number>WINDOW_OUTPUT_INDEX_MAX||
		strncmp(end,apps,sizeof(apps)-1U)){errno=ENOTSUP;return -1;}
	*transport=(unsigned)number;
	group=end+sizeof(apps)-1U;
	*app=strtoull(group,&end,10);
	if(*group<'0'||*group>'9'||errno){errno=ENOTSUP;return -1;}
	return 0;
}

static int desktop_session_rehome_status(const ipcbus_message*message){
	return message->error?:message->status<0?-message->status:0;
}

/* That it was asked is all there is to it: the manager tells when the lock screen is up. */
static void desktop_session_rehome_locked(int bus,int call,const ipcbus_message*message,void*userdata){
	const int error=desktop_session_rehome_status(message);
	(void)bus,(void)call;
	if(error)aux_log(AUX_LOG_WARN,"desktop-session","lock output %u: %s",
		(unsigned)(uintptr_t)userdata,strerror(error));
}

static int desktop_session_rehome_lock(void*opaque,const desktop_session_display*display){
	char path[DESKTOP_SESSION_WM_PATH_MAX];
	ipcbus_writer writer;
	int result;
	(void)opaque;
	if(gui_wm_client_path(display->transport_index,path,sizeof(path))<0)return -1;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_null(&writer);
	result=ipcbus_call_method_async_writer(desktop_session_main_bus,path,"Lock",&writer,0,
		desktop_session_rehome_locked,(void*)(uintptr_t)display->transport_index);
	ipcbus_writer_fini(&writer);
	return result<0?-1:0;
}

/* Something else having the focus by now is no failure. */
static void desktop_session_rehome_focused(int bus,int call,const ipcbus_message*message,void*userdata){
	const int error=desktop_session_rehome_status(message);
	(void)bus,(void)call;
	if(error)aux_log(error==EBUSY||error==ENOENT||error==ESTALE?AUX_LOG_DEBUG:AUX_LOG_WARN,
		"desktop-session","focus a window of output %u: %s",(unsigned)(uintptr_t)userdata,strerror(error));
}

static int desktop_session_rehome_focus(void*opaque,const desktop_session_window*window){
	char path[DESKTOP_SESSION_WM_PATH_MAX];
	ipcbus_writer writer;
	int result;
	(void)opaque;
	if(gui_wm_client_path(window->transport,path,sizeof(path))<0)return -1;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"id");ipcbus_write_int(&writer,window->id);
	ipcbus_write_key(&writer,"birth");ipcbus_write_int(&writer,(int64_t)window->birth);
	ipcbus_write_map_end(&writer);
	result=ipcbus_call_method_async_writer(desktop_session_main_bus,path,"RestoreFocus",&writer,0,
		desktop_session_rehome_focused,(void*)(uintptr_t)window->transport);
	ipcbus_writer_fini(&writer);
	return result<0?-1:0;
}

static desktop_session_rehomes desktop_session_rehoming;

static void desktop_session_rehome_done(int bus,int call,const ipcbus_message*message,void*userdata){
	(void)bus,(void)call;
	desktop_session_rehome_moved(&desktop_session_rehoming,(uint64_t)(uintptr_t)userdata,
		desktop_session_rehome_status(message));
}

static int desktop_session_rehome_move(
	void*opaque,const desktop_session_window*window,unsigned from,unsigned to,uint64_t ticket
){
	char number[2][24];
	ipcbus_writer writer;
	int result;
	(void)opaque;
	snprintf(number[0],sizeof(number[0]),"%u",from);
	snprintf(number[1],sizeof(number[1]),"%u",to);
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"from");ipcbus_write_string(&writer,number[0]);
	ipcbus_write_key(&writer,"to");ipcbus_write_string(&writer,number[1]);
	ipcbus_write_key(&writer,"process");ipcbus_write_fd(&writer,window->pidfd);
	ipcbus_write_map_end(&writer);
	result=ipcbus_call_method_async_writer(desktop_session_main_bus,"/system/esysmgr","MoveApp",
		&writer,0,desktop_session_rehome_done,(void*)(uintptr_t)ticket);
	ipcbus_writer_fini(&writer);
	return result<0?-1:0;
}

static void desktop_session_rehome_answer(
	void*opaque,void*call,int error,const desktop_session_rehome_place*place
){
	ipcbus_writer writer;
	(void)opaque;
	if(!place&&error){
		(void)desktop_session_bus_error(call,error);
		return;
	}
	ipcbus_writer_init(&writer,NULL,0);
	if(!place){
		ipcbus_write_null(&writer);
		if(ipcbus_reply_writer(call,0,&writer)<0)
			aux_log(AUX_LOG_WARN,"desktop-session","answer Home: %s",strerror(errno));
		ipcbus_writer_fini(&writer);
		return;
	}
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"display");ipcbus_write_int(&writer,place->transport);
	ipcbus_write_key(&writer,"x");ipcbus_write_int(&writer,place->rect.x);
	ipcbus_write_key(&writer,"y");ipcbus_write_int(&writer,place->rect.y);
	ipcbus_write_key(&writer,"width");ipcbus_write_int(&writer,place->rect.width);
	ipcbus_write_key(&writer,"height");ipcbus_write_int(&writer,place->rect.height);
	ipcbus_write_key(&writer,"placement");ipcbus_write_string(&writer,place->placement);
	ipcbus_write_map_end(&writer);
	if(ipcbus_reply_writer(call,0,&writer)<0)
		aux_log(AUX_LOG_WARN,"desktop-session","answer Rehome: %s",strerror(errno));
	ipcbus_writer_fini(&writer);
}

static void desktop_session_rehome_notified(int bus,int call,const ipcbus_message*message,void*userdata){
	const int error=desktop_session_rehome_status(message);
	(void)bus,(void)call,(void)userdata;
	if(error)aux_log(AUX_LOG_WARN,"desktop-session","notify of a moved window: %s",strerror(error));
}

/* It may show over a lock screen, and so names the program but not what its window says. */
static void desktop_session_rehome_notify(
	void*opaque,const char*name,unsigned transport,enum desktop_session_rehome_news news
){
	notification_message message;
	ipcbus_writer writer;
	(void)opaque;
	notification_message_init(&message);
	snprintf(message.app,sizeof(message.app),NOTIFICATION_APP_SESSION);
	if(news==DESKTOP_SESSION_REHOME_WAITS){
		snprintf(message.title,sizeof(message.title),"%s is waiting for a display",name);
		snprintf(message.body,sizeof(message.body),
			"Display %u could not be locked. The window opens there once it is.",transport);
	}else{
		snprintf(message.title,sizeof(message.title),"A window of %s was closed",name);
		snprintf(message.body,sizeof(message.body),
			"Its display was disconnected, and it could not be moved to another one.");
	}
	ipcbus_writer_init(&writer,NULL,0);
	notification_message_write(&writer,&message);
	if(ipcbus_call_method_async_writer(desktop_session_main_bus,NOTIFICATION_BUS_PATH,"Submit",
		&writer,0,desktop_session_rehome_notified,NULL)<0)
		aux_log(AUX_LOG_WARN,"desktop-session","notify of a moved window: %s",strerror(errno));
	ipcbus_writer_fini(&writer);
}

static const desktop_session_rehome_ops desktop_session_rehome_posix={
	.ready=desktop_session_rehome_ready,
	.where=desktop_session_rehome_where,
	.lock=desktop_session_rehome_lock,
	.focus=desktop_session_rehome_focus,
	.move=desktop_session_rehome_move,
	.answer=desktop_session_rehome_answer,
	.notify=desktop_session_rehome_notify,
};

/* What a program calls itself, for people to read. */
static void desktop_session_program_name(pid_t program,char*name,size_t size){
	char path[64];
	ssize_t length;
	int fd;
	snprintf(path,sizeof(path),"/proc/%d/comm",(int)program);
	fd=open(path,O_RDONLY|O_CLOEXEC);
	length=fd<0?-1:read(fd,name,size-1U);
	if(fd>=0)(void)close(fd);
	name[length>0?length:0]=0;
	name[strcspn(name,"\r\n")]=0;
	for(char*at=name;*at;at++)if(*at<' '||*at>'~')*at='?';
	if(!name[0])snprintf(name,size,"A program");
}

/* Anybody may ask, and is answered for windows of its own only. */
static int32_t desktop_session_on_rehome(int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata){
	desktop_session*session=userdata;
	const pid_t owner=desktop_session_bus_owner(message);
	char name[DESKTOP_SESSION_REHOME_NAME_MAX];
	ipcbus_call*kept;
	uint64_t birth;
	int error;
	(void)bus;
	if(desktop_session_bus_u64(message,"birth",&birth,false)<0)return desktop_session_bus_error(call,errno);
	/* A failure without a name is no refusal: the next session is asked again. */
	if(session->stopping)return -ECANCELED;
	if(!(kept=ipcbus_defer(call)))return -errno;
	desktop_session_program_name(owner,name,sizeof(name));
	if((error=desktop_session_rehome_ask(
		&desktop_session_rehoming,&session->windows,birth,owner,name,kept)))
		(void)desktop_session_bus_error(kept,error);
	return 0;
}

/* The same of a window that was opened on another display, about the way back. */
static int32_t desktop_session_on_home(int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata){
	desktop_session*session=userdata;
	ipcbus_call*kept;
	uint64_t birth;
	int error;
	(void)bus;
	if(desktop_session_bus_u64(message,"birth",&birth,false)<0)return desktop_session_bus_error(call,errno);
	if(session->stopping)return -ECANCELED;
	if(!(kept=ipcbus_defer(call)))return -errno;
	if((error=desktop_session_home_ask(&desktop_session_rehoming,&session->windows,birth,
		desktop_session_bus_owner(message),kept)))(void)desktop_session_bus_error(kept,error);
	return 0;
}

static void desktop_session_rehome_canceled(int bus,int method,const ipcbus_message*message,void*userdata){
	(void)bus,(void)method,(void)userdata;
	for(size_t index=0;index<desktop_session_rehoming.home_count;index++){
		void*call=desktop_session_rehoming.homes[index].call;
		if(ipcbus_call_id(call)!=message->call_id)continue;
		desktop_session_rehome_cancel(&desktop_session_rehoming,call);
		return;
	}
	for(size_t index=0;index<desktop_session_rehoming.count;index++){
		void*call=desktop_session_rehoming.items[index].call;
		if(ipcbus_call_id(call)!=message->call_id)continue;
		desktop_session_rehome_cancel(&desktop_session_rehoming,call);
		return;
	}
}

static int32_t desktop_session_on_rehomed(int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata){
	desktop_session*session=userdata;
	uint64_t birth,now;
	(void)bus;
	if(desktop_session_bus_u64(message,"birth",&birth,false)<0||
		desktop_session_bus_u64(message,"now",&now,false)<0||
		desktop_session_windows_became(&session->windows,birth,now,desktop_session_bus_owner(message))<0)
		return desktop_session_bus_error(call,errno);
	return 0;
}

static int32_t desktop_session_on_forget(int bus,ipcbus_call*call,const ipcbus_message*message,void*userdata){
	desktop_session*session=userdata;
	uint64_t birth;
	(void)bus;
	if(desktop_session_bus_u64(message,"birth",&birth,false)<0||
		desktop_session_windows_forget(&session->windows,birth,desktop_session_bus_owner(message))<0)
		return desktop_session_bus_error(call,errno);
	return 0;
}

/* Programs of any user have windows, so the group that may use the rest does not do for these. */
static int desktop_session_rehome_open(desktop_session*session,int bus){
	static const struct{
		const char*name;
		uint32_t flags;
		ipcbus_method_cb callback;
	}methods[]={
		{"Rehome",IPCBUS_REG_CANCEL,desktop_session_on_rehome},
		{"Rehomed",0,desktop_session_on_rehomed},
		{"Home",IPCBUS_REG_CANCEL,desktop_session_on_home},
		{"Forget",0,desktop_session_on_forget},
	};
	desktop_session_rehoming.ops=&desktop_session_rehome_posix;
	desktop_session_rehoming.opaque=session;
	for(size_t index=0;index<sizeof(methods)/sizeof(*methods);index++){
		int method=ipcbus_create_method_ex(bus,GUI_SESSION_PATH,methods[index].name,
			methods[index].flags,methods[index].callback,session);
		if(method<0||ipcbus_chmod(method,0555)<0||((methods[index].flags&IPCBUS_REG_CANCEL)&&
			ipcbus_method_on_cancel(method,desktop_session_rehome_canceled)<0))return -1;
	}
	return 0;
}

/* Publish the session API before services start; -1 and errno leaves it running without a bus. */
static int desktop_session_bus_open(desktop_session*session){
	ipcbus_value*initial;
	ipcbus_writer topology,windows;
	const char*published=getenv("ESYSMGR_BUS_FD");
	int bus,fd=-1,saved;
#ifdef CONFIG_SELFTEST
	int test_app=-1;
#endif
	if(published){
		char*end;
		long value=strtol(published,&end,10);
		if(*published<=' '||*end||value<3||value>INT_MAX){errno=EINVAL;return -1;}
		fd=(int)value;
		bus=ipcbus_import(fd);
		close(fd);
	}else bus=ipcbus_create();
	if(bus<0)return -1;
	desktop_session_identity_bus=bus;
	desktop_session_activity_bus.method=-1;
	if(desktop_activity_wm_cache_open(&desktop_session_wm_cache,bus)<0){
		saved=errno;
		desktop_session_identity_bus=-1;
		(void)ipcbus_destroy(bus);
		errno=saved;
		return -1;
	}
	gui_activity_catalog_init(&desktop_session_catalog);
	if(desktop_session_catalog_load()<0)
		aux_log(AUX_LOG_WARN,"desktop-session","load activity catalog: %s",strerror(errno));
	if(!(desktop_session_activity=desktop_activity_session_create())){
		saved=errno;
		desktop_activity_wm_cache_close(&desktop_session_wm_cache);
		gui_activity_catalog_clear(&desktop_session_catalog);
		desktop_session_identity_bus=-1;
		(void)ipcbus_destroy(bus);
		errno=saved;
		return -1;
	}
	if(!(initial=ipcbus_value_int(0))){
		saved=errno;
		desktop_activity_wm_cache_close(&desktop_session_wm_cache);
		desktop_activity_session_destroy(desktop_session_activity);
		desktop_session_activity=NULL;
		gui_activity_catalog_clear(&desktop_session_catalog);
		desktop_session_identity_bus=-1;
		(void)ipcbus_destroy(bus);
		errno=saved;
		return -1;
	}
	ipcbus_writer_init(&topology,NULL,0);
	desktop_session_write_topology(&topology,&session->multimon);
	ipcbus_writer_init(&windows,NULL,0);
	desktop_session_write_windows(&windows,&session->multimon);
	if(ipcbus_set_mode(bus,0510)<0||desktop_activity_bus_open(
		&desktop_session_activity_bus,bus,GUI_SESSION_PATH,&desktop_session_catalog,
		desktop_session_activity,desktop_activity_pkgd_identity,desktop_session_wm_state,
		&desktop_session_identity_bus
	)<0||
		ipcbus_create_method(bus,GUI_SESSION_PATH,"Logout",desktop_session_on_logout,NULL)<0||
		ipcbus_create_method(bus,GUI_SESSION_PATH,"Continue",desktop_session_on_continue,NULL)<0||
		ipcbus_create_method(bus,GUI_SESSION_PATH,"Shown",desktop_session_on_shown,NULL)<0||
		ipcbus_create_method(bus,GUI_SESSION_PATH,"RegisterWindow",
			desktop_session_on_register_window,session)<0||
		ipcbus_create_method(bus,GUI_SESSION_PATH,"UnregisterWindow",
			desktop_session_on_unregister_window,session)<0||
		ipcbus_create_method(bus,GUI_SESSION_PATH,"MoveWindowPrepare",
			desktop_session_on_move_window_prepare,session)<0||
		ipcbus_create_method(bus,GUI_SESSION_PATH,"MoveWindowCommit",
			desktop_session_on_move_window_commit,session)<0||
		ipcbus_create_method(bus,GUI_SESSION_PATH,"MoveWindowAbort",
			desktop_session_on_move_window_abort,session)<0||
		ipcbus_create_method(bus,GUI_SESSION_PATH,"MoveWindowStatus",
			desktop_session_on_move_window_status,session)<0||
		ipcbus_create_method(bus,GUI_SESSION_PATH,"SetWorkspace",
			desktop_session_on_workspace,session)<0||
		desktop_session_rehome_open(session,bus)<0||
		ipcbus_set_mode(bus,0444)<0||
		(desktop_session_shown_property=ipcbus_create_property(
			bus,GUI_SESSION_PATH,"DesktopShown",0,initial,NULL,NULL
		))<0||
		(desktop_session_topology_property=ipcbus_create_property_writer(
			bus,GUI_SESSION_PATH,"Topology",IPCBUS_PROP_READONLY,&topology,NULL,NULL
		))<0||
		(desktop_session_windows_property=ipcbus_create_property_writer(
			bus,GUI_SESSION_PATH,"Windows",IPCBUS_PROP_READONLY,&windows,NULL,NULL
		))<0||
		(desktop_session_state_channel=ipcbus_create_channel(
			bus,GUI_SESSION_PATH,"desktop-session"
		))<0||ipcbus_chmod(desktop_session_shown_property,0444)<0||
		desktop_saved_state_open(&desktop_session_saved_state,bus)<0){
		saved=errno;
		desktop_activity_bus_close(&desktop_session_activity_bus);
		desktop_activity_session_destroy(desktop_session_activity);
		desktop_session_activity=NULL;
		gui_activity_catalog_clear(&desktop_session_catalog);
		desktop_session_identity_bus=-1;
		desktop_saved_state_close(&desktop_session_saved_state);
		desktop_activity_wm_cache_close(&desktop_session_wm_cache);
		ipcbus_writer_fini(&topology);
		ipcbus_writer_fini(&windows);
		ipcbus_value_free(initial);
		(void)ipcbus_destroy(bus);
		desktop_session_shown_property=-1;
		desktop_session_topology_property=-1;
		desktop_session_windows_property=-1;
		desktop_session_state_channel=-1;
		errno=saved;
		return -1;
	}
#ifdef CONFIG_SELFTEST
	test_app=ipcbus_create_method(bus,GUI_SESSION_PATH,"TestAppRead",
		desktop_session_on_test_app,NULL);
	if(test_app<0||ipcbus_chmod(test_app,0777)<0){
		saved=errno;
		desktop_activity_bus_close(&desktop_session_activity_bus);
		desktop_activity_session_destroy(desktop_session_activity);
		desktop_session_activity=NULL;
		gui_activity_catalog_clear(&desktop_session_catalog);
		desktop_session_identity_bus=-1;
		desktop_saved_state_close(&desktop_session_saved_state);
		desktop_activity_wm_cache_close(&desktop_session_wm_cache);
		ipcbus_writer_fini(&topology);
		ipcbus_writer_fini(&windows);
		ipcbus_value_free(initial);
		(void)ipcbus_destroy(bus);
		desktop_session_shown_property=-1;
		desktop_session_topology_property=-1;
		desktop_session_windows_property=-1;
		desktop_session_state_channel=-1;
		errno=saved;
		return -1;
	}
#endif
	ipcbus_writer_fini(&topology);
	ipcbus_writer_fini(&windows);
	ipcbus_value_free(initial);
	return bus;
}

static void desktop_session_bus_close(int bus){
	if(bus<0)return;
	desktop_saved_state_close(&desktop_session_saved_state);
	desktop_activity_bus_close(&desktop_session_activity_bus);
	desktop_activity_wm_cache_close(&desktop_session_wm_cache);
	desktop_activity_session_destroy(desktop_session_activity);
	desktop_session_activity=NULL;
	gui_activity_catalog_clear(&desktop_session_catalog);
	desktop_session_identity_bus=-1;
	(void)ipcbus_destroy(bus);
}

static desktop_session*desktop_session_active;
static bool desktop_session_images_up;
static bool desktop_session_outputs_pending;

static void desktop_session_apply_smoke_options(
	desktop_session_options*options
)
{
#ifdef CONFIG_SELFTEST
	const char *marker;
#endif

	if (!options)
		return;
#ifdef CONFIG_SELFTEST
	marker = getenv("AUX_DESKTOP_SESSION_SHELL_INPUT_FILE");
	if (marker && marker[0] && access(marker, F_OK) == 0) {
		options->once = true;
		options->no_notifications = true;
		options->no_assistive = true;
		options->no_images = true;
		options->exercise_launcher = true;
		options->bootmenu = false;
		memcpy(options->mode, "mobile", sizeof("mobile"));
		return;
	}
	marker = getenv("AUX_DESKTOP_SESSION_SMOKE_FILE");
	if (!marker || !marker[0] || access(marker, F_OK) < 0)
		return;
	options->once = true;
	options->no_notifications = true;
	options->no_assistive = true;
	options->no_images = true;
	options->exercise_handheld = true;
	options->bootmenu = false;
	memcpy(options->mode, "handheld", sizeof("handheld"));
#endif
}

static int desktop_session_authorize(
	void*opaque,const char*path,pid_t child,const char*method
){
	ipcbus_result result={.timeout_ms=150};
	ipcbus_writer writer;
	int fd,r,saved;
	(void)opaque;
	if(desktop_session_main_bus<0){errno=ENOTCONN;return -1;}
	if((fd=pidfd_open(child,0))<0)return -1;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"tgid");
	ipcbus_write_int(&writer,child);
	ipcbus_write_key(&writer,"process");
	ipcbus_write_fd(&writer,fd);
	ipcbus_write_map_end(&writer);
	r=ipcbus_call_method_writer(desktop_session_main_bus,path,method,&writer,&result);
	saved=errno;
	if(!r){
		saved=-result.status;
		r=saved?-1:0;
		ipcbus_result_release(desktop_session_main_bus,&result);
	}
	ipcbus_writer_fini(&writer);
	close(fd);
	errno=saved;
	return r;
}

static int desktop_session_authorize_shell(void*opaque,const char*path,pid_t child){
	return desktop_session_authorize(opaque,path,child,"AuthorizeShell");
}

static int desktop_session_authorize_touchpad(void*opaque,const char*path,pid_t child){
	return desktop_session_authorize(opaque,path,child,"AuthorizeTouchpad");
}

/* The shell a root session runs is a child of it, and so in the unit's own group: no application is. */
static bool desktop_session_from_shell(int bus,const ipcbus_message*message,const char*display){
	if(!geteuid())return message&&!message->uid&&ipcbus_peer_in_unit(bus,message,"desktop-session");
	return ipcbus_peer_display_component(bus,message,"desktop-session",display,"shell");
}

static int32_t desktop_session_on_launch_app(int bus,ipcbus_call*call,
	const ipcbus_message*message,void*userdata){
	desktop_session_launch_context*context=userdata;
	ipcbus_writer request,response;
	ipcbus_result reply={0};
	const char*app;
	int proxy=-1,result;
	int64_t pid,handle;
	if(!context||!desktop_session_from_shell(bus,message,context->display))
		return ipcbus_reply_error(call,-EACCES,
			DESKTOP_SESSION_ERROR "AccessDenied",strerror(EACCES));
	/* The bus is still answered while the programs end. */
	if(!desktop_session_active||desktop_session_active->stopping)
		return ipcbus_reply_error(call,-ECANCELED,
			DESKTOP_SESSION_ERROR "Canceled",strerror(ECANCELED));
	app=ipcbus_view_string(ipcbus_view_get(message->value,"app"),NULL);
	if(!app||ipcbus_view_count(message->value)!=1||!gui_app_registry_id_valid(app))
		return ipcbus_reply_error(call,-EINVAL,
			DESKTOP_SESSION_ERROR "InvalidArguments",strerror(EINVAL));
	if((proxy=ipcbus_create())<0)return -errno;
	ipcbus_writer_init(&request,NULL,0);
	ipcbus_write_map_begin(&request);
	ipcbus_write_key(&request,"role");ipcbus_write_string(&request,"app");
	ipcbus_write_key(&request,"display");ipcbus_write_string(&request,context->display);
	ipcbus_write_key(&request,"app");ipcbus_write_string(&request,app);
	ipcbus_write_map_end(&request);
	if(request.error)result=-request.error;
	else if(ipcbus_call_method_writer(proxy,"/system/esysmgr","SpawnDelegated",
		&request,&reply)<0)result=-errno;
	else result=reply.status<0?-reply.status:0;
	ipcbus_writer_fini(&request);
	if(result){
		ipcbus_result_release(proxy,&reply);ipcbus_destroy(proxy);
		return ipcbus_reply_error(call,-result,
			DESKTOP_SESSION_ERROR "LaunchFailed",strerror(result));
	}
	/* The handle is 0 when an app started elsewhere took the launch. */
	if(!ipcbus_view_int(ipcbus_view_get(reply.value,"pid"),&pid)||
		!ipcbus_view_int(ipcbus_view_get(reply.value,"handle"),&handle)||
		pid<=0||handle<0){
		ipcbus_result_release(proxy,&reply);ipcbus_destroy(proxy);
		return ipcbus_reply_error(call,-EPROTO,
			DESKTOP_SESSION_ERROR "LaunchFailed",strerror(EPROTO));
	}
	ipcbus_result_release(proxy,&reply);
	ipcbus_destroy(proxy);
	ipcbus_writer_init(&response,NULL,0);
	ipcbus_write_map_begin(&response);
	ipcbus_write_key(&response,"pid");ipcbus_write_int(&response,pid);
	ipcbus_write_key(&response,"handle");ipcbus_write_int(&response,handle);
	ipcbus_write_map_end(&response);
	if(response.error){
		result=response.error;ipcbus_writer_fini(&response);return -result;
	}
	result=ipcbus_reply_writer(call,0,&response)<0?-errno:0;
	ipcbus_writer_fini(&response);
	return result;
}

static pid_t desktop_session_posix_spawn_delegated(
	void*opaque,const char*role,const char*display,char*const args[],uint64_t*handle
){
	ipcbus_writer writer;
	ipcbus_result reply={0};
	int64_t pid_value,handle_value;
	const char*log=getenv("AUX_ACCESSIBILITY_LOG");
	int result,output=-1;
	(void)opaque;
	if(desktop_session_main_bus<0||!role||!display||!handle){errno=EINVAL;return -1;}
	/* The service manager starts it, so it is handed the log it would have been given here. */
	if(!strcmp(role,"assistive")&&log&&log[0]&&
		(output=open(log,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0600))<0){
		static bool warned;
		if(!warned)aux_log(AUX_LOG_WARN,"desktop-session","assistive log %s: %s",log,strerror(errno));
		warned=true;
	}
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"role");ipcbus_write_string(&writer,role);
	ipcbus_write_key(&writer,"display");ipcbus_write_string(&writer,display);
	if(args&&args[0]){
		ipcbus_write_key(&writer,"args");
		ipcbus_write_array_begin(&writer);
		for(size_t index=0;args[index];index++)ipcbus_write_string(&writer,args[index]);
		ipcbus_write_array_end(&writer);
	}
	if(output>=0){
		ipcbus_write_key(&writer,"output");
		ipcbus_write_fd(&writer,output);
	}
	ipcbus_write_map_end(&writer);
	if(writer.error){errno=writer.error;result=-1;}
	else result=ipcbus_call_method_writer(desktop_session_main_bus,
		"/system/esysmgr","SpawnDelegated",&writer,&reply);
	int saved=errno;
	ipcbus_writer_fini(&writer);
	if(output>=0)close(output);
	errno=saved;
	if(result<0){return -1;}
	if(reply.status<0){errno=-reply.status;ipcbus_result_release(desktop_session_main_bus,&reply);return -1;}
	if(!ipcbus_view_int(ipcbus_view_get(reply.value,"pid"),&pid_value)||
		!ipcbus_view_int(ipcbus_view_get(reply.value,"handle"),&handle_value)||
		pid_value<=0||handle_value<=0||pid_value>INT_MAX){
		ipcbus_result_release(desktop_session_main_bus,&reply);
		errno=EPROTO;
		return -1;
	}
	*handle=(uint64_t)handle_value;
	ipcbus_result_release(desktop_session_main_bus,&reply);
	return (pid_t)pid_value;
}

static int desktop_session_posix_signal_delegated(
	void*opaque,uint64_t handle,int signal_number
){
	ipcbus_writer writer;
	ipcbus_result reply={0};
	int result;
	(void)opaque;
	if(desktop_session_main_bus<0||!handle||signal_number<=0){errno=EINVAL;return -1;}
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	ipcbus_write_key(&writer,"handle");ipcbus_write_int(&writer,(int64_t)handle);
	ipcbus_write_key(&writer,"signal");ipcbus_write_int(&writer,signal_number);
	ipcbus_write_map_end(&writer);
	if(writer.error){errno=writer.error;ipcbus_writer_fini(&writer);return -1;}
	result=ipcbus_call_method_writer(desktop_session_main_bus,
		"/system/esysmgr","SignalDelegated",&writer,&reply);
	ipcbus_writer_fini(&writer);
	if(result<0)return -1;
	if(reply.status<0){errno=-reply.status;result=-1;}
	else result=0;
	ipcbus_result_release(desktop_session_main_bus,&reply);
	return result;
}

static void desktop_session_delegated_watch(
	int bus,int watch,const ipcbus_message*message,void*userdata
){
	int64_t handle,status;
	(void)bus;(void)watch;(void)userdata;
	if(!message||!desktop_session_active)return;
	if(message->type==IPCBUS_MSG_LOST||message->type==IPCBUS_MSG_HANGUP){
		if(desktop_session_delegated_lost(desktop_session_active)<0)
			aux_log(AUX_LOG_ERR,"desktop-session","delegated events: %s",strerror(errno));
		return;
	}
	if(message->type!=IPCBUS_MSG_EVENT)return;
	if(!ipcbus_view_int(ipcbus_view_get(message->value,"handle"),&handle)||
		!ipcbus_view_int(ipcbus_view_get(message->value,"status"),&status)||
		handle<=0)return;
	(void)desktop_session_delegated_exit(
		desktop_session_active,(uint64_t)handle,(int)status
	);
}

static void desktop_session_outputs_watch(int bus,int watch,const ipcbus_message*message,void*userdata){
	(void)bus,(void)watch,(void)userdata;
	aux_log(AUX_LOG_DEBUG,"desktop-session","output event type=%d",message->type);
	if(message->type==IPCBUS_MSG_UP||message->type==IPCBUS_MSG_EVENT||
		message->type==IPCBUS_MSG_LOST)desktop_session_outputs_pending=true;
}

/* imaged's methods came on the bus: the wait ends, and what waited for it starts. */
static void desktop_session_images_watch(int bus,int watch,const ipcbus_message*message,void*userdata){
	(void)bus,(void)watch,(void)userdata;
	if(message->type==IPCBUS_MSG_UP)desktop_session_images_up=true;
	else if(message->type==IPCBUS_MSG_HANGUP)desktop_session_images_up=false;
}

static bool desktop_session_posix_ready(void*opaque,enum desktop_session_service_id id){
	ipcbus_result listing={0};
	bool served;
	(void)opaque;
	if(id!=DESKTOP_SESSION_SERVICE_IMAGES||desktop_session_images_up)return true;
	/* Without a bus to ask, nothing waits. */
	if(desktop_session_main_bus<0)return true;
	if(ipcbus_list(desktop_session_main_bus,IMAGED_BUS_PATH,&listing)<0)return false;
	served=listing.status>=0&&ipcbus_view_count(listing.value)>0;
	ipcbus_result_release(desktop_session_main_bus,&listing);
	return served;
}

/* The manager at wm_path, the process pid, published that it holds its output. */
static bool desktop_session_posix_wm_ready(void*opaque,const char*wm_path,
	pid_t pid){
	(void)opaque;
	/* Without a bus to ask, nothing waits. */
	if(desktop_session_main_bus<0)return true;
	return desktop_session_wm_ready_on_bus(desktop_session_main_bus,wm_path,pid);
}

/* The bus failed: only signals and the time end a wait from then on. */
static bool desktop_session_bus_lost;

/*
 * Until something happens the next step has to look at: a child or an owner of
 * windows ends, a message or a signal comes. No longer than milliseconds, for
 * as long as it takes with -1. What came on the bus is answered.
 */
static int desktop_session_wait(int milliseconds){
	struct pollfd fds[1U+DESKTOP_MULTIMON_MAX_WINDOWS+DESKTOP_SESSION_WINDOWS_MAX];
	struct timespec time;
	desktop_session*session=desktop_session_active;
	const int bus=desktop_session_bus_lost?-1:desktop_session_main_bus;
	const nfds_t owners=session?(nfds_t)session->owner_watch_count:0;
	const nfds_t windows=session?(nfds_t)session->windows.count:0;
	int limit;
	/* One without a bus is passed over. */
	fds[0]=(struct pollfd){.fd=bus,.events=POLLIN};
	for(nfds_t index=0;index<owners;index++)
		fds[1U+index]=(struct pollfd){.fd=session->owner_watches[index].pidfd,.events=POLLIN};
	for(nfds_t index=0;index<windows;index++)
		fds[1U+owners+index]=(struct pollfd){.fd=session->windows.items[index].pidfd,.events=POLLIN};
	/* A call of ours that runs out of time is failed by ipcbus_poll. */
	if(bus>=0&&(limit=ipcbus_timeout(bus))>=0&&(milliseconds<0||limit<milliseconds))
		milliseconds=limit;
	time=(struct timespec){
		.tv_sec=(time_t)(milliseconds/1000),
		.tv_nsec=(int64_t)(milliseconds%1000)*1000000,
	};
	if(ppoll(fds,1U+owners+windows,milliseconds<0?NULL:&time,&desktop_session_unblocked)<0)
		return errno==EINTR?0:-1;
	/* Each takes the last one's place, which was seen to already. */
	for(nfds_t index=owners;index;index--)
		if(fds[index].revents)desktop_session_owner_gone(session,index-1U);
	for(nfds_t index=windows;index;index--)
		if(fds[owners+index].revents)desktop_session_windows_remove(&session->windows,index-1U);
	if(bus<0)return 0;
	if(fds[0].revents&&!(fds[0].revents&POLLIN))errno=ECONNRESET;
	else if(ipcbus_poll(bus,0)>=0||errno==EINTR)return 0;
	desktop_session_bus_lost=true;
	return -1;
}

static int desktop_session_posix_wait_ms(void*opaque,unsigned milliseconds){
	(void)opaque;
	return desktop_session_wait(milliseconds>INT_MAX?INT_MAX:(int)milliseconds);
}

static const desktop_session_process_ops desktop_session_posix_process={
	.spawn_delegated=desktop_session_posix_spawn_delegated,
	.spawn=desktop_session_posix_spawn,
	.wait=desktop_session_posix_wait,
	.signal_group=desktop_session_posix_signal_group,
	.signal_delegated=desktop_session_posix_signal_delegated,
	.ready=desktop_session_posix_ready,
	.wm_ready=desktop_session_posix_wm_ready,
	.authorize_shell=desktop_session_authorize_shell,
	.authorize_touchpad=desktop_session_authorize_touchpad,
};

static const desktop_session_clock_ops desktop_session_posix_clock={
	.now_ms=desktop_session_posix_now,
	.wait_ms=desktop_session_posix_wait_ms,
};

int desktop_session_main(int argc,char**argv){
	static desktop_session_options options;
	static desktop_session session;
	desktop_session_process_ops process=desktop_session_posix_process;
	int parsed,result,bus,timeout;
	uint64_t now;
	bool automatic;
	/* The components of a session that is root are its own children. */
	if(!geteuid())process.spawn_delegated=NULL;
	aux_boot_milestone("boot progress: desktop session entered");
	desktop_session_options_init(&options);
	parsed=desktop_session_options_parse(argc,argv,&options);
	if(parsed>0){
		desktop_session_options_usage(argv[0]);
		desktop_session_options_destroy(&options);
		return 0;
	}
	if(parsed<0){
		aux_log(AUX_LOG_ERR,"desktop-session","invalid options");
		desktop_session_options_usage(argv[0]);
		desktop_session_options_destroy(&options);
		return 2;
	}
	desktop_session_apply_smoke_options(&options);
	desktop_session_check_bootmenu(&options,DESKTOP_SESSION_BOOTMENU_APP);
	automatic=!options.display_count;
	options.supervisor_pid=getpid();
	if(desktop_session_take_signals()<0){
		aux_log(AUX_LOG_ERR,"desktop-session","signal: %s",strerror(errno));
		desktop_session_options_destroy(&options);
		return 1;
	}
	/* Before the programs start, so they find the session there. */
	bus=desktop_session_bus_open(&session);
	if(bus<0&&getenv("ESYSMGR_BUS_FD")){
		aux_log(AUX_LOG_ERR,"desktop-session","bus: %s",strerror(errno));
		desktop_session_options_destroy(&options);
		return 1;
	}
	if(bus<0)
		aux_log(AUX_LOG_WARN,"desktop-session","bus: %s",strerror(errno));
	else if(ipcbus_watch_method(bus,IMAGED_BUS_PATH,"Icon",desktop_session_images_watch,NULL)<0)
		aux_log(AUX_LOG_WARN,"desktop-session","watch imaged: %s",strerror(errno));
	desktop_session_main_bus=bus;
	/* Subscribe before the snapshot so publication during discovery is replayed. */
	if(automatic&&(bus<0||ipcbus_subscribe(bus,"/kernel/window","OutputsChanged",
		desktop_session_outputs_watch,NULL)<0)){
		aux_log(AUX_LOG_ERR,"desktop-session","watch outputs: %s",strerror(errno));
		desktop_session_bus_close(bus);
		desktop_session_options_destroy(&options);
		return 1;
	}
	aux_boot_milestone("boot progress: desktop discovering displays");
	if(desktop_session_discover_displays(&options,NULL,NULL)<0){
		aux_log(AUX_LOG_ERR,"desktop-session","discover displays: %s",strerror(errno));
		desktop_session_bus_close(bus);
		desktop_session_options_destroy(&options);
		return 1;
	}
	if(bus>=0&&ipcbus_set_mode(bus,0510)<0){
		aux_log(AUX_LOG_ERR,"desktop-session","LaunchApp mode: %s",strerror(errno));
		(void)ipcbus_destroy(bus);
		desktop_session_options_destroy(&options);
		return 1;
	}
	aux_boot_milestone("boot progress: desktop discovered displays");
	if(desktop_session_init(
		&session,&options,&process,
		&desktop_session_posix_clock,NULL
	)<0){
		aux_log(AUX_LOG_ERR,"desktop-session","start: %s",strerror(errno));
		desktop_session_bus_close(bus);
		desktop_session_destroy(&session);
		desktop_session_options_destroy(&options);
		return 1;
	}
	if(desktop_session_sync_multimon(&session)<0){
		aux_log(AUX_LOG_ERR,"desktop-session","topology: %s",strerror(errno));
		if(bus>=0)(void)ipcbus_destroy(bus);
		desktop_session_destroy(&session);
		desktop_session_options_destroy(&options);
		return 1;
	}
	desktop_session_active=&session;
	if(bus>=0&&ipcbus_subscribe(bus,"/system/esysmgr","DelegatedChanged",
		desktop_session_delegated_watch,NULL)<0){
		aux_log(AUX_LOG_ERR,"desktop-session","delegated events: %s",strerror(errno));
		(void)desktop_session_shutdown(&session);
		(void)ipcbus_destroy(bus);desktop_session_main_bus=-1;
		desktop_session_active=NULL;
		desktop_session_destroy(&session);
		desktop_session_options_destroy(&options);
		return 1;
	}
	(void)desktop_session_publish_multimon(&session);
	if(bus>=0&&desktop_session_publish_launch_methods(
		bus,options.displays,options.display_count,desktop_session_on_launch_app
	)<0){
		aux_log(AUX_LOG_ERR,"desktop-session","LaunchApp: %s",strerror(errno));
		(void)desktop_session_shutdown(&session);
		desktop_session_launch_contexts_close();
		(void)ipcbus_destroy(bus);
		desktop_session_active=NULL;
		desktop_session_destroy(&session);
		desktop_session_options_destroy(&options);
		return 1;
	}
	aux_boot_milestone("boot progress: desktop starting supervised programs");
	if(desktop_session_start(&session)<0){
		aux_log(AUX_LOG_ERR,"desktop-session","start: %s",strerror(errno));
		(void)desktop_session_shutdown(&session);
		desktop_session_bus_close(bus);
		desktop_session_active=NULL;
		desktop_session_destroy(&session);
		desktop_session_options_destroy(&options);
		return 1;
	}
	aux_boot_milestone("boot progress: desktop supervisor running");
	while(desktop_session_running(&session)){
		if(desktop_session_received_signal){
			desktop_session_request_stop(&session,desktop_session_received_signal);
			desktop_session_received_signal=0;
		}
		if(desktop_session_menu_continued){
			desktop_session_continue_menu(&session);
			desktop_session_menu_continued=0;
		}
		if(!session.stopping&&desktop_session_outputs_pending){
			aux_log(AUX_LOG_DEBUG,"desktop-session","refreshing outputs before=%zu",
				options.display_count);
			desktop_session_outputs_pending=false;
			if(desktop_session_refresh_displays(&options,NULL,NULL)<0||
				desktop_session_sync_multimon(&session)<0||
				desktop_session_update_displays(&session)<0){
				aux_log(AUX_LOG_ERR,"desktop-session","update outputs: %s",strerror(errno));
				desktop_session_request_stop(&session,SIGTERM);
				break;
			}
			aux_log(AUX_LOG_DEBUG,"desktop-session","refreshed outputs after=%zu",
				options.display_count);
			if(bus>=0&&desktop_session_publish_launch_methods(
				bus,options.displays,options.display_count,desktop_session_on_launch_app
			)<0)aux_log(AUX_LOG_WARN,"desktop-session","LaunchApp: %s",strerror(errno));
		}
		if(desktop_session_step(&session)<0){
			aux_log(AUX_LOG_ERR,"desktop-session","supervise: %s",strerror(errno));
			desktop_session_request_stop(&session,SIGTERM);
			break;
		}
		if(session.stopping)break;
		desktop_session_owner_watches_prune(&session);
		desktop_session_watch_managers(&session);
		if(!desktop_session_posix_now(NULL,&now))desktop_session_wake_at(&session,
			desktop_session_rehome_step(&desktop_session_rehoming,&session.windows,&options,now));
		if(desktop_session_timeout(&session,&timeout)<0||desktop_session_wait(timeout)<0){
			aux_log(AUX_LOG_ERR,"desktop-session","wait: %s",strerror(errno));
			desktop_session_request_stop(&session,SIGTERM);
			break;
		}
	}
	desktop_session_rehome_clear(&desktop_session_rehoming);
	result=desktop_session_shutdown(&session);
	desktop_session_launch_contexts_close();
	desktop_session_bus_close(bus);
	desktop_session_active=NULL;
	desktop_session_destroy(&session);
	desktop_session_options_destroy(&options);
	return result<0?1:result;
}
