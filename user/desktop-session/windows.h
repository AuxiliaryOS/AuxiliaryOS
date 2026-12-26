/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef AUXILIARYOS_USER_DESKTOP_SESSION_WINDOWS_H
#define AUXILIARYOS_USER_DESKTOP_SESSION_WINDOWS_H

#include"multimon.h"
#include<ipcbus.h>
#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>
#include<sys/types.h>

/* As many as all of a session's managers tell of together; what is over is not remembered. */
#define DESKTOP_SESSION_WINDOWS_MAX 256U

typedef struct desktop_session_window{
	/* No other window ever has the same. */
	uint64_t birth;
	uint32_t id;
	uint32_t display;
	uint32_t desktop;
	pid_t owner;
	desktop_multimon_rect rect;
	char placement[16];
	bool minimized;
	/* Its manager told of it no more, which says nothing yet: the output may be the one that went. */
	bool missing;
	/* It went with its output. pidfd tells of the end of its program, which nothing brings back then. */
	bool away;
	int pidfd;
}desktop_session_window;

/*
 * Which windows there are on each display, by what the managers say by
 * themselves; no program registers any. An all zero one is empty.
 */
typedef struct desktop_session_windows{
	desktop_session_window items[DESKTOP_SESSION_WINDOWS_MAX];
	size_t count;
}desktop_session_windows;

/*
 * What the manager of display says there is now: 1 if windows are missing in
 * it, 0, or -1 and errno. None is in a list that says it was truncated.
 */
extern int desktop_session_windows_told(
	desktop_session_windows*windows,uint32_t display,ipcbus_view value
);
/* Those missing on display are closed if its output is still there, or else away. */
extern void desktop_session_windows_settle(
	desktop_session_windows*windows,uint32_t display,bool attached
);
/* The output of display is gone, with all windows on it. */
extern void desktop_session_windows_lost(desktop_session_windows*windows,uint32_t display);
extern void desktop_session_windows_remove(desktop_session_windows*windows,size_t index);
extern void desktop_session_windows_clear(desktop_session_windows*windows);
extern desktop_session_window*desktop_session_windows_find(
	desktop_session_windows*windows,uint64_t birth
);

#endif
