/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include<gui/css.h>
#include<gui/lvgl-app-host.h>
#include<gui/wm-client.h>
#include"window-fake.h"
#include<dlfcn.h>
#include<errno.h>
#include<pthread.h>
#include<stdio.h>
#include<string.h>
#include<time.h>

typedef struct app_host_test{
	window_fake*fake;
	bool sent,committed,completed,back_called,tick,consumed;
	bool pause_test,paused;
	unsigned complete_count;
	lv_obj_t*label;
	bool close_test;
	unsigned close_asked,kept;
	bool styled,style_kept;
	/* The output goes with the first frame; how many frames and builds there were, and when it began. */
	bool lose_test;
	volatile bool gone;
	unsigned frames,builds;
	/* How many windows its next output refuses. */
	volatile unsigned refuse_creates;
	time_t began;
	char text[16];
	struct app_host_session*session;
}app_host_test;

/* The session's side: what it says to the first questions, and what it heard. */
typedef struct app_host_session{
	app_host_test*test;
	int bus;
	pthread_t thread;
	volatile bool stop;
	bool refuse;
	/* Each question waits for so many turns of 20 ms before it is answered. */
	unsigned held_turns;
	ipcbus_call*held;
	volatile unsigned asks,told,forgot;
	int64_t asked_birth,told_birth,told_now;
}app_host_session;

extern const char*aux_lv_rehome_path;

static window_fake app_host_fake;
static unsigned show_calls,visible_refused;

/* Stand in for libgui's own: a manager that cannot show the window. */
int gui_wm_client_show(const char*path,uint32_t window_id){
	(void)path,(void)window_id;
	show_calls++;
	errno=ENOSPC;
	return -1;
}

/* The kernel refuses an App that shows itself under a manager. */
int gui_window_client_set_visible(gui_window_client*client,bool visible,uint64_t cookie){
	static int(*real)(gui_window_client*,bool,uint64_t);
	if(visible&&show_calls){
		visible_refused++;
		errno=EBUSY;
		return -1;
	}
	if(!real){
		void*library=dlopen("libgui.so",RTLD_NOW|RTLD_LOCAL);
		if(library)real=(int(*)(gui_window_client*,bool,uint64_t))
			dlsym(library,"gui_window_client_set_visible");
		if(!real){
			errno=ENOSYS;
			return -1;
		}
	}
	return real(client,visible,cookie);
}

static bool label_styled(const app_host_test*test){
	lv_color_t color=lv_obj_get_style_text_color(test->label,LV_PART_MAIN);
	return color.red==0x12&&color.green==0x34&&color.blue==0x56;
}

static void build(lv_obj_t*screen,void*opaque){
	static const char css[]="#title{color:#123456;}";
	app_host_test*test=opaque;
	aux_css_sheet*sheet=aux_css_parse(css,sizeof(css)-1,"<apphost.css>",NULL);
	test->builds++;
	test->label=lv_label_create(screen);
	lv_label_set_text(test->label,"Gesture apphost");
	/* As an application of XML and CSS builds its screen. */
	test->styled=sheet&&aux_css_set_name(test->label,"title")==0&&
		aux_css_apply(sheet,test->label)==0&&label_styled(test);
	aux_css_free(sheet);
}

static void send_close_request(window_fake*fake){
	window_fake_events(fake,&(struct window_event){
		.version=WINDOW_ABI_VERSION,
		.type=WINDOW_EVENT_CLOSE_REQUEST,
		.flags=WINDOW_EVENT_HAS_TARGET,
		.window_id=fake->info.id,
	},1);
}

