/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* A turned output with hardware planes: a 2D engine turns onto a retained buffer, which is presented. */
#include<string.h>
#include<kernel/tests/selftest.h>
#include"video-selftest-private.h"
#include"../../../drivers/interaction/display/core/display/frame-private.h"
#include<kernel/interaction/display/display-present.h>

extern int display_rotation_last_turn(const display_device*display,bool*hardware,int*fallback);
extern bool display_present_stuck(display_device*display);
extern void display_restart_later(display_device*display,bool lit);

#define ROTATED_JUNK UINT32_C(0xdeadbeef)

typedef struct rotated_output{
	display_test_state display;
	device dev;
	completion entered,finish;
	unsigned commits;
	bool delay;
}rotated_output;

/* A panel of 2x3 turned by 90 degrees, so that it shows a picture of 3x2. */
typedef struct rotated_fixture{
	rotated_output f;
	uint32_t panel[6],shown[6];
	unsigned turns;
	int error;
	bool torn;
	/* A pixel which must not be shown any more, and whether it was. */
	uint32_t old;
	bool old_shown;
	/* How many frames the output is to refuse, and was asked for. */
	unsigned refuse,asked;
	/* What the output says to a frame before it is even queued, and how often it was asked. */
	int reject;
	unsigned checked;
	/* Whether the engine draws as well as it turns, how it fails to, and how often it was asked. */
	bool draw;
	int draw_error;
	unsigned drawn;
	const gfx_bo*drawn_from;
	/* How many frames the output is to take and never show, and how often it was stopped and started. */
	unsigned lose,stops,starts;
	/* How often it is not to be stopped when asked to. */
	unsigned busy;
	/* Whether a flush of the screen buffer is told to be done. */
	bool flush_done;
	/* The picture that the engine turned last. */
	struct{
		const file*memory;
		uint32_t width,height,pixels[6];
	}seen;
}rotated_fixture;

static int rotated_test_exec(gfx2d_engine*engine,const gfx2d_op*op,void*src,void*dst){
	rotated_fixture*t=engine->private_data;
	(void)src,(void)dst;
	t->turns++;
	t->seen.memory=op->src->memfd,t->seen.width=op->src->width,t->seen.height=op->src->height;
	memcpy(t->seen.pixels,op->src->cpu,MIN(op->src->size,sizeof(t->seen.pixels)));
	if(!t->error)return gfx2d_cpu_exec(op);
	for(size_t i=0;i<op->dst->size/sizeof(uint32_t);i++)((uint32_t*)op->dst->cpu)[i]=ROTATED_JUNK;
	op->dst->cpu_error=t->error;
	return t->error;
}

static int rotated_test_check(gfx2d_engine*engine,const gfx2d_op*op){
	const rotated_fixture*t=engine->private_data;
	return op->cmd.op==GFX2D_ROTATE||t->draw?0:ENOTSUP;
}

static int rotated_test_batch(gfx2d_engine*engine,const gfx2d_binding*ops,size_t count){
	rotated_fixture*t=engine->private_data;
	if(!t->draw||!count||!ops[0].op->dst->pages)return ENOTSUP;
	t->drawn++;
	t->drawn_from=ops[count-1U].op->src;
	for(size_t i=0;i<count;i++){
		const gfx_bo*dst=ops[i].op->dst;
		int r=gfx2d_cpu_exec(ops[i].op);
		if(r)return r;
		if(t->draw_error)for(size_t j=0;j<dst->size/sizeof(uint32_t);j++)((uint32_t*)dst->cpu)[j]=ROTATED_JUNK;
	}
	return t->draw_error;
}

static const gfx2d_ops rotated_test_gfx_ops={
	.exec=rotated_test_exec,.batch=rotated_test_batch,.check_op=rotated_test_check,
};

static int rotated_test_commit(device*dev,gfx_bo*bo,const area*dirty,display_frame_state*state,bool*retained){
	rotated_fixture*t=container_of(
		container_of((display_test_state*)dev->data,rotated_output,display),rotated_fixture,f);
	(void)dirty;
	t->asked++;
	if(t->refuse){t->refuse--;return EIO;}
	*retained=true;
	if(t->lose){t->lose--;return EIO;}
	if(t->f.delay){
		complete(&t->f.entered);
		(void)wait_for_completion(&t->f.finish);
	}
	memcpy(t->shown,bo->cpu,sizeof(t->shown));
	for(unsigned i=0;i<ARRAY_SIZE(t->shown);i++){
		t->torn|=t->shown[i]==ROTATED_JUNK;
		t->old_shown|=t->old&&(t->shown[i]&0xffffffU)==t->old;
	}
	t->f.commits++;
	display_frame_done(dev,display_frame_now_ns(),0);
	(void)display_frame_get(dev,state);
	return 0;
}

static int rotated_test_compose(
	device*dev,const display_layer_view*layers,size_t layer_count,const area*dirty
){
	(void)dev,(void)layers,(void)layer_count,(void)dirty;
	return 0;
}

static int rotated_test_present_check(device*dev,const gfx_bo*bo){
	rotated_fixture*t=container_of(
		container_of((display_test_state*)dev->data,rotated_output,display),rotated_fixture,f);
	(void)bo;
	t->checked++;
	return t->reject;
}

