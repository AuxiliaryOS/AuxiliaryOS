/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef KERNEL_DISPLAY_PRESENT_PRIVATE_H
#define KERNEL_DISPLAY_PRESENT_PRIVATE_H

#include<kernel/interaction/display/display-present.h>

extern display_present_queue*display_present_queue_get_display(display_device*display);
extern void display_present_destroy(display_device*display);
extern int display_present_stop(display_device*display);
/* The output was covered: returns once no present from before that is still on its way. */
extern void display_present_cover(display_device*display);
/* A composed frame did not reach the screen, or one did. */
extern void display_scene_lost(display_device*display);
extern void display_scene_shown(display_device*display);
/* A redraw waiting for its next try is tried now. */
extern void display_cover_retry(display_device*display);
/*
 * Two scenes in a row failed on their way: nothing more is taken until a frame is done or the output stops. To
 * know that none is done by now, have the queue look first; not under a lock which a present takes.
 */
extern bool display_present_stuck(display_device*display);
extern void display_present_look(display_device*display);
/*
 * Around a flush of something else than a scene. The id is of the scene shown if none is on its way, else 0. Once
 * a frame is done after clock, that flush is what is shown, and the scene is released. For that the done count has
 * to belong to the flush: with an id every scene handed over has been waited for, no other can be until the flush
 * is over, as it holds the screen, and a pulse without a finished frame does not count (display_frame_tick()).
 */
extern uint64_t display_present_shown(display_device*display,display_frame_state*clock);
extern void display_present_replaced(display_device*display,uint64_t id,const display_frame_state*clock);

#endif
