/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"../rehome.h"
#include<errno.h>
#include<stdio.h>
#include<string.h>
#include<sys/pidfd.h>
#include<unistd.h>

extern unsigned desktop_session_rehome_selftest(void);

static unsigned failures;

typedef struct rehome_mock{
	bool ready;
	unsigned scope;
	int where_error,move_error;
	/* A window of this one is of another program; all others are of the same. */
	pid_t stranger;
	uint64_t focused;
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

static int mock_where(
	void*opaque,const desktop_session_window*window,unsigned*transport,uint64_t*app
){
	const rehome_mock*mock=opaque;
	if(mock->where_error){errno=mock->where_error;return -1;}
	*transport=mock->scope;
	*app=mock->stranger&&window->owner==mock->stranger?8:7;
	return 0;
}

static int mock_focus(void*opaque,const desktop_session_window*window){
	rehome_mock*mock=opaque;
	mock->focused=window->birth;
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
	.focus=mock_focus,.move=mock_move,.answer=mock_answer,.notify=mock_notify,
};

static rehome_mock mock;
static desktop_session_rehomes rehomes;
static desktop_session_windows windows;
static desktop_session_display displays[2];
static desktop_session_options options;
static int calls[2];

/* One that does not end, whatever number the window has. */
static int rehome_program(void){
	const int pidfd=pidfd_open(getpid(),0);
	rehome_check(pidfd>=0,"hold a program");
	return pidfd;
}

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
	desktop_session_windows_clear(&windows);
	memset(&windows,0,sizeof(windows));
	windows.items[0]=(desktop_session_window){
		.birth=10,.id=4,.display=2,.owner=100,.transport=1,.attachment=5,
		.rect={.x=1000,.y=300,.width=1000,.height=600},
		.placement="left",.away=true,.pidfd=rehome_program(),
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
	(void)close(windows.items[0].pidfd);
	windows.items[0].pidfd=-1;
	rehome_check(rehome_asked()==EACCES&&!rehomes.count,"nor one of a program known by its number alone");
	rehome_reset();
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
		.birth=20,.id=9,.display=1,.owner=100,.placement="normal",.pidfd=rehome_program(),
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

/*
 * Two windows of one program on the built-in display, that were on the second
 * one first; that is back.
 */
static void home_reset(void){
	rehome_reset();
	mock.scope=0;
	displays[1].present=true;
	displays[1].attachment=6;
	windows.outputs[1]=(desktop_session_windows_output){.display=2,.transport=1,.attachment=6};
	windows.output_count=2;
	desktop_session_windows_remove(&windows,0);
	for(size_t index=0;index<2U;index++)windows.items[index]=(desktop_session_window){
		.birth=20U+index,.id=4U+(uint32_t)index,.display=1,.owner=getpid()+(pid_t)index,
		.transport=0,.attachment=3,.rect={.x=10,.y=20,.width=300,.height=200},
		.placement="normal",.pidfd=rehome_program(),
		.home={.display=2,.rect={.x=1000,.y=300,.width=1000,.height=600},
			.placement="left",.focused=!index},
	};
	windows.count=2;
}

static int home_asked(size_t index){
	return desktop_session_home_ask(
		&rehomes,&windows,20U+index,getpid()+(pid_t)index,&calls[index]);
}

/* Both have asked, and been left alone for long enough: told to go at 2000. */
static void home_released(void){
	home_reset();
	(void)home_asked(0);
	(void)home_asked(1);
	(void)rehome_step(1000);
	(void)rehome_step(2000);
}

static void test_home_together(void){
	home_reset();
	rehome_check(!home_asked(0)&&rehome_step(1000)==1000U+DESKTOP_SESSION_HOME_SETTLE_MS&&
		!mock.answers,"where a window is put is known once it has settled");
	(void)rehome_step(2000);
	rehome_check(!mock.answers,"one window does not go before the other wants to");
	rehome_check(!home_asked(1)&&rehome_step(2001)==2001U+DESKTOP_SESSION_HOME_LEAVE_MS&&
		mock.answers==2&&!mock.error&&!mock.placed&&!rehomes.home_count,"both are told together");
	home_reset();
	mock.stranger=getpid()+1;
	(void)home_asked(0);
	(void)rehome_step(1000);
	(void)rehome_step(2000);
	rehome_check(mock.answers==1&&!mock.error&&!windows.items[1].leaving,
		"another program is not waited for, nor told");
	home_reset();
	windows.items[1].home.placement[0]=0;
	(void)home_asked(0);
	(void)rehome_step(1000);
	(void)rehome_step(2000);
	rehome_check(mock.answers==1&&mock.error==ENOENT&&home_asked(0)==ENOENT,
		"a program with a window opened since stays");
}

static void test_home_touched(void){
	home_reset();
	(void)home_asked(0);
	(void)home_asked(1);
	displays[1].present=false;
	(void)rehome_step(1000);
	(void)rehome_step(2000);
	windows.items[1].rect.x=50;
	rehome_check(rehome_step(3000)==3000U+DESKTOP_SESSION_HOME_SETTLE_MS&&!mock.answers,
		"a window may be moved by its manager, before the display is known to have changed");
	displays[0].workarea.width=600;
	(void)rehome_step(3500);
	(void)rehome_step(4500);
	rehome_check(!mock.answers&&windows.items[1].home.placement[0],"as it was then");
	strcpy(windows.items[1].placement,"maximized");
	(void)rehome_step(5000);
	(void)rehome_step(6000);
	rehome_check(mock.answers==1&&mock.call==&calls[1]&&mock.error==ENOENT,"the user's choice counts");
	displays[1].present=true;
	(void)rehome_step(6001);
	rehome_check(mock.answers==2&&mock.call==&calls[0]&&mock.error==ENOENT,
		"and keeps the other windows of the program");
	home_reset();
	displays[0].mode="tablet";
	(void)home_asked(0);
	(void)home_asked(1);
	displays[1].present=false;
	(void)rehome_step(1000);
	(void)rehome_step(2000);
	windows.items[0].rect.width=900;
	(void)rehome_step(3000);
	(void)rehome_step(4000);
	rehome_check(!mock.answers,"nobody puts windows anywhere where they fill the display");
	windows.items[0].desktop=3;
	(void)rehome_step(5000);
	(void)rehome_step(6000);
	rehome_check(mock.answers==1&&mock.error==ENOENT,"but on another desktop");
}

static void test_home_held(void){
	home_reset();
	windows.outputs[0].locked=true;
	(void)home_asked(0);
	(void)home_asked(1);
	(void)rehome_step(1000);
	rehome_check(rehome_step(2000)==UINT64_MAX&&!mock.answers,"nothing moves behind a lock");
	windows.outputs[0].locked=false;
	windows.outputs[1].locked=true;
	(void)rehome_step(2001);
	rehome_check(!mock.answers,"nor to behind one");
	windows.outputs[1].locked=false;
	windows.outputs[1].kiosk=true;
	(void)rehome_step(2002);
	rehome_check(!mock.answers,"nor to a kiosk");
	windows.outputs[1].kiosk=false;
	displays[1].id=9;
	(void)rehome_step(2003);
	rehome_check(!mock.answers,"another display in its place is not the one");
	rehome_check(!home_asked(0)&&mock.answers==1&&mock.error==ECANCELED&&rehomes.home_count==2,
		"a call made again takes the place of the first");
	desktop_session_rehome_clear(&rehomes);
	rehome_check(mock.answers==3&&!rehomes.home_count,"the end of the session refuses nobody");
}

static void test_home_way(void){
	desktop_session_window*window;
	home_released();
	windows.items[0].missing=true;
	desktop_session_windows_settle(&windows,1,true);
	window=desktop_session_windows_find(&windows,20);
	rehome_check(window&&window->away&&window->returning,"one that closes for it is not over");
	(void)desktop_session_rehome_ask(&rehomes,&windows,20,getpid(),"program",&calls[0]);
	rehome_check(rehome_step(2100)==2000U+DESKTOP_SESSION_HOME_LEAVE_MS&&!mock.moves,
		"its program stays until the other is closed");
	windows.items[1].away=windows.items[1].returning=true;
	(void)rehome_step(2200);
	rehome_check(mock.moves==1&&mock.from==0&&mock.to==1,"then it is moved home");
	mock.scope=1;
	desktop_session_rehome_moved(&rehomes,mock.ticket,0);
	(void)rehome_step(2300);
	rehome_check(mock.placed&&mock.place.transport==1&&mock.place.rect.x==1000&&
		mock.place.rect.width==1000&&!strcmp(mock.place.placement,"left"),"and is where it was");
	windows.items[2]=(desktop_session_window){
		.birth=30,.id=9,.display=2,.owner=getpid(),.transport=1,.attachment=6,
		.placement="left",.pidfd=rehome_program(),
	};
	windows.count=3;
	rehome_check(!desktop_session_windows_became(&windows,20,30,getpid()),"the new one is told of");
	(void)rehome_step(2400);
	rehome_check(mock.focused==30,"and has the focus it had");
	mock.focused=0;
	(void)rehome_step(2500);
	rehome_check(!mock.focused,"once");
	desktop_session_windows_clear(&windows);
}

static void test_home_late(void){
	home_released();
	windows.items[0].missing=true;
	desktop_session_windows_settle(&windows,1,true);
	(void)desktop_session_rehome_ask(&rehomes,&windows,20,getpid(),"program",&calls[0]);
	(void)rehome_step(2100);
	(void)rehome_step(2000U+DESKTOP_SESSION_HOME_LEAVE_MS);
	rehome_check(!mock.moves&&mock.placed&&mock.place.transport==0&&mock.place.rect.x==10,
		"a program that does not close in time stays where it is");
	desktop_session_windows_clear(&windows);
	home_released();
	(void)rehome_step(2000U+DESKTOP_SESSION_HOME_LEAVE_MS);
	windows.items[0].missing=true;
	desktop_session_windows_settle(&windows,1,true);
	(void)desktop_session_rehome_ask(&rehomes,&windows,20,getpid(),"program",&calls[0]);
	(void)rehome_step(20000);
	rehome_check(!mock.moves&&mock.placed&&mock.place.transport==0&&mock.place.rect.x==10,
		"one that closes only after that opens again where it was");
	home_released();
	(void)rehome_step(2000U+DESKTOP_SESSION_HOME_LEAVE_MS);
	windows.items[0].missing=true;
	desktop_session_windows_settle(&windows,1,true);
	rehome_check(rehome_step(20000)==20000U+DESKTOP_SESSION_HOME_LEAVE_MS&&
		desktop_session_windows_find(&windows,20),"nobody may have asked yet");
	(void)rehome_step(20000U+DESKTOP_SESSION_HOME_LEAVE_MS);
	rehome_check(!desktop_session_windows_find(&windows,20)&&desktop_session_windows_find(&windows,21)&&
		!mock.moves&&!mock.news&&!mock.placed,"a window the user closes then is over, and nothing moves");
	home_released();
	windows.items[0].missing=windows.items[1].missing=true;
	windows.items[1].owner=getpid();
	desktop_session_windows_settle(&windows,1,true);
	displays[1].present=false;
	(void)desktop_session_rehome_ask(&rehomes,&windows,20,getpid(),"program",&calls[0]);
	(void)rehome_step(2100);
	rehome_check(!mock.moves&&mock.placed&&mock.place.transport==0,"so does one whose display went again");
	(void)rehome_step(2100U+DESKTOP_SESSION_HOME_LEAVE_MS);
	rehome_check(!desktop_session_windows_find(&windows,21),"one nobody asks for was closed");
	desktop_session_windows_clear(&windows);
}

unsigned desktop_session_rehome_selftest(void){
	test_home_together();
	test_home_touched();
	test_home_held();
	test_home_way();
	test_home_late();
	test_rehome_other();
	test_rehome_back();
	test_rehome_lock();
	test_rehome_refused();
	test_rehome_failed();
	test_rehome_became();
	return failures;
}