static rotated_fixture*rotated_test_fixture(device*dev){
	return container_of(container_of((display_test_state*)dev->data,rotated_output,display),rotated_fixture,f);
}

static int rotated_test_present_stop(device*dev){
	rotated_fixture*t=rotated_test_fixture(dev);
	if(t->busy){t->busy--;return EIO;}
	t->stops++;
	return 0;
}

static int rotated_test_set_mode(device*dev,const display_mode*mode){
	(void)mode;
	rotated_test_fixture(dev)->starts++;
	return 0;
}

static int rotated_test_flush(device*dev,const area*dirty){
	(void)dirty;
	if(rotated_test_fixture(dev)->flush_done)display_frame_done(dev,display_frame_now_ns(),0);
	return 0;
}

static const display_ops rotated_test_ops={
	.set_mode=rotated_test_set_mode,
	.flush=rotated_test_flush,
	.compose=rotated_test_compose,
	.present_check=rotated_test_present_check,
	.present=rotated_test_commit,
	.present_stop=rotated_test_present_stop,
};
static const display_driver rotated_test_driver={
	.driver={.type=DRIVER_DISPLAY},
	.ops=&rotated_test_ops,
};

/* Whether pixels are the picture as turned: its bottom left is the panel's top left. */
static bool rotated_test_turned(const uint32_t*pixels,const uint32_t*picture){
	static const unsigned from[6]={3,0,4,1,5,2};
	for(unsigned i=0;i<ARRAY_SIZE(from);i++)
		if((pixels[i]&0xffffffU)!=(picture[from[i]]&0xffffffU))return false;
	return true;
}

/* Whether the last frame presented was the picture. */
static bool rotated_test_shows(const rotated_fixture*t,const uint32_t*picture){
	return rotated_test_turned(t->shown,picture);
}

static void rotated_test_pulse(rotated_fixture*t){
	display_present_queue*q=t->f.display.display.present_queue;
	if(!q)return;
	display_present_queue_flush(q);
	display_frame_tick(&t->f.dev,DISPLAY_FRAME_TE,display_frame_now_ns());
	flush_work(&t->f.display.display.frame_clock->work);
	display_present_queue_flush(q);
}

/* A redraw that is still owed may be at the screen just then, on another CPU: it is not turned meanwhile. */
static int rotated_test_rotate(rotated_fixture*t,bool enabled,uint32_t degrees){
	int r=EBUSY;
	for(unsigned i=0;i<2000&&(r=display_set_rotation_override(&t->f.dev,enabled,degrees))==EBUSY;i++){
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
		task_msleep(1);
	}
	if(r)log_error("the output is not turned: %s",strerror(r));
	return r;
}

/* Have dirty drawn, and wait until the panel shows a frame more. */
static int rotated_test_draw(rotated_fixture*t,const area*dirty){
	unsigned commits=t->f.commits;
	int r=EBUSY;
	for(unsigned i=0;i<200&&t->f.commits==commits;i++){
		if(r==EBUSY)r=screen_refresh_replace(&t->f.display.display.screen,dirty);
		if(r&&r!=EBUSY)return r;
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
		task_msleep(1);
	}
	return t->f.commits==commits?ETIMEDOUT:0;
}

/* Draw until the panel shows the picture: frames sent before may still come first. */
static int rotated_test_settle(rotated_fixture*t,const uint32_t*picture){
	area full={{0,0},{2,3}};
	int r=rotated_test_draw(t,&full);
	for(unsigned i=0;!r&&i<200&&!rotated_test_shows(t,picture);i++)r=rotated_test_draw(t,&full);
	return r?:rotated_test_shows(t,picture)?0:ETIMEDOUT;
}

/* Whether a frame comes to the panel without being asked for, and is the picture. */
static bool rotated_test_redrawn(rotated_fixture*t,const uint32_t*picture){
	unsigned commits=t->f.commits;
	for(unsigned i=0;i<200&&t->f.commits==commits;i++){
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
		task_msleep(1);
	}
	return t->f.commits!=commits&&rotated_test_shows(t,picture);
}

/* One frame held on its way to the panel, and one behind it with value+1 as its second pixel. */
static int rotated_test_hold(rotated_fixture*t,uint32_t*picture,uint32_t value){
	area full={{0,0},{2,3}};
	int r;
	display_present_queue_flush(t->f.display.display.present_queue);
	t->f.delay=true;
	picture[1]=0xff000000U|value;
	r=screen_refresh_replace(&t->f.display.display.screen,&full);
	if(!r&&selftest_wait_completion(&t->f.entered))r=ETIMEDOUT;
	picture[1]=0xff000000U|(value+1U);
	if(!r)r=screen_refresh_replace(&t->f.display.display.screen,&full);
	return r;
}

/* Whether the picture comes to the screen buffer without being asked for, and nothing is presented. */
static bool rotated_test_fell_back(rotated_fixture*t,const uint32_t*picture){
	unsigned commits=t->f.commits;
	for(unsigned i=0;i<200&&!rotated_test_turned(t->panel,picture);i++){
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
		task_msleep(1);
	}
	return rotated_test_turned(t->panel,picture)&&t->f.commits==commits;
}