static void present(uint64_t frame,void*opaque){
	app_host_test*test=opaque;
	(void)frame;
	test->frames++;
	if(test->lose_test){
		if(test->frames>1){
			(void)strlcpy(test->text,lv_label_get_text(test->label),sizeof(test->text));
			return;
		}
		lv_label_set_text(test->label,"Typed");
		test->gone=true;
		window_fake_events(test->fake,&(struct window_event){
			.version=WINDOW_ABI_VERSION,.type=WINDOW_EVENT_DESTROYED,
			.flags=WINDOW_EVENT_HAS_TARGET,.window_id=test->fake->info.id,
		},1);
		return;
	}
	if(test->sent){
		if(test->pause_test&&test->fake->listener&&
			test->fake->listener->activity==WINDOW_ACTIVITY_PAUSED&&!test->tick)
			aux_lv_app_request_quit();
		return;
	}
	test->sent=true;
	test->style_kept=label_styled(test);
	if(test->close_test){send_close_request(test->fake);return;}
	if(test->pause_test){
		test->fake->listener->activity=WINDOW_ACTIVITY_RESUMED;
		return;
	}
	window_fake_events(test->fake,&(struct window_event){
		.version=WINDOW_ABI_VERSION,
		.type=WINDOW_EVENT_GESTURE,
		.flags=WINDOW_EVENT_GLOBAL|WINDOW_EVENT_HAS_TARGET,
		.window_id=test->fake->info.id,
		.gesture={
			.gesture=9,.revision=test->fake->info.navigation_revision?:1,
			.action=WINDOW_GESTURE_ACTION_BACK_COMMIT,
		},
	},1);
}

static int event(const struct window_event*event,void*opaque){
	app_host_test*test=opaque;
	if(event->type==WINDOW_EVENT_GESTURE&&
		event->gesture.action==WINDOW_GESTURE_ACTION_BACK_COMMIT)
		test->committed=true;
	if(!test->pause_test)return AUX_LV_APP_EVENT_NONE;
	/* Only what an app changed is drawn again, so a redraw needs a change. */
	lv_label_set_text(test->label,"Back");
	return AUX_LV_APP_EVENT_REDRAW;
}

static int tick(void*opaque){
	app_host_test*test=opaque;
	test->tick=true;
	if(test->lose_test){
		if((test->session->told&&test->frames>1)||time(NULL)-test->began>20)aux_lv_app_request_quit();
		return 0;
	}
	if(test->completed||test->pause_test)aux_lv_app_request_quit();
	return 0;
}

static enum aux_lv_app_back_result back(void*opaque){
	app_host_test*test=opaque;
	test->back_called=true;
	return AUX_LV_APP_BACK_HANDLED;
}

/* Keeps the window once, as an app with unsaved work does. */
static bool close_request(void*opaque){
	app_host_test*test=opaque;
	return ++test->close_asked>1;
}

static int pause_during_wait(window_fake*fake,int timeout_ms){
	app_host_test*test=fake->hook_opaque;
	if(timeout_ms<=0)return 0;
	fake->wait_hook=NULL;
	if(fake->listener){
		fake->listener->activity=WINDOW_ACTIVITY_PAUSED;
		test->paused=true;
	}
	window_fake_events(fake,&(struct window_event){
		.version=WINDOW_ABI_VERSION,
		.type=WINDOW_EVENT_GESTURE,
		.flags=WINDOW_EVENT_GLOBAL|WINDOW_EVENT_HAS_TARGET,
		.window_id=fake->info.id,
		.gesture={
			.gesture=9,.revision=fake->info.navigation_revision?:1,
			.action=WINDOW_GESTURE_ACTION_BACK_COMMIT,
		},
	},1);
	return test->fake->listener?1:0;
}

static int hook(
	window_fake*fake,const char*method,ipcbus_view args,gui_window_answer*answer
){
	app_host_test*test=fake->hook_opaque;
	bool consumed;
	(void)answer;
	if(test->gone){errno=ENODEV;return -1;}
	if(test->refuse_creates&&test->frames&&!strcmp(method,"Create")){
		test->refuse_creates--;
		errno=EACCES;
		return -1;
	}
	if(!strcmp(method,"KeepOpen")){
		test->kept++;
		send_close_request(fake);
		return 0;
	}
	if(strcmp(method,"CompleteBack"))return WINDOW_FAKE_UNHANDLED;
	test->complete_count++;
	test->consumed=window_fake_arg_bool(args,"consumed",&consumed)&&consumed;
	test->completed=true;
	return 0;
}

static int run_host(app_host_test*test);

