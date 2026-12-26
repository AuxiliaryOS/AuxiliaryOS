/* SPDX-License-Identifier: LGPL-3.0-or-later */

#define TAG "window-input-touch-test"
#include<defines.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/core/log.h>
#include<kernel/interaction/display/display.h>
#include<kernel/interaction/input/input.h>
#include<kernel/tests/selftest.h>
#include<kernel/video/window.h>
#include"../../video/window/seat-private.h"

#define WINDOW_INPUT_TOUCH_WIDTH 800U
#define WINDOW_INPUT_TOUCH_HEIGHT 600U
#define WINDOW_INPUT_TOUCH_PANEL_MAX 4095U
#define WINDOW_INPUT_TOUCH_EVENTS 32U
#define WINDOW_INPUT_TOUCH_SLOTS 20U

struct window_input_touch {
	bool active;
	int32_t tool;
	int32_t x;
	int32_t y;
	int32_t pressure;
	int32_t major;
	int32_t minor;
	int32_t orientation;
};

struct window_input_frame {
	int32_t num_touches;
	struct window_input_touch touches[WINDOW_INPUT_TOUCH_SLOTS];
};

typedef struct window_input_touch_state{
	display_device display;
	display_mode mode;
	window_seat_event*events;
	size_t capacity;
	size_t count;
	unsigned flush;
}window_input_touch_state;

static unsigned window_input_touch_failures;

static int window_input_touch_flush(device*dev,const area*dirty){
	window_input_touch_state*state=dev?dev->data:NULL;
	if(unlikely(!state||!dirty))RET(EINVAL);
	state->flush++;
	return 0;
}

static const display_ops window_input_touch_ops={
	.flush=window_input_touch_flush,
};

static display_driver window_input_touch_driver={
	.driver={
		.id="window-input-touch-selftest",
		.name="Window generic input touch self test",
		.type=DRIVER_DISPLAY,
	},
	.ops=&window_input_touch_ops,
};

static void window_input_touch_check(bool valid,const char*message){
	if(valid)return;
	window_input_touch_failures++;
	log_error("FAIL: %s",message);
}

static void window_input_touch_event(
	window_seat*seat,const window_seat_event*event,void*data
){
	window_input_touch_state*state=data;
	(void)seat;
	if(!state||!event)return;
	if(state->count<state->capacity)
		state->events[state->count]=*event;
	state->count++;
}

static void window_input_touch_reset(window_input_touch_state*state){
	memzero(state->events,sizeof(*state->events)*state->capacity);
	state->count=0;
}

static size_t window_input_touch_touches(const window_input_touch_state*state){
	size_t touches=0;
	for(size_t index=0;index<state->count&&index<state->capacity;index++)
		if(state->events[index].type>=WINDOW_SEAT_EVENT_TOUCH_DOWN&&
			state->events[index].type<=WINDOW_SEAT_EVENT_TOUCH_CANCEL)
			touches++;
	return touches;
}

static int window_input_touch_setup(input_dev*input){
	int r;
	if(!input)return EINVAL;
	memzero(input,sizeof(*input));
	input->name="window-input-touch";
	input->phys="input/window";
	input->kind=INPUT_DEVICE_TOUCHSCREEN;
	input->id.bustype=BUS_VIRTUAL;
	r=input_set_capability(input,EV_KEY,BTN_TOUCH);
	if(r)return r;
	r=input_mt_init_slots(input,WINDOW_INPUT_TOUCH_SLOTS,INPUT_MT_DIRECT);
	if(r)return r;
	for(unsigned code=ABS_MT_TOUCH_MAJOR;code<=ABS_MT_TOOL_Y;code++){
		if(code==ABS_MT_SLOT||code==ABS_MT_TOOL_TYPE||
			code==ABS_MT_TRACKING_ID)continue;
		r=input_set_abs_params(input,code,0,
			(int)WINDOW_INPUT_TOUCH_PANEL_MAX,0,0,0);
		if(r)return r;
	}
	return input_register_device(input);
}

static int window_input_touch_route(
	window_seat*seat,input_dev*device,input_event_data*events,size_t count
){
	for(size_t index=0;index<count;index++){
		int r=window_seat_route_input(seat,device,&events[index]);
		if(r)return r;
	}
	return 0;
}

