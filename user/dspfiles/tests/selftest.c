/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* Requests as the library of the DSP packs them, right ones and each kind of wrong one. */
#include<endian.h>
#include<stdio.h>
#include<string.h>
#include"../refuse.h"

typedef struct buffer{
	const void*data;
	uint32_t length;
}buffer;

typedef struct sample{
	const char*what;
	uint32_t handle,scalars;
	dspfiles_op op;
	buffer inputs[DSPFILES_BUFFERS];
	uint32_t outputs[2];
}sample;

#define TEXT(_s) {_s,sizeof(_s)}
#define WORDS(...) {(const uint32_t[]){__VA_ARGS__},sizeof((const uint32_t[]){__VA_ARGS__})}

static const sample samples[]={
	{"open",0,0x00020200U,DSPFILES_OPEN,{WORDS(9,255),TEXT("apps_std")},{8,255}},
	{"open without room for an error",0,0x00020200U,DSPFILES_OPEN,{WORDS(9,0),TEXT("apps_std")},{8,0}},
	{"close",0,0x01010200U,DSPFILES_CLOSE,{WORDS(1,255)},{4,255}},
	{"fopen",1,0x00030100U,DSPFILES_FOPEN,{WORDS(9,2),TEXT("json.lst"),TEXT("r")},{4}},
	{"fclose",1,0x03010000U,DSPFILES_FCLOSE,{WORDS(1)},{0}},
	{"fread",1,0x04010200U,DSPFILES_FREAD,{WORDS(1,65536)},{8,65536}},
	{"ftell",1,0x08010100U,DSPFILES_FTELL,{WORDS(1)},{4}},
	{"fseek",1,0x09010000U,DSPFILES_FSEEK,{WORDS(1,0,2)},{0}},
	{"flen",1,0x0a010100U,DSPFILES_FLEN,{WORDS(1)},{8}},
	{"rewind",1,0x0b010000U,DSPFILES_REWIND,{WORDS(1)},{0}},
	{"feof",1,0x0c010100U,DSPFILES_FEOF,{WORDS(1)},{4}},
	{"getenv",1,0x10020200U,DSPFILES_GETENV,{WORDS(5,1024),TEXT("PATH")},{4,1024}},
	{"fileExists",1,0x16020100U,DSPFILES_EXISTS,{WORDS(2),TEXT("a")},{1}},
	{"opendir",1,0x1a020100U,DSPFILES_OPENDIR,{WORDS(2),TEXT("/")},{8}},
	{"closedir",1,0x1b010000U,DSPFILES_CLOSEDIR,{WORDS(1,0)},{0}},
	{"readdir",1,0x1c010100U,DSPFILES_READDIR,{WORDS(1,0)},{264}},
	{"stat",1,0x1f020100U,DSPFILES_STAT,{WORDS(31,2),TEXT("a")},{96}},
};

static uint8_t room[DSPFILES_ROOM+16U],answer[DSPFILES_ROOM];
static unsigned int passed,failed;

static void check(bool ok,const char*sample_name,const char*what){
	if(ok)passed++;
	else{
		failed++;
		printf("  FAIL dspfiles %s: %s\n",sample_name,what);
	}
}

static size_t put_word(size_t at,uint32_t value){
	value=htole32(value);
	memcpy(room+at,&value,sizeof(value));
	return at+sizeof(value);
}

/* Lengths have no alignment, what is behind them has one of 8. */
static dspfiles_head pack(const sample*s){
	const unsigned int inputs=s->scalars>>16&0xffU,outputs=s->scalars>>8&0xffU;
	size_t at=0;
	memset(room,0xa5,sizeof(room));
	for(unsigned int i=0;i<inputs;i++){
		at=put_word(at,s->inputs[i].length);
		if(!s->inputs[i].length)continue;
		at=(at+7U)&~(size_t)7U;
		memcpy(room+at,s->inputs[i].data,s->inputs[i].length);
		at+=s->inputs[i].length;
	}
	for(unsigned int i=0;i<outputs;i++)at=put_word(at,s->outputs[i]);
	return (dspfiles_head){.context=7,.handle=s->handle,.scalars=s->scalars,.length=(uint32_t)at};
}