/* An output which rejects frames before they are queued, first for good and then with an error each time. */
static void rotated_test_rejected(rotated_fixture*t,uint32_t*picture){
	display_device*display=&t->f.display.display;
	area full={{0,0},{2,3}};
	display_present*shown=NULL;
	display_fence*present,*release;
	display_fence_state presented={0},released={0};
	uint32_t kept[6];
	unsigned checked;
	int r=rotated_test_settle(t,picture);
	display_present_queue_flush(display->present_queue);
	flush_workqueue(system_wq);
	for(unsigned i=0;i<ARRAY_SIZE(display->fenced_present);i++){
		if(!display->fenced_present[i])continue;
		release=display_present_fence(display->fenced_present[i],true);
		(void)display_fence_get_state(release,&released);
		display_fence_put(release);
		if(released.complete)continue;
		shown=display->fenced_present[i];
		display_present_get(shown);
		memcpy(kept,display->fenced_bo[i]->cpu,sizeof(kept));
		break;
	}
	check(!r&&shown,"one frame is on the panel");
	if(!shown)return;
	present=display_present_fence(shown,false),release=display_present_fence(shown,true);
	(void)display_fence_get_state(present,&presented),(void)display_fence_get_state(release,&released);
	check(presented.complete&&!released.complete,"it was presented, and keeps its buffer as long as it is shown");
	t->reject=ENOTSUP;
	picture[1]=0xff000000U|0x801U;
	(void)screen_refresh_replace(&display->screen,&full);
	check(rotated_test_fell_back(t,picture),"the picture goes to the screen buffer without waiting for that buffer");
	(void)display_fence_get_state(release,&released);
	{
		bool untouched=false;
		for(unsigned i=0;i<ARRAY_SIZE(display->fenced_present);i++)
			if(display->fenced_present[i]==shown)untouched=!memcmp(kept,display->fenced_bo[i]->cpu,sizeof(kept));
		check(!released.complete&&untouched,"which nothing has drawn on");
	}
	t->reject=0;
	check(!display_frame_power_set(&t->f.dev,false)&&!display_frame_power_set(&t->f.dev,true)&&
		rotated_test_redrawn(t,picture),"an output lit again is asked again");
	(void)display_fence_get_state(release,&released);
	check(released.complete,"and its next frame releases the buffer");
	display_fence_put(present),display_fence_put(release);
	display_present_put(shown);

	t->reject=EIO;
	checked=t->checked;
	picture[1]=0xff000000U|0x802U;
	(void)screen_refresh_replace(&display->screen,&full);
	check(rotated_test_fell_back(t,picture)&&t->checked-checked<=8U,
		"an output which fails before it takes a frame is not asked for ever, and gets the picture all the same");
	t->reject=0;
	check(!display_frame_power_set(&t->f.dev,false)&&!display_frame_power_set(&t->f.dev,true)&&
		rotated_test_redrawn(t,picture),"until it is lit again");
}

/* Have the output take frames until it lost all it is to lose. */
static bool rotated_test_lost(rotated_fixture*t){
	area full={{0,0},{2,3}};
	for(unsigned i=0;i<200&&t->lose;i++){
		(void)screen_refresh_replace(&t->f.display.display.screen,&full);
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
		task_msleep(1);
	}
	return !t->lose;
}

/* Frames which the output took and never showed keep every buffer, as it may read them still. */
static void rotated_test_stuck(rotated_fixture*t,uint32_t*picture){
	display_device*display=&t->f.display.display;
	area full={{0,0},{2,3}};
	unsigned saved=display_present_stuck_ms,starts=t->starts,stops=t->stops,commits;
	int r=rotated_test_settle(t,picture);
	display_present_stuck_ms=1;
	t->lose=2;
	picture[1]=0xff000000U|0x901U;
	check(!r&&rotated_test_lost(t)&&rotated_test_redrawn(t,picture)&&t->starts==starts+1U&&t->stops==stops+1U,
		"an output which holds every buffer is started anew, and shows the picture");

	/* More often than it is started anew for nothing. */
	starts=t->starts,stops=t->stops;
	r=rotated_test_settle(t,picture);
	t->lose=2,t->busy=5;
	picture[1]=0xff000000U|0x904U;
	check(!r&&rotated_test_lost(t)&&rotated_test_redrawn(t,picture)&&!t->busy&&t->starts==starts+1U&&
		t->stops==stops+1U,"one which cannot be stopped for a while is once it can");

	display_present_stuck_ms=600000;
	starts=t->starts;
	r=rotated_test_settle(t,picture);
	t->lose=2;
	picture[1]=0xff000000U|0x905U;
	check(!r&&rotated_test_lost(t)&&display_present_stuck(display),"two frames are lost once more");
	/* They were only late: the time is up before anyone looked. */
	display_frame_done(&t->f.dev,display_frame_now_ns(),0);
	display_frame_done(&t->f.dev,display_frame_now_ns(),0);
	display_present_stuck_ms=0;
	display_restart_later(display,false);
	flush_workqueue(system_highpri_wq);
	check(!display_present_stuck(display)&&t->starts==starts&&!display->fenced_restarts,
		"an output which is done with them after all is not started anew");

	display_present_stuck_ms=600000;
	starts=t->starts;
	r=rotated_test_settle(t,picture);
	t->lose=2;
	picture[1]=0xff000000U|0x902U;
	check(!r&&rotated_test_lost(t)&&screen_refresh_replace(&display->screen,&full)==EBUSY&&t->starts==starts,
		"it is given time to show one after all");
	commits=t->f.commits;
	check(!display_frame_power_set(&t->f.dev,false),"it goes dark meanwhile");
	flush_workqueue(system_highpri_wq);
	check(t->starts==starts&&t->f.commits==commits,"and is left alone");
	check(!display_frame_power_set(&t->f.dev,true)&&rotated_test_redrawn(t,picture)&&t->starts==starts+1U,
		"until it is lit, which starts it anew at once");

	display_present_stuck_ms=1;
	starts=t->starts;
	t->lose=UINT_MAX;
	for(unsigned i=0;i<100;i++){
		(void)screen_refresh_replace(&display->screen,&full);
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
		task_msleep(1);
	}
	check(t->starts>starts&&t->starts-starts<=3U,"an output which never shows any is not started for ever");
	t->lose=0;
	picture[1]=0xff000000U|0x903U;
	check(!display_frame_power_set(&t->f.dev,false)&&!display_frame_power_set(&t->f.dev,true)&&
		rotated_test_redrawn(t,picture),"but again when it is lit");
	display_present_stuck_ms=saved;
}

