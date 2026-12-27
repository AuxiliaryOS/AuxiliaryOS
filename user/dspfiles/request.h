/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* What a DSP asks its host for by the FastRPC listener, see docs/design/adsp-sensor-files.md. */
#ifndef _DSPFILES_REQUEST_H
#define _DSPFILES_REQUEST_H
#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>

/* The longest request, and the longest answer: 64 KiB of a file, and what is around it. */
#define DSPFILES_ROOM (68U*1024U)
#define DSPFILES_READ_MAX (64U*1024U)
#define DSPFILES_STRING_MAX 256U
#define DSPFILES_BUFFERS 3U

/* Results: errno values and those of AEEStdErr.h, as Qualcomm's library sends them. */
#define DSPFILES_OK 0U
#define DSPFILES_ENOENT 0x2U
#define DSPFILES_EBADF 0x9U
#define DSPFILES_UNABLE_TO_LOAD 0x6U
#define DSPFILES_UNSUPPORTED 0x14U

typedef enum dspfiles_op{
	/* Well formed as far as it is looked at, and not in the table. */
	DSPFILES_OTHER,
	/* Of the loader of services, handle 0. */
	DSPFILES_OPEN,
	DSPFILES_CLOSE,
	/* Of apps_std, handle 1. */
	DSPFILES_FOPEN,
	DSPFILES_FCLOSE,
	DSPFILES_FREAD,
	DSPFILES_FTELL,
	DSPFILES_FSEEK,
	DSPFILES_FLEN,
	DSPFILES_REWIND,
	DSPFILES_FEOF,
	DSPFILES_GETENV,
	DSPFILES_EXISTS,
	DSPFILES_OPENDIR,
	DSPFILES_CLOSEDIR,
	DSPFILES_READDIR,
	DSPFILES_STAT,
}dspfiles_op;

/* What next2 gives, next to the request itself: C in the design. */
typedef struct dspfiles_head{
	uint32_t context;
	uint32_t handle;
	uint32_t scalars;
	uint32_t length;
}dspfiles_head;

typedef struct dspfiles_request{
	uint32_t context,handle,scalars;
	/* Its number, that in the first word if the scalars have 31. */
	uint32_t method;
	dspfiles_op op;
	/* As many as the scalars have. Only DSPFILES_OTHER can have more than are kept here. */
	unsigned int inputs,outputs;
	/* In the room given to dspfiles_parse(); of no alignment but to 8 from its start. */
	const uint8_t*input[DSPFILES_BUFFERS];
	uint32_t input_length[DSPFILES_BUFFERS];
	uint32_t output_length[DSPFILES_BUFFERS];
	/* Checked: ends with the only NUL in it. NULL for what has none. */
	const char*name;
}dspfiles_request;

/*
 * Takes apart a request of head->length bytes in room, which has size. NULL if
 * it is one to answer, DSPFILES_OTHER included, or else what is wrong with it:
 * that is the end of the session.
 */
extern const char*dspfiles_parse(const dspfiles_head*head,const void*room,size_t size,dspfiles_request*request);

/* The number at a place in the first input, which the row of its method has. */
extern uint32_t dspfiles_number(const dspfiles_request*request,unsigned int index);

/*
 * The answer to a request that was done: its first output, and as much of the
 * second one as there is, the rest being zero. How long it is, or 0 if it does
 * not fit. One with another result than 0 has no answer.
 */
extern size_t dspfiles_answer(const dspfiles_request*request,const void*first,const void*second,size_t length,
	void*room,size_t size);

extern const char*dspfiles_op_name(dspfiles_op op);
#endif
