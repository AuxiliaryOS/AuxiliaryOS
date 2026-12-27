/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include<endian.h>
#include<string.h>
#include"request.h"

#define HANDLE_LOADER 0U
#define HANDLE_FILES 1U
/* In five bits of the scalars: the number is the first word of the first input. */
#define METHOD_IN_INPUT 31U
#define NAME_ROOM_MAX 1024U

/* The first input and the first output have a fixed length. What the others have is said by the first input. */
typedef struct dspfiles_row{
	uint32_t handle,scalars;
	dspfiles_op op;
	uint16_t first_input,first_output;
	const char*name;
}dspfiles_row;

static const dspfiles_row rows[]={
	{HANDLE_LOADER,0x00020200U,DSPFILES_OPEN,8,8,"open"},
	{HANDLE_LOADER,0x01010200U,DSPFILES_CLOSE,8,4,"close"},
	{HANDLE_FILES,0x00030100U,DSPFILES_FOPEN,8,4,"fopen"},
	{HANDLE_FILES,0x03010000U,DSPFILES_FCLOSE,4,0,"fclose"},
	{HANDLE_FILES,0x04010200U,DSPFILES_FREAD,8,8,"fread"},
	{HANDLE_FILES,0x08010100U,DSPFILES_FTELL,4,4,"ftell"},
	{HANDLE_FILES,0x09010000U,DSPFILES_FSEEK,12,0,"fseek"},
	{HANDLE_FILES,0x0a010100U,DSPFILES_FLEN,4,8,"flen"},
	{HANDLE_FILES,0x0b010000U,DSPFILES_REWIND,4,0,"rewind"},
	{HANDLE_FILES,0x0c010100U,DSPFILES_FEOF,4,4,"feof"},
	{HANDLE_FILES,0x10020200U,DSPFILES_GETENV,8,4,"getenv"},
	{HANDLE_FILES,0x16020100U,DSPFILES_EXISTS,4,1,"fileExists"},
	{HANDLE_FILES,0x1a020100U,DSPFILES_OPENDIR,4,8,"opendir"},
	{HANDLE_FILES,0x1b010000U,DSPFILES_CLOSEDIR,8,0,"closedir"},
	{HANDLE_FILES,0x1c010100U,DSPFILES_READDIR,8,264,"readdir"},
	{HANDLE_FILES,0x1f020100U,DSPFILES_STAT,8,96,"stat"},
};

const char*dspfiles_op_name(dspfiles_op op){
	for(size_t i=0;i<sizeof(rows)/sizeof(*rows);i++)if(rows[i].op==op)return rows[i].name;
	return "other";
}

static uint32_t read_number(const uint8_t*from){
	uint32_t value;
	memcpy(&value,from,sizeof(value));
	return le32toh(value);
}

uint32_t dspfiles_number(const dspfiles_request*request,unsigned int index){
	return read_number(request->input[0]+index*sizeof(uint32_t));
}

/* The next length at *at, which has no alignment. */
static bool take_length(const uint8_t*room,size_t length,size_t*at,uint32_t*value){
	if(length-*at<sizeof(*value))return false;
	*value=read_number(room+*at);
	*at+=sizeof(*value);
	return true;
}

/*
 * All inputs, each with its length in front, and the lengths of the outputs:
 * that is all of it. A method that is not in the table may have more of them
 * than there is a place for: those are checked, and not kept.
 */
static bool take_buffers(const uint8_t*room,size_t length,dspfiles_request*request){
	size_t at=0;
	for(unsigned int i=0;i<request->inputs;i++){
		uint32_t n;
		if(!take_length(room,length,&at,&n))return false;
		if(n){
			/* at is at most length here, which is far from a wrap. */
			at=(at+7U)&~(size_t)7U;
			if(at>length||n>length-at)return false;
		}
		if(i<DSPFILES_BUFFERS){
			request->input[i]=room+at;
			request->input_length[i]=n;
		}
		at+=n;
	}
	for(unsigned int i=0;i<request->outputs;i++){
		uint32_t n;
		if(!take_length(room,length,&at,&n))return false;
		if(i<DSPFILES_BUFFERS)request->output_length[i]=n;
	}
	return at==length;
}