/* The screen buffer takes over from the last scene, and a turn lets the output be asked for scenes again. */
static void rotated_test_replaced(rotated_fixture*t,uint32_t*picture){
	display_device*display=&t->f.display.display;
	area full={{0,0},{2,3}};
	bool held=false;
	int r=rotated_test_settle(t,picture);
	t->reject=ENOTSUP,t->flush_done=true;
	picture[1]=0xff000000U|0xa01U;
	(void)screen_refresh_replace(&display->screen,&full);
	check(!r&&rotated_test_fell_back(t,picture),"the picture goes to the screen buffer");
	display_present_queue_flush(display->present_queue);
	for(unsigned i=0;i<ARRAY_SIZE(display->fenced_present);i++){
		display_fence_state state={0};
		display_fence*release;
		if(!display->fenced_present[i])continue;
		release=display_present_fence(display->fenced_present[i],true);
		(void)display_fence_get_state(release,&state);
		display_fence_put(release);
		held|=!state.complete;
	}
	check(!held,"and once that is shown no scene keeps its buffer");
	t->reject=0,t->flush_done=false;
	r=rotated_test_rotate(t,true,270);
	if(!r)r=rotated_test_rotate(t,true,90);
	check(!r&&!rotated_test_settle(t,picture),"an output which turned is asked for scenes again");
}

/* A turned output which is dark before anything was presented to it. */
static void rotated_test_dark(rotated_fixture*t,const uint32_t*picture){
	area full={{0,0},{2,3}};
	int r;
	check(!display_frame_power_set(&t->f.dev,false),"the output goes dark before its first frame");
	flush_workqueue(system_wq);
	memset(t->panel,0,sizeof(t->panel));
	r=screen_refresh_replace(&t->f.display.display.screen,&full);
	flush_workqueue(system_wq);
	check(!r&&!t->f.commits&&!rotated_test_turned(t->panel,picture),"it is drawn nothing");
	check(!display_frame_power_set(&t->f.dev,true)&&rotated_test_redrawn(t,picture),
		"and the whole picture once it is lit");
}

static void rotated_test_let_go(rotated_fixture*t){
	t->f.delay=false;
	complete(&t->f.finish);
}