static bool refused(const sample*s){
	dspfiles_head head=pack(s);
	dspfiles_request request;
	return dspfiles_parse(&head,room,DSPFILES_ROOM,&request)!=NULL;
}

/* Each length but the right one is wrong, and so is each that does not fit what is there. */
static void test_cut(const sample*s){
	const unsigned int inputs=s->scalars>>16&0xffU;
	dspfiles_request request;
	dspfiles_head head=pack(s);
	for(uint32_t length=0;length<head.length;length++){
		dspfiles_head less=head;
		less.length=length;
		if(!dspfiles_parse(&less,room,DSPFILES_ROOM,&request)){
			check(false,s->what,"a request that is cut off is refused");
			break;
		}
	}
	head.length++;
	check(dspfiles_parse(&head,room,DSPFILES_ROOM,&request)!=NULL,s->what,"so is one with a byte more");
	for(unsigned int i=0;i<inputs;i++){
		/* As long as can be written, and what comes out as nothing with what is before it. */
		static const uint32_t huge[]={0xffffffffU,0xfffffff8U,0xfffffff0U,0x7fffffffU,DSPFILES_ROOM};
		size_t at=0;
		head=pack(s);
		for(unsigned int j=0;j<i;j++)at=((at+4U+7U)&~(size_t)7U)+s->inputs[j].length;
		for(size_t j=0;j<sizeof(huge)/sizeof(*huge);j++){
			(void)put_word(at,huge[j]);
			check(dspfiles_parse(&head,room,DSPFILES_ROOM,&request)!=NULL,s->what,"a length does not wrap");
		}
	}
}

static void test_lengths(const sample*s){
	const unsigned int inputs=s->scalars>>16&0xffU,outputs=s->scalars>>8&0xffU;
	test_cut(s);
	for(unsigned int i=0;i<inputs;i++)for(int step=-1;step<=1;step+=2){
		static uint8_t longer[DSPFILES_STRING_MAX+8U];
		sample other=*s;
		memset(longer,0,sizeof(longer));
		memcpy(longer,s->inputs[i].data,s->inputs[i].length);
		other.inputs[i]=(buffer){longer,s->inputs[i].length+(uint32_t)step};
		check(refused(&other),s->what,"an input has the length that is said of it");
	}
	for(unsigned int i=0;i<outputs;i++)for(int step=-1;step<=1;step+=2){
		sample other=*s;
		if(!s->outputs[i]&&step<0)continue;
		other.outputs[i]+=(uint32_t)step;
		check(refused(&other),s->what,"and so has an output");
	}
}

static void test_strings(const sample*s,unsigned int input,unsigned int word){
	static char text[DSPFILES_STRING_MAX+1U];
	uint32_t numbers[3]={0};
	sample other=*s;
	memcpy(numbers,s->inputs[0].data,s->inputs[0].length);
	other.inputs[0].data=numbers;
	other.inputs[input].data=text;
	memset(text,'a',sizeof(text));
	for(uint32_t length=1;length<=DSPFILES_STRING_MAX+1U;length+=length==1?DSPFILES_STRING_MAX-1U:1U){
		text[length-1U]=0;
		numbers[word]=other.inputs[input].length=length;
		check(refused(&other)==(length>DSPFILES_STRING_MAX),s->what,"a string has 256 bytes at most");
		text[length-1U]='a';
	}
	numbers[word]=other.inputs[input].length=4;
	check(refused(&other),s->what,"a string has an end");
	text[1]=text[3]=0;
	check(refused(&other),s->what,"and only one");
	numbers[word]=other.inputs[input].length=0;
	check(refused(&other),s->what,"and is not nothing");
}

