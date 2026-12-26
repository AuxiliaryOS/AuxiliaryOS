/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef AUXILIARYOS_USER_DESKTOP_SHELL_LOCK_H
#define AUXILIARYOS_USER_DESKTOP_SHELL_LOCK_H

#include<gui/lvgl-window.h>
#include<gui/shell-prefs.h>
#include<lvgl.h>
#include<stdbool.h>
#include<stdint.h>

typedef struct shell_lock shell_lock;

/* Each size of text on it, in pixels. */
#define SHELL_LOCK_FONTS 8U

typedef struct shell_lock_font{
	uint32_t px;
	const lv_font_t*font;
}shell_lock_font;

struct shell_lock{
	aux_lv_window*window;
	lv_obj_t*root;
	/* The clock and the date. */
	lv_obj_t*top;
	lv_obj_t*clock;
	lv_obj_t*date;
	lv_obj_t*hint;
	lv_obj_t*pin_label;
	/* The keypad shows once a swipe asks for the PIN; the swipe prompt until then. */
	lv_obj_t*keypad;
	lv_obj_t*swipe;
	lv_timer_t*ticker;
	/* The user's wallpaper behind it all; the gradient of the screen shows without one. */
	lv_obj_t*backdrop;
	lv_image_dsc_t*backdrop_image;
	char pin_buf[16];
	bool unlocked_pending;
	bool pin_mode;
	/* The screen has no room for the clock over the keypad. */
	bool cramped;
	/* Nor for a line of text over keys that can be told apart. */
	bool bare;
	bool active;
	/* The display is off: the clock stands until it is lit. */
	bool dark;
	int32_t drag_start_y;
	bool dragging;
	unsigned output;
	/* The screen it is laid out for. */
	uint32_t width;
	uint32_t height;
	uint32_t dpi;
	/* Its own, for that density: the shell may have another, or go back to it. */
	shell_lock_font fonts[SHELL_LOCK_FONTS];
	shell_prefs*prefs;
};

extern int shell_lock_open(shell_lock*lock,unsigned output,uint32_t dpi,shell_prefs*prefs);
extern void shell_lock_close(shell_lock*lock);
/* Takes the picture over and frees it; NULL goes back to the gradient. */
extern void shell_lock_set_backdrop(shell_lock*lock,lv_image_dsc_t*image);
/* Draws the lock screen as it first shows, still hidden: the manager locks before it is seen. */
extern int shell_lock_prepare(shell_lock*lock);
extern int shell_lock_show(shell_lock*lock);
/* Covers an output of this size and density, shown or not; what was typed of a PIN on another is gone. */
extern int shell_lock_fit(shell_lock*lock,uint32_t width,uint32_t height,uint32_t dpi);
/* Lowered at once where no manager takes it away; one that does may still be showing it go. */
extern void shell_lock_hide(shell_lock*lock,bool lower);
extern void shell_lock_set_lit(shell_lock*lock,bool lit);
extern int shell_lock_poll(shell_lock*lock,int timeout_ms);
extern bool shell_lock_consume_unlock(shell_lock*lock);
extern void shell_lock_refresh_i18n(shell_lock*lock);

#endif