static void rotated_test_races(rotated_fixture*t,uint32_t*picture,gfx2d_engine*engine,bool*registered){
	display_device*display=&t->f.display.display;
	area full={{0,0},{2,3}};
	bool hardware=true;
	unsigned commits,asked;
	int r,turned,fallback=0;

	r=rotated_test_hold(t,picture,0x401U);
	t->old=0x402U,t->old_shown=false;
	picture[1]=0xff000000U|0x403U;
	turned=display_set_rotation_override(&t->f.dev,true,270);
	rotated_test_let_go(t);
	if(!r)r=rotated_test_draw(t,&full);
	if(!r)r=rotated_test_rotate(t,true,90);
	if(!r)r=rotated_test_settle(t,picture);
	check(!r&&!turned&&!t->old_shown,"a frame queued before the output turned is dropped, and the picture drawn again");

	r=rotated_test_hold(t,picture,0x501U);
	gfx2d_engine_unregister(engine);
	*registered=false;
	picture[1]=0xff000000U|0x503U;
	turned=screen_refresh_replace(&display->screen,&full);
	/* One frame is shown, one held and one behind it: there is no buffer for this one yet. */
	check(turned==EBUSY,"with every buffer in use a frame has to wait");
	rotated_test_let_go(t);
	if(!r)r=rotated_test_settle(t,picture);
	check(!r&&!display_rotation_last_turn(display,&hardware,&fallback)&&!hardware&&fallback==ENOTSUP,
		"without its engine the picture follows the frames on their way, turned by the CPU");
	commits=t->f.commits;
	for(unsigned i=0;i<8;i++){
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
	}
	check(rotated_test_shows(t,picture)&&!rotated_test_draw(t,&full)&&t->f.commits!=commits&&
		rotated_test_shows(t,picture),"no older frame comes after it, and its buffers are free again");
	*registered=gfx2d_engine_register(engine)==0;

	check(!display_frame_power_set(&t->f.dev,false),"the turned output goes dark");
	commits=t->f.commits;
	picture[1]=0xff000000U|0x601U;
	r=screen_refresh_replace(&display->screen,&full);
	for(unsigned i=0;i<8;i++){
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
	}
	check(!r&&t->f.commits==commits,"a dark output is sent no frames, and nobody waits for it");
	check(!display_frame_power_set(&t->f.dev,true)&&rotated_test_redrawn(t,picture),
		"and gets the whole picture once it is lit");

	t->refuse=1;
	picture[1]=0xff000000U|0x701U;
	r=screen_refresh_replace(&display->screen,&full);
	check(!r&&rotated_test_redrawn(t,picture),"a frame the output refused is sent again");
	t->refuse=UINT_MAX;
	asked=t->asked;
	picture[1]=0xff000000U|0x702U;
	r=screen_refresh_replace(&display->screen,&full);
	for(unsigned i=0;i<50;i++){
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
		task_msleep(1);
	}
	check(!r&&t->asked-asked<=8U,"but not for ever by an output which refuses them all");
	t->refuse=0;
	check(!rotated_test_settle(t,picture),"and the next change is shown when it takes them again");
	rotated_test_rejected(t,picture);
}

/* Whether the screen buffer turns black without being asked to. */
static bool rotated_test_black(rotated_fixture*t){
	bool black=false;
	for(unsigned i=0;i<1000&&!black;i++){
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
		black=true;
		for(unsigned j=0;j<ARRAY_SIZE(t->panel);j++)black&=!(t->panel[j]&0xffffffU);
		if(!black)task_msleep(1);
	}
	return black;
}

/* A turned output which is covered must not keep its last frame, be it dark or fail to draw another. */
static void rotated_test_covered(rotated_fixture*t,uint32_t*picture){
	display_device*display=&t->f.display.display;
	area full={{0,0},{2,3}};
	unsigned commits,asked;
	bool shown=false;
	int r=rotated_test_settle(t,picture);
	check(!r&&!display_frame_power_set(&t->f.dev,false),"a turned output goes dark with a frame on it");
	flush_workqueue(system_wq);
	memset(t->panel,0x55,sizeof(t->panel));
	commits=t->f.commits;
	display_set_cover(display,true);
	picture[1]=0xff000000U|0x901U;
	r=screen_refresh_replace(&display->screen,&full);
	check(!r&&rotated_test_black(t)&&t->f.commits==commits,"covered in the dark it is made black");
	check(!display_frame_power_set(&t->f.dev,true)&&rotated_test_redrawn(t,picture),
		"and gets the picture once it is lit");

	memset(t->panel,0x55,sizeof(t->panel));
	t->refuse=5;
	asked=t->asked;
	picture[1]=0xff000000U|0x902U;
	r=screen_refresh_replace(&display->screen,&full);
	check(!r&&rotated_test_black(t),"covered it is black while it refuses frames");
	for(unsigned i=0;i<5000&&!shown;i++){
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
		shown=rotated_test_shows(t,picture);
		if(!shown)task_msleep(1);
	}
	check(shown&&t->asked-asked>5U,"and is asked until it takes one, however often it refused");
	t->refuse=0;
	display_set_cover(display,false);
	check(!rotated_test_settle(t,picture),"uncovered it goes on as before");
}

/* The lock screen of a turned output dies: what is left is black, and not the console under it. */
static void rotated_test_console(rotated_fixture*t,const uint32_t*picture,display_layer*lock){
	display_device*display=&t->f.display.display;
	uint32_t console[6],black[6]={0};
	display_layer*layer=NULL;
	display_layer_state under={.z=INT32_MIN,.visible=true,.opaque=true,.opacity=255};
	display_layer_visibility shown={.layer=lock,.visible=false};
	int r;
	for(unsigned i=0;i<ARRAY_SIZE(console);i++)console[i]=0xff000000U|(0xc01U+i);
	flush_workqueue(system_wq);
	r=display_layer_create_owned_with_state(&t->f.dev,&layer,2,console,sizeof(console),3,2,12,
		FORMAT_BGRA8888,&under,t);
	display_set_cover(display,true);
	if(!r)r=rotated_test_settle(t,picture);
	check(!r,"a turned output shows its lock screen over the console");
	t->old=console[0]&0xffffffU,t->old_shown=false;
	if(!r)r=display_layers_set_visibility(&shown,1);
	if(!r)r=rotated_test_settle(t,black);
	check(!r&&!t->old_shown,"it is black once that has gone, and the console is not shown for a moment");
	t->old=0;
	display_set_cover(display,false);
	if(!r)r=rotated_test_settle(t,console);
	check(!r,"uncovered it shows the console");
	shown.visible=true;
	flush_workqueue(system_wq);
	r=display_layers_set_visibility(&shown,1);
	if(!r&&layer)r=display_layer_destroy_owned(layer,t);
	if(!r)r=rotated_test_settle(t,picture);
	check(!r,"and what is over it again");
}