static void test_answer(const sample*s){
	static uint8_t first[264],second[DSPFILES_READ_MAX];
	const unsigned int outputs=s->scalars>>8&0xffU;
	dspfiles_head head=pack(s);
	dspfiles_request request;
	size_t at=0,length,have=s->outputs[1]/2U;
	bool right=true;
	memset(first,0x11,sizeof(first));
	memset(second,0x22,sizeof(second));
	memset(answer,0xff,sizeof(answer));
	if(dspfiles_parse(&head,room,DSPFILES_ROOM,&request))return;
	length=dspfiles_answer(&request,first,second,have,answer,sizeof(answer));
	for(unsigned int i=0;i<outputs;i++){
		uint32_t n;
		memcpy(&n,answer+at,sizeof(n));
		right=right&&le32toh(n)==s->outputs[i];
		at+=sizeof(n);
		if(!s->outputs[i])continue;
		for(;at&7U;at++)right=right&&!answer[at];
		for(uint32_t j=0;j<s->outputs[i];j++)
			right=right&&answer[at+j]==(!i?0x11:j<have?0x22:0);
		at+=s->outputs[i];
	}
	check(right&&length==at,s->what,"the answer has each output, and zero where there is nothing");
	if(outputs)check(!dspfiles_answer(&request,first,second,have,answer,at-1U),s->what,"and needs its room");
	if(outputs>1)check(!dspfiles_answer(&request,first,second,s->outputs[1]+1U,answer,sizeof(answer)),
		s->what,"no more is answered than was asked for");
}

