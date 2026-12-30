/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef AUXILIARYOS_DESKTOP_SHELL_HOME_GRID_H
#define AUXILIARYOS_DESKTOP_SHELL_HOME_GRID_H

#include <gui/simple-ui.h>
#include <gui/lvgl-fonts.h>
#include <string.h>

static inline unsigned home_columns(unsigned width, unsigned dpi, bool short_screen)
{
	unsigned columns = width / shell_prefs_scale(96, dpi);
	if(width < shell_prefs_scale(600, dpi)){
		if(width < shell_prefs_scale(320, dpi))return 3;
		return width < shell_prefs_scale(480, dpi) ? 4 : 5;
	}
	if(short_screen || width < shell_prefs_scale(840, dpi))return LV_MIN(columns, 8U);
	return LV_MIN(columns, 10U);
}

/* Match the stable desktop entry icon, never the translated app name. */
static inline const char *home_symbol(const char *name)
{
	static const struct { const char *name, *symbol; } icons[] = {
		{"terminal", "\uf120"}, {"file-manager", LV_SYMBOL_DIRECTORY},
		{"settings", LV_SYMBOL_SETTINGS}, {"confmgr", "\uf1de"},
		{"bootmenu", "\uf0cb"}, {"boot-linux", LV_SYMBOL_PLAY},
		{"uefi-dxe-load", "\uf2db"}, {"mount-manager", LV_SYMBOL_EJECT},
		{"log-viewer", "\uf022"}, {"clipboard", "\uf328"},
		{"calendar", "\uf073"}, {"image-viewer", LV_SYMBOL_IMAGE},
		{"calculator", "\uf1ec"}, {"text-editor", "\uf15c"},
		{"system-monitor", "\uf3fd"}, {"pointer-test", "\uf245"},
		{"busmgr", "\uf0e8"}, {"abootimg", "\uf17b"},
		{"emulated-input", LV_SYMBOL_KEYBOARD}, {"acpi", "\uf0e7"},
		{"partition-manager", "\uf0a0"}, {"registry-editor", "\uf0e8"},
		{"boot-config", "\uf0ae"}, {"files", LV_SYMBOL_DIRECTORY},
	};
	if(name)for(size_t i=0; i<sizeof(icons)/sizeof(icons[0]); i++)
		if(!strcmp(name,icons[i].name))return icons[i].symbol;
	return "\uf009";
}

static inline lv_obj_t *home_icon(lv_obj_t *button, const char *name,
		unsigned size, unsigned dpi, simple_palette colors)
{
	lv_obj_t *tile=lv_obj_create(button);
	lv_obj_remove_style_all(tile);
	lv_obj_remove_flag(tile,LV_OBJ_FLAG_CLICKABLE|LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_size(tile,size,size);
	lv_obj_set_style_bg_color(tile,colors.fill,0);
	lv_obj_set_style_bg_opa(tile,LV_OPA_COVER,0);
	lv_obj_set_style_radius(tile,(size*3U+5U)/10U,0);
	lv_obj_t *symbol=lv_label_create(tile);
	lv_label_set_text(symbol,home_symbol(name));
	lv_obj_set_style_text_font(symbol,aux_lv_font_px(size<=shell_prefs_scale(48,dpi)?18:size<=shell_prefs_scale(56,dpi)?21:24),0);
	lv_obj_set_style_text_color(symbol,colors.ink,0);
	lv_obj_center(symbol);
	return tile;
}
#endif
