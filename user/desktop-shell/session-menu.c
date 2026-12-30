/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"session-menu.h"
#include<gui/i18n.h>
#include<gui/lvgl-fonts.h>
#include<gui/lvgl-material.h>
#include<gui/simple-ui.h>
#include<errno.h>
#include<linux/input-event-codes.h>
#include<lvgl.h>
#include<string.h>

#define SHELL_SESSION_ACCESSIBILITY_ROOT_ID UINT64_C(1)
#define SHELL_SESSION_ACCESSIBILITY_WINDOW_ID UINT64_C(2)
#define SHELL_SESSION_ACCESSIBILITY_DIALOG_ID UINT64_C(3)
#define SHELL_SESSION_ACCESSIBILITY_ACTION_BASE UINT64_C(16)
#define SHELL_SESSION_ACCESSIBILITY_CONFIRM_ID UINT64_C(32)
#define SHELL_SESSION_ACCESSIBILITY_CANCEL_ID UINT64_C(33)

static const char*shell_session_action_name(shell_session_action action){
	switch(action){
	case SHELL_SESSION_ACTION_LOCK:return _("Lock");
	case SHELL_SESSION_ACTION_BOOT_MENU:return _("Boot Menu");
	case SHELL_SESSION_ACTION_LOGOUT:return _("Log Out");
	case SHELL_SESSION_ACTION_RESTART:return _("Restart");
	case SHELL_SESSION_ACTION_POWER_OFF:return _("Power Off");
	default:return "";
	}
}

static const char*shell_session_action_prompt(shell_session_action action){
	switch(action){
	case SHELL_SESSION_ACTION_LOGOUT:return _("End this desktop session?");
	case SHELL_SESSION_ACTION_RESTART:return _("Restart the system?");
	case SHELL_SESSION_ACTION_POWER_OFF:return _("Power off the system?");
	default:return _("Choose an action");
	}
}

static gui_rect shell_session_object_rect(lv_obj_t*object){
	lv_area_t area;
	if(!object||lv_obj_has_flag(object,LV_OBJ_FLAG_HIDDEN))return (gui_rect){0};
	lv_obj_get_coords(object,&area);
	if(area.x2<area.x1||area.y2<area.y1)return (gui_rect){0};
	return (gui_rect){
		.x=area.x1,
		.y=area.y1,
		.width=(uint32_t)((int64_t)area.x2-area.x1+1),
		.height=(uint32_t)((int64_t)area.y2-area.y1+1),
	};
}

static int shell_session_accessibility_add(
	shell_session_menu*menu,uint64_t id,uint64_t parent,
	gui_accessibility_role role,gui_rect frame,const char*name,uint32_t actions
){
	gui_accessibility_node node={
		.id=id,
		.parent_id=parent,
		.role=role,
		.actions=actions,
		.frame=frame,
		.name=name,
		.name_length=name?strlen(name):0,
	};
	if(menu->focused_id==id)node.state|=GUI_ACCESSIBILITY_STATE_FOCUSED;
	return gui_accessibility_upsert(&menu->accessibility,&node);
}