/* The answer to a held question: another output, or none for this window. */
static void session_answer(app_host_session*session){
	static const struct{const char*key;int64_t value;}place[]={
		{"display",1},{"x",30},{"y",40},{"width",192},{"height",128},
	};
	ipcbus_call*call=session->held;
	ipcbus_writer writer;
	session->held=NULL;
	if(session->refuse){
		(void)ipcbus_reply_error(call,-ENOENT,"org.auxiliaryos.Session.Error.NotFound","no such window");
		return;
	}
	session->test->fake->caps.output_index=1;
	session->test->gone=false;
	ipcbus_writer_init(&writer,NULL,0);
	ipcbus_write_map_begin(&writer);
	for(size_t i=0;i<sizeof(place)/sizeof(place[0]);i++){
		ipcbus_write_key(&writer,place[i].key);ipcbus_write_int(&writer,place[i].value);
	}
	ipcbus_write_key(&writer,"placement");ipcbus_write_string(&writer,"normal");
	ipcbus_write_map_end(&writer);
	(void)ipcbus_reply_writer(call,0,&writer);
	ipcbus_writer_fini(&writer);
}

static int32_t session_rehome(int bus,ipcbus_call*call,const ipcbus_message*message,void*opaque){
	app_host_session*session=opaque;
	(void)bus;
	(void)ipcbus_view_int(ipcbus_view_get(message->value,"birth"),&session->asked_birth);
	session->asks++;
	session->held=ipcbus_defer(call);
	session->held_turns=5;
	return 0;
}

static int32_t session_rehomed(int bus,ipcbus_call*call,const ipcbus_message*message,void*opaque){
	app_host_session*session=opaque;
	(void)bus,(void)call;
	(void)ipcbus_view_int(ipcbus_view_get(message->value,"birth"),&session->told_birth);
	(void)ipcbus_view_int(ipcbus_view_get(message->value,"now"),&session->told_now);
	session->told++;
	return 0;
}

static int32_t session_forget(int bus,ipcbus_call*call,const ipcbus_message*message,void*opaque){
	app_host_session*session=opaque;
	(void)bus,(void)call,(void)message;
	session->forgot++;
	return 0;
}

static void*session_loop(void*opaque){
	app_host_session*session=opaque;
	while(!session->stop){
		if(ipcbus_poll(session->bus,20)<0&&errno!=EINTR)break;
		if(session->held&&!session->held_turns--)session_answer(session);
	}
	return NULL;
}

/* An application whose output goes, with a session that has a place for it or none. */
static bool lost_output(bool refuse){
	app_host_test test={.fake=&app_host_fake,.lose_test=true,.began=time(NULL)};
	app_host_session session={.test=&test,.refuse=refuse};
	/* What the fake makes of its first window, and of the next. */
	const int64_t first=1001,next=1002;
	bool good;
	int r;
	test.session=&session;
	window_fake_init(test.fake,192,128);
	test.fake->hook=hook;
	test.fake->hook_opaque=&test;
	aux_lv_rehome_path="/test/app-host/session";
	if((session.bus=ipcbus_create())<0||
		ipcbus_create_method(session.bus,aux_lv_rehome_path,"Rehome",session_rehome,&session)<0||
		ipcbus_create_method(session.bus,aux_lv_rehome_path,"Rehomed",session_rehomed,&session)<0||
		ipcbus_create_method(session.bus,aux_lv_rehome_path,"Forget",session_forget,&session)<0||
		pthread_create(&session.thread,NULL,session_loop,&session)){
		printf("FAIL: a session to ask: %s\n",strerror(errno));
		return false;
	}
	/* The first place it is given does not take it. */
	if(!refuse)test.refuse_creates=1;
	r=run_host(&test);
	session.stop=true;
	(void)pthread_join(session.thread,NULL);
	(void)ipcbus_destroy(session.bus);
	good=refuse?r==0&&session.asks==1&&!session.told&&test.fake->creates==1&&test.frames==1:
		r==0&&session.asks==2&&session.told==1&&session.asked_birth==first&&
		session.told_birth==first&&session.told_now==next&&
		test.fake->creates==2&&test.fake->info.x==30&&test.fake->info.y==40&&
		!strcmp(test.fake->path,"/kernel/window/1")&&test.frames>1&&test.builds==1&&!strcmp(test.text,"Typed");
	if(!good)printf("FAIL: apphost %s (run=%d, asks=%u, told=%u, birth=%lld/%lld/%lld, creates=%u, "
		"at=%lld,%lld, path=%s, frames=%u, builds=%u, text=%s)\n",
		refuse?"without a place to go":"on another output",r,session.asks,session.told,
		(long long)session.asked_birth,(long long)session.told_birth,(long long)session.told_now,
		test.fake->creates,(long long)test.fake->info.x,(long long)test.fake->info.y,
		test.fake->path,test.frames,test.builds,test.text);
	window_fake_fini(test.fake);
	return good;
}