/* Draws until the engine is asked to again, which after a failure is so only a while later. */
static int rotated_test_asked_again(rotated_fixture*t,const uint32_t*picture){
	unsigned drawn=t->drawn;
	int r=0;
	for(unsigned i=0;!r&&t->drawn==drawn&&i<1000U;i++){
		r=rotated_test_settle(t,picture);
		if(!r&&t->drawn==drawn)task_msleep(10);
	}
	return r?:t->drawn==drawn?ETIMEDOUT:0;
}

/* Gives the output a new picture. */
static int rotated_test_new_picture(rotated_fixture*t,const uint32_t*picture){
	int r;
	t->draw=false,t->draw_error=0;
	r=rotated_test_rotate(t,true,180);
	if(!r)r=rotated_test_rotate(t,true,90);
	return r?:rotated_test_settle(t,picture);
}

/* Plain memory under the windows, as the console's, does not keep the engine from drawing all of them. */
static void rotated_test_readable(rotated_fixture*t,const uint32_t*picture,display_layer*over,gfx2d_engine*engine){
	display_layer_state under={.z=INT32_MIN,.visible=true,.opaque=true,.opacity=255};
	display_layer_visibility shown={.layer=over,.visible=false};
	display_layer*layer=NULL;
	gfx_bo*bo=NULL,*other=NULL;
	uint32_t*console=NULL,caps=engine->caps;
	int r=gfx_bo_create_cached(3,2,12,FORMAT_BGRA8888,&bo);
	if(!r)r=gfx_bo_create_cached(2,3,8,FORMAT_BGRA8888,&other);
	if(!r){
		console=bo->cpu;
		for(unsigned i=0;i<6U;i++)console[i]=0xff000000U|(0xd01U+i);
		flush_workqueue(system_wq);
		r=display_layer_create_owned_with_state(&t->f.dev,&layer,2,console,bo->size,3,2,12,
			FORMAT_BGRA8888,&under,t);
	}
	check(!r&&display_layer_set_readable(layer,&under,bo)==EPERM&&
		display_layer_set_readable(layer,t,other)==EINVAL&&!display_layer_set_readable(layer,t,bo),
		"only its owner lets an engine read a layer, and only as it is");
	engine->caps=GFX2D_CAP_ALL,t->draw=true,t->drawn=0,t->drawn_from=NULL;
	flush_workqueue(system_wq);
	if(!r)r=display_layers_set_visibility(&shown,1);
	if(!r)r=rotated_test_settle(t,console);
	check(!r&&t->drawn&&t->drawn_from==bo,"the engine draws it from there");
	if(!r){
		console[2]=0xff000000U|0xd13U;
		r=rotated_test_settle(t,console);
	}
	check(!r&&!t->torn,"with what its owner has written since");
	engine->caps=caps,t->draw=false;
	shown.visible=true;
	flush_workqueue(system_wq);
	(void)display_layers_set_visibility(&shown,1);
	if(layer)r=display_layer_destroy_owned(layer,t);
	gfx_bo_put(bo);
	gfx_bo_put(other);
	check(!r&&!rotated_test_settle(t,picture),"and what was over it is shown again");
}

/* Turned from wide to tall the picture has another shape, but is as large. */
static void rotated_test_reshaped(rotated_fixture*t,const uint32_t*picture){
	const file*memory;
	int r=rotated_test_settle(t,picture);
	memory=t->seen.memory;
	check(!r&&memory&&t->seen.width==3&&t->seen.height==2,"a turned output has its picture in memory of its own");
	if(!r)r=rotated_test_rotate(t,true,180);
	if(!r)r=rotated_test_draw(t,&(area){{0,0},{2,3}});
	check(!r&&t->seen.memory==memory&&t->seen.width==2&&t->seen.height==3,
		"turned on by 90 degrees it is drawn into the same memory");
	if(!r){
		const uint32_t*pixels=t->seen.pixels;
		bool drawn=!((pixels[4]|pixels[5])&0xffffffU);
		for(unsigned y=0;y<2U;y++)for(unsigned x=0;x<2U;x++)
			drawn&=!((pixels[y*2U+x]^picture[y*3U+x])&0xffffffU);
		check(drawn,"with nothing left there of what it was");
	}
	if(!r)r=rotated_test_rotate(t,true,90);
	if(!r)r=rotated_test_settle(t,picture);
	check(!r&&!t->torn&&t->seen.memory==memory&&t->seen.width==3,"and is whole again when it turns back");
}