static int shell_session_accessibility_publish(shell_session_menu*menu){
	gui_window_client*client;
	gui_window_info info;
	const uint32_t activate=GUI_ACCESSIBILITY_ACTION_BIT(GUI_ACCESSIBILITY_ACTION_FOCUS)|
		GUI_ACCESSIBILITY_ACTION_BIT(GUI_ACCESSIBILITY_ACTION_ACTIVATE);
	if(!menu||!menu->window||!menu->active)return 0;
	client=aux_lv_window_client(menu->window);
	if(!(client->caps.features&WINDOW_FEATURE_ACCESSIBILITY))return 0;
	lv_obj_update_layout(menu->root);
	if(gui_window_client_get_info(client,&info)<0||gui_accessibility_tree_init(
		&menu->accessibility,menu->accessibility_nodes,
		sizeof(menu->accessibility_nodes)/sizeof(menu->accessibility_nodes[0])
	)<0)return -1;
	if(shell_session_accessibility_add(
		menu,SHELL_SESSION_ACCESSIBILITY_ROOT_ID,GUI_ACCESSIBILITY_ID_NONE,
		GUI_ACCESSIBILITY_ROLE_APPLICATION,(gui_rect){0,0,info.width,info.height},
		"Desktop Shell",0
	)<0||shell_session_accessibility_add(
		menu,SHELL_SESSION_ACCESSIBILITY_WINDOW_ID,SHELL_SESSION_ACCESSIBILITY_ROOT_ID,
		GUI_ACCESSIBILITY_ROLE_WINDOW,(gui_rect){0,0,info.width,info.height},
		"Session",0
	)<0||shell_session_accessibility_add(
		menu,SHELL_SESSION_ACCESSIBILITY_DIALOG_ID,SHELL_SESSION_ACCESSIBILITY_WINDOW_ID,
		GUI_ACCESSIBILITY_ROLE_DIALOG,shell_session_object_rect(menu->panel),
		menu->pending==SHELL_SESSION_ACTION_NONE?"Session":
			shell_session_action_name(menu->pending),0
	)<0)return -1;
	if(menu->pending==SHELL_SESSION_ACTION_NONE){
		for(shell_session_action action=SHELL_SESSION_ACTION_LOCK;
			action<SHELL_SESSION_ACTION_COUNT;action++)
			if(shell_session_accessibility_add(
				menu,SHELL_SESSION_ACCESSIBILITY_ACTION_BASE+(uint64_t)action,
				SHELL_SESSION_ACCESSIBILITY_DIALOG_ID,GUI_ACCESSIBILITY_ROLE_BUTTON,
				shell_session_object_rect(menu->option_buttons[action-1]),
				shell_session_action_name(action),activate
			)<0)return -1;
	}else if(shell_session_accessibility_add(
		menu,SHELL_SESSION_ACCESSIBILITY_CONFIRM_ID,SHELL_SESSION_ACCESSIBILITY_DIALOG_ID,
		GUI_ACCESSIBILITY_ROLE_BUTTON,shell_session_object_rect(menu->confirm_button),
		_("Confirm"),activate
	)<0)return -1;
	if(shell_session_accessibility_add(
		menu,SHELL_SESSION_ACCESSIBILITY_CANCEL_ID,SHELL_SESSION_ACCESSIBILITY_DIALOG_ID,
		GUI_ACCESSIBILITY_ROLE_BUTTON,shell_session_object_rect(menu->pending==SHELL_SESSION_ACTION_NONE?menu->close_button:menu->cancel_button),
		menu->pending==SHELL_SESSION_ACTION_NONE?_("Cancel"):_("Back"),activate
	)<0)return -1;
	menu->accessibility.focused_id=menu->focused_id;
	return gui_window_client_accessibility_set(
		client,&menu->accessibility,&menu->accessibility_generation
	);
}

#define SHELL_SESSION_ANIM_MS 180U

static void shell_session_anim_translate_y(void*object,int32_t value){
	if(object)lv_obj_set_style_translate_y(object,value,0);
}

static void shell_session_start_anim(
	lv_obj_t*object,lv_anim_exec_xcb_t callback,int32_t from,int32_t to,
	uint32_t duration
){
	lv_anim_t anim;
	if(!object||!callback)return;
	lv_anim_delete(object,callback);
	lv_anim_init(&anim);
	lv_anim_set_var(&anim,object);
	lv_anim_set_exec_cb(&anim,callback);
	lv_anim_set_values(&anim,from,to);
	lv_anim_set_duration(&anim,duration);
	lv_anim_set_path_cb(&anim,lv_anim_path_ease_out);
	lv_anim_start(&anim);
}

static int shell_session_menu_present(shell_session_menu*menu){
	if(!menu||!menu->window){errno=EINVAL;return -1;}
	aux_lv_tick(16);
	aux_lv_timer_handler();
	lv_refr_now(aux_lv_window_display(menu->window));
	if(shell_session_accessibility_publish(menu)<0)return -1;
	return aux_lv_window_present(menu->window);
}

