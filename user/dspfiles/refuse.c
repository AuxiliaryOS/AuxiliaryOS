/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include<endian.h>
#include<limits.h>
#include<string.h>
#include"refuse.h"

#define SERVICE "apps_std"
#define SERVICE_HANDLE 1U

uint32_t dspfiles_refuse(dspfiles_session*session,const dspfiles_request*request,
	void*room,size_t size,uint32_t*length,const char**wrong){
	uint32_t first[2]={0};
	*length=0;
	*wrong=NULL;
	if(request->handle&&!session->opened){
		*wrong="a request is for a service that is not open";
		return DSPFILES_EBADF;
	}
	switch(request->op){
		case DSPFILES_OPEN:
			if(strcmp(request->name,SERVICE)||session->opened==UINT_MAX)return DSPFILES_UNABLE_TO_LOAD;
			/* The handle and no error. */
			first[0]=htole32(SERVICE_HANDLE);
			session->opened++;
			break;
		case DSPFILES_CLOSE:
			if(!session->opened||dspfiles_number(request,0)!=SERVICE_HANDLE)return DSPFILES_EBADF;
			session->opened--;
			break;
		case DSPFILES_FOPEN:
		case DSPFILES_EXISTS:
		case DSPFILES_OPENDIR:
		case DSPFILES_STAT:
		case DSPFILES_GETENV:
			return DSPFILES_ENOENT;
		case DSPFILES_OTHER:
			return DSPFILES_UNSUPPORTED;
		default:
			/* It was given no file and no directory. */
			return DSPFILES_EBADF;
	}
	*length=(uint32_t)dspfiles_answer(request,first,NULL,0,room,size);
	return DSPFILES_OK;
}