static int window_input_touch_report(
	window_seat*seat,input_dev*input,const struct window_input_frame*frame,
	input_event_data*events
){
	size_t count;
	if(!seat||!input||!frame||!events||frame->num_touches<0||
		frame->num_touches>(int32_t)WINDOW_INPUT_TOUCH_SLOTS)return EINVAL;
	for(unsigned slot=0;slot<WINDOW_INPUT_TOUCH_SLOTS;slot++){
		const struct window_input_touch*touch=&frame->touches[slot];
		unsigned tool=MT_TOOL_FINGER;
		input_mt_slot(input,slot);
		if(touch->active&&touch->tool>=MT_TOOL_FINGER&&
			touch->tool<=MT_TOOL_MAX)
			tool=(unsigned)touch->tool;
		input_mt_report_slot_state(input,tool,touch->active);
		if(!touch->active)continue;
		input_report_abs(input,ABS_MT_TOOL_TYPE,(int)tool);
		input_report_abs(input,ABS_MT_TOUCH_MAJOR,touch->major);
		input_report_abs(input,ABS_MT_TOUCH_MINOR,touch->minor);
		input_report_abs(input,ABS_MT_ORIENTATION,touch->orientation);
		input_report_abs(input,ABS_MT_PRESSURE,touch->pressure);
		input_report_abs(input,ABS_MT_POSITION_X,touch->x);
		input_report_abs(input,ABS_MT_POSITION_Y,touch->y);
	}
	input_report_key(input,BTN_TOUCH,frame->num_touches>0);
	input_sync(input);
	count=input_fetch_events(input,events,INPUT_EVENT_QUEUE_LEN);
	return window_input_touch_route(seat,input,events,count);
}

static bool window_input_touch_has(
	const window_input_touch_state*state,window_seat_event_type type,
	uint32_t slot,int64_t x,int64_t y
){
	for(size_t index=0;index<state->count&&index<state->capacity;index++){
		const window_seat_event*event=&state->events[index];
		if(event->type==type&&event->slot==slot&&
			event->global_x==x&&event->global_y==y)return true;
	}
	return false;
}

#define WINDOW_INPUT_TOUCH_LIFT (-1)
#define WINDOW_INPUT_TOUCH_MOVE (-2)

/* One contact of a device: down when tracking is an id, which a device says once, or moved, or lifted. */
static int window_input_touch_contact(
	window_seat*seat,input_dev*input,unsigned slot,int tracking,int x,int y
){
	input_event_data events[5]={{.type=EV_ABS,.code=ABS_MT_SLOT,.value=(int)slot}};
	size_t count=1;
	if(tracking!=WINDOW_INPUT_TOUCH_MOVE)
		events[count++]=(input_event_data){.type=EV_ABS,.code=ABS_MT_TRACKING_ID,.value=tracking};
	if(tracking!=WINDOW_INPUT_TOUCH_LIFT){
		events[count++]=(input_event_data){.type=EV_ABS,.code=ABS_MT_POSITION_X,.value=x};
		events[count++]=(input_event_data){.type=EV_ABS,.code=ABS_MT_POSITION_Y,.value=y};
	}
	events[count++]=(input_event_data){.type=EV_SYN,.code=SYN_REPORT};
	return window_input_touch_route(seat,input,events,count);
}

/* The slot of the only touch event told, when it is of this type. */
static uint32_t window_input_touch_slot(
	const window_input_touch_state*state,window_seat_event_type type
){
	uint32_t slot=UINT32_MAX;
	if(window_input_touch_touches(state)!=1)return UINT32_MAX;
	for(size_t index=0;index<state->count&&index<state->capacity;index++)
		if(state->events[index].type==type)slot=state->events[index].slot;
	return slot;
}

