/* SPDX-License-Identifier: LGPL-3.0-or-later */

#include"lock.h"
#include<gui/i18n.h>
#include<gui/lvgl-fonts.h>
#include<gui/lvgl-material.h>
#include<gui/wm-client.h>
#include"../gui/lvgl-gfx2d.h"
#include<errno.h>
#include<lvgl.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<time.h>

/* Lengths at SHELL_PREFS_DPI_DEFAULT. */
#define SHELL_LOCK_KEY_SIZE 72
#define SHELL_LOCK_KEY_GAP 16
/* Smaller keys than this take the place of the text over them. */
#define SHELL_LOCK_KEY_LEAST 32
#define SHELL_LOCK_SWIPE_DISTANCE 80

static int32_t shell_lock_px(const shell_lock*lock,int32_t length){
	return (int32_t)shell_prefs_scale((uint32_t)length,lock->dpi);
}

/* The font of px pixels, made when it is first asked for. */
static const lv_font_t*shell_lock_text(shell_lock*lock,int32_t px){
	const lv_font_t*font;
	for(unsigned index=0;index<SHELL_LOCK_FONTS;index++){
		shell_lock_font*entry=&lock->fonts[index];
		if(entry->font&&entry->px==(uint32_t)px)return entry->font;
		if(entry->font)continue;
		if(!(font=aux_lv_font_make((uint32_t)px)))break;
		*entry=(shell_lock_font){.px=(uint32_t)px,.font=font};
		return font;
	}
	return aux_lv_font_small();
}

static void shell_lock_free_fonts(shell_lock_font*fonts){
	for(unsigned index=0;index<SHELL_LOCK_FONTS;index++)
		if(fonts[index].font)aux_lv_font_free(fonts[index].font);
}

/* Nothing of a PIN is left in memory, also not after its end. */
static void shell_lock_forget_pin(shell_lock*lock){
	explicit_bzero(lock->pin_buf,sizeof(lock->pin_buf));
}

/* A dot per digit typed, spaced so the count reads at a glance. */
static void shell_lock_refresh_pin(shell_lock*lock){
	char dots[sizeof(lock->pin_buf)*4U];
	size_t length,used=0;
	if(!lock||!lock->pin_label)return;
	length=strlen(lock->pin_buf);
	for(size_t index=0;index<length&&used+5U<sizeof(dots);index++){
		memcpy(dots+used,"\xE2\x80\xA2",3U);
		used+=3U;
		if(index+1U<length)dots[used++]=' ';
	}
	dots[used]=0;
	lv_label_set_text(lock->pin_label,dots);
}

/* The keypad once a PIN is asked for, in place of the clock where both do not fit; the swipe prompt until then. */
static void shell_lock_update_mode(shell_lock*lock){
	if(!lock||!lock->keypad||!lock->swipe)return;
	if(lock->pin_mode&&lock->cramped)lv_obj_add_flag(lock->top,LV_OBJ_FLAG_HIDDEN);
	else lv_obj_remove_flag(lock->top,LV_OBJ_FLAG_HIDDEN);
	if(lock->pin_mode){
		lv_obj_remove_flag(lock->keypad,LV_OBJ_FLAG_HIDDEN);
		lv_obj_add_flag(lock->swipe,LV_OBJ_FLAG_HIDDEN);
	}else{
		lv_obj_add_flag(lock->keypad,LV_OBJ_FLAG_HIDDEN);
		lv_obj_remove_flag(lock->swipe,LV_OBJ_FLAG_HIDDEN);
	}
}

/* The next minute, or no time at all for a lock screen nobody can see. */
static void shell_lock_schedule(shell_lock*lock){
	uint32_t period=LV_NO_TIMER_READY;
	struct timespec now;
	if(!lock->ticker)return;
	if(lock->active&&!lock->dark){
		period=60000U;
		if(clock_gettime(CLOCK_REALTIME,&now)==0)
			period=(uint32_t)(60-now.tv_sec%60)*1000U-(uint32_t)(now.tv_nsec/1000000L)+1U;
	}
	lv_timer_set_period(lock->ticker,period);
	lv_timer_reset(lock->ticker);
}

