/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"../rehome.h"
#include<errno.h>
#include<stdio.h>
#include<string.h>

extern unsigned desktop_session_rehome_selftest(void);

static unsigned failures;

typedef struct rehome_mock{
	bool ready;
	unsigned scope;
	int where_error,move_error;
	unsigned locks,moves,answers,news;
	unsigned from,to;
	uint64_t ticket;
	void*call;
	int error;
	bool placed;
	desktop_session_rehome_place place;
	enum desktop_session_rehome_news last;
}rehome_mock;

static void rehome_check(bool condition,const char*message){
	if(condition)return;
	failures++;
	printf("FAIL: %s\n",message);
}

static bool mock_ready(void*opaque,const desktop_session_display*display){
	const rehome_mock*mock=opaque;
	(void)display;
	return mock->ready;
}

static int mock_where(void*opaque,const desktop_session_window*window,unsigned*transport){
	const rehome_mock*mock=opaque;
	(void)window;
	if(mock->where_error){errno=mock->where_error;return -1;}
	*transport=mock->scope;
	return 0;
}

static int mock_lock(void*opaque,const desktop_session_display*display){
	rehome_mock*mock=opaque;
	(void)display;
	mock->locks++;
	return 0;
}

static int mock_move(
	void*opaque,const desktop_session_window*window,unsigned from,unsigned to,uint64_t ticket
){
	rehome_mock*mock=opaque;
	(void)window;
	mock->moves++;
	if(mock->move_error){errno=mock->move_error;return -1;}
	mock->from=from,mock->to=to,mock->ticket=ticket;
	return 0;
}

static void mock_answer(
	void*opaque,void*call,int error,const desktop_session_rehome_place*place
){
	rehome_mock*mock=opaque;
	mock->answers++;
	mock->call=call,mock->error=error;
	if((mock->placed=place))mock->place=*place;
}

static void mock_notify(
	void*opaque,const char*name,unsigned transport,enum desktop_session_rehome_news news
){
	rehome_mock*mock=opaque;
	(void)name,(void)transport;
	mock->news++,mock->last=news;
}

static const desktop_session_rehome_ops mock_ops={
	.ready=mock_ready,.where=mock_where,.lock=mock_lock,
	.move=mock_move,.answer=mock_answer,.notify=mock_notify,
};

static rehome_mock mock;
static desktop_session_rehomes rehomes;
static desktop_session_windows windows;
static desktop_session_display displays[2];
static desktop_session_options options;
static int calls[2];

/* A window at the lower right of the second display, whose output is gone; the built-in one is there. */
static void rehome_reset(void){
	mock=(rehome_mock){.ready=true,.scope=1};
	memset(&rehomes,0,sizeof(rehomes));
	rehomes.ops=&mock_ops,rehomes.opaque=&mock;
	displays[0]=(desktop_session_display){
		.id=1,.transport_index=0,.attachment=3,.present=true,.internal=true,
		.workarea={.width=1000,.height=600},.logical_dpi=160,
	};
	displays[1]=(desktop_session_display){
		.id=2,.transport_index=1,.attachment=5,
		.workarea={.width=2000,.height=1200},.logical_dpi=320,
	};
	memset(&options,0,sizeof(options));
	strcpy(options.mode,"auto");
	options.displays=displays,options.display_count=2;
	memset(&windows,0,sizeof(windows));
	windows.items[0]=(desktop_session_window){
		.birth=10,.id=4,.display=2,.owner=100,.transport=1,.attachment=5,
		.rect={.x=1000,.y=300,.width=1000,.height=600},
		.placement="left",.away=true,.pidfd=-1,
	};
	windows.count=1;
	windows.outputs[0]=(desktop_session_windows_output){.display=1,.transport=0,.attachment=3};
	windows.output_count=1;
}

static int rehome_asked(void){
	return desktop_session_rehome_ask(&rehomes,&windows,10,100,"program",&calls[0]);
}

static uint64_t rehome_step(uint64_t now){
	return desktop_session_rehome_step(&rehomes,&windows,&options,now);
}