/* Two devices that both count their contacts from 0, with no finger down on either. */
static void window_input_touch_two_devices(
	window_input_touch_state*state,window_seat*seat,input_dev*first
){
	window_seat_state before={0},now={0};
	input_dev*second=zalloc(sizeof(*second));
	uint32_t slots=0;
	bool registered=false,seated=false,good=true;
	int r=second?window_input_touch_setup(second):ENOMEM;
	registered=!r;
	if(!r)r=window_seat_add_input(seat,second);
	seated=!r;
	window_input_touch_check(!r,"the seat takes a second touchscreen");
	if(r)goto done;
	window_input_touch_reset(state);
	r=window_input_touch_contact(seat,first,0,1000,100,200);
	window_input_touch_check(
		!r&&window_input_touch_slot(state,WINDOW_SEAT_EVENT_TOUCH_DOWN)==0,
		"the first device's contact keeps its number"
	);
	window_input_touch_reset(state);
	r=window_input_touch_contact(seat,second,0,1000,2048,1024);
	window_input_touch_check(
		!r&&window_input_touch_slot(state,WINDOW_SEAT_EVENT_TOUCH_DOWN)==1&&
			window_input_touch_has(state,WINDOW_SEAT_EVENT_TOUCH_DOWN,1,399,149),
		"a contact of another device with the same number gets one of its own"
	);
	window_input_touch_reset(state);
	r=window_input_touch_contact(seat,first,0,WINDOW_INPUT_TOUCH_LIFT,0,0);
	window_input_touch_check(
		!r&&window_input_touch_slot(state,WINDOW_SEAT_EVENT_TOUCH_UP)==0,
		"the lift of one device's contact is not the other's"
	);
	window_input_touch_reset(state);
	r=window_input_touch_contact(seat,second,0,WINDOW_INPUT_TOUCH_MOVE,1024,2048);
	window_input_touch_check(
		!r&&window_input_touch_slot(state,WINDOW_SEAT_EVENT_TOUCH_MOTION)==1,
		"a contact keeps its number while it is down"
	);
	window_input_touch_reset(state);
	r=window_input_touch_contact(seat,first,1,1001,100,200);
	window_input_touch_check(
		!r&&window_input_touch_slot(state,WINDOW_SEAT_EVENT_TOUCH_DOWN)==0,
		"a number given back is free for another contact"
	);
	window_input_touch_reset(state);
	r=window_seat_remove_input(seat,second);
	seated=false;
	window_input_touch_check(
		!r&&window_input_touch_slot(state,WINDOW_SEAT_EVENT_TOUCH_CANCEL)==1,
		"a device that goes away cancels its contact by the same number"
	);
	(void)window_input_touch_contact(seat,first,1,WINDOW_INPUT_TOUCH_LIFT,0,0);
	window_input_touch_reset(state);
	r=window_input_touch_contact(seat,first,1,1002,100,200);
	window_input_touch_check(
		!r&&window_input_touch_slot(state,WINDOW_SEAT_EVENT_TOUCH_DOWN)==1,
		"and gives it back"
	);
	(void)window_input_touch_contact(seat,first,1,WINDOW_INPUT_TOUCH_LIFT,0,0);
	r=window_seat_add_input(seat,second);
	seated=!r;
	if(!r)r=window_seat_get_state(seat,&before);
	for(unsigned index=0;!r&&index<WINDOW_SEAT_MAX_TOUCH_SLOTS;index++){
		bool own=index<WINDOW_INPUT_TOUCH_SLOTS;
		uint32_t slot;
		window_input_touch_reset(state);
		r=window_input_touch_contact(
			seat,own?first:second,own?index:index-WINDOW_INPUT_TOUCH_SLOTS,
			2000+(int)index,100+(int)index*8,200
		);
		slot=window_input_touch_slot(state,WINDOW_SEAT_EVENT_TOUCH_DOWN);
		if(slot>=WINDOW_SEAT_MAX_TOUCH_SLOTS||(slots&(uint32_t)BIT(slot)))good=false;
		else slots|=(uint32_t)BIT(slot);
	}
	window_input_touch_check(!r&&good&&slots==UINT32_MAX,"every slot goes to one contact");
	window_input_touch_reset(state);
	r=window_input_touch_contact(seat,second,19,3000,2048,1024);
	if(!r)r=window_input_touch_contact(seat,second,19,WINDOW_INPUT_TOUCH_MOVE,1024,2048);
	if(!r)r=window_input_touch_contact(seat,second,19,WINDOW_INPUT_TOUCH_LIFT,0,0);
	window_input_touch_check(
		!r&&!window_input_touch_touches(state)&&window_seat_get_state(seat,&now)==0&&
			now.dropped_touches==before.dropped_touches+1U&&
			now.active_touches==WINDOW_SEAT_MAX_TOUCH_SLOTS,
		"a contact too many goes nowhere and is counted once"
	);
	(void)window_input_touch_contact(seat,first,7,WINDOW_INPUT_TOUCH_LIFT,0,0);
	window_input_touch_reset(state);
	r=window_input_touch_contact(seat,second,19,3001,2048,1024);
	window_input_touch_check(
		!r&&window_input_touch_slot(state,WINDOW_SEAT_EVENT_TOUCH_DOWN)==7,
		"the next one gets the slot that was freed"
	);
	for(unsigned slot=0;slot<WINDOW_INPUT_TOUCH_SLOTS;slot++)
		(void)window_input_touch_contact(seat,first,slot,WINDOW_INPUT_TOUCH_LIFT,0,0);
done:
	if(seated)(void)window_seat_remove_input(seat,second);
	if(registered)(void)input_unregister_device(second);
	free(second);
	window_input_touch_check(
		window_seat_get_state(seat,&now)==0&&!now.active_touches,"no contact is left behind"
	);
}