static void shell_lock_tick(lv_timer_t*timer){
	shell_lock*lock=lv_timer_get_user_data(timer);
	char text[32];
	time_t now=time(NULL);
	struct tm local;
	size_t length;
	bool half;
	if(!lock)return;
	shell_lock_schedule(lock);
	if(!lock->clock||!localtime_r(&now,&local))return;
	half=lock->prefs&&lock->prefs->clock_12h;
	if(half)snprintf(text,sizeof(text),"%d:%02d",local.tm_hour%12?:12,local.tm_min);
	if((half||strftime(text,sizeof(text),"%H:%M",&local))&&strcmp(lv_label_get_text(lock->clock),text))
		lv_label_set_text(lock->clock,text);
	if(!(length=strftime(text,sizeof(text),"%Y-%m-%d",&local)))return;
	/* The big digits leave no room beside them. */
	if(half)snprintf(text+length,sizeof(text)-length,"  %s",local.tm_hour<12?_("AM"):_("PM"));
	if(strcmp(lv_label_get_text(lock->date),text))lv_label_set_text(lock->date,text);
}

/* The line over the keypad: a prompt, or a refusal in the error colour. */
static void shell_lock_set_hint(shell_lock*lock,const char*text,bool error){
	aux_m3_scheme scheme;
	if(!lock||!lock->hint)return;
	aux_m3_scheme_for(&scheme,lock->prefs?lock->prefs->theme:SHELL_PREFS_THEME_DARK);
	if(strcmp(lv_label_get_text(lock->hint),text))lv_label_set_text(lock->hint,text);
	lv_obj_set_style_text_color(lock->hint,error?scheme.error:scheme.on_surface,0);
}

static void shell_lock_try_unlock(shell_lock*lock){
	if(!lock||!lock->prefs)return;
	if(!lock->prefs->lock_pin_hash[0]||
		shell_prefs_pin_matches(lock->prefs,lock->pin_buf)){
		lock->unlocked_pending=true;
		shell_lock_forget_pin(lock);
		shell_lock_refresh_pin(lock);
	}else{
		shell_lock_forget_pin(lock);
		shell_lock_refresh_pin(lock);
		shell_lock_set_hint(lock,_("Wrong PIN"),true);
	}
}

static void shell_lock_pin_digit(lv_event_t*event){
	shell_lock*lock=lv_event_get_user_data(event);
	uintptr_t digit=(uintptr_t)lv_obj_get_user_data(lv_event_get_target(event));
	size_t length;
	if(!lock||digit>9)return;
	length=strlen(lock->pin_buf);
	if(length+1>=sizeof(lock->pin_buf))return;
	lock->pin_buf[length]=(char)('0'+(int)digit);
	lock->pin_buf[length+1]=0;
	/* A new attempt takes the refusal away. */
	shell_lock_set_hint(lock,_("Enter PIN"),false);
	shell_lock_refresh_pin(lock);
}

static void shell_lock_pin_backspace(lv_event_t*event){
	shell_lock*lock=lv_event_get_user_data(event);
	size_t length;
	if(!lock)return;
	length=strlen(lock->pin_buf);
	if(length)explicit_bzero(&lock->pin_buf[length-1],1);
	shell_lock_refresh_pin(lock);
}

static void shell_lock_pin_enter(lv_event_t*event){
	shell_lock_try_unlock(lv_event_get_user_data(event));
}

static void shell_lock_gesture(lv_event_t*event){
	shell_lock*lock=lv_event_get_user_data(event);
	lv_event_code_t code=lv_event_get_code(event);
	lv_indev_t*indev;
	lv_point_t point;
	if(!lock||!lock->active)return;
	indev=lv_indev_active();
	if(code==LV_EVENT_PRESSED&&indev){
		lv_indev_get_point(indev,&point);
		lock->dragging=true;
		lock->drag_start_y=point.y;
		return;
	}
	if((code==LV_EVENT_RELEASED||code==LV_EVENT_PRESS_LOST)&&lock->dragging){
		lock->dragging=false;
		if(!indev)return;
		lv_indev_get_point(indev,&point);
		/* As far as a small screen lets a finger go. */
		if(lock->drag_start_y-point.y>
			LV_MIN(shell_lock_px(lock,SHELL_LOCK_SWIPE_DISTANCE),(int32_t)lock->height/3)){
			if(lock->prefs&&lock->prefs->lock_pin_hash[0]){
				lock->pin_mode=true;
				shell_lock_set_hint(lock,_("Enter PIN"),false);
				shell_lock_update_mode(lock);
			}else{
				lock->unlocked_pending=true;
			}
		}
	}
}

