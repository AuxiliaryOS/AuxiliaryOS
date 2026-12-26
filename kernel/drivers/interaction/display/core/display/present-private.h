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

#endif