static bool string_valid(const dspfiles_request*request,unsigned int index,uint32_t length){
	const uint8_t*text=request->input[index];
	return length&&length<=DSPFILES_STRING_MAX&&request->input_length[index]==length&&
		memchr(text,0,length)==text+length-1U;
}

/* What the row says of the lengths beyond those of the first input and output. */
static bool lengths_valid(const dspfiles_request*request){
	switch(request->op){
		case DSPFILES_OPEN:
		case DSPFILES_GETENV:
			return string_valid(request,1,dspfiles_number(request,0))&&
				request->output_length[1]==dspfiles_number(request,1)&&request->output_length[1]<=NAME_ROOM_MAX;
		case DSPFILES_CLOSE:
			return request->output_length[1]==dspfiles_number(request,1)&&request->output_length[1]<=NAME_ROOM_MAX;
		case DSPFILES_FOPEN:
			return string_valid(request,1,dspfiles_number(request,0))&&
				string_valid(request,2,dspfiles_number(request,1));
		case DSPFILES_FREAD:
			return request->output_length[1]==dspfiles_number(request,1)&&
				request->output_length[1]<=DSPFILES_READ_MAX;
		case DSPFILES_FSEEK:
			return dspfiles_number(request,2)<=2U;
		case DSPFILES_EXISTS:
		case DSPFILES_OPENDIR:
			return string_valid(request,1,dspfiles_number(request,0));
		case DSPFILES_STAT:
			return string_valid(request,1,dspfiles_number(request,1));
		case DSPFILES_CLOSEDIR:
		case DSPFILES_READDIR:
			return !dspfiles_number(request,1);
		default:
			return true;
	}
}

const char*dspfiles_parse(const dspfiles_head*head,const void*room,size_t size,dspfiles_request*request){
	const dspfiles_row*row=NULL;
	memset(request,0,sizeof(*request));
	if(!head->context)return "a request has no context";
	if(head->length>size||head->length>DSPFILES_ROOM)return "a request is too long";
	request->context=head->context;
	request->handle=head->handle;
	request->scalars=head->scalars;
	request->method=head->scalars>>24&0x1fU;
	if(head->scalars>>29||head->scalars&0xffU)return "a request has handles or attributes";
	if(head->handle!=HANDLE_LOADER&&head->handle!=HANDLE_FILES)return "a request is for another handle";
	for(size_t i=0;i<sizeof(rows)/sizeof(*rows)&&!row;i++)
		if(rows[i].handle==head->handle&&rows[i].scalars==head->scalars)row=&rows[i];
	request->inputs=head->scalars>>16&0xffU;
	request->outputs=head->scalars>>8&0xffU;
	if(!take_buffers(room,head->length,request))return "a request has other lengths than its buffers";
	if(request->method==METHOD_IN_INPUT){
		if(!request->inputs||request->input_length[0]<sizeof(uint32_t))return "a request has no number of its method";
		request->method=dspfiles_number(request,0);
		if(request->method!=METHOD_IN_INPUT)return NULL;
	}
	if(!row)return NULL;
	if(request->input_length[0]!=row->first_input)return "a request has another first input than its method";
	if(request->outputs&&request->output_length[0]!=row->first_output)
		return "a request has another first output than its method";
	request->op=row->op;
	if(!lengths_valid(request))return "a request has numbers that do not fit";
	if(request->inputs>1)request->name=(const char*)request->input[1];
	return NULL;
}

size_t dspfiles_answer(const dspfiles_request*request,const void*first,const void*second,size_t length,
	void*room,size_t size){
	const void*from[]={first,second};
	uint8_t*to=room;
	size_t at=0;
	for(unsigned int i=0;i<request->outputs;i++){
		const uint32_t n=request->output_length[i],wire=htole32(n);
		const size_t have=i?length:n;
		size_t start;
		if(i>=sizeof(from)/sizeof(*from)||have>n||size-at<sizeof(wire))return 0;
		memcpy(to+at,&wire,sizeof(wire));
		at+=sizeof(wire);
		if(!n)continue;
		start=(at+7U)&~(size_t)7U;
		if(start>size||n>size-start)return 0;
		memset(to+at,0,start-at);
		if(have)memcpy(to+start,from[i],have);
		memset(to+start+have,0,n-have);
		at=start+n;
	}
	return at;
}
