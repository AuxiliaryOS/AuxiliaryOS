/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef AUXILIARYOS_GUI_SIMPLE_UI_H
#define AUXILIARYOS_GUI_SIMPLE_UI_H

#include <gui/shell-prefs.h>
#include <lvgl.h>

/* Keep foreground/background pairs together when switching appearance. */
typedef struct simple_palette {
	lv_color_t surface, ink, muted, fill, rule, danger;
} simple_palette;

static inline simple_palette simple_colors(shell_prefs_theme theme)
{
	bool light = theme == SHELL_PREFS_THEME_LIGHT;
	bool contrast = theme == SHELL_PREFS_THEME_HIGH_CONTRAST;
	return (simple_palette){
		.surface = light ? lv_color_white() : lv_color_black(),
		.ink = lv_color_hex(light ? 0x111111 : 0xf5f5f7),
		.muted = lv_color_hex(light ? 0x69696e : contrast ? 0xffffff : 0xa1a1a6),
		.fill = lv_color_hex(light ? 0xf3f3f4 : 0x1c1c1e),
		.rule = lv_color_hex(light ? 0xe5e5e7 : contrast ? 0xffffff : 0x343438),
		.danger = lv_color_hex(light ? 0xd70015 : 0xff6961),
	};
}
/* Tracking for headings, menu items and primary actions only. */
static inline void simple_tracking(lv_obj_t *label, uint32_t size)
{
	lv_obj_set_style_text_letter_space(label,-(int32_t)(shell_prefs_px(size)*34U/1000U),0);
}
#endif