static void shell_session_menu_update(shell_session_menu*menu){
	bool confirming;
	if(!menu||!menu->root)return;
	confirming=menu->pending!=SHELL_SESSION_ACTION_NONE;
	(void)aux_lv_window_set_secure_input(menu->window,confirming);
	lv_label_set_text(
		menu->title,confirming?shell_session_action_name(menu->pending):_("Session")
	);
	lv_label_set_text(menu->message,shell_session_action_prompt(menu->pending));
	lv_obj_t*actions=lv_obj_get_parent(menu->confirm_button);
	if(confirming){
		simple_palette colors=simple_colors(menu->theme);
		bool power=menu->pending==SHELL_SESSION_ACTION_POWER_OFF;
		lv_obj_add_flag(menu->options,LV_OBJ_FLAG_HIDDEN);
		lv_obj_add_flag(menu->close_button,LV_OBJ_FLAG_HIDDEN);
		lv_obj_remove_flag(menu->title,LV_OBJ_FLAG_HIDDEN);
		lv_obj_remove_flag(actions,LV_OBJ_FLAG_HIDDEN);
		lv_obj_set_style_bg_color(menu->confirm_button,power?colors.danger:colors.ink,0);
		lv_obj_set_style_text_color(menu->confirm_button,colors.surface,0);
		lv_label_set_text(lv_obj_get_child(menu->confirm_button,0),shell_session_action_name(menu->pending));
		lv_label_set_text(lv_obj_get_child(menu->cancel_button,0),_("Back"));
	}else{
		lv_obj_add_flag(menu->title,LV_OBJ_FLAG_HIDDEN);
		lv_obj_add_flag(actions,LV_OBJ_FLAG_HIDDEN);
		lv_obj_remove_flag(menu->close_button,LV_OBJ_FLAG_HIDDEN);
		lv_obj_remove_flag(menu->options,LV_OBJ_FLAG_HIDDEN);
	}
	lv_obj_set_style_pad_ver(menu->message,shell_prefs_scale(confirming?20:8,menu->dpi),0);
	lv_obj_scroll_to_y(menu->panel,0,LV_ANIM_OFF);
}

int shell_session_menu_select(shell_session_menu*menu,shell_session_action action){
	if(!menu||!menu->active||action<=SHELL_SESSION_ACTION_NONE||
		action>=SHELL_SESSION_ACTION_COUNT){errno=EINVAL;return -1;}
	if(action<SHELL_SESSION_ACTION_LOGOUT){
		if(menu->handler(menu->handler_opaque,action)<0)return -1;
		shell_session_menu_hide(menu);
		return 0;
	}
	menu->pending=action;
	menu->focused_id=SHELL_SESSION_ACCESSIBILITY_CONFIRM_ID;
	shell_session_menu_update(menu);
	lv_group_focus_obj(menu->confirm_button);
	return shell_session_menu_present(menu);
}

int shell_session_menu_confirm(shell_session_menu*menu){
	if(!menu||!menu->active||menu->pending<SHELL_SESSION_ACTION_LOGOUT||
		menu->pending>=SHELL_SESSION_ACTION_COUNT){errno=EINVAL;return -1;}
	if(menu->handler(menu->handler_opaque,menu->pending)<0){
		lv_label_set_text(menu->message,strerror(errno));
		(void)shell_session_menu_present(menu);
		return -1;
	}
	shell_session_menu_hide(menu);
	return 0;
}

void shell_session_menu_cancel(shell_session_menu*menu){
	if(!menu||!menu->active)return;
	if(menu->pending!=SHELL_SESSION_ACTION_NONE){
		shell_session_action previous=menu->pending;
		menu->pending=SHELL_SESSION_ACTION_NONE;
		menu->focused_id=SHELL_SESSION_ACCESSIBILITY_ACTION_BASE+previous;
		shell_session_menu_update(menu);
		lv_group_focus_obj(menu->option_buttons[previous-1]);
		(void)shell_session_menu_present(menu);
		return;
	}
	shell_session_menu_hide(menu);
}

