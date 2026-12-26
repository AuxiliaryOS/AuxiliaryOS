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
	/* The output it was on: its number, and the kernel's for that time it was attached. */
	unsigned transport;
	uint64_t attachment;
	/* How that output was when it was last told to be there. */
	bool locked,kiosk;
	/* Its manager told of it no more, which says nothing yet: the output may be the one that went. */
	bool missing;
	/* It went with its output. pidfd tells of the end of its program, which nothing brings back then. */
	bool away;
	/* When it was first seen to be away, 0 before. */
	uint64_t away_since;
	int pidfd;
	/* Where it was before it had to go to another display; none without a placement. */
	struct{
		uint32_t display;
		desktop_multimon_rect rect;
		char placement[16];
	}home;
}desktop_session_window;

/* A display whose manager tells of its windows; none is known of others. */
typedef struct desktop_session_windows_output{
	uint32_t display;
	unsigned transport;
	uint64_t attachment;
	bool locked;
	/* Its lock screen is up, not only the output locked. */
	bool lock_shown;
	bool kiosk;
}desktop_session_windows_output;

/*
 * Which windows there are on each display, by what the managers say by
 * themselves; no program registers any. An all zero one is empty.
 */
typedef struct desktop_session_windows{
	desktop_session_window items[DESKTOP_SESSION_WINDOWS_MAX];
	size_t count;
	desktop_session_windows_output outputs[DESKTOP_MULTIMON_MAX_DISPLAYS];
	size_t output_count;
}desktop_session_windows;

/*
 * What the manager of a display says there is now: 1 if windows are missing in
 * it, 0, or -1 and errno. None is in a list that says it was truncated. from
 * tells which display it is; whether that is locked is in value.
 */
extern int desktop_session_windows_told(
	desktop_session_windows*windows,const desktop_session_windows_output*from,ipcbus_view value
);
/* The manager of display is gone, and what it said of the display with it. */
extern void desktop_session_windows_unknown(desktop_session_windows*windows,uint32_t display);
extern const desktop_session_windows_output*desktop_session_windows_output_of(
	const desktop_session_windows*windows,uint32_t display
);
/*
 * owner opened the window now in place of the one of birth, which was away:
 * 0, or -1 and errno.
 */
extern int desktop_session_windows_became(
	desktop_session_windows*windows,uint64_t birth,uint64_t now,pid_t owner
);
/* owner wants the window of birth back no more. One still open is not forgotten. */
extern int desktop_session_windows_forget(
	desktop_session_windows*windows,uint64_t birth,pid_t owner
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