static int run_host(app_host_test*test){
	return aux_lv_app_run(&(struct aux_lv_app_host){
		.title="Gesture apphost",.width=192,.height=128,.fullscreen=true,
		.dpi=test->lose_test?160U:0U,
		.build=build,.present=present,.event=event,.back=back,.tick=tick,
		.close_request=test->close_test?close_request:NULL,
		.window_ops=&window_fake_ops,.window_ops_opaque=test->fake,.opaque=test,
	});
}

int main(void){
	app_host_test test={0};
	int r;
	test.fake=&app_host_fake;
	window_fake_init(test.fake,192,128);
	test.fake->hook=hook;
	test.fake->hook_opaque=&test;
	r=run_host(&test);
	window_fake_fini(test.fake);
	if(r<0||!test.sent||!test.committed||!test.back_called||
		test.complete_count!=1||!test.consumed){
		printf("FAIL: apphost Back fixture (run=%d, sent=%d, commit=%d, back=%d, complete=%u, consumed=%d)\n",
			r,test.sent,test.committed,test.back_called,test.complete_count,test.consumed);
		return 1;
	}
	if(!test.tick){puts("FAIL: apphost runs its tick callback");return 1;}
	if(!test.styled||!test.style_kept){
		printf("FAIL: the theme leaves an application's own CSS (built=%d, shown=%d)\n",
			test.styled,test.style_kept);
		return 1;
	}
	test=(app_host_test){.fake=&app_host_fake,.pause_test=true};
	window_fake_init(test.fake,192,128);
	test.fake->hook=hook;
	test.fake->hook_opaque=&test;
	test.fake->wait_hook=pause_during_wait;
	r=run_host(&test);
	window_fake_fini(test.fake);
	if(r<0||!test.sent||!test.paused||!test.committed||!test.back_called||
		test.complete_count!=1||!test.consumed||test.tick){
		printf("FAIL: paused apphost tick policy (run=%d, sent=%d, paused=%d, commit=%d, back=%d, complete=%u, consumed=%d, tick=%d)\n",
			r,test.sent,test.paused,test.committed,test.back_called,test.complete_count,
			test.consumed,test.tick);
		return 1;
	}
	test=(app_host_test){.fake=&app_host_fake,.close_test=true};
	window_fake_init(test.fake,192,128);
	test.fake->hook=hook;
	test.fake->hook_opaque=&test;
	r=run_host(&test);
	window_fake_fini(test.fake);
	if(r!=0||test.close_asked!=2||test.kept!=1){
		printf("FAIL: apphost close request (run=%d, asked=%u, kept=%u)\n",r,test.close_asked,test.kept);
		return 1;
	}
	puts("gui-app-host selftest: Back gesture completes through the host");
	if(!lost_output(false)||!lost_output(true))return 1;
	puts("gui-app-host selftest: an application goes on where the session says");
	/* On a window of the kernel's, as only those are shown by a manager. */
	errno=0;
	r=aux_lv_app_run(&(struct aux_lv_app_host){
		.title="Refused apphost",.width=192,.height=128,.once=true,.build=build,.opaque=&test,
	});
	if(r>=0||errno!=ENOSPC||show_calls!=1||visible_refused!=1){
		printf("FAIL: a refused Show (run=%d, errno=%d, shows=%u, refused=%u)\n",
			r,errno,show_calls,visible_refused);
		return 1;
	}
	puts("gui-app-host selftest: a refused Show tells the manager's error");
	return 0;
}