static void shell_session_option_clicked(lv_event_t*event){
	shell_session_menu*menu=lv_event_get_user_data(event);
	shell_session_action action=(shell_session_action)(uintptr_t)
		lv_obj_get_user_data(lv_event_get_target(event));
	(void)shell_session_menu_select(menu,action);
}

static void shell_session_confirm_clicked(lv_event_t*event){
	(void)shell_session_menu_confirm(lv_event_get_user_data(event));
}

static void shell_session_cancel_clicked(lv_event_t*event){
	shell_session_menu_cancel(lv_event_get_user_data(event));
}

static shell_prefs_theme shell_session_saved_theme(void){
	shell_prefs prefs;
	shell_prefs_init(&prefs);
	(void)shell_prefs_load(&prefs,NULL);
	return prefs.theme;
}

/* A tap on the scrim, outside the panel, dismisses the whole menu. */
static void shell_session_scrim_clicked(lv_event_t*event){
	shell_session_menu*menu=lv_event_get_user_data(event);
	if(lv_event_get_target(event)!=menu->root)return;
	shell_session_menu_hide(menu);
}

static int32_t shell_session_px(const shell_session_menu*menu,uint32_t length){
	return (int32_t)shell_prefs_scale(length,menu->dpi);
}

/* Drops the theme's own looks, so the menu's local styles are all there is. */
static lv_obj_t*shell_session_plain(lv_obj_t*object){
	lv_obj_remove_style_all(object);
	lv_obj_remove_flag(object,LV_OBJ_FLAG_SCROLLABLE);
	return object;
}

static lv_obj_t*shell_session_option(shell_session_menu*menu,shell_session_action action){
	simple_palette colors=simple_colors(menu->theme);
	lv_obj_t*row=shell_session_plain(lv_button_create(menu->options));
	lv_obj_t*name=lv_label_create(row);
	lv_obj_set_size(row,LV_PCT(100),LV_SIZE_CONTENT);
	lv_obj_set_style_min_height(row,shell_session_px(menu,52),0);
	lv_obj_set_style_pad_ver(row,shell_session_px(menu,14),0);
	lv_obj_set_style_pad_hor(row,shell_session_px(menu,24),0);
	lv_obj_set_style_bg_color(row,colors.fill,LV_STATE_PRESSED);
	lv_obj_set_style_bg_opa(row,LV_OPA_COVER,LV_STATE_PRESSED);
	lv_obj_set_style_bg_color(row,colors.fill,LV_STATE_FOCUS_KEY);
	lv_obj_set_style_bg_opa(row,LV_OPA_COVER,LV_STATE_FOCUS_KEY);
	lv_obj_add_flag(row,LV_OBJ_FLAG_SCROLL_ON_FOCUS);
	if(action!=SHELL_SESSION_ACTION_LOCK){
		lv_obj_set_style_border_width(row,1,0);
		lv_obj_set_style_border_side(row,LV_BORDER_SIDE_TOP,0);
		lv_obj_set_style_border_color(row,colors.rule,0);
	}
	lv_obj_set_width(name,LV_PCT(100));
	lv_label_set_text(name,shell_session_action_name(action));
	lv_obj_set_style_text_font(name,aux_lv_font_px(17),0);
	simple_tracking(name,17);
	lv_obj_set_style_text_color(name,action==SHELL_SESSION_ACTION_POWER_OFF?colors.danger:colors.ink,0);
	lv_obj_align(name,LV_ALIGN_LEFT_MID,0,0);
	lv_obj_set_user_data(row,(void*)(uintptr_t)action);
	lv_obj_add_event_cb(row,shell_session_option_clicked,LV_EVENT_CLICKED,menu);
	return row;
}