static void test_rehome_other(void){
	rehome_reset();
	rehome_check(!rehome_asked()&&rehome_step(1000)==1000U+DESKTOP_SESSION_REHOME_RETURN_MS&&
		!mock.moves&&!mock.answers,"an output may come back before its windows go elsewhere");
	rehome_check(rehome_step(3000)==UINT64_MAX&&mock.moves==1&&mock.from==1&&mock.to==0&&!mock.answers,
		"then the program is moved to the built-in display");
	(void)rehome_step(3001);
	rehome_check(mock.moves==1&&!mock.answers,"nothing is said before it has been moved");
	desktop_session_rehome_moved(&rehomes,mock.ticket+1U,0);
	(void)rehome_step(3002);
	rehome_check(!mock.answers,"the end of another move is not that of this one");
	mock.scope=0;
	desktop_session_rehome_moved(&rehomes,mock.ticket,0);
	(void)rehome_step(3003);
	rehome_check(mock.answers==1&&mock.placed&&!mock.error&&mock.call==&calls[0]&&!rehomes.count&&
		mock.place.transport==0&&!strcmp(mock.place.placement,"left"),"then it hears where to go");
	rehome_check(mock.place.rect.width==500&&mock.place.rect.height==300&&
		mock.place.rect.x==500&&mock.place.rect.y==150,"as large to the eye, and as far between the edges");
	rehome_check(windows.count==1&&windows.items[0].away,"the window is known until the new one is");
	rehome_reset();
	displays[0].mode="tablet";
	mock.scope=0;
	(void)rehome_asked();
	(void)rehome_step(1000);
	rehome_check(mock.placed&&!mock.moves&&!strcmp(mock.place.placement,"normal"),
		"one moved with another window already goes there at once, and at no side where there is none");
}

static void test_rehome_back(void){
	rehome_reset();
	displays[1].present=true;
	windows.outputs[1]=(desktop_session_windows_output){.display=2,.transport=1,.attachment=5};
	windows.output_count=2;
	(void)rehome_asked();
	(void)rehome_step(1000);
	rehome_check(!mock.answers,"an output still listed as it was is not back");
	displays[1].attachment=6;
	(void)rehome_step(1500);
	rehome_check(mock.placed&&!mock.moves&&mock.place.transport==1&&
		mock.place.rect.x==1000&&mock.place.rect.width==1000,"one that is back has its windows as they were");
}

static void test_rehome_lock(void){
	rehome_reset();
	windows.items[0].locked=true;
	(void)rehome_asked();
	(void)rehome_step(1000);
	rehome_check(rehome_step(3000)==3000U+DESKTOP_SESSION_REHOME_LOCK_MS&&mock.locks==1&&!mock.moves,
		"what was behind a lock has the other display locked first");
	windows.outputs[0].locked=true;
	(void)rehome_step(3500);
	rehome_check(mock.locks==1&&!mock.moves,"a locked output without its lock screen does not do");
	(void)rehome_step(6000);
	rehome_check(!mock.moves&&!mock.answers&&mock.news==1&&mock.last==DESKTOP_SESSION_REHOME_WAITS,
		"one that does not lock takes nothing, and somebody is told");
	(void)rehome_step(6001);
	(void)rehome_step(10000);
	rehome_check(mock.locks==2&&!mock.moves&&mock.news==1,"it is asked again, and nobody told twice");
	windows.outputs[0].lock_shown=true;
	(void)rehome_step(10001);
	rehome_check(mock.moves==1,"behind the lock screen the program is moved");
	mock.scope=0;
	desktop_session_rehome_moved(&rehomes,mock.ticket,0);
	(void)rehome_step(10002);
	rehome_check(mock.placed,"and hears where to go");
	rehome_reset();
	windows.outputs[0].locked=windows.outputs[0].lock_shown=true;
	(void)rehome_asked();
	(void)rehome_step(1000);
	(void)rehome_step(3000);
	mock.scope=0;
	desktop_session_rehome_moved(&rehomes,mock.ticket,0);
	(void)rehome_step(3001);
	rehome_check(mock.placed&&!mock.locks&&windows.items[0].locked,
		"a window that went behind a lock is taken from there as one");
}