/* A plain box that lays out its children and takes no taps of its own. */
static lv_obj_t*shell_lock_box(lv_obj_t*parent,lv_flex_flow_t flow){
	lv_obj_t*box=lv_obj_create(parent);
	lv_obj_remove_style_all(box);
	lv_obj_set_size(box,LV_SIZE_CONTENT,LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(box,flow);
	lv_obj_set_flex_align(box,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_remove_flag(box,LV_OBJ_FLAG_CLICKABLE);
	lv_obj_remove_flag(box,LV_OBJ_FLAG_SCROLLABLE);
	return box;
}

static lv_obj_t*shell_lock_label(
	shell_lock*lock,lv_obj_t*parent,const char*text,int32_t size,lv_color_t color
){
	lv_obj_t*label=lv_label_create(parent);
	lv_label_set_text(label,text);
	lv_obj_set_style_text_font(label,shell_lock_text(lock,shell_lock_px(lock,size)),0);
	lv_obj_set_style_text_color(label,color,0);
	return label;
}

static lv_obj_t*shell_lock_key(
	shell_lock*lock,lv_obj_t*grid,const aux_m3_scheme*scheme,const lv_font_t*font,const char*text,
	uint32_t column,uint32_t row,lv_event_cb_t callback
){
	lv_obj_t*button=lv_button_create(grid);
	lv_obj_t*label=lv_label_create(button);
	lv_obj_set_style_radius(button,LV_RADIUS_CIRCLE,0);
	lv_obj_set_style_bg_color(button,scheme->surface_container_highest,0);
	lv_obj_set_style_bg_opa(button,LV_OPA_COVER,0);
	lv_obj_set_style_bg_color(button,scheme->secondary_container,LV_STATE_PRESSED);
	lv_obj_set_style_shadow_width(button,0,0);
	lv_obj_set_style_border_width(button,0,0);
	lv_obj_set_style_text_color(button,scheme->on_surface,0);
	lv_obj_set_style_text_font(label,font,0);
	lv_label_set_text(label,text);
	lv_obj_center(label);
	lv_obj_set_grid_cell(button,LV_GRID_ALIGN_STRETCH,(int32_t)column,1,LV_GRID_ALIGN_STRETCH,(int32_t)row,1);
	lv_obj_add_event_cb(button,callback,LV_EVENT_CLICKED,lock);
	return button;
}

void shell_lock_set_backdrop(shell_lock*lock,lv_image_dsc_t*image){
	lv_image_dsc_t*old;
	if(!lock||!lock->root){free(image);return;}
	if((old=lock->backdrop_image)){
		if(!image)lv_image_set_src(lock->backdrop,NULL);
		aux_lv_gfx2d_release_image(lv_obj_get_display(lock->root),old->data);
	}
	if(image&&!lock->backdrop){
		lock->backdrop=lv_image_create(lv_obj_get_parent(lock->root));
		lv_obj_set_size(lock->backdrop,LV_PCT(100),LV_PCT(100));
		lv_image_set_inner_align(lock->backdrop,LV_IMAGE_ALIGN_STRETCH);
		lv_obj_remove_flag(lock->backdrop,LV_OBJ_FLAG_CLICKABLE);
		lv_obj_move_to_index(lock->backdrop,0);
	}
	if(image)lv_image_set_src(lock->backdrop,image);
	lock->backdrop_image=image;
	if(lock->backdrop){
		if(image)lv_obj_remove_flag(lock->backdrop,LV_OBJ_FLAG_HIDDEN);
		else lv_obj_add_flag(lock->backdrop,LV_OBJ_FLAG_HIDDEN);
	}
	free(old);
}

static int32_t shell_lock_line(shell_lock*lock,int32_t size){
	return lv_font_get_line_height(shell_lock_text(lock,shell_lock_px(lock,size)));
}

/* The keys as large as they are meant to be, or as the screen has room for: all of them stay on it. */
static void shell_lock_measure(shell_lock*lock,int32_t*pad,int32_t*key,int32_t*gap){
	int32_t width=(int32_t)lock->width,height=(int32_t)lock->height,room;
	int32_t top=shell_lock_line(lock,88)+shell_lock_px(lock,4)+shell_lock_line(lock,18);
	int32_t prompt=shell_lock_line(lock,18)+shell_lock_line(lock,28)+2*shell_lock_px(lock,12);
	*pad=shell_lock_px(lock,48);
	*key=shell_lock_px(lock,SHELL_LOCK_KEY_SIZE);
	*gap=shell_lock_px(lock,SHELL_LOCK_KEY_GAP);
	lock->cramped=2**pad+top+prompt+4**key+3**gap>height;
	if(lock->cramped)*pad=LV_MIN(shell_lock_px(lock,12),height/16);
	lock->bare=lock->cramped&&(height-2**pad-prompt)/4<shell_lock_px(lock,SHELL_LOCK_KEY_LEAST);
	if(lock->bare)prompt=0;
	room=LV_MAX(LV_MIN((height-2**pad-prompt)/4,width/3),2);
	if(*key+*gap<=room)return;
	*gap=LV_MIN(*gap,room/5);
	*key=room-*gap;
}

static void shell_lock_build(shell_lock*lock){
	static int32_t columns[4],rows[5];
	lv_obj_t*screen=(lv_obj_t*)aux_lv_window_screen(lock->window);
	aux_m3_scheme scheme;
	lv_obj_t*top,*button;
	const lv_font_t*digits;
	int32_t pad,key,gap;
	shell_lock_measure(lock,&pad,&key,&gap);
	digits=shell_lock_text(lock,LV_MAX(LV_MIN(shell_lock_px(lock,28),key*3/5),1));
	/* The lock screen keeps the dark scheme whatever the desktop's, over its own backdrop. */
	aux_m3_scheme_for(&scheme,lock->prefs&&lock->prefs->theme==SHELL_PREFS_THEME_HIGH_CONTRAST?
		SHELL_PREFS_THEME_HIGH_CONTRAST:SHELL_PREFS_THEME_DARK);
	lv_obj_clean(screen);
	lv_obj_set_style_bg_color(screen,scheme.surface_container_low,0);
	lv_obj_set_style_bg_grad_color(screen,scheme.surface_container_lowest,0);
	lv_obj_set_style_bg_grad_dir(screen,LV_GRAD_DIR_VER,0);
	lv_obj_set_style_bg_opa(screen,LV_OPA_COVER,0);
	lock->root=lv_obj_create(screen);
	lv_obj_remove_style_all(lock->root);
	lv_obj_set_size(lock->root,LV_PCT(100),LV_PCT(100));
	lv_obj_set_flex_flow(lock->root,LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(lock->root,LV_FLEX_ALIGN_START,LV_FLEX_ALIGN_CENTER,LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_ver(lock->root,pad,0);
	lv_obj_remove_flag(lock->root,LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_add_flag(lock->root,LV_OBJ_FLAG_CLICKABLE);
	lv_obj_add_event_cb(lock->root,shell_lock_gesture,LV_EVENT_ALL,lock);

	lock->top=top=shell_lock_box(lock->root,LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(top,shell_lock_px(lock,4),0);
	lock->clock=shell_lock_label(lock,top,"--:--",88,scheme.on_surface);
	lock->date=shell_lock_label(lock,top,"",18,scheme.on_surface_variant);
	lv_obj_set_flex_grow(shell_lock_box(lock->root,LV_FLEX_FLOW_ROW),1);

	lock->keypad=shell_lock_box(lock->root,LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(lock->keypad,shell_lock_px(lock,12),0);
	lock->hint=shell_lock_label(lock,lock->keypad,_("Enter PIN"),18,scheme.on_surface);
	lock->pin_label=shell_lock_label(lock,lock->keypad,"",28,scheme.primary);
	lv_obj_set_style_min_height(lock->pin_label,shell_lock_line(lock,28),0);
	if(lock->bare){
		lv_obj_add_flag(lock->hint,LV_OBJ_FLAG_HIDDEN);
		lv_obj_add_flag(lock->pin_label,LV_OBJ_FLAG_HIDDEN);
	}
	{
		lv_obj_t*grid=lv_obj_create(lock->keypad);
		lv_obj_remove_style_all(grid);
		for(unsigned index=0;index<3U;index++)columns[index]=key;
		columns[3]=LV_GRID_TEMPLATE_LAST;
		for(unsigned index=0;index<4U;index++)rows[index]=key;
		rows[4]=LV_GRID_TEMPLATE_LAST;
		lv_obj_set_grid_dsc_array(grid,columns,rows);
		lv_obj_set_style_pad_gap(grid,gap,0);
		lv_obj_set_size(grid,LV_SIZE_CONTENT,LV_SIZE_CONTENT);
		lv_obj_remove_flag(grid,LV_OBJ_FLAG_SCROLLABLE);
		for(uint32_t digit=1;digit<=9U;digit++){
			char text[2]={(char)('0'+digit),0};
			button=shell_lock_key(lock,grid,&scheme,digits,text,
				(digit-1U)%3U,(digit-1U)/3U,shell_lock_pin_digit);
			lv_obj_set_user_data(button,(void*)(uintptr_t)digit);
		}
		(void)shell_lock_key(lock,grid,&scheme,digits,LV_SYMBOL_BACKSPACE,0,3,shell_lock_pin_backspace);
		button=shell_lock_key(lock,grid,&scheme,digits,"0",1,3,shell_lock_pin_digit);
		lv_obj_set_user_data(button,(void*)(uintptr_t)0);
		button=shell_lock_key(lock,grid,&scheme,digits,LV_SYMBOL_OK,2,3,shell_lock_pin_enter);
		lv_obj_set_style_bg_color(button,scheme.primary,0);
		lv_obj_set_style_text_color(button,scheme.on_primary,0);
	}

	lock->swipe=shell_lock_box(lock->root,LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(lock->swipe,shell_lock_px(lock,4),0);
	(void)shell_lock_label(lock,lock->swipe,LV_SYMBOL_UP,20,scheme.on_surface_variant);
	(void)shell_lock_label(lock,lock->swipe,_("Swipe up to unlock"),16,scheme.on_surface_variant);

	shell_lock_refresh_pin(lock);
	shell_lock_update_mode(lock);
	if(!lock->ticker)lock->ticker=lv_timer_create(shell_lock_tick,1000,lock);
	shell_lock_tick(lock->ticker);
}

int shell_lock_open(
	shell_lock*lock,unsigned output,uint32_t dpi,shell_prefs*prefs
){
	struct aux_lv_window_create options;
	gui_window_caps caps;
	if(!lock||!prefs){errno=EINVAL;return -1;}
	memset(lock,0,sizeof(*lock));
	lock->output=output;
	lock->dpi=dpi?dpi:SHELL_PREFS_DPI_DEFAULT;
	lock->prefs=prefs;
	if(gui_window_output_caps(output,&caps)<0)return -1;
	lock->width=caps.width;
	lock->height=caps.height;
	options=(struct aux_lv_window_create){
		.output=output,
		.width=caps.width,
		.height=caps.height,
		.dpi=lock->dpi,
		.title="Lock Screen",
		.role=WINDOW_ROLE_SHELL,
		.start_hidden=true,
		.secure_input=true,
	};
	lock->window=aux_lv_window_create(&options);
	if(!lock->window)return -1;
	shell_lock_build(lock);
	(void)gui_window_client_set_visible(aux_lv_window_client(lock->window),false,2);
	(void)gui_window_client_restack(
		aux_lv_window_client(lock->window),WINDOW_RESTACK_LOWER,3
	);
	aux_lv_window_set_refresh(lock->window,false);
	lock->active=false;
	return 0;
}

void shell_lock_close(shell_lock*lock){
	if(!lock)return;
	if(lock->ticker)lv_timer_delete(lock->ticker);
	shell_lock_set_backdrop(lock,NULL);
	if(lock->window)aux_lv_window_destroy(lock->window);
	shell_lock_free_fonts(lock->fonts);
	shell_lock_forget_pin(lock);
	memset(lock,0,sizeof(*lock));
}

int shell_lock_prepare(shell_lock*lock){
	if(!lock||!lock->window){errno=EINVAL;return -1;}
	/* What it was sent on its way out last time unlocks nothing now. */
	(void)aux_lv_window_poll(lock->window,0);
	aux_lv_timer_handler();
	lock->unlocked_pending=lock->dragging=false;
	lock->active=true;
	lock->pin_mode=false;
	shell_lock_forget_pin(lock);
	shell_lock_set_hint(lock,_("Enter PIN"),false);
	shell_lock_refresh_pin(lock);
	shell_lock_update_mode(lock);
	shell_lock_tick(lock->ticker);
	aux_lv_window_set_refresh(lock->window,true);
	aux_lv_window_become_default(lock->window);
	aux_lv_tick(16);
	aux_lv_timer_handler();
	(void)aux_lv_window_present(lock->window);
	return 0;
}

int shell_lock_show(shell_lock*lock){
	if(!lock||!lock->window){errno=EINVAL;return -1;}
	if(aux_lv_window_set_screen_on(lock->window,true)<0)return -1;
	lv_obj_invalidate(aux_lv_window_screen(lock->window));
	aux_lv_timer_handler();
	(void)aux_lv_window_present(lock->window);
	return 0;
}

/* Builds it again for the size it has now, behind the frame that still covers the output. */
static void shell_lock_rebuild(shell_lock*lock){
	lv_display_t*display=lv_display_get_default();
	lv_group_t*group=lv_group_get_default();
	lv_image_dsc_t*backdrop=lock->backdrop_image;
	shell_lock_font old[SHELL_LOCK_FONTS];
	shell_lock_forget_pin(lock);
	lock->dragging=false;
	/* What is there has them until it is built again. */
	memcpy(old,lock->fonts,sizeof(old));
	memset(lock->fonts,0,sizeof(lock->fonts));
	/* Its object goes with the others, its picture stays. */
	lock->backdrop=NULL;
	lock->backdrop_image=NULL;
	aux_lv_window_set_dpi(lock->window,lock->dpi);
	aux_lv_window_become_default(lock->window);
	shell_lock_build(lock);
	shell_lock_free_fonts(old);
	shell_lock_set_backdrop(lock,backdrop);
	lv_display_set_default(display);
	lv_group_set_default(group);
}

int shell_lock_fit(shell_lock*lock,uint32_t width,uint32_t height,uint32_t dpi){
	if(!lock||!lock->window)return 0;
	if(!dpi)dpi=SHELL_PREFS_DPI_DEFAULT;
	if(aux_lv_window_resize(lock->window,width,height,8)<0)return -1;
	if(lock->width!=width||lock->height!=height||lock->dpi!=dpi){
		lock->width=width;
		lock->height=height;
		lock->dpi=dpi;
		shell_lock_rebuild(lock);
		if(lock->active)lv_refr_now(aux_lv_window_display(lock->window));
	}
	return !lock->active||aux_lv_window_present(lock->window)>=0?0:-1;
}

void shell_lock_hide(shell_lock*lock,bool lower){
	if(!lock||!lock->window)return;
	lock->active=false;
	shell_lock_forget_pin(lock);
	shell_lock_schedule(lock);
	(void)aux_lv_window_set_screen_on(lock->window,false);
	if(lower)(void)gui_window_client_restack(
		aux_lv_window_client(lock->window),WINDOW_RESTACK_LOWER,6
	);
	aux_lv_window_set_refresh(lock->window,false);
}

void shell_lock_set_lit(shell_lock*lock,bool lit){
	if(!lock||lock->dark==!lit)return;
	lock->dark=!lit;
	if(!lock->ticker)return;
	if(lit&&lock->active)shell_lock_tick(lock->ticker);
	else shell_lock_schedule(lock);
}

int shell_lock_poll(shell_lock*lock,int timeout_ms){
	if(!lock||!lock->window||!lock->active)return 0;
	return aux_lv_window_poll(lock->window,timeout_ms);
}

bool shell_lock_consume_unlock(shell_lock*lock){
	if(!lock||!lock->window||!lock->unlocked_pending)return false;
	lock->unlocked_pending=false;
	return true;
}

void shell_lock_refresh_i18n(shell_lock*lock){
	if(!lock||!lock->window||!lock->active)return;
	shell_lock_refresh_pin(lock);
	shell_lock_set_hint(lock,_("Enter PIN"),false);
	shell_lock_tick(lock->ticker);
	(void)aux_lv_window_present(lock->window);
}