static void test_others(void){
	dspfiles_request request;
	dspfiles_head head=pack(&samples[0]);
	head.context=0;
	check(dspfiles_parse(&head,room,DSPFILES_ROOM,&request)!=NULL,"head","a request has a context");
	head=pack(&samples[0]);
	check(dspfiles_parse(&head,room,head.length-1U,&request)!=NULL,"head","it is not longer than the room");
	check(dspfiles_parse(&head,room,head.length,&request)==NULL,"head","but may fill it");
	head.handle=2;
	check(dspfiles_parse(&head,room,DSPFILES_ROOM,&request)!=NULL,"head","there are two handles");
	for(unsigned int bit=0;bit<32;bit++){
		if(bit>=8&&bit<29)continue;
		head=pack(&samples[0]);
		head.scalars|=UINT32_C(1)<<bit;
		check(dspfiles_parse(&head,room,DSPFILES_ROOM,&request)!=NULL,"head","there are no handles and attributes in it");
	}
	/* A method with other buffers than it has is none of the table, as is that of the other handle. */
	const sample fewer={"fopen",1,0x00020100U,DSPFILES_OTHER,{WORDS(9,2),TEXT("json.lst")},{4}};
	head=pack(&fewer);
	check(!dspfiles_parse(&head,room,DSPFILES_ROOM,&request)&&request.op==DSPFILES_OTHER&&!request.method,
		"other","a method with other buffers is not supported");
	head=pack(&samples[3]);
	head.handle=0;
	check(!dspfiles_parse(&head,room,DSPFILES_ROOM,&request)&&request.op==DSPFILES_OTHER,
		"other","nor is one of the other handle");
	/* mkdir and fopen_with_env write, or make names out of parts. */
	const sample made={"mkdir",1,0x1f020000U,DSPFILES_OTHER,{WORDS(32,2,0),TEXT("a")},{0}};
	head=pack(&made);
	check(!dspfiles_parse(&head,room,DSPFILES_ROOM,&request)&&request.op==DSPFILES_OTHER&&request.method==32,
		"other","a number in the first input is told");
	const sample as_stat={"remove",1,0x1f020100U,DSPFILES_OTHER,{WORDS(24,2),TEXT("a")},{96}};
	head=pack(&as_stat);
	check(!dspfiles_parse(&head,room,DSPFILES_ROOM,&request)&&request.op==DSPFILES_OTHER&&request.method==24,
		"other","also if the buffers are those of stat");
	head=(dspfiles_head){.context=1,.handle=1,.scalars=0x1f000000U};
	check(dspfiles_parse(&head,room,DSPFILES_ROOM,&request)!=NULL,"other","one that has none is refused");
	const sample few={"short",1,0x1f010000U,DSPFILES_OTHER,{{"abc",3}},{0}};
	check(refused(&few),"other","so is one with less than a number");
	/* Those that are not in the table are looked at in the same way, however many buffers they have. */
	const sample unknown={"unknown",1,0x02030200U,DSPFILES_OTHER,{WORDS(1),TEXT("a"),WORDS(2,3)},{4,8}};
	head=pack(&unknown);
	check(!dspfiles_parse(&head,room,DSPFILES_ROOM,&request)&&request.op==DSPFILES_OTHER&&request.method==2,
		"unknown","a method that is not in the table is told");
	test_cut(&unknown);
	/* What nobody has looked at for its end is no name. */
	static char endless[DSPFILES_STRING_MAX];
	sample unnamed=unknown;
	memset(endless,'a',sizeof(endless));
	unnamed.inputs[1]=(buffer){endless,sizeof(endless)};
	head=pack(&unnamed);
	check(!dspfiles_parse(&head,room,DSPFILES_ROOM,&request)&&request.op==DSPFILES_OTHER&&!request.name&&
		request.input_length[1]==sizeof(endless),"unknown","a method that is not in the table has no name");
	const sample as_number={"unknown",1,0x1f020100U,DSPFILES_OTHER,{WORDS(24,256),{endless,sizeof(endless)}},{96}};
	head=pack(&as_number);
	check(!dspfiles_parse(&head,room,DSPFILES_ROOM,&request)&&request.op==DSPFILES_OTHER&&!request.name,
		"unknown","nor has one that is told by a number");
	const sample empty={"unknown",1,0x02000000U,DSPFILES_OTHER,{{0}},{0}};
	head=pack(&empty);
	check(!head.length&&!dspfiles_parse(&head,room,DSPFILES_ROOM,&request)&&request.op==DSPFILES_OTHER&&
		!request.name&&!request.inputs&&!request.outputs,"unknown","one without any buffers is told as well");
	head.length=1;
	check(dspfiles_parse(&head,room,DSPFILES_ROOM,&request)!=NULL,"unknown","but not with something behind it");
	for(unsigned int count=1;count<=255;count+=127){
		size_t at=0;
		for(unsigned int i=0;i<count;i++){
			at=put_word(at,1);
			at=(at+7U)&~(size_t)7U;
			room[at++]=0;
		}
		for(unsigned int i=0;i<count;i++)at=put_word(at,1);
		head=(dspfiles_head){.context=1,.handle=1,.scalars=0x02000000U|count<<16|count<<8,.length=(uint32_t)at};
		check(!dspfiles_parse(&head,room,DSPFILES_ROOM,&request)&&request.op==DSPFILES_OTHER&&
			request.inputs==count&&request.outputs==count,"unknown","it may have up to 255 buffers of each kind");
		head.length--;
		check(dspfiles_parse(&head,room,DSPFILES_ROOM,&request)!=NULL,"unknown","all of which are looked at");
	}
	const sample whence={"fseek",1,0x09010000U,DSPFILES_FSEEK,{WORDS(1,0,3)},{0}};
	check(refused(&whence),"fseek","there are three places to count from");
	const sample upper={"readdir",1,0x1c010100U,DSPFILES_READDIR,{WORDS(1,1)},{264}};
	check(refused(&upper),"readdir","a directory has a small number");
	const sample large={"fread",1,0x04010200U,DSPFILES_FREAD,{WORDS(1,65537)},{8,65537}};
	check(refused(&large),"fread","64 KiB are read at most");
	const sample wide={"getenv",1,0x10020200U,DSPFILES_GETENV,{WORDS(5,1025),TEXT("PATH")},{4,1025}};
	check(refused(&wide),"getenv","a value has 1024 bytes at most");
}

/* What the probe says to a request, or UINT32_MAX if that ends the session. */
static uint32_t say_to(dspfiles_session*session,const sample*s,uint32_t*length){
	dspfiles_head head=pack(s);
	dspfiles_request request;
	const char*wrong;
	uint32_t result;
	*length=0;
	if(dspfiles_parse(&head,room,DSPFILES_ROOM,&request))return UINT32_MAX;
	result=dspfiles_refuse(session,&request,answer,sizeof(answer),length,&wrong);
	return wrong?UINT32_MAX:result;
}

