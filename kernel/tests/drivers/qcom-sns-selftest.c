/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "qcom-sns-test"
#include<defines.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/core/log.h>
#include<kernel/tests/selftest.h>
#include"../../drivers/sensors/qcom-sns/proto.h"

#define CHECK(_expr) do{if(!(_expr)){log_error("line %u: %s",__LINE__,#_expr);return EIO;}}while(0)

typedef struct sns_seen{
	unsigned events;
	uint32_t id;
	sns_suid from;
	const uint8_t*payload;
	size_t size;
}sns_seen;

static void sns_see(void*priv,const sns_suid*from,uint32_t id,const void*payload,size_t size){
	sns_seen*seen=priv;
	seen->events++;
	seen->from=*from,seen->id=id,seen->payload=payload,seen->size=size;
}

static void put_suid(sns_writer*w,unsigned field,uint64_t low,uint64_t high){
	uint8_t data[24];
	sns_writer part={.data=data,.size=sizeof(data)};
	sns_put_fixed64(&part,1,low);
	sns_put_fixed64(&part,2,high);
	sns_put_bytes(w,field,data,part.used);
}

static void put_event(sns_writer*w,uint32_t id,const void*payload,size_t size){
	uint8_t data[128];
	sns_writer part={.data=data,.size=sizeof(data)};
	sns_put_fixed32(&part,1,id);
	sns_put_fixed64(&part,2,1234);
	sns_put_bytes(&part,3,payload,size);
	w->failed|=part.failed;
	sns_put_bytes(w,2,data,part.used);
}

static int test_request(void){
	static const uint8_t lookup[]={
		0x0a,0x12,0x09,0xab,0xab,0xab,0xab,0xab,0xab,0xab,0xab,0x11,0xab,0xab,0xab,0xab,0xab,0xab,0xab,0xab,
		0x15,0x00,0x02,0x00,0x00,0x1a,0x04,0x08,0x01,0x10,0x01,
		0x22,0x0d,0x12,0x0b,0x0a,0x05,'a','c','c','e','l',0x10,0x01,0x18,0x00,
	};
	static const uint8_t attributes[]={
		0x0a,0x12,0x09,0x08,0x07,0x06,0x05,0x04,0x03,0x02,0x01,0x11,0x11,0,0,0,0,0,0,0,
		0x15,0x01,0x00,0x00,0x00,0x1a,0x04,0x08,0x01,0x10,0x01,0x22,0x00,
	};
	sns_suid suid={UINT64_C(0x0102030405060708),0x11};
	uint8_t out[80];
	size_t used=0;
	CHECK(!sns_lookup_request(out,sizeof(out),&used,"accel"));
	CHECK(used==sizeof(lookup)&&!memcmp(out,lookup,used));
	CHECK(!sns_request(out,sizeof(out),&used,&suid,SNS_MSG_ATTR_REQ,NULL,0));
	CHECK(used==sizeof(attributes)&&!memcmp(out,attributes,used));
	for(size_t size=0;size<sizeof(lookup);size++){
		memset(out,0x5a,sizeof(out));
		CHECK(sns_lookup_request(out,size,&used,"accel")==EMSGSIZE);
		CHECK(out[size]==0x5a);
	}
	CHECK(sns_lookup_request(out,sizeof(out),&used,
		"a name which is longer than any type of sensor there is, by far")==EMSGSIZE);
	return 0;
}

static int next_error(const void*data,size_t size){
	sns_reader r={.at=data,.left=size};
	sns_field f;
	return sns_next(&r,&f);
}

