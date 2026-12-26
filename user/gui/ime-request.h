/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef AUXILIARYOS_GUI_IME_REQUEST_H
#define AUXILIARYOS_GUI_IME_REQUEST_H

/*
 * What one window wants of the input method, kept until its manager has done
 * it. A manager that is not there, starts again or refuses is asked again when
 * something changes: it is back, or the owner says that the window is. Wanting
 * the same once more is no change, so an owner may say it in every turn of its
 * loop. Nothing waits for an answer, and nothing is asked while all is as wanted.
 */

#include<gui/window-client.h>
#include<stdbool.h>
#include<stdint.h>

typedef struct gui_ime_request{
	/* The manager's object, and the window's id there. */
	char path[GUI_WINDOW_PATH_MAX];
	uint32_t window;
	/* The manager coming and going, and the call it has not answered yet; -1 for none. */
	int watch;
	int call;
	bool wanted;
	/* The manager is known to have it so, and how. */
	bool known;
	bool shown;
	/* What the call under way asks for. */
	bool asked;
	/* The last call came to nothing: the next one waits for a change. */
	bool refused;
	/* The manager went, and with it all it was told. */
	bool gone;
}gui_ime_request;

/* It stays where it is: its address is given to the bus. */
extern void gui_ime_request_init(gui_ime_request*request);
/* Wants it shown or hidden for window at the manager path; again asks also when it is so already. */
extern void gui_ime_request_set(
	gui_ime_request*request,const char*path,uint32_t window,bool shown,bool again
);
/* Asks again for what is wanted and was not done, or could not be watched. */
extern void gui_ime_request_retry(gui_ime_request*request);
/* What the watch of the manager says, an ipcbus_msg_type. */
extern void gui_ime_request_heard(gui_ime_request*request,uint32_t type);
/* The window is gone, and its input method with it; what was wanted is still known. */
extern void gui_ime_request_forget(gui_ime_request*request);
/* Hides what may be shown and ends all of it. */
extern void gui_ime_request_close(gui_ime_request*request);

#endif
