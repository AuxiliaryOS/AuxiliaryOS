/* SPDX-License-Identifier: GPL-2.0-only */
#define TAG "qcom-tqftp-test"
#include<defines.h>
#include<errno.h>
#include<endian.h>
#include<stdint.h>
#include<stddef.h>
#include<stdlib.h>
#include<string.h>
#include<stdio.h>
#include<kernel/core/log.h>
#include<kernel/firmware/firmware.h>
#include<kernel/fs/filesystem.h>
#include<kernel/mm/memory.h>
#include<kernel/net/qrtr.h>
#include<kernel/tests/selftest.h>
#include"../../drivers/soc/qcom/tqftp.h"

typedef struct tqftp_case{
	uint32_t node;
	const char*path;
	tqftp_access access;
	const char*name;
}tqftp_case;

static const tqftp_case cases[]={
	{0,"/readonly/firmware/image/wlanmdsp.mbn",TQFTP_FIRMWARE,"wlanmdsp.mbn"},
	{0,"/readonly/firmware/image/modem_pr/mcfg/configs/mcfg_sw/mbn_sw.dig",TQFTP_FIRMWARE,
		"modem_pr/mcfg/configs/mcfg_sw/mbn_sw.dig"},
	{10,"/readonly/vendor/firmware/cdsp.b00",TQFTP_FIRMWARE,"cdsp.b00"},
	{0,"/readwrite/server_check.txt",TQFTP_MEMORY,"0:/readwrite/server_check.txt"},
	{5,"/readwrite/server_check.txt",TQFTP_MEMORY,"5:/readwrite/server_check.txt"},
	{0,"/shared/server_info.txt",TQFTP_MEMORY,"/shared/server_info.txt"},
	{9,"/shared/server_info.txt",TQFTP_MEMORY,"/shared/server_info.txt"},
	/* The rest of the partitions, and what the vendor's server takes and we do not. */
	{0,"/readonly/persist/sensors/registry/registry/DIR",TQFTP_REFUSED,NULL},
	{0,"/readonly/vendor/etc/passwd",TQFTP_REFUSED,NULL},
	{0,"/readonly/vendor/firmware_mnt/image/a.mbn",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/verinfo/ver_info.txt",TQFTP_REFUSED,NULL},
	{0,"/readonly/dsp/adsp/a.so",TQFTP_REFUSED,NULL},
	{0,"/hlos/sensors/sns_reg_config",TQFTP_REFUSED,NULL},
	{0,"/ramdumps/a.bin",TQFTP_REFUSED,NULL},
	{0,"/etc/passwd",TQFTP_REFUSED,NULL},
	/* Names which are not plain. */
	{0,"",TQFTP_REFUSED,NULL},
	{0,"/",TQFTP_REFUSED,NULL},
	{0,"readwrite/a",TQFTP_REFUSED,NULL},
	{0,"wlanmdsp.mbn",TQFTP_REFUSED,NULL},
	{0,"/readwrite/",TQFTP_REFUSED,NULL},
	{0,"/readwrite",TQFTP_REFUSED,NULL},
	{0,"/readwritex/a",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/image/",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/image/../../persist/a",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/image/./a",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/image/.a",TQFTP_REFUSED,NULL},
	{0,"/readonly/firmware/image//a",TQFTP_REFUSED,NULL},
	{0,"//readwrite/a",TQFTP_REFUSED,NULL},
	{0,"/readwrite/a b",TQFTP_REFUSED,NULL},
	{0,"/readwrite/a\\b",TQFTP_REFUSED,NULL},
	{0,"/readwrite/a%2e",TQFTP_REFUSED,NULL},
	{0,"/readwrite/a:b",TQFTP_REFUSED,NULL},
	{0,"/readwrite/a\x1b[0m",TQFTP_REFUSED,NULL},
	{0,"/readwrite/\xc3\xa4",TQFTP_REFUSED,NULL},
	/* Dots inside of a name are nothing special. */
	{0,"/readwrite/a..b",TQFTP_MEMORY,"0:/readwrite/a..b"},
	/* A processor of a number not seen yet is one all the same. */
	{14,"/readwrite/a",TQFTP_MEMORY,"14:/readwrite/a"},
};

/* Whether the last of these names, each in the one before it and the first in the root, counts as firmware. */
static bool tqftp_place(const char*const*names,size_t count){
	static file chain[5];
	memset(chain,0,sizeof(chain));
	for(size_t i=0;i<count;i++){
		chain[i+1U].parent=&chain[i];
		strlcpy(chain[i+1U].name,names[i],sizeof(chain[i+1U].name));
	}
	return tqftp_is_firmware(&chain[count]);
}

static unsigned tqftp_places(void){
	static const struct{const char*names[4];size_t count;bool firmware;}places[]={
		{{"image","a.mbn"},2,true},
		{{"image","modem_pr","a.mbn"},3,true},
		{{"firmware","a.mbn"},2,true},
		{{"usr","lib","firmware","a.mbn"},4,true},
		{{"lib","firmware","a.mbn"},3,true},
		{{"a.mbn"},1,false},
		{{"image"},1,false},
		{{"etc","a.mbn"},2,false},
		{{"etc","firmware","a.mbn"},3,false},
		{{"etc","image","a.mbn"},3,false},
		{{"lib","a.mbn"},2,false},
	};
	unsigned failed=0;
	for(size_t i=0;i<ARRAY_SIZE(places);i++)if(tqftp_place(places[i].names,places[i].count)!=places[i].firmware)
		failed++,log_error("place %zu",i);
	if(tqftp_is_firmware(NULL))failed++,log_error("no file");
	return failed;
}

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
#define TQFTP_TEST_SMALL 700U
#define TQFTP_TEST_HUGE (12U*1024U*1024U)
#define CHECK(x) do{if(!(x)){log_error("line %d: %s",__LINE__,#x);return EIO;}}while(0)

/* A processor of ours, or what claims to be one: it keeps the last packet it got. */
typedef struct tqftp_peer{
	qrtr_endpoint ep;
	uint32_t node,server,from;
	unsigned packets,fail,leave;
	uint8_t data[4+512];
	size_t size;
}tqftp_peer;

static int tqftp_peer_post(tqftp_peer*p,unsigned type,uint32_t port,uint32_t to,const void*data,size_t size){
	uint8_t packet[32+128]={0};
	uint32_t header[]={1,type,p->node,port,0,(uint32_t)size,QRTR_LOCAL_NODE,to};
	size_t whole=sizeof(header)+((size+3U)&~(size_t)3U);
	if(whole>sizeof(packet))return EMSGSIZE;
	for(unsigned i=0;i<ARRAY_SIZE(header);i++)header[i]=htole32(header[i]);
	memcpy(packet,header,sizeof(header));
	memcpy(packet+sizeof(header),data,size);
	return qrtr_endpoint_post(&p->ep,packet,whole);
}

/* On that port it says once more that it has the first block, and then that it leaves. */
static void tqftp_peer_leave(tqftp_peer*p,uint32_t port){
	static const uint8_t ack[4]={0,4,0,1};
	qrtr_ctrl_pkt bye={.cmd=htole32(QRTR_TYPE_BYE)};
	(void)tqftp_peer_post(p,QRTR_TYPE_DATA,port,p->from,ack,sizeof(ack));
	(void)tqftp_peer_post(p,QRTR_TYPE_BYE,QRTR_PORT_CTRL,QRTR_PORT_CTRL,&bye,sizeof(bye));
}

static int tqftp_peer_xmit(qrtr_endpoint*ep,struct sk_buff*skb){
	tqftp_peer*p=ep->priv;
	uint32_t header[8];
	int r=0;
	memcpy(header,skb->data,sizeof(header));
	if(le32toh(header[1])==QRTR_TYPE_DATA){
		if(p->fail)p->fail--,r=EAGAIN;
		else{
			p->from=le32toh(header[3]),p->size=MIN((size_t)le32toh(header[5]),sizeof(p->data));
			memcpy(p->data,skb->data+sizeof(header),p->size);
			p->packets++;
			if(p->leave&&!--p->leave)tqftp_peer_leave(p,le32toh(header[7]));
		}
	}
	kfree_skb(skb);
	return r;
}

/* From port of the processor to port to of ours, and until that was worked on. */
static int tqftp_peer_send(tqftp_peer*p,unsigned type,uint32_t port,uint32_t to,const void*data,size_t size){
	size_t held;
	unsigned sessions;
	int r=tqftp_peer_post(p,type,port,to,data,size);
	tqftp_test_state(&sessions,&held);
	return r;
}

static int tqftp_peer_hello(tqftp_peer*p){
	qrtr_ctrl_pkt hello={.cmd=htole32(QRTR_TYPE_HELLO)};
	return tqftp_peer_send(p,QRTR_TYPE_HELLO,QRTR_PORT_CTRL,QRTR_PORT_CTRL,&hello,sizeof(hello));
}

static int tqftp_peer_ask(tqftp_peer*p,uint32_t port,bool write,const char*path,bool size){
	uint8_t request[96]={0,write?2:1};
	size_t at=2,length=strlen(path)+1U;
	memcpy(request+at,path,length),at+=length;
	memcpy(request+at,"octet",6),at+=6;
	if(size)memcpy(request+at,"tsize\0" "0",8),at+=8;
	return tqftp_peer_send(p,QRTR_TYPE_DATA,port,p->server,request,at);
}

/* An acknowledgement (4), or data (3) of size bytes, for the session that spoke last. */
static int tqftp_peer_say(tqftp_peer*p,uint32_t port,unsigned op,unsigned block,size_t size){
	uint8_t packet[4+64]={0,op,block>>8,block};
	memset(packet+4,0x5a,size);
	return tqftp_peer_send(p,QRTR_TYPE_DATA,port,p->from,packet,4+size);
}

static bool tqftp_peer_got(const tqftp_peer*p,unsigned op,unsigned block,size_t size){
	return p->size==4+size&&p->data[1]==op&&p->data[2]==(block>>8)&&p->data[3]==(block&0xffU);
}

static bool tqftp_peer_refused(const tqftp_peer*p,unsigned code){
	return p->size>4&&p->data[1]==5&&p->data[3]==code;
}

static int tqftp_test_open(const char*name,const firmware**out,size_t max){
	size_t size=!strcmp(name,"huge.mbn")?TQFTP_TEST_HUGE:!strcmp(name,"small.mbn")?TQFTP_TEST_SMALL:0;
	firmware*fw;
	uint8_t*data;
	*out=NULL;
	if(!size)return ENOENT;
	if(size>max)return EFBIG;
	/* Of the huge one nothing is ever read here. */
	fw=zalloc(sizeof(*fw)),data=mm_mem_alloc(TQFTP_TEST_SMALL);
	if(!fw||!data){
		free(fw);
		if(data)mm_mem_free(data);
		return ENOMEM;
	}
	for(size_t i=0;i<TQFTP_TEST_SMALL;i++)data[i]=(uint8_t)(i*7U);
	fw->data=fw->allocation=data,fw->size=size;
	*out=fw;
	return 0;
}

static bool tqftp_holds(unsigned want_sessions,size_t want_held){
	unsigned sessions;
	size_t held;
	tqftp_test_state(&sessions,&held);
	if(sessions==want_sessions&&held==want_held)return true;
	log_error("%u sessions hold %zu bytes, not %u and %zu",sessions,held,want_sessions,want_held);
	return false;
}

#define SMALL_FW "/readonly/firmware/image/small.mbn"
#define HUGE_FW "/readonly/vendor/firmware/huge.mbn"

static int tqftp_service_reads(tqftp_peer*p){
	unsigned packets;
	CHECK(!tqftp_peer_ask(p,40,false,SMALL_FW,false)&&tqftp_peer_got(p,3,1,512)&&tqftp_holds(1,TQFTP_TEST_SMALL));
	CHECK(p->data[4+511]==(uint8_t)(511U*7U));
	/* It says again what it has: it lacks the first one. */
	packets=p->packets;
	CHECK(!tqftp_peer_say(p,40,4,0,0)&&p->packets==packets+1U&&tqftp_peer_got(p,3,1,512));
	/* The next does not go out: nothing is skipped for that. */
	p->fail=1;
	CHECK(!tqftp_peer_say(p,40,4,1,0)&&p->packets==packets+1U&&tqftp_holds(1,TQFTP_TEST_SMALL));
	tqftp_test_age(0);
	CHECK(p->packets==packets+2U&&tqftp_peer_got(p,3,2,TQFTP_TEST_SMALL-512U)&&p->data[4]==(uint8_t)(512U*7U));
	/* One of a block which was never sent is none. */
	CHECK(!tqftp_peer_say(p,40,4,9,0)&&tqftp_holds(1,TQFTP_TEST_SMALL));
	CHECK(!tqftp_peer_say(p,40,4,2,0)&&tqftp_holds(0,0));
	return 0;
}

static int tqftp_service_writes(tqftp_peer*p){
	unsigned packets;
	CHECK(!tqftp_peer_ask(p,41,true,"/readwrite/note",false)&&tqftp_peer_got(p,4,0,0));
	packets=p->packets;
	p->fail=1;
	CHECK(!tqftp_peer_say(p,41,3,1,20)&&p->packets==packets&&tqftp_holds(1,0));
	/* It hears nothing and sends it again, twice. */
	CHECK(!tqftp_peer_say(p,41,3,1,20)&&tqftp_peer_got(p,4,1,0));
	packets=p->packets;
	CHECK(!tqftp_peer_say(p,41,3,1,20)&&p->packets==packets+1U&&tqftp_peer_got(p,4,1,0)&&tqftp_holds(1,0));
	tqftp_test_age(5001);
	CHECK(tqftp_holds(0,0));
	CHECK(!tqftp_peer_ask(p,42,false,"/readwrite/note",false)&&tqftp_peer_got(p,3,1,20)&&p->data[4]==0x5a);
	CHECK(!tqftp_peer_say(p,42,4,1,0)&&tqftp_holds(0,0));
	return 0;
}

static int tqftp_service_limits(tqftp_peer*p,tqftp_peer*other){
	CHECK(!tqftp_peer_ask(p,43,false,HUGE_FW,true)&&p->data[1]==6&&tqftp_holds(1,TQFTP_TEST_HUGE));
	/* A second one is too much for one processor, but not for another. */
	CHECK(!tqftp_peer_ask(p,44,false,HUGE_FW,true)&&tqftp_peer_refused(p,3)&&tqftp_holds(1,TQFTP_TEST_HUGE));
	CHECK(!tqftp_peer_ask(other,43,false,HUGE_FW,true)&&other->data[1]==6&&tqftp_holds(2,2U*TQFTP_TEST_HUGE));
	/* The same one asked for again takes the place of the first. */
	CHECK(!tqftp_peer_ask(other,43,false,HUGE_FW,true)&&other->data[1]==6&&tqftp_holds(2,2U*TQFTP_TEST_HUGE));
	/* What is no part of a transfer keeps none. */
	tqftp_test_age(59000);
	CHECK(!tqftp_peer_say(other,43,4,77,0)&&tqftp_holds(2,2U*TQFTP_TEST_HUGE));
	tqftp_test_age(1500);
	CHECK(tqftp_holds(0,0));
	/* Nor does asking again and again for what does not go out. */
	CHECK(!tqftp_peer_ask(p,46,false,HUGE_FW,true)&&tqftp_holds(1,TQFTP_TEST_HUGE));
	tqftp_test_age(59000);
	p->fail=1000;
	CHECK(!tqftp_peer_say(p,46,4,0,0)&&!tqftp_peer_say(p,46,4,0,0)&&tqftp_holds(1,TQFTP_TEST_HUGE));
	tqftp_test_age(1500);
	p->fail=0;
	CHECK(tqftp_holds(0,0));
	return 0;
}

/* It leaves, and what it held goes with it, but not what it asks for once it is back. */
static int tqftp_service_returns(tqftp_peer*p){
	uint64_t generation=qrtr_processor_generation(p->node);
	int r;
	CHECK(!tqftp_peer_ask(p,45,false,HUGE_FW,true)&&tqftp_holds(1,TQFTP_TEST_HUGE));
	qrtr_endpoint_unregister(&p->ep);
	CHECK(tqftp_holds(0,0)&&!qrtr_processor_generation(p->node));
	if((r=qrtr_endpoint_register(&p->ep,QRTR_EP_NID_AUTO)))return r;
	CHECK(!tqftp_peer_hello(p)&&qrtr_processor_generation(p->node)>generation);
	CHECK(!tqftp_peer_ask(p,45,false,SMALL_FW,true)&&tqftp_holds(1,TQFTP_TEST_SMALL));
	/* The late news of its leaving. */
	generation=qrtr_processor_generation(p->node);
	tqftp_test_age(0);
	CHECK(tqftp_holds(1,TQFTP_TEST_SMALL)&&qrtr_processor_generation(p->node)==generation);
	/* It says itself that it leaves. */
	{
		qrtr_ctrl_pkt bye={.cmd=htole32(QRTR_TYPE_BYE)};
		CHECK(!tqftp_peer_send(p,QRTR_TYPE_BYE,QRTR_PORT_CTRL,QRTR_PORT_CTRL,&bye,sizeof(bye))&&tqftp_holds(0,0));
	}
	/* It leaves just as the second block goes out, with a packet waiting to be looked at: that gets no answer. */
	{
		unsigned packets;
		CHECK(!tqftp_peer_hello(p)&&!tqftp_peer_ask(p,48,false,SMALL_FW,false)&&tqftp_peer_got(p,3,1,512));
		packets=p->packets;
		p->leave=1;
		CHECK(!tqftp_peer_say(p,48,4,1,0)&&!p->leave&&p->packets==packets+1U&&tqftp_holds(0,0));
		CHECK(!tqftp_peer_hello(p));
	}
	return 0;
}

/* There is an end to the processors kept in mind. Beyond it one is connected, but gets nothing here. */
static int tqftp_service_crowd(tqftp_peer*p){
	char name[32];
	qrtr_endpoint ep={.xmit=tqftp_peer_xmit,.priv=p,.processor=name};
	unsigned count=0;
	bool known=true;
	int r;
	for(;known&&count<64U;count++){
		snprintf(name,sizeof(name),"tqftp-test/many%u",count);
		if((r=qrtr_endpoint_register(&ep,TQFTP_TEST_NODE+16U+count)))return r;
		known=qrtr_processor_generation(TQFTP_TEST_NODE+16U+count)!=0;
		qrtr_endpoint_unregister(&ep);
	}
	CHECK(count>1U&&!known);
	/* One from before counts still. */
	if((r=qrtr_endpoint_register(&p->ep,p->node)))return r;
	known=qrtr_processor_generation(p->node)!=0;
	qrtr_endpoint_unregister(&p->ep);
	CHECK(known);
	qrtr_test_forget("tqftp-test/many");
	if((r=qrtr_endpoint_register(&ep,TQFTP_TEST_NODE+16U)))return r;
	known=qrtr_processor_generation(TQFTP_TEST_NODE+16U)!=0;
	qrtr_endpoint_unregister(&ep);
	CHECK(known);
	return 0;
}

/* Someone else with the number of a processor, by the way of another processor or of a bus. */
static int tqftp_service_claims(tqftp_peer*p,tqftp_peer*other){
	const uint32_t node=other->node;
	const char*processor=other->ep.processor;
	int r;
	/* A processor which has a number is none with a second one. It is connected, but gets nothing here. */
	{
		static tqftp_peer second;
		second=(tqftp_peer){.ep={.xmit=tqftp_peer_xmit,.priv=&second,.processor=p->ep.processor},
			.node=TQFTP_TEST_NODE+TQFTP_TEST_NODES,.server=p->server};
		if((r=qrtr_endpoint_register(&second.ep,QRTR_EP_NID_AUTO)))return r;
		CHECK(!tqftp_peer_hello(&second)&&!qrtr_processor_generation(second.node)&&qrtr_processor_generation(p->node));
		CHECK(!tqftp_peer_ask(&second,49,false,SMALL_FW,false)&&tqftp_peer_refused(&second,2)&&tqftp_holds(0,0));
		qrtr_endpoint_unregister(&second.ep);
		/* Started again it is another device with the same name, and has its number. */
		qrtr_endpoint_unregister(&p->ep);
		second.node=p->node;
		if((r=qrtr_endpoint_register(&second.ep,QRTR_EP_NID_AUTO)))return r;
		/* Once around, the generations leave out the one of nobody. */
		qrtr_test_generation(UINT64_MAX-1U);
		CHECK(!tqftp_peer_ask(&second,47,false,HUGE_FW,true)&&tqftp_holds(1,TQFTP_TEST_HUGE));
		CHECK(qrtr_processor_generation(p->node)==UINT64_MAX);
		/* It never said hello, and what it holds goes with it all the same. */
		qrtr_endpoint_unregister(&second.ep);
		CHECK(tqftp_holds(0,0));
		if((r=qrtr_endpoint_register(&p->ep,QRTR_EP_NID_AUTO)))return r;
		CHECK(!tqftp_peer_hello(p)&&qrtr_processor_generation(p->node)==2U);
	}
	qrtr_endpoint_unregister(&p->ep);
	qrtr_endpoint_unregister(&other->ep);
	other->node=p->node;
	for(unsigned bus=0;bus<2;bus++){
		if(bus)other->ep.processor=NULL;
		if((r=qrtr_endpoint_register(&other->ep,QRTR_EP_NID_AUTO)))return r;
		CHECK(!tqftp_peer_hello(other)&&!qrtr_processor_generation(p->node));
		CHECK(!tqftp_peer_ask(other,40,false,SMALL_FW,false)&&tqftp_peer_refused(other,2)&&tqftp_holds(0,0));
		qrtr_endpoint_unregister(&other->ep);
	}
	/* A number of its own is fine for a device on a bus, and gets it nothing. */
	other->node=TQFTP_TEST_NODE+TQFTP_TEST_NODES;
	if((r=qrtr_endpoint_register(&other->ep,QRTR_EP_NID_AUTO)))return r;
	CHECK(!tqftp_peer_hello(other)&&!qrtr_processor_generation(other->node));
	CHECK(!tqftp_peer_ask(other,40,false,SMALL_FW,false)&&tqftp_peer_refused(other,2)&&tqftp_holds(0,0));
	qrtr_endpoint_unregister(&other->ep);
	other->node=node,other->ep.processor=processor;
	return tqftp_service_crowd(p);
}

static int tqftp_service_with(tqftp_peer*p,tqftp_peer*other){
	int r;
	if((r=qrtr_endpoint_register(&p->ep,QRTR_EP_NID_AUTO)))return r;
	if((r=qrtr_endpoint_register(&other->ep,QRTR_EP_NID_AUTO)))return r;
	CHECK(!tqftp_peer_hello(p)&&!tqftp_peer_hello(other)&&qrtr_processor_generation(p->node));
	if((r=tqftp_service_reads(p)))return r;
	if((r=tqftp_service_writes(p)))return r;
	if((r=tqftp_service_limits(p,other)))return r;
	if((r=tqftp_service_returns(other)))return r;
	return tqftp_service_claims(p,other);
}

static int tqftp_service(void){
	static tqftp_peer peers[TQFTP_TEST_NODES];
	static const char*const names[TQFTP_TEST_NODES]={"tqftp-test/one","tqftp-test/two"};
	qrtr_service service={0};
	size_t count=1;
	int r=tqftp_test_start(tqftp_test_open);
	if(r)return r;
	r=qrtr_lookup(4096,1,0,&service,&count);
	if(!r&&count!=1)r=ENOENT;
	for(unsigned i=0;i<ARRAY_SIZE(peers);i++)peers[i]=(tqftp_peer){
		.ep={.xmit=tqftp_peer_xmit,.priv=&peers[i],.processor=names[i]},.node=TQFTP_TEST_NODE+i,.server=service.address.port,
	};
	if(!r)r=tqftp_service_with(&peers[0],&peers[1]);
	for(unsigned i=0;i<ARRAY_SIZE(peers);i++)if(peers[i].ep.node)qrtr_endpoint_unregister(&peers[i].ep);
	qrtr_test_forget("tqftp-test/");
	tqftp_test_stop();
	return r;
}
#endif

static int qcom_tqftp_selftest(void){
	char path[TQFTP_PATH_MAX+8U],name[TQFTP_PATH_MAX];
	unsigned failed=tqftp_places();
#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
	if(tqftp_service())failed++;
#endif
	for(size_t i=0;i<ARRAY_SIZE(cases);i++){
		const tqftp_case*c=&cases[i];
		tqftp_access access;
		memset(name,0,sizeof(name));
		access=tqftp_judge(true,c->node,c->path,name);
		if(access!=c->access||(c->name&&strcmp(name,c->name))||
			tqftp_judge(false,c->node,c->path,name)!=TQFTP_REFUSED){
			log_error("case %zu, node %u: %d '%s'",i,c->node,(int)access,name);
			failed++;
		}
	}
	/* The longest names there may be, and one more; a key has the number of the node before it. */
	memset(path,'a',sizeof(path));
	memcpy(path,"/shared/",8);
	path[TQFTP_PATH_MAX-1U]=0;
	if(tqftp_judge(true,0,path,name)!=TQFTP_MEMORY||strcmp(path,name))failed++,log_error("longest shared name");
	path[TQFTP_PATH_MAX-1U]='a',path[TQFTP_PATH_MAX]=0;
	if(tqftp_judge(true,0,path,name)!=TQFTP_REFUSED)failed++,log_error("overlong name");
	memcpy(path,"/readwrite/",11);
	path[TQFTP_PATH_MAX-1U]=0;
	if(tqftp_judge(true,0,path,name)!=TQFTP_REFUSED)failed++,log_error("a key which would be cut");
	path[TQFTP_PATH_MAX-3U]=0;
	if(tqftp_judge(true,0,path,name)!=TQFTP_MEMORY||strncmp(name,"0:",2)||strcmp(name+2,path))
		failed++,log_error("longest key");
	return failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(qcom_tqftp,"qcom-tqftp","names a remote processor may ask for",qcom_tqftp_selftest,
	SELFTEST_DEFAULT);
