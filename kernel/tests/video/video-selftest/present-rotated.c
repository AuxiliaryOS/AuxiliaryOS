/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* A turned output with hardware planes: a 2D engine turns onto a retained buffer, which is presented. */
#include<string.h>
#include<kernel/tests/selftest.h>
#include"video-selftest-private.h"
#include"../../../drivers/interaction/display/core/display/frame-private.h"
#include<kernel/interaction/display/display-present.h>

extern int display_rotation_last_turn(const display_device*display,bool*hardware,int*fallback);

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
}rotated_fixture;

static int rotated_test_exec(gfx2d_engine*engine,const gfx2d_op*op,void*src,void*dst){
	rotated_fixture*t=engine->private_data;
	(void)src,(void)dst;
	t->turns++;
	if(!t->error)return gfx2d_cpu_exec(op);
	for(size_t i=0;i<op->dst->size/sizeof(uint32_t);i++)((uint32_t*)op->dst->cpu)[i]=ROTATED_JUNK;
	op->dst->cpu_error=t->error;
	return t->error;
}

static int rotated_test_check(gfx2d_engine*engine,const gfx2d_op*op){
	(void)engine;
	return op->cmd.op==GFX2D_ROTATE?0:ENOTSUP;
}

static int rotated_test_batch(gfx2d_engine*engine,const gfx2d_binding*ops,size_t count){
	(void)engine,(void)ops,(void)count;
	return ENOTSUP;
}

static const gfx2d_ops rotated_test_gfx_ops={
	.exec=rotated_test_exec,.batch=rotated_test_batch,.check_op=rotated_test_check,
};

static int rotated_test_commit(device*dev,gfx_bo*bo,const area*dirty,display_frame_state*state,bool*retained){
	rotated_fixture*t=container_of(
		container_of((display_test_state*)dev->data,rotated_output,display),rotated_fixture,f);
	(void)dirty;
	*retained=true;
	if(t->f.delay){
		complete(&t->f.entered);
		(void)wait_for_completion(&t->f.finish);
	}
	memcpy(t->shown,bo->cpu,sizeof(t->shown));
	for(unsigned i=0;i<ARRAY_SIZE(t->shown);i++)t->torn|=t->shown[i]==ROTATED_JUNK;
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
	(void)dev,(void)bo;
	return 0;
}

static int rotated_test_present_stop(device*dev){
	(void)dev;
	return 0;
}

static const display_ops rotated_test_ops={
	.compose=rotated_test_compose,
	.present_check=rotated_test_present_check,
	.present=rotated_test_commit,
	.present_stop=rotated_test_present_stop,
};
static const display_driver rotated_test_driver={
	.driver={.type=DRIVER_DISPLAY},
	.ops=&rotated_test_ops,
};

/* Whether the panel shows the picture: its bottom left is the panel's top left. */
static bool rotated_test_shows(const rotated_fixture*t,const uint32_t*picture){
	static const unsigned from[6]={3,0,4,1,5,2};
	for(unsigned i=0;i<ARRAY_SIZE(from);i++)
		if((t->shown[i]&0xffffffU)!=(picture[from[i]]&0xffffffU))return false;
	return true;
}

static void rotated_test_pulse(rotated_fixture*t){
	display_present_queue*q=t->f.display.display.present_queue;
	if(!q)return;
	display_present_queue_flush(q);
	display_frame_tick(&t->f.dev,DISPLAY_FRAME_TE,display_frame_now_ns());
	flush_work(&t->f.display.display.frame_clock->work);
	display_present_queue_flush(q);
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
	{
		bool same=true;
		(void)display_layer_destroy(layer);
		layer=NULL;
		r=display_set_rotation_override(&t->f.dev,false,0);
		if(!r)r=rotated_test_draw(t,&full);
		for(unsigned i=0;i<ARRAY_SIZE(kept);i++)same&=kept[i]&&kept[i]==display->fenced_bo[i];
		check(!r&&same,"the buffers stay when the output turns back");
	}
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