static int window_input_touch_selftest(void){
	input_event_data*events=NULL;
	window_seat_event*seat_events=NULL;
	struct window_input_frame frame={0};
	window_input_touch_state state={
		.mode={
			.id=0,
			.width=WINDOW_INPUT_TOUCH_WIDTH,
			.height=WINDOW_INPUT_TOUCH_HEIGHT,
			.stride=WINDOW_INPUT_TOUCH_WIDTH*4U,
			.buffer_length=WINDOW_INPUT_TOUCH_WIDTH*WINDOW_INPUT_TOUCH_HEIGHT*4U,
			.format=FORMAT_RGBA8888,
		},
	};
	device dev={
		.driver=&window_input_touch_driver.driver,
		.data=&state,
	};
	window_config config={
		.id=1,
		.width=WINDOW_INPUT_TOUCH_WIDTH,
		.height=WINDOW_INPUT_TOUCH_HEIGHT,
		.format=FORMAT_RGBA8888,
		.opacity=255,
		.visible=true,
	};
	window_seat_state seat_state={0};
	input_dev*input=NULL;
	window_compositor*compositor=NULL;
	window_desktop*desktop=NULL;
	window_seat*seat=NULL;
	window*win=NULL;
	void*buffer=NULL;
	bool seated=false;
	bool input_registered=false;
	int r;

	window_input_touch_failures=0;
	if(!(buffer=zalloc(state.mode.buffer_length)))return ENOMEM;
	if(!(input=zalloc(sizeof(*input)))){free(buffer);return ENOMEM;}
	if(!(events=zalloc(sizeof(*events)*INPUT_EVENT_QUEUE_LEN))){
		free(input);free(buffer);return ENOMEM;
	}
	if(!(seat_events=zalloc(sizeof(*seat_events)*WINDOW_INPUT_TOUCH_EVENTS))){
		free(events);free(input);free(buffer);return ENOMEM;
	}
	state.events=seat_events;
	state.capacity=WINDOW_INPUT_TOUCH_EVENTS;
	r=display_device_init(
		&state.display,&dev,buffer,state.mode.buffer_length,&state.mode,1,0
	);
	if(!r)r=window_compositor_create(&dev,&compositor);
	if(!r)r=window_compositor_active_desktop(compositor,&desktop);
	if(!r)r=window_create_on_desktop(desktop,&config,&win);
	if(!r)r=window_compositor_commit(compositor);
	if(!r)r=window_seat_create(
		compositor,window_input_touch_event,&state,&seat
	);
	window_input_touch_check(
		!r&&seat,"a composited output accepts an input seat for touch"
	);
	if(!r){
		r=window_input_touch_setup(input);
		input_registered=!r;
	}
	window_input_touch_check(
		!r&&input_registered&&input->mt_slot_count==WINDOW_INPUT_TOUCH_SLOTS&&
			input_test_capability(input,EV_KEY,BTN_TOUCH)&&
			input_test_capability(input,EV_ABS,ABS_MT_POSITION_X),
		"the generic input core registers the multitouch device"
	);
	if(!r){
		r=window_seat_add_input(seat,input);
		seated=!r;
	}
	window_input_touch_check(
		!r&&seated&&window_seat_get_state(seat,&seat_state)==0&&
			seat_state.input_count==1,
		"the seat accepts the generic touchscreen as a direct input source"
	);
	if(!r&&seated){
		window_input_touch_reset(&state);
		frame.num_touches=1;
		frame.touches[0]=(struct window_input_touch){
			.active=true,
			.tool=MT_TOOL_FINGER,
			.x=2048,
			.y=1024,
			.pressure=50,
		};
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_input_touch_touches(&state)==1&&
				window_input_touch_has(
					&state,WINDOW_SEAT_EVENT_TOUCH_DOWN,0,399,149
				)&&window_seat_get_state(seat,&seat_state)==0&&
				seat_state.active_touches==1&&
				seat_state.pointer_x==399&&seat_state.pointer_y==149,
			"the seat scales a press from the panel range to the output"
		);
		window_input_touch_reset(&state);
		frame.touches[0].x=WINDOW_INPUT_TOUCH_PANEL_MAX;
		frame.touches[0].y=WINDOW_INPUT_TOUCH_PANEL_MAX;
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_input_touch_touches(&state)==1&&
				window_input_touch_has(
					&state,WINDOW_SEAT_EVENT_TOUCH_MOTION,0,
					WINDOW_INPUT_TOUCH_WIDTH-1,
					WINDOW_INPUT_TOUCH_HEIGHT-1
				),
			"a one-finger move reaches the compositor at the far corner"
		);
		window_input_touch_reset(&state);
		frame.num_touches=2;
		frame.touches[1]=(struct window_input_touch){
			.active=true,
			.tool=MT_TOOL_FINGER,
			.x=0,
			.y=0,
			.pressure=60,
		};
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_input_touch_touches(&state)==2&&
				window_input_touch_has(
					&state,WINDOW_SEAT_EVENT_TOUCH_DOWN,1,0,0
				)&&window_seat_get_state(seat,&seat_state)==0&&
				seat_state.active_touches==2,
			"a second contact down reports its own slot and position"
		);
		window_input_touch_reset(&state);
		frame.touches[0].x=1024;
		frame.touches[0].y=2048;
		frame.touches[1].x=WINDOW_INPUT_TOUCH_PANEL_MAX;
		frame.touches[1].y=0;
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_input_touch_touches(&state)==2&&
				window_input_touch_has(
					&state,WINDOW_SEAT_EVENT_TOUCH_MOTION,0,199,299
				)&&window_input_touch_has(
					&state,WINDOW_SEAT_EVENT_TOUCH_MOTION,1,
					WINDOW_INPUT_TOUCH_WIDTH-1,0
				),
			"both active contacts move independently in one frame"
		);
		window_input_touch_reset(&state);
		frame.num_touches=1;
		frame.touches[0].active=false;
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_input_touch_touches(&state)==2&&
				window_input_touch_has(
					&state,WINDOW_SEAT_EVENT_TOUCH_UP,0,199,299
				)&&window_seat_get_state(seat,&seat_state)==0&&
				seat_state.active_touches==1,
			"releasing one contact leaves the other contact active"
		);
		window_input_touch_reset(&state);
		frame.num_touches=0;
		frame.touches[1].active=false;
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_input_touch_touches(&state)==1&&
				window_input_touch_has(
					&state,WINDOW_SEAT_EVENT_TOUCH_UP,1,799,0
				)&&window_seat_get_state(seat,&seat_state)==0&&
				!seat_state.active_touches,
			"releasing the last contact leaves the seat idle"
		);
		window_input_touch_reset(&state);
		frame.num_touches=1;
		frame.touches[0]=(struct window_input_touch){
			.active=true,
			.tool=MT_TOOL_FINGER,
			.x=100,
			.y=200,
			.pressure=20,
		};
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_input_touch_touches(&state)==1&&
				window_input_touch_has(
					&state,WINDOW_SEAT_EVENT_TOUCH_DOWN,0,19,29
				)&&window_seat_get_state(seat,&seat_state)==0&&
				seat_state.active_touches==1,
			"a released slot is reusable for a new contact"
		);
		window_input_touch_reset(&state);
		frame.num_touches=0;
		frame.touches[0].active=false;
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_input_touch_touches(&state)==1&&
				window_input_touch_has(
					&state,WINDOW_SEAT_EVENT_TOUCH_UP,0,19,29
				)&&window_seat_get_state(seat,&seat_state)==0&&
				!seat_state.active_touches,
			"the reused contact releases cleanly"
		);
		/* The manager takes a finger from a window, and follows it from there. */
		window_input_touch_reset(&state);
		frame.num_touches=1;
		frame.touches[0].active=true;
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_reset(&state);
		window_input_touch_check(
			r==0&&window_seat_cancel_touches(seat,win)==0&&
				window_input_touch_touches(&state)==1&&
				state.events[0].type==WINDOW_SEAT_EVENT_TOUCH_CANCEL&&
				state.events[0].target_only&&!state.events[0].manager_only&&
				window_seat_cancel_touches(seat,win)==0&&
				window_input_touch_touches(&state)==1,
			"a window loses its touch to the manager once"
		);
		window_input_touch_reset(&state);
		frame.touches[0].x=2048;
		frame.touches[0].y=1024;
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_input_touch_touches(&state)==1&&state.events[0].manager_only&&
				window_input_touch_has(
					&state,WINDOW_SEAT_EVENT_TOUCH_MOTION,0,399,149
				),
			"the manager sees where the finger goes"
		);
		window_input_touch_reset(&state);
		frame.num_touches=0;
		frame.touches[0].active=false;
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_input_touch_touches(&state)==1&&state.events[0].manager_only&&
				state.events[0].type==WINDOW_SEAT_EVENT_TOUCH_UP&&
				window_seat_get_state(seat,&seat_state)==0&&!seat_state.active_touches,
			"and where it lifts"
		);
		window_input_touch_reset(&state);
		frame.num_touches=1;
		frame.touches[0].active=true;
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_input_touch_touches(&state)==1&&
				state.events[0].type==WINDOW_SEAT_EVENT_TOUCH_DOWN&&!state.events[0].manager_only,
			"the next finger is the window's again"
		);
		frame.num_touches=0;
		frame.touches[0].active=false;
		(void)window_input_touch_report(seat,input,&frame,events);
		window_input_touch_two_devices(&state,seat,input);
		/* A device that goes away with a finger down, as an injector's does. */
		window_input_touch_reset(&state);
		frame.num_touches=1;
		frame.touches[0]=(struct window_input_touch){
			.active=true,
			.tool=MT_TOOL_FINGER,
			.x=100,
			.y=200,
			.pressure=20,
		};
		r=window_input_touch_report(seat,input,&frame,events);
		window_input_touch_check(
			r==0&&window_seat_get_state(seat,&seat_state)==0&&
				seat_state.active_touches==1,
			"a contact is held while its device is removed"
		);
		window_input_touch_reset(&state);
		window_input_touch_check(
			window_seat_remove_input(seat,input)==0&&
				window_input_touch_touches(&state)==1&&
				state.events[0].type==WINDOW_SEAT_EVENT_TOUCH_CANCEL&&
				window_seat_get_state(seat,&seat_state)==0&&
				!seat_state.active_touches,
			"removing a device cancels its held contacts without any lift event"
		);
		seated=false;
	}
	if(win)(void)window_destroy(win);
	if(seat)(void)window_seat_destroy(seat);
	if(compositor)(void)window_compositor_destroy(compositor);
	if(state.display.registered)(void)display_device_unregister(&state.display);
	if(input_registered)(void)input_unregister_device(input);
	free(input);
	free(seat_events);
	free(events);
	free(buffer);
	return window_input_touch_failures?EIO:0;
}

REGISTER_DRIVER_SELFTEST(
	window_input_touch,"window-input-touch",
	"window seat delivery of generic input touch frames",
	window_input_touch_selftest,SELFTEST_DEFAULT
);
