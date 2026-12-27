/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* How the probe answers: the service is there, and has not one file. */
#ifndef _DSPFILES_REFUSE_H
#define _DSPFILES_REFUSE_H
#include"request.h"

typedef struct dspfiles_session{
	/* How often the service is open; each time has the same handle. */
	unsigned int opened;
}dspfiles_session;

/*
 * The result of a request that dspfiles_parse() let through, and in *length
 * how long its answer in room is, 0 with any other result than 0. NULL in
 * *wrong, or why this is the end of the session, and then no result.
 */
extern uint32_t dspfiles_refuse(dspfiles_session*session,const dspfiles_request*request,
	void*room,size_t size,uint32_t*length,const char**wrong);
#endif
