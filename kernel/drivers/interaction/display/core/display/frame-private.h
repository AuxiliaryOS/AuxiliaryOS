/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef KERNEL_DISPLAY_FRAME_PRIVATE_H
#define KERNEL_DISPLAY_FRAME_PRIVATE_H

#include<kernel/interaction/display/display-frame.h>

#define DISPLAY_FRAME_STATS_SAMPLES 128U

struct display_frame_clock{
	spinlock lock;
	display_device*display;
	display_frame_state state;
	/* The power_generation the display bus was last told. */
	uint64_t power_announced;
	uint64_t done_times[DISPLAY_FRAME_STATS_SAMPLES];
	unsigned done_head;
	unsigned done_samples;
	uint64_t compose_frames,compose_pixels,compose_queue_us,compose_draw_us;
	uint64_t compose_logged_s;
	display_frame_listener*listeners;
	work_struct work;
	delayed_work fallback;
	uint64_t fallback_deadline_ns;
	size_t count;
	bool stopping;
};

extern int display_frame_init(display_device*display);
extern void display_frame_destroy(display_device*display);
extern void display_frame_disconnect(display_device*display);
extern void display_frame_mode_changed(display_device*display);
/* Count one fenced frame: the time to hand it over, and then until it was drawn. Any context. */
extern void display_frame_composed(display_device*display,uint64_t pixels,uint64_t queue_us,uint64_t draw_us);
extern void display_frame_bus_remove(device*dev);
/* Publish a changed output rotation to watchers of its Rotation property. */
extern void display_frame_bus_rotation_changed(device*dev);
/* Likewise the Power property; may sleep. */
extern void display_frame_bus_power_changed(device*dev);

#endif
