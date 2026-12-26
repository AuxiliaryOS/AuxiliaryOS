/* SPDX-License-Identifier: LGPL-3.0-or-later */

#ifndef AUXILIARYOS_USER_DESKTOP_SESSION_HOME_H
#define AUXILIARYOS_USER_DESKTOP_SESSION_HOME_H

#include"rehome.h"

/* The parts of rehome.c and home.c that only the other one uses. */

/* Whether windows may come to a display at all: a kiosk's own is the only one there. */
extern bool desktop_session_rehome_admits(
	const desktop_session_rehomes*rehomes,const desktop_session_windows*windows,
	const desktop_session_display*display
);
/* Only a desktop puts a window at a side; what an automatic mode comes to, its manager knows. */
extern bool desktop_session_rehome_floats(
	const desktop_session_options*options,const desktop_session_display*display
);
/* The call for the window of birth is over with error, if there is one. */
extern void desktop_session_home_drop(desktop_session_rehomes*rehomes,uint64_t birth,int error);
extern uint64_t desktop_session_home_step(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	const desktop_session_options*options,uint64_t now
);
/*
 * Whether the program of window, which was told to go home and closed it, still
 * can: 1 with its display in target, 0 if that is to be seen, or -1 and it stays
 * where it is. scope is the output its program belongs to.
 */
extern int desktop_session_home_way(
	desktop_session_rehomes*rehomes,desktop_session_windows*windows,
	const desktop_session_options*options,const desktop_session_window*window,
	unsigned scope,uint64_t now,uint64_t*wake,const desktop_session_display**target
);

#endif