static int test_fields(void){
	static const uint8_t most[]={0x08,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x01};
	static const uint8_t over[]={0x08,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x02};
	static const uint8_t endless[]={0x08,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x01};
	static const uint8_t huge[]={0x0a,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x01,0x00};
	sns_reader r={.at=most,.left=sizeof(most)};
	sns_field f;
	CHECK(!sns_next(&r,&f)&&f.number==1&&f.wire==SNS_VARINT&&f.value==UINT64_MAX);
	CHECK(sns_next(&r,&f)==ENOENT);
	for(size_t size=1;size<sizeof(most);size++)CHECK(next_error(most,size)==EBADMSG);
	CHECK(next_error(over,sizeof(over))==EBADMSG);
	CHECK(next_error(endless,sizeof(endless))==EBADMSG);
	/* A length which would wrap, one past the end, and one just right. */
	CHECK(next_error(huge,sizeof(huge))==EBADMSG);
	CHECK(next_error("\x0a\x02\x00",3)==EBADMSG);
	CHECK(!next_error("\x0a\x01\x00",3));
	/* Field 0, the kinds that are none, a tag of more than 32 bits, and short numbers. */
	CHECK(next_error("\x00\x00",2)==EBADMSG);
	CHECK(next_error("\x0b",1)==EBADMSG&&next_error("\x0c",1)==EBADMSG);
	CHECK(next_error("\x0e\x00",2)==EBADMSG&&next_error("\x0f\x00",2)==EBADMSG);
	CHECK(next_error("\x88\x80\x80\x80\x10\x00",6)==EBADMSG);
	CHECK(next_error("\x0d\x00\x00\x00",4)==EBADMSG);
	CHECK(next_error("\x09\x00\x00\x00\x00\x00\x00\x00",8)==EBADMSG);
	return 0;
}

static int test_report(void){
	uint8_t data[256],list[8]={0};
	sns_writer w={.data=data,.size=sizeof(data)};
	sns_seen seen={0};
	size_t whole,first;
	put_suid(&w,1,7,9);
	put_event(&w,SNS_MSG_ATTR_EVENT,"abc",3);
	first=w.used;
	put_event(&w,SNS_MSG_ERROR_EVENT,NULL,0);
	CHECK(!w.failed);
	whole=w.used;
	CHECK(!sns_report(data,whole,sns_see,&seen)&&seen.events==2);
	CHECK(seen.id==SNS_MSG_ERROR_EVENT&&seen.from.low==7&&seen.from.high==9&&!seen.size);
	/* Cut anywhere, in memory of just that size: whole events, or none at all. */
	for(size_t size=0;size<whole;size++){
		uint8_t*cut=malloc(size?size:1);
		int r;
		bool good;
		CHECK(cut);
		memcpy(cut,data,size);
		seen=(sns_seen){0};
		r=sns_report(cut,size,sns_see,&seen);
		good=size==first?!r&&seen.events==1&&seen.size==3&&seen.payload>=cut&&
			seen.payload+seen.size<=cut+size:size==20U?!r&&!seen.events:r==EBADMSG&&!seen.events;
		free(cut);
		if(!good)log_error("cut to %zu of %zu: %d, %u events",size,whole,r,seen.events);
		CHECK(good);
	}
	/* The sensor may come last; without one, or with half of it, nobody is told. */
	w.used=0;
	put_event(&w,5,"x",1);
	first=w.used;
	put_suid(&w,1,3,4);
	seen=(sns_seen){0};
	CHECK(!sns_report(data,w.used,sns_see,&seen)&&seen.events==1&&seen.from.low==3);
	CHECK(sns_report(data,first,sns_see,&seen)==EBADMSG&&seen.events==1);
	w.used=first;
	sns_put_bytes(&w,1,"\x09\x01\x00\x00\x00\x00\x00\x00\x00",9);
	CHECK(sns_report(data,w.used,sns_see,&seen)==EBADMSG&&seen.events==1);
	/* An event without an id spoils the good one before it. */
	w.used=0;
	put_suid(&w,1,3,4);
	put_event(&w,5,"x",1);
	sns_put_bytes(&w,2,list,0);
	CHECK(sns_report(data,w.used,sns_see,&seen)==EBADMSG&&seen.events==1);
	return 0;
}