/* An engine that draws the picture, too, and then one that leaves junk in it. */
static void rotated_test_drawn(rotated_fixture*t,uint32_t*picture,gfx2d_engine*engine){
	display_device*display=&t->f.display.display;
	area full={{0,0},{2,3}};
	uint32_t caps=engine->caps;
	bool shown=false;
	int r=rotated_test_new_picture(t,picture);
	engine->caps=GFX2D_CAP_ALL;
	t->draw=true,t->drawn=0;
	picture[1]=0xff000000U|0xa01U;
	if(!r)r=rotated_test_settle(t,picture);
	check(!r&&t->drawn,"an engine that can draws the picture before it turns it");
	t->draw_error=EIO,t->drawn=0;
	picture[1]=0xff000000U|0xa02U;
	r=rotated_test_settle(t,picture);
	check(!r&&t->drawn&&!t->torn,"a picture it failed to draw is not shown, and the CPU draws it");
	t->draw_error=0;
	r=rotated_test_asked_again(t,picture);
	if(!r)r=rotated_test_settle(t,picture);
	check(!r&&t->drawn>2&&!t->torn,"until the engine is asked again, and does it");
	{
		/* A frame on its way to the panel while the engine draws the next ones. */
		r=rotated_test_hold(t,picture,0xb01U);
		t->f.delay=false;
		complete(&t->f.finish);
		if(!r)r=rotated_test_settle(t,picture);
		check(!r&&!t->torn,"a picture drawn while a frame before it is held is shown whole");
	}

	r=rotated_test_new_picture(t,picture);
	display_set_cover(display,true);
	memset(t->panel,0x55,sizeof(t->panel));
	t->draw=true,t->draw_error=EIO,t->drawn=0;
	picture[1]=0xff000000U|0xa03U;
	(void)screen_refresh_replace(&display->screen,&full);
	/* If the screen is busy just then the next try is the CPU's, with what may be seen: nothing from before shows. */
	check(!r&&(rotated_test_black(t)||(rotated_test_shows(t,picture)&&!t->torn)),
		"covered it is black when that happens, or has the new picture at once");
	for(unsigned i=0;i<5000&&!shown;i++){
		rotated_test_pulse(t);
		flush_workqueue(system_wq);
		shown=rotated_test_shows(t,picture);
		if(!shown)task_msleep(1);
	}
	check(shown&&t->drawn==1&&!t->torn,"until the CPU has drawn it");
	task_msleep(1200);
	r=rotated_test_settle(t,picture);
	check(!r&&t->drawn==1,"and the engine is not asked again as long as it is covered");
	display_set_cover(display,false);
	t->draw_error=0;
	check(!rotated_test_asked_again(t,picture),"uncovered it is");
	t->draw=false;
	engine->caps=caps;
	check(!rotated_test_new_picture(t,picture),"and all is as before");
}

/* Removed while a restart is still to come: that one never comes. The output has no layer any more. */
static void rotated_test_removed(rotated_fixture*t){
	display_device*display=&t->f.display.display;
	unsigned saved=display_present_stuck_ms,starts=t->starts,stops;
	int r=EBUSY;
	display_present_stuck_ms=600000;
	t->lose=2;
	check(rotated_test_lost(t)&&display_present_stuck(display),"an output is stuck, and to be started anew later");
	flush_workqueue(system_wq);
	display_present_stuck_ms=300;
	display_restart_later(display,false);
	for(unsigned i=0;r==EBUSY&&i<100U;i++){
		r=display_device_unregister(display);
		if(r==EBUSY)task_msleep(1);
	}
	check(!r&&t->starts==starts,"it is removed before that");
	stops=t->stops;
	task_msleep(500);
	flush_workqueue(system_highpri_wq);
	check(t->starts==starts&&t->stops==stops,"and neither stopped nor started any more");
	display_present_stuck_ms=saved;
}

