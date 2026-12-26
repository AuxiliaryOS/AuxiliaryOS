/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef AUXILIARYOS_GUI_LVGL_REHOME_H
#define AUXILIARYOS_GUI_LVGL_REHOME_H

/*
 * For the loop of a program whose window is movable: once its output went, the
 * session is asked where the window goes on. It answers when there is a place,
 * be that at once or when a display is plugged in again.
 *
 *	if(aux_lv_window_lost(window)){
 *		int step=aux_lv_rehome_step(&rehome,window,dpi);
 *		if(step<0)...the window is over, as if it had been closed
 *		if(step>0)...it is there again, hidden: make what is sized for the old
 *			output again, then aux_lv_rehome_show(&rehome,window);
 *	}else aux_lv_rehome_run(&rehome,window);
 *	...wait for aux_lv_rehome_wait_ms(&rehome,window) at most
 */

#include<gui/lvgl-window.h>
#include<stdbool.h>
#include<stdint.h>

#ifdef __cplusplus
extern "C"{
#endif

/* Zeroed it is ready for use; it must not move while a window is lost. */
typedef struct aux_lv_rehome{
	/* The window as the session knows it, 0 with none to tell of. */
	uint64_t birth;
	/* An open question, and its handle. */
	bool asking;
	int call;
	bool placed,refused;
	struct aux_lv_window_place place;
	char placement[16];
	/* When to ask again after a failure, 0 at once, and the wait before that. */
	uint64_t retry_at_ms;
	uint32_t delay_ms;
	/* How often in a row the question got no answer. */
	unsigned unanswered;
	/* The output it went to has another density: what is sized for the old one is to be made again. */
	bool rescaled;
	/* The manager was asked to show it, and is to be asked again at retry_at_ms if it could not. */
	bool showing,shown,show_failed;
	/* There is no manager to ask. */
	bool unmanaged;
	/* How often it could not be shown there. */
	unsigned show_failures;
	/*
	 * A window that is away asks when it may go home. Then it leaves by itself,
	 * and goes back to where it left if the session has no place for it after all.
	 */
	bool home_asking,home_ready,leaving;
	int home_call;
	struct aux_lv_window_place left;
}aux_lv_rehome;

/*
 * Takes a lost window on: 1 once it is made again, hidden, 0 while that is to
 * come, or -1 when it is not. configured is the density set by the user or the
 * program, 0 for that of the output.
 */
extern int aux_lv_rehome_step(aux_lv_rehome*rehome,aux_lv_window*window,uint32_t configured);
/* How long to wait for the next step if nothing else happens: milliseconds, or -1. */
extern int aux_lv_rehome_wait_ms(const aux_lv_rehome*rehome,const aux_lv_window*window);
/*
 * Tells the session of the window that was made again, and has the manager show
 * it, maximized or at a side if it was, under the window in use and without
 * taking the focus from that. On a locked output that is after the unlock:
 * nobody waits for it, the program goes on as with any window that is not shown.
 */
extern void aux_lv_rehome_show(aux_lv_rehome*rehome,aux_lv_window*window);
/*
 * To be called now and then while the window is not lost: asks again, and
 * brings its dialogs after it. 0, or -1 once it was refused so often that
 * nobody will see it: it is over then, as if it had been closed. The window is
 * lost after this when its own output is back, and goes there with the next step.
 */
extern int aux_lv_rehome_run(aux_lv_rehome*rehome,aux_lv_window*window);
/* The program is done with the window, lost or not. */
extern void aux_lv_rehome_end(aux_lv_rehome*rehome);

#ifdef __cplusplus
}
#endif
#endif