static void test_refusal(void){
	const sample*open=&samples[0],*close=&samples[2];
	const sample other={"open",0,0x00020200U,DSPFILES_OPEN,{WORDS(9,255),TEXT("apps_mem")},{8,255}};
	const sample second={"close",0,0x01010200U,DSPFILES_CLOSE,{WORDS(2,255)},{4,255}};
	const sample unknown={"unknown",1,0x02000000U,DSPFILES_OTHER,{{0}},{0}};
	dspfiles_session session={0};
	uint32_t length,handle;
	check(say_to(&session,&samples[3],&length)==UINT32_MAX,"session","nothing is asked of a service before it is open");
	check(say_to(&session,close,&length)==DSPFILES_EBADF&&!length,"session","and it is not closed");
	check(say_to(&session,&other,&length)==DSPFILES_UNABLE_TO_LOAD&&!length&&!session.opened,"session","there is no other");
	check(say_to(&session,open,&length)==DSPFILES_OK&&length==8U+8U+8U+255U,"session","it opens");
	memcpy(&handle,answer+8,sizeof(handle));
	check(le32toh(handle)==1U,"session","and has its handle");
	for(size_t i=3;i<sizeof(samples)/sizeof(*samples);i++){
		const dspfiles_op op=samples[i].op;
		const bool named=op==DSPFILES_FOPEN||op==DSPFILES_GETENV||op==DSPFILES_EXISTS||op==DSPFILES_OPENDIR||
			op==DSPFILES_STAT;
		check(say_to(&session,&samples[i],&length)==(named?DSPFILES_ENOENT:DSPFILES_EBADF)&&!length,
			samples[i].what,"no name is there, and no number");
	}
	check(say_to(&session,&unknown,&length)==DSPFILES_UNSUPPORTED&&!length,"session","what is unknown is not supported");
	check(say_to(&session,open,&length)==DSPFILES_OK&&session.opened==2,"session","it opens a second time");
	check(say_to(&session,&second,&length)==DSPFILES_EBADF&&session.opened==2,"session","another handle is not closed");
	check(say_to(&session,close,&length)==DSPFILES_OK&&length&&say_to(&session,&samples[3],&length)==DSPFILES_ENOENT,
		"session","closed once it is still open");
	check(say_to(&session,close,&length)==DSPFILES_OK&&say_to(&session,&samples[3],&length)==UINT32_MAX,
		"session","closed as often as opened it is not");
	check(say_to(&session,open,&length)==DSPFILES_OK&&say_to(&session,&samples[3],&length)==DSPFILES_ENOENT,
		"session","and can be opened anew");
}

int main(int argc,char**argv){
	(void)argc;(void)argv;
	passed=failed=0;
	for(size_t i=0;i<sizeof(samples)/sizeof(*samples);i++){
		const sample*s=&samples[i];
		dspfiles_head head=pack(s);
		dspfiles_request request;
		const char*wrong=dspfiles_parse(&head,room,DSPFILES_ROOM,&request);
		check(!wrong&&request.op==s->op&&request.context==7&&!strcmp(dspfiles_op_name(request.op),
			s->op==DSPFILES_OPEN?"open":s->what),s->what,wrong?:"it is what it was made as");
		check(wrong||(s->scalars>>16&0xffU)<2U?request.name==NULL:
			request.name&&!strcmp(request.name,s->inputs[1].data),s->what,"it has the name that was put in");
		test_lengths(s);
		test_answer(s);
	}
	test_strings(&samples[0],1,0);
	test_strings(&samples[3],1,0);
	test_strings(&samples[3],2,1);
	test_strings(&samples[16],1,1);
	test_others();
	test_refusal();
	printf("dspfiles requests: %u passed, %u failed\n",passed,failed);
	return failed?1:0;
}
