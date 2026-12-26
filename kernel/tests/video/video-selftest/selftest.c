/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include "video-selftest-private.h"
#include <stdlib.h>

void video_lock_screen_destroy(video_lock_screen*screen){
	if(!screen)return;
	if(screen->win)check(!window_destroy(screen->win),"the lock screen window goes");
	if(screen->compositor)check(!window_compositor_commit(screen->compositor)&&
		!window_compositor_destroy(screen->compositor),"and its compositor");
	display_test_release(&screen->test.display);
	free(screen);
}

video_lock_screen*video_lock_screen_create(void){
	video_lock_screen*screen=calloc(1,sizeof(*screen));
	const window_config config={.width=1,.height=1,.format=FORMAT_RGB888,.opacity=255,.visible=true};
	if(screen){
		screen->test.modes[0]=(display_mode){
			.width=4,.height=4,.stride=16,.buffer_length=sizeof(screen->output),
			.format=FORMAT_RGBA8888,.flags=DISPLAY_MODE_PREFERRED,
		};
		screen->dev=(device){.driver=&display_test_driver.driver,.data=&screen->test};
		if(!display_device_init(&screen->test.display,&screen->dev,screen->output,sizeof(screen->output),
				screen->test.modes,1,0)&&!window_compositor_create(&screen->dev,&screen->compositor)&&
			!window_create(screen->compositor,&config,&screen->win))return screen;
		video_lock_screen_destroy(screen);
	}
	check(false,"a lock screen to lock behind is made");
	return NULL;
}

static int video_selftest(void){
	passed=0,failed=0;
	log_debug("=== video self test start ===");
	test_area();
	test_color();
	test_drawing();
	test_console_scroll();
	test_display_framework();
	test_display_refresh_modes();
	test_display_frame_events();
	test_display_frame_bus();
	test_display_frame_unplug();
	test_window_endpoint_property();
	test_display_present();
	test_display_present_edges();
	test_display_present_bus();
	test_display_fenced_scanout_bo();
	test_display_rotated_present();
	test_display_software_layers();
	test_display_hardware_layers();
	test_display_primary_scanout();
	test_display_primary_cover();
	test_display_owned_layer();
	test_display_rotation();
	test_blit2d_engine();
	test_gfx2d();
	test_gfx2d_cpu();
	test_gfx2d_paint();
	test_gfx2d_bus();
	test_window_snapshot();
	test_window_compositor();
	test_window_borders();
	test_window_dynamic_layers();
	test_window_desktops();
	test_window_update_retry();
	test_window_visible_busy_state();
	test_window_present_busy_retry();
	test_window_clipboard();
	test_window_accessibility();
	test_window_device_input();
	test_window_input_secure_tag();
	test_window_seat_routing();
	test_kiosk_guard();
	test_window_safe_area();
#ifdef CONFIG_FULL_SELFTEST
	test_bootlogo_handoff();
#endif
	test_window_seat_rotation();
	test_window_bufferqueue();
	log_info("=== video self test done: %"FMT_S" passed, %"FMT_S" failed ===",passed,failed);
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(video,"video","video self test",video_selftest,SELFTEST_DEFAULT);
