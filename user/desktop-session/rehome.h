/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef AUXILIARYOS_USER_DESKTOP_SESSION_REHOME_H
#define AUXILIARYOS_USER_DESKTOP_SESSION_REHOME_H

#include"session.h"
#include"windows.h"
#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>
#include<sys/types.h>

/* An output that is back this soon was only shaken: its windows go nowhere else. */
#define DESKTOP_SESSION_REHOME_RETURN_MS 2000U
/* How long a display has to show its lock screen before somebody is told. */
#define DESKTOP_SESSION_REHOME_LOCK_MS 3000U
/* A move that may do later is tried again after this, doubled each time. */
#define DESKTOP_SESSION_REHOME_RETRY_MS 250U
#define DESKTOP_SESSION_REHOME_RETRIES 3U
/* No display chosen moves a program more often than this before it is given up. */
#define DESKTOP_SESSION_REHOME_MOVES 16U
#define DESKTOP_SESSION_REHOME_NAME_MAX 64U
/* No output in particular. */
#define DESKTOP_SESSION_REHOME_ANYWHERE UINT32_MAX

/* Where a window goes, in the pixels of the output, as the managers tell of windows. */
typedef struct desktop_session_rehome_place{
	unsigned transport;
	desktop_multimon_rect rect;
	const char*placement;
}desktop_session_rehome_place;

enum desktop_session_rehome_news{
	/* The program is still there, waiting for a display it may show on. */
	DESKTOP_SESSION_REHOME_WAITS,
	/* Its window is over: it could not be moved. */
	DESKTOP_SESSION_REHOME_CLOSED,
};

typedef struct desktop_session_rehome_ops{
	/* Whether the manager of a display holds its output now. */
	bool(*ready)(void*opaque,const desktop_session_display*display);
	/* The output number whose windows the program of window may open: 0, or -1 and errno. */
	int(*where)(void*opaque,const desktop_session_window*window,unsigned*transport);
	/* Asks for the lock screen of a display; its manager tells when it is up. */
	int(*lock)(void*opaque,const desktop_session_display*display);
	/*
	 * Has the program of window moved with all it started; how that went comes
	 * to desktop_session_rehome_moved with ticket, never from inside this.
	 */
	int(*move)(void*opaque,const desktop_session_window*window,
		unsigned from,unsigned to,uint64_t ticket);
	/* Answers call, which is over then: with place, or without one with error. */
	void(*answer)(void*opaque,void*call,int error,const desktop_session_rehome_place*place);
	void(*notify)(void*opaque,const char*name,unsigned transport,
		enum desktop_session_rehome_news news);
}desktop_session_rehome_ops;

typedef struct desktop_session_rehome{
	uint64_t birth;
	void*call;
	char name[DESKTOP_SESSION_REHOME_NAME_MAX];
	/* The move under way, 0 without one; done once it has ended, with error. */
	uint64_t ticket;
	bool done;
	int error;
	unsigned moves,retries;
	uint64_t retry_at;
	/* The display asked to lock, until lock_until. */
	bool lock_asked;
	uint32_t lock_display;
	uint64_t lock_until;
	/* Somebody has been told that it waits. */
	bool told;
}desktop_session_rehome;

/* Programs that lost a window with its output, and wait to hear where to open it again. */
typedef struct desktop_session_rehomes{
	const desktop_session_rehome_ops*ops;
	void*opaque;
	desktop_session_rehome items[DESKTOP_SESSION_WINDOWS_MAX];
	size_t count;
	uint64_t tickets;
}desktop_session_rehomes;

/*
 * owner asks where the window of birth goes. 0 keeps call until there is an
 * answer, which takes as long as it takes; otherwise an errno, ENOENT for a
 * window that is not known or never moves. An earlier call for the same window
 * is answered ECANCELED.
 */
extern int desktop_session_rehome_ask(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	uint64_t birth,pid_t owner,const char*name,void*call
);
/* The caller waits no more. The call is answered, though nobody hears it. */
extern void desktop_session_rehome_cancel(desktop_session_rehomes*rehomes,const void*call);
/* The session ends: all are answered ECANCELED, and may ask the next one. */
extern void desktop_session_rehome_clear(desktop_session_rehomes*rehomes);
extern void desktop_session_rehome_moved(desktop_session_rehomes*rehomes,uint64_t ticket,int error);
/*
 * Does what can be done now; it is all looked at again with each step of the
 * session. The time to look again without one, or UINT64_MAX.
 */
extern uint64_t desktop_session_rehome_step(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	const desktop_session_options*options,uint64_t now
);

#endif