/* A dialog button: text by default, filled when it confirms. */
static lv_obj_t*shell_session_button(
	shell_session_menu*menu,lv_obj_t*parent,const aux_m3_scheme*scheme,
	const char*text,lv_event_cb_t callback
){
	lv_obj_t*button=shell_session_plain(lv_button_create(parent));
	lv_obj_t*label=lv_label_create(button);
	lv_obj_set_size(button,LV_SIZE_CONTENT,shell_session_px(menu,48));
	lv_obj_set_style_pad_hor(button,shell_session_px(menu,20),0);
	lv_obj_set_style_radius(button,LV_RADIUS_CIRCLE,0);
	lv_obj_set_style_bg_color(button,simple_colors(menu->theme).muted,LV_STATE_PRESSED);
	lv_obj_set_style_bg_opa(button,LV_OPA_20,LV_STATE_PRESSED);
	lv_obj_set_style_outline_width(button,shell_session_px(menu,3),LV_STATE_FOCUS_KEY);
	lv_obj_set_style_outline_color(button,scheme->secondary,LV_STATE_FOCUS_KEY);
	lv_obj_set_style_text_color(button,simple_colors(menu->theme).ink,0);
	lv_obj_set_style_text_font(label,aux_lv_font_px(14),0);
	lv_label_set_text(label,text);
	lv_obj_center(label);
	lv_obj_add_event_cb(button,callback,LV_EVENT_CLICKED,menu);
	return button;
}