void test_display_rotated_present(void){
	rotated_fixture*t=zalloc(sizeof(*t));
	device dma_dev={0};
	gfx2d_engine engine={
		.name="rotated-present-test",
		.ops=&rotated_test_gfx_ops,
		.caps=GFX2D_CAP(GFX2D_ROTATE),
		.formats=GFX2D_FORMATS,
		.private_data=t,
		.validated=true,
	};
	display_device*display;
	gfx_bo*source=NULL,*kept[DISPLAY_FENCED_SLOTS];
	uint32_t*picture;
	display_layer*layer=NULL;
	display_layer_state layer_state={.visible=true,.opaque=true,.opacity=255};
	area full={{0,0},{2,3}};
	bool engine_registered=false,hardware=false;
	int r,fallback=0;
	check(t!=NULL,"rotated present fixture allocation");
	if(!t)return;
	display=&t->f.display.display;
	completion_init(&t->f.entered,"rotated-entered");
	completion_init(&t->f.finish,"rotated-finish");
	t->f.dev=(device){.driver=&rotated_test_driver.driver,.data=&t->f.display};
	t->f.display.modes[0]=(display_mode){
		.id=0,.width=2,.height=3,.stride=8,
		.format=FORMAT_BGRA8888,.refresh_millihz=60000,
	};
	engine_registered=gfx2d_engine_register(&engine)==0;
	check(engine_registered,"rotated present test registers an engine that turns");
	if(!engine_registered)goto out;
	display->dma_dev=&dma_dev;
	r=display_device_init_private(display,&t->f.dev,t->panel,sizeof(t->panel),
		t->f.display.modes,1,0);
	check(!r,"rotated present test initializes display");
	if(r)goto out;
	t->f.dev.of.fdt=(fdt)(uintptr_t)1;
	r=display_set_rotation_override(&t->f.dev,true,90);
	if(!r)r=gfx_bo_create_private(3,2,12,FORMAT_BGRA8888,&source);
	if(!r)r=display_layer_create_bo(&t->f.dev,&layer,1,source,&layer_state);
	check(!r&&layer,"rotated present test turns the output and creates a layer");
	if(r)goto out;
	picture=source->cpu;
	for(unsigned i=0;i<6;i++)picture[i]=0xff000000U|(i+1U);
	rotated_test_dark(t,picture);
	r=rotated_test_draw(t,&full);
	check(!r&&t->turns&&rotated_test_shows(t,picture)&&
		!display_rotation_last_turn(display,&hardware,&fallback)&&hardware,
		"an engine turns the picture onto a retained buffer, which is shown");
	{
		/* One pixel a frame: each buffer has to catch up with what the others were given. */
		bool followed=true;
		for(unsigned i=0;i<6;i++){
			unsigned x=1U-i/3U,y=i%3U;
			picture[i]=0xff000000U|(0x100U+i);
			r=rotated_test_draw(t,&(area){{x,y},{x+1U,y+1U}});
			followed&=!r&&rotated_test_shows(t,picture);
		}
		check(followed,"a buffer that missed frames gets their areas with its own");
	}
	rotated_test_stuck(t,picture);
	rotated_test_replaced(t,picture);
	for(unsigned i=0;i<ARRAY_SIZE(kept);i++)kept[i]=display->fenced_bo[i];
	/* The engine leaves junk and fails, over an area smaller than the junk. */
	t->error=EIO;
	t->turns=0;
	picture[0]=0xff000000U|0x200U;
	r=rotated_test_draw(t,&(area){{1,0},{2,1}});
	check(!r&&t->turns&&!t->torn&&rotated_test_shows(t,picture),
		"a turn the engine failed is drawn again whole by the CPU, and only that is shown");
	check(!display_rotation_last_turn(display,&hardware,&fallback)&&!hardware&&fallback==EIO,
		"and is known to have come from the CPU");
	t->error=0;
	picture[5]=0xff000000U|0x205U;
	r=rotated_test_draw(t,&(area){{0,2},{1,3}});
	check(!r&&!t->torn&&rotated_test_shows(t,picture)&&
		!display_rotation_last_turn(display,&hardware,&fallback)&&hardware,
		"the next turn is the engine's again");
	{
		/* One buffer is on the panel, one on its way there and one waits: a fourth frame finds none. */
		unsigned turns,commits=t->f.commits;
		int busy;
		display_present_queue_flush(display->present_queue);
		t->f.delay=true;
		picture[1]=0xff000000U|0x301U;
		r=screen_refresh_replace(&display->screen,&full);
		check(!r&&!selftest_wait_completion(&t->f.entered),"a frame is held on its way to the panel");
		picture[1]=0xff000000U|0x302U;
		if(!r)r=screen_refresh_replace(&display->screen,&full);
		turns=t->turns;
		picture[1]=0xff000000U|0x303U;
		busy=screen_refresh_replace(&display->screen,&full);
		check(!r&&busy==EBUSY&&t->turns==turns&&t->f.commits==commits,
			"with all buffers in use a frame waits, and nothing is turned for it");
		t->f.delay=false;
		complete(&t->f.finish);
		r=rotated_test_draw(t,&full);
		for(unsigned i=0;!r&&i<200&&!rotated_test_shows(t,picture);i++)
			r=rotated_test_draw(t,&full);
		check(!r&&!t->torn&&rotated_test_shows(t,picture),"and is shown once a buffer is free");
	}
	rotated_test_races(t,picture,&engine,&engine_registered);
	rotated_test_covered(t,picture);
	rotated_test_console(t,picture,layer);
	rotated_test_reshaped(t,picture);
	if(engine_registered)rotated_test_readable(t,picture,layer,&engine);
	if(engine_registered)rotated_test_drawn(t,picture,&engine);
	{
		bool same=true;
		(void)display_layer_destroy(layer);
		layer=NULL;
		r=rotated_test_rotate(t,false,0);
		if(!r)r=rotated_test_draw(t,&full);
		for(unsigned i=0;i<ARRAY_SIZE(kept);i++)same&=kept[i]&&kept[i]==display->fenced_bo[i];
		check(!r&&same,"the buffers stay when the output turns back");
		/* The first may see a frame sent before: that one more comes says composing with no layer ended. */
		check(!rotated_test_draw(t,&full)&&!rotated_test_draw(t,&full),"an output with no layer draws again and again");
	}
	rotated_test_removed(t);
out:
	if(t->f.delay)t->f.delay=false,complete(&t->f.finish);
	t->f.dev.of.fdt=NULL;
	if(layer)(void)display_layer_destroy(layer);
	gfx_bo_put(source);
	display_present_quiesced(&t->f.dev);
	if(t->f.display.display.present_queue)
		display_present_queue_flush(t->f.display.display.present_queue);
	if(t->f.display.display.registered)
		(void)display_device_unregister(&t->f.display.display);
	if(engine_registered)gfx2d_engine_unregister(&engine);
	free(t);
}