static int test_lookup(void){
	uint8_t data[512];
	sns_writer w={.data=data,.size=sizeof(data)};
	sns_lookup found;
	sns_put_bytes(&w,1,"accel",5);
	CHECK(!sns_lookup_event(data,w.used,&found)&&!strcmp(found.data_type,"accel")&&!found.count);
	for(unsigned i=0;i<SNS_SUIDS_MAX+3U;i++)put_suid(&w,2,i+1U,100U+i);
	CHECK(!w.failed);
	CHECK(!sns_lookup_event(data,w.used,&found)&&found.count==SNS_SUIDS_MAX+3U);
	CHECK(found.suid[0].low==1&&found.suid[0].high==100);
	CHECK(found.suid[SNS_SUIDS_MAX-1U].low==SNS_SUIDS_MAX);
	CHECK(sns_lookup_event(data,w.used-1U,&found)==EBADMSG);
	/* A name of theirs is cut, and what would not print goes. */
	w.used=0;
	sns_put_bytes(&w,1,"a\nb\x1b[0m 0123456789012345678901234567890123456789",48);
	CHECK(!sns_lookup_event(data,w.used,&found)&&strlen(found.data_type)==SNS_NAME_MAX-1U);
	CHECK(!strncmp(found.data_type,"ab[0m0123",9));
	w.used=0;
	put_suid(&w,2,1,2);
	CHECK(sns_lookup_event(data,w.used,&found)==EBADMSG);
	CHECK(sns_lookup_event(NULL,0,&found)==EBADMSG);
	return 0;
}

static void put_attribute(sns_writer*w,unsigned id,const char*text,const uint32_t*floats,unsigned count){
	uint8_t values[96],item[48],body[128];
	sns_writer list={.data=values,.size=sizeof(values)},one,part={.data=body,.size=sizeof(body)};
	for(unsigned i=0;i<(text?1U:count);i++){
		one=(sns_writer){.data=item,.size=sizeof(item)};
		if(text)sns_put_bytes(&one,2,text,strlen(text));
		else sns_put_fixed32(&one,3,floats[i]);
		sns_put_bytes(&list,1,item,one.used);
	}
	sns_put_varint(&part,1,id);
	sns_put_bytes(&part,2,values,list.used);
	sns_put_bytes(w,1,body,part.used);
	w->failed|=list.failed||part.failed;
}

static int test_attributes(void){
	/* 100, 12.5 and 400 Hz, one that is no number, and one below zero. */
	static const uint32_t rates[]={0x42c80000U,0x41480000U,0x43c80000U,0x7fc00000U,0xbf800000U};
	uint8_t data[256];
	sns_writer w={.data=data,.size=sizeof(data)};
	sns_attributes a;
	uint64_t milli;
	put_attribute(&w,0,"chip",NULL,0);
	put_attribute(&w,1,"maker",NULL,0);
	put_attribute(&w,6,NULL,rates,ARRAY_SIZE(rates));
	put_attribute(&w,77,"other",NULL,0);
	CHECK(!w.failed&&!sns_attributes_event(data,w.used,&a));
	CHECK(!strcmp(a.name,"chip")&&!strcmp(a.vendor,"maker"));
	CHECK(a.rates==3&&a.rate_min==12500&&a.rate_max==400000);
	CHECK(sns_attributes_event(data,w.used-1U,&a)==EBADMSG);
	CHECK(!sns_attributes_event(NULL,0,&a)&&!a.name[0]&&!a.rates);
	CHECK(!sns_float_milli(0,&milli)&&!milli);
	CHECK(!sns_float_milli(0x80000000U,&milli)&&!milli);
	CHECK(!sns_float_milli(1,&milli)&&!milli);
	CHECK(!sns_float_milli(0x3f800000U,&milli)&&milli==1000);
	CHECK(!sns_float_milli(0x4effffffU,&milli)&&milli==UINT64_C(2147483520000));
	CHECK(sns_float_milli(0x4f000000U,&milli)==ERANGE&&sns_float_milli(0x7f800000U,&milli)==ERANGE);
	return 0;
}

static int qcom_sns_selftest(void){
	int r;
	if((r=test_request()))return r;
	if((r=test_fields()))return r;
	if((r=test_report()))return r;
	if((r=test_lookup()))return r;
	return test_attributes();
}

REGISTER_DRIVER_SELFTEST(qcom_sns,"qcom-sns","ADSP sensor messages self test",qcom_sns_selftest,SELFTEST_DEFAULT);