static void shell_session_menu_build(shell_session_menu*menu){
	lv_obj_t*screen=(lv_obj_t*)aux_lv_window_screen(menu->window);
	aux_m3_scheme scheme;
	lv_obj_t*actions;
	lv_display_t*display=lv_obj_get_display(screen);
	int32_t width=lv_display_get_horizontal_resolution(display);
	int32_t height=lv_display_get_vertical_resolution(display);
	bool sheet=width<shell_session_px(menu,600)&&height>width;
	simple_palette colors=simple_colors(menu->theme);
	aux_m3_scheme_for(&scheme,menu->theme);
	menu->root=screen;
	lv_obj_clean(screen);
	lv_obj_set_style_bg_opa(
		lv_display_get_layer_bottom(lv_obj_get_display(screen)),LV_OPA_TRANSP,0
	);
	/* The desktop shows dimmed through a scrim, and a tap on it closes the menu. */
	lv_obj_set_style_bg_color(screen,lv_color_black(),0);
	lv_obj_set_style_bg_opa(screen,LV_OPA_30,0);
	lv_obj_add_flag(screen,LV_OBJ_FLAG_CLICKABLE);
	lv_obj_remove_event_cb(screen,shell_session_scrim_clicked);
	lv_obj_add_event_cb(screen,shell_session_scrim_clicked,LV_EVENT_CLICKED,menu);
	menu->panel=shell_session_plain(lv_obj_create(screen));
	/* Taps on the panel itself stay there instead of reaching the scrim. */
	lv_obj_add_flag(menu->panel,LV_OBJ_FLAG_CLICKABLE);
	lv_obj_set_size(menu->panel,sheet?LV_PCT(100):shell_session_px(menu,360),LV_SIZE_CONTENT);
	if(!sheet)lv_obj_set_style_max_width(menu->panel,LV_PCT(92),0);
	lv_obj_set_style_max_height(menu->panel,LV_PCT(94),0);
	lv_obj_add_flag(menu->panel,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_scroll_dir(menu->panel,LV_DIR_VER);
	lv_obj_set_scrollbar_mode(menu->panel,LV_SCROLLBAR_MODE_ACTIVE);
	lv_obj_set_style_bg_color(menu->panel,colors.surface,0);
	lv_obj_set_style_bg_opa(menu->panel,LV_OPA_COVER,0);
	lv_obj_set_style_radius(menu->panel,shell_session_px(menu,sheet?24:16),0);
	lv_obj_set_style_pad_bottom(menu->panel,shell_session_px(menu,sheet?16:8),0);
	lv_obj_set_style_pad_top(menu->panel,shell_session_px(menu,8),0);
	lv_obj_set_flex_flow(menu->panel,LV_FLEX_FLOW_COLUMN);
	if(sheet){
		lv_obj_align(menu->panel,LV_ALIGN_BOTTOM_MID,0,0);
		lv_obj_t*handle=shell_session_plain(lv_obj_create(menu->panel));
		lv_obj_set_size(handle,shell_session_px(menu,32),shell_session_px(menu,4));
		lv_obj_set_style_radius(handle,LV_RADIUS_CIRCLE,0);
		lv_obj_set_style_bg_color(handle,colors.muted,0);
		lv_obj_set_style_bg_opa(handle,LV_OPA_40,0);
		lv_obj_remove_flag(handle,LV_OBJ_FLAG_CLICKABLE);
	}else lv_obj_center(menu->panel);
	lv_obj_set_flex_align(menu->panel,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	menu->title=lv_label_create(menu->panel);
	lv_obj_set_width(menu->title,LV_PCT(100));
	lv_obj_set_style_pad_hor(menu->title,shell_session_px(menu,24),0);
	lv_obj_set_style_pad_top(menu->title,shell_session_px(menu,16),0);
	lv_obj_set_style_text_font(menu->title,aux_lv_font_bold(24),0);
	simple_tracking(menu->title,24);
	lv_obj_set_style_text_color(menu->title,colors.ink,0);
	lv_obj_t*header=shell_session_plain(lv_obj_create(menu->panel));
	lv_obj_set_size(header,LV_PCT(100),LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(header,LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(header,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_left(header,shell_session_px(menu,24),0);
	lv_obj_set_style_pad_right(header,shell_session_px(menu,8),0);
	menu->message=lv_label_create(header);
	lv_obj_set_flex_grow(menu->message,1);
	lv_obj_set_style_text_font(menu->message,aux_lv_font_px(13),0);
	lv_obj_set_style_text_color(menu->message,colors.muted,0);
	menu->close_button=shell_session_button(menu,header,&scheme,LV_SYMBOL_CLOSE,shell_session_cancel_clicked);
	lv_obj_set_size(menu->close_button,shell_session_px(menu,48),shell_session_px(menu,48));
	lv_obj_set_style_pad_all(menu->close_button,0,0);
	lv_obj_set_style_text_color(menu->close_button,colors.muted,0);
	menu->options=shell_session_plain(lv_obj_create(menu->panel));
	lv_obj_remove_flag(menu->options,LV_OBJ_FLAG_CLICKABLE);
	lv_obj_set_size(menu->options,LV_PCT(100),LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(menu->options,LV_FLEX_FLOW_COLUMN);
	for(shell_session_action action=SHELL_SESSION_ACTION_LOCK;
		action<SHELL_SESSION_ACTION_COUNT;action++)
		menu->option_buttons[action-1]=shell_session_option(menu,action);
	actions=shell_session_plain(lv_obj_create(menu->panel));
	lv_obj_remove_flag(actions,LV_OBJ_FLAG_CLICKABLE);
	lv_obj_set_size(actions,LV_PCT(100),LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(actions,LV_FLEX_FLOW_ROW_WRAP);
	lv_obj_set_flex_align(actions,LV_FLEX_ALIGN_END,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(actions,shell_session_px(menu,8),0);
	lv_obj_set_style_pad_hor(actions,shell_session_px(menu,16),0);
	menu->cancel_button=shell_session_button(
		menu,actions,&scheme,_("Cancel"),shell_session_cancel_clicked
	);
	menu->confirm_button=shell_session_button(
		menu,actions,&scheme,_("Confirm"),shell_session_confirm_clicked
	);
	lv_obj_set_style_bg_opa(menu->confirm_button,LV_OPA_COVER,0);
	shell_session_menu_update(menu);
}

static void shell_session_window_event(
	void*opaque,aux_lv_window*window,const struct window_event*event
){
	shell_session_menu*menu=opaque;
	uint64_t id;
	(void)window;
	if(!menu||!event)return;
	if(menu->activity_handler)menu->activity_handler(menu->handler_opaque,event);
	if(event->type==WINDOW_EVENT_DESTROYED){menu->active=false;return;}
	if(event->type==WINDOW_EVENT_KEYBOARD_KEY&&event->input.input_value==1&&
		(event->input.input_code==KEY_ESC||event->input.input_code==KEY_BACK)){
		shell_session_menu_cancel(menu);
		return;
	}
	if(event->type!=WINDOW_EVENT_ACCESSIBILITY_ACTION||
		event->version!=WINDOW_ABI_VERSION)return;
	if(event->accessibility.snapshot_generation!=menu->accessibility_generation)return;
	id=event->accessibility.node_id;
	if(event->accessibility.action==WINDOW_ACCESSIBILITY_ACTION_FOCUS){
		menu->focused_id=id;
		(void)shell_session_accessibility_publish(menu);
		return;
	}
	if(event->accessibility.action!=WINDOW_ACCESSIBILITY_ACTION_ACTIVATE)return;
	if(id>SHELL_SESSION_ACCESSIBILITY_ACTION_BASE&&
		id<SHELL_SESSION_ACCESSIBILITY_ACTION_BASE+SHELL_SESSION_ACTION_COUNT){
		(void)shell_session_menu_select(
			menu,(shell_session_action)(id-SHELL_SESSION_ACCESSIBILITY_ACTION_BASE)
		);
	}else if(id==SHELL_SESSION_ACCESSIBILITY_CONFIRM_ID)
		(void)shell_session_menu_confirm(menu);
	else if(id==SHELL_SESSION_ACCESSIBILITY_CANCEL_ID)shell_session_menu_cancel(menu);
}

int shell_session_menu_open(
	shell_session_menu*menu,unsigned output,uint32_t dpi,
	shell_session_action_handler handler,
	shell_session_activity_handler activity_handler,void*opaque
){
	struct aux_lv_window_create options;
	gui_window_caps caps;
	if(!menu||!handler){errno=EINVAL;return -1;}
	memset(menu,0,sizeof(*menu));
	menu->output=output,menu->dpi=dpi?:96,menu->handler=handler;
	menu->activity_handler=activity_handler;
	menu->handler_opaque=opaque;
	if(gui_window_output_caps(output,&caps)<0)return -1;
	if(!caps.width||!caps.height){errno=ENOSPC;return -1;}
	options=(struct aux_lv_window_create){
		.output=output,
		.x=0,
		.y=0,
		.width=caps.width,
		.height=caps.height,
		.dpi=menu->dpi,
		.title="Session",
		.role=WINDOW_ROLE_SHELL,
		.decorated=false,
		.start_hidden=true,
		.transparent=true,
		.own_accessibility=true,
		.event_observer=shell_session_window_event,
		.event_opaque=menu,
	};
	menu->window=aux_lv_window_create(&options);
	if(!menu->window)return -1;
	menu->theme=shell_session_saved_theme();
	shell_session_menu_build(menu);
	/* Pre-warm GPU BO mapping and glyph atlas while hidden so opening is instant. */
	aux_lv_window_skip_flush_damage(menu->window,true);
	lv_refr_now(aux_lv_window_display(menu->window));
	aux_lv_window_skip_flush_damage(menu->window,false);
	aux_lv_window_set_refresh(menu->window,false);
	return 0;
}

void shell_session_menu_close(shell_session_menu*menu){
	if(!menu)return;
	if(menu->window)aux_lv_window_destroy(menu->window);
	memset(menu,0,sizeof(*menu));
}

int shell_session_menu_show(shell_session_menu*menu){
	shell_prefs_theme theme;
	if(!menu||!menu->window){errno=EINVAL;return -1;}
	/* The theme may have changed since the menu was drawn. */
	if((theme=shell_session_saved_theme())!=menu->theme){
		menu->theme=theme;
		shell_session_menu_build(menu);
	}
	menu->active=true,menu->pending=SHELL_SESSION_ACTION_NONE;
	menu->focused_id=SHELL_SESSION_ACCESSIBILITY_ACTION_BASE+SHELL_SESSION_ACTION_LOCK;
	shell_session_menu_update(menu);
	lv_group_focus_obj(menu->option_buttons[0]);
	if(menu->root&&menu->panel){
		int32_t offset_y = shell_session_px(menu, 48);
		lv_anim_delete(menu->root,NULL);
		lv_anim_delete(menu->panel,NULL);
		lv_obj_set_style_bg_opa(menu->root, LV_OPA_30, 0);
		lv_obj_set_style_opa(menu->panel, LV_OPA_COVER, 0);
		lv_obj_set_style_translate_y(menu->panel,offset_y,0);
		shell_session_start_anim(
			menu->panel,shell_session_anim_translate_y,
			offset_y,0,SHELL_SESSION_ANIM_MS
		);
	}
	if(gui_window_client_set_visible(
		aux_lv_window_client(menu->window),true,++menu->cookie
	)<0)goto fail;
	if(aux_lv_window_client(menu->window)->caps.features&WINDOW_FEATURE_RESTACK)
		if(gui_window_client_restack(
			aux_lv_window_client(menu->window),WINDOW_RESTACK_RAISE,++menu->cookie
		)<0)goto fail;
	aux_lv_window_set_refresh(menu->window,true);
	aux_lv_window_become_default(menu->window);
	return shell_session_menu_present(menu);
fail:
	menu->active=false;
	if(menu->root)lv_anim_delete(menu->root,NULL);
	if(menu->panel)lv_anim_delete(menu->panel,NULL);
	(void)gui_window_client_set_visible(
		aux_lv_window_client(menu->window),false,++menu->cookie
	);
	aux_lv_window_set_refresh(menu->window,false);
	return -1;
}

void shell_session_menu_hide(shell_session_menu*menu){
	if(!menu||!menu->window)return;
	menu->active=false,menu->pending=SHELL_SESSION_ACTION_NONE;
	if(menu->root){
		lv_anim_delete(menu->root,NULL);
		lv_obj_set_style_bg_opa(menu->root,LV_OPA_30,0);
	}
	if(menu->panel){
		lv_anim_delete(menu->panel,NULL);
		lv_obj_set_style_opa(menu->panel,LV_OPA_COVER,0);
		lv_obj_set_style_translate_y(menu->panel,0,0);
	}
	(void)aux_lv_window_set_secure_input(menu->window,false);
	menu->focused_id=GUI_ACCESSIBILITY_ID_NONE;
	menu->accessibility_generation=0;
	(void)gui_window_client_set_visible(
		aux_lv_window_client(menu->window),false,++menu->cookie
	);
	if(aux_lv_window_client(menu->window)->caps.features&WINDOW_FEATURE_RESTACK)
		(void)gui_window_client_restack(
			aux_lv_window_client(menu->window),WINDOW_RESTACK_LOWER,++menu->cookie
		);
	aux_lv_window_set_refresh(menu->window,false);
}

int shell_session_menu_poll(shell_session_menu*menu,int timeout_ms){
	if(!menu||!menu->window||!menu->active)return 0;
	return aux_lv_window_poll(menu->window,timeout_ms);
}

void shell_session_menu_refresh_i18n(shell_session_menu*menu){
	if(!menu||!menu->window)return;
	for(shell_session_action action=SHELL_SESSION_ACTION_LOCK;
		action<SHELL_SESSION_ACTION_COUNT;action++){
		lv_obj_t*label=lv_obj_get_child(menu->option_buttons[action-1],0);
		if(label)lv_label_set_text(label,shell_session_action_name(action));
	}
	{
		lv_obj_t*label=lv_obj_get_child(menu->confirm_button,0);
		if(label)lv_label_set_text(label,_("Confirm"));
	}
	shell_session_menu_update(menu);
	if(menu->active)(void)shell_session_menu_present(menu);
}