static void test_rehome_refused(void){
	rehome_reset();
	windows.outputs[0].kiosk=true;
	(void)rehome_asked();
	(void)rehome_step(1000);
	rehome_check(rehome_step(3000)==UINT64_MAX&&!mock.moves&&!mock.locks&&!mock.answers,
		"no window goes to a kiosk, and it waits for a display without waking");
	rehome_reset();
	windows.items[0].kiosk=true;
	rehome_check(rehome_asked()==ENOENT&&!rehomes.count,"a kiosk's own goes nowhere");
	rehome_reset();
	rehome_check(desktop_session_rehome_ask(&rehomes,&windows,10,101,"other",&calls[0])==EACCES&&
		desktop_session_rehome_ask(&rehomes,&windows,11,100,"program",&calls[0])==ENOENT&&!rehomes.count,
		"a window of another program, or none, is not asked for");
	rehome_check(!rehome_asked()&&
		!desktop_session_rehome_ask(&rehomes,&windows,10,100,"program",&calls[1])&&
		mock.answers==1&&mock.call==&calls[0]&&mock.error==ECANCELED&&rehomes.count==1,
		"a call made again takes the place of the first");
	desktop_session_rehome_cancel(&rehomes,&calls[0]);
	rehome_check(rehomes.count==1,"one that is over cannot be canceled");
	desktop_session_rehome_cancel(&rehomes,&calls[1]);
	rehome_check(!rehomes.count&&mock.answers==2&&mock.error==ECANCELED,"one that waits can");
	(void)rehome_asked();
	desktop_session_rehome_clear(&rehomes);
	rehome_check(!rehomes.count&&mock.answers==3&&mock.error==ECANCELED&&windows.count==1,
		"the end of the session refuses nobody");
}

static void test_rehome_failed(void){
	rehome_reset();
	(void)rehome_asked();
	(void)rehome_step(1000);
	(void)rehome_step(3000);
	desktop_session_rehome_moved(&rehomes,mock.ticket,EAGAIN);
	rehome_check(rehome_step(3001)==3001U+DESKTOP_SESSION_REHOME_RETRY_MS&&!mock.answers&&!mock.news,
		"a move that may do later is made again later");
	(void)rehome_step(3001U+DESKTOP_SESSION_REHOME_RETRY_MS);
	rehome_check(mock.moves==2,"when it is time");
	desktop_session_rehome_moved(&rehomes,mock.ticket,EPERM);
	(void)rehome_step(4000);
	rehome_check(mock.answers==1&&!mock.placed&&mock.error==ENOENT&&mock.news==1&&
		mock.last==DESKTOP_SESSION_REHOME_CLOSED&&!windows.count,
		"one that will not be moved is told so, and so is somebody");
	rehome_reset();
	(void)rehome_asked();
	mock.where_error=ESRCH;
	(void)rehome_step(1000);
	rehome_check(mock.answers==1&&!mock.placed&&!mock.news&&!windows.count,
		"a program that has ended is nothing to tell of");
	rehome_reset();
	(void)rehome_asked();
	mock.move_error=EPERM;
	(void)rehome_step(1000);
	(void)rehome_step(3000);
	rehome_check(mock.answers==1&&!mock.placed&&mock.news==1,"a move that cannot even be asked for failed");
}

/* The window a program opened instead, which may be told of before the program does or after. */
static void test_rehome_became(void){
	desktop_session_window*window;
	rehome_reset();
	windows.items[0].away_since=1000;
	rehome_check(desktop_session_windows_became(&windows,10,20,101)<0&&errno==EACCES&&
		desktop_session_windows_became(&windows,11,20,100)<0&&errno==ENOENT&&
		desktop_session_windows_became(&windows,10,10,100)<0&&errno==EINVAL,
		"only the program itself tells of a new window");
	rehome_check(!desktop_session_windows_became(&windows,10,20,100)&&windows.count==1&&
		(window=desktop_session_windows_find(&windows,20))&&window->away&&!window->away_since,
		"one not shown yet may lose its output as well");
	rehome_reset();
	windows.items[1]=(desktop_session_window){
		.birth=20,.id=9,.display=1,.owner=100,.placement="normal",.pidfd=-1,
	};
	windows.count=2;
	rehome_check(!desktop_session_windows_became(&windows,10,20,100)&&windows.count==1&&
		(window=desktop_session_windows_find(&windows,20))&&!window->away&&window->home.display==2&&
		window->home.rect.x==1000&&!strcmp(window->home.placement,"left"),
		"one shown already knows where the first was");
	rehome_check(!desktop_session_windows_forget(&windows,20,100)&&windows.count==1,
		"a window that is open is not forgotten");
	rehome_reset();
	rehome_check(desktop_session_windows_forget(&windows,10,101)<0&&errno==EACCES&&windows.count==1&&
		!desktop_session_windows_forget(&windows,10,100)&&!windows.count&&
		!desktop_session_windows_forget(&windows,10,100),"one that is away is, by its own program");
}

unsigned desktop_session_rehome_selftest(void){
	test_rehome_other();
	test_rehome_back();
	test_rehome_lock();
	test_rehome_refused();
	test_rehome_failed();
	test_rehome_became();
	return failures;
}
