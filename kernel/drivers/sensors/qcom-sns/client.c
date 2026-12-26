/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * The sensors behind Qualcomm's ADSP. It has them on buses of its own and
 * offers them as a QMI service, which passes protobuf messages on. So far this
 * only asks which sensors there are, and says so once; nothing is switched on.
 *
 * Everything runs in one work item, which a message, a service that came or
 * went, or the deadline of a question queues. Nothing polls.
 */
#define TAG "qcom-sns"
#include<defines.h>
#include<errno.h>
#include<inttypes.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/core/initdata.h>
#include<kernel/core/log.h>
#include<kernel/core/sections.h>
#include<kernel/soc/qcom/qmi.h>
#include<kernel/task/workqueue.h>
#include<kernel/time/timer.h>
#include"proto.h"

#define SNS_SERVICE 400U
#define SNS_VERSION 1U
#define SNS_QMI_CLIENT_REQ 0x20U
#define SNS_QMI_REPORT_IND 0x21U
#define SNS_QMI_JUMBO_REPORT_IND 0x22U
#define SNS_REQUEST_MAX 1000U
#define SNS_REPORT_MAX 10240U
/* As the service's interface has them, without the header of QMI. */
#define SNS_QMI_REQUEST_MAX 1009U
#define SNS_QMI_MESSAGE_MAX 10256U
#define SNS_ANSWER_MS 10000U

typedef struct sns_qmi_request{
	uint32_t size;
	uint8_t data[SNS_REQUEST_MAX];
}sns_qmi_request;

typedef struct sns_qmi_response{
	qmi_response_type_v01 qmi;
	uint8_t client_valid,result_valid;
	uint64_t client;
	uint32_t result;
}sns_qmi_response;

typedef struct sns_qmi_report{
	uint64_t client;
	uint32_t size;
	uint8_t data[SNS_REPORT_MAX];
}sns_qmi_report;

#define E(_type,_count,_size,_array,_tlv,_s,_f) {_type,_count,_size,_array,_tlv,offsetof(_s,_f),NULL}

static const qmi_elem_info request_ei[]={
	E(QMI_DATA_LEN,1,2,NO_ARRAY,1,sns_qmi_request,size),
	E(QMI_UNSIGNED_1_BYTE,SNS_REQUEST_MAX,1,VAR_LEN_ARRAY,1,sns_qmi_request,data),
	{.data_type=QMI_EOTI},
};

static const qmi_elem_info response_ei[]={
	{QMI_STRUCT,1,sizeof(qmi_response_type_v01),NO_ARRAY,2,offsetof(sns_qmi_response,qmi),qmi_response_type_v01_ei},
	E(QMI_OPT_FLAG,1,1,NO_ARRAY,0x10,sns_qmi_response,client_valid),
	E(QMI_UNSIGNED_8_BYTE,1,8,NO_ARRAY,0x10,sns_qmi_response,client),
	E(QMI_OPT_FLAG,1,1,NO_ARRAY,0x11,sns_qmi_response,result_valid),
	E(QMI_UNSIGNED_4_BYTE,1,4,NO_ARRAY,0x11,sns_qmi_response,result),
	{.data_type=QMI_EOTI},
};

static const qmi_elem_info report_ei[]={
	E(QMI_UNSIGNED_8_BYTE,1,8,NO_ARRAY,1,sns_qmi_report,client),
	E(QMI_DATA_LEN,1,2,NO_ARRAY,2,sns_qmi_report,size),
	E(QMI_UNSIGNED_1_BYTE,SNS_REPORT_MAX,1,VAR_LEN_ARRAY,2,sns_qmi_report,data),
	{.data_type=QMI_EOTI},
};

/* What is asked for, and what came of it. */
typedef struct sns_wanted{
	const char*data_type;
	qmi_txn lookup_txn,attributes_txn;
	sns_qmi_response lookup_response,attributes_response;
	unsigned count;
	sns_suid suid;
	/* There was an answer to the lookup; it was asked for attributes; it has told them. */
	bool answered,asked,known;
	sns_attributes attributes;
}sns_wanted;

static struct{
	work_struct work;
	delayed_work deadline;
	qmi_handle*qmi;
	bool started,told,told_all;
	/* Not listening to this service any more; the next one is another matter. */
	bool stopped;
	uint64_t generation;
	uint64_t answer_by;
	sns_wanted wanted[2];
	sns_qmi_request request;
	sns_qmi_report report;
}sns={.wanted={{.data_type="accel"},{.data_type="device_orient"}}};

static void sns_wake(void*priv){
	(void)priv;
	schedule_work(&sns.work);
}

static void sns_deadline(work_struct*work){
	(void)work;
	schedule_work(&sns.work);
}

/* Sends what sns.request holds. */
static int sns_send(qmi_txn*txn,sns_qmi_response*response){
	int r;
	memset(response,0,sizeof(*response));
	if((r=qmi_txn_init(sns.qmi,txn,response_ei,response)))return r;
	r=qmi_send_request(sns.qmi,txn,SNS_QMI_CLIENT_REQ,SNS_QMI_REQUEST_MAX,request_ei,&sns.request,SNS_ANSWER_MS);
	if(r)qmi_txn_cancel(txn);
	return r;
}

static int sns_ask_lookup(sns_wanted*w){
	size_t used;
	int r=sns_lookup_request(sns.request.data,sizeof(sns.request.data),&used,w->data_type);
	if(r)return r;
	sns.request.size=used;
	return sns_send(&w->lookup_txn,&w->lookup_response);
}

static int sns_ask_attributes(sns_wanted*w){
	size_t used;
	int r=sns_request(sns.request.data,sizeof(sns.request.data),&used,&w->suid,SNS_MSG_ATTR_REQ,NULL,0);
	if(r)return r;
	sns.request.size=used;
	return sns_send(&w->attributes_txn,&w->attributes_response);
}

static void sns_event(void*priv,const sns_suid*from,uint32_t id,const void*payload,size_t size){
	int r;
	(void)priv;
	if(from->low==SNS_SUID_LOOKUP&&from->high==SNS_SUID_LOOKUP){
		sns_lookup found;
		if(id!=SNS_MSG_SUID_EVENT)return;
		if((r=sns_lookup_event(payload,size,&found))){
			log_debug("bad lookup answer of %zu bytes: %s",size,strerror(r));
			return;
		}
		log_debug("%s: %u sensors",found.data_type,found.count);
		for(unsigned i=0;i<ARRAY_SIZE(sns.wanted);i++){
			sns_wanted*w=&sns.wanted[i];
			if(strcmp(w->data_type,found.data_type))continue;
			w->count=found.count,w->answered=true;
			if(!found.count||w->asked)continue;
			w->suid=found.suid[0];
			if((r=sns_ask_attributes(w)))
				log_debug("%s: ask for attributes: %s",w->data_type,strerror(r));
			else{
				w->asked=true;
				/* A sensor which came late: nothing else ends this question. */
				if(sns.told)schedule_delayed_work(&sns.deadline,SNS_ANSWER_MS);
			}
		}
		return;
	}
	for(unsigned i=0;i<ARRAY_SIZE(sns.wanted);i++){
		sns_wanted*w=&sns.wanted[i];
		if(!w->asked||w->suid.low!=from->low||w->suid.high!=from->high)continue;
		log_debug("%s: message %u of %zu bytes",w->data_type,id,size);
		if(id!=SNS_MSG_ATTR_EVENT||w->known)continue;
		if((r=sns_attributes_event(payload,size,&w->attributes)))
			log_debug("%s: bad attributes of %zu bytes: %s",w->data_type,size,strerror(r));
		else w->known=true;
	}
}

static void sns_indication(void*priv,unsigned id,const void*data,size_t len){
	int r;
	(void)priv;
	if(id!=SNS_QMI_REPORT_IND&&id!=SNS_QMI_JUMBO_REPORT_IND)return;
	sns.report.size=0;
	r=qmi_decode_message(data,len,report_ei,&sns.report);
	if(!r)r=sns_report(sns.report.data,sns.report.size,sns_event,NULL);
	if(r)log_debug("bad report %#x of %zu bytes: %s",id,len,strerror(r));
}

static void sns_forget(void){
	for(unsigned i=0;i<ARRAY_SIZE(sns.wanted);i++)
		sns.wanted[i]=(sns_wanted){.data_type=sns.wanted[i].data_type};
	sns.started=sns.told=sns.told_all=false;
	cancel_delayed_work(&sns.deadline);
}

static void sns_start(void){
	qrtr_service service;
	int r;
	sns.started=true;
	if(!qmi_get_service(sns.qmi,&service)){
		sns.generation=service.generation;
		log_debug("service at %u:%u",service.address.node,service.address.port);
	}
	for(unsigned i=0;i<ARRAY_SIZE(sns.wanted);i++)
		if((r=sns_ask_lookup(&sns.wanted[i])))
			log_debug("%s: look up: %s",sns.wanted[i].data_type,strerror(r));
	sns.answer_by=timer_read_milliseconds()+SNS_ANSWER_MS;
	schedule_delayed_work(&sns.deadline,SNS_ANSWER_MS);
}

static void sns_describe(const sns_wanted*w,char*out,size_t size){
	const sns_attributes*a=&w->attributes;
	const qmi_txn*txn=w->asked?&w->attributes_txn:&w->lookup_txn;
	const sns_qmi_response*response=w->asked?&w->attributes_response:&w->lookup_response;
	int r=qmi_txn_result(txn);
	if(w->known&&a->rates)snprintf(out,size,"%s %s (%s), %"PRIu64".%03"PRIu64"-%"PRIu64".%03"PRIu64" Hz",
		w->data_type,a->name,a->vendor,a->rate_min/1000U,a->rate_min%1000U,a->rate_max/1000U,a->rate_max%1000U);
	else if(w->known)snprintf(out,size,"%s %s (%s)",w->data_type,a->name,a->vendor);
	else if(w->answered&&!w->count)snprintf(out,size,"no %s",w->data_type);
	else if(r)snprintf(out,size,"%s: %s",w->data_type,strerror(r==EAGAIN?ETIMEDOUT:r));
	else if(response->qmi.result||(response->result_valid&&response->result))
		snprintf(out,size,"%s refused, %u/%u/%u",w->data_type,response->qmi.result,response->qmi.error,response->result);
	else if(w->asked)snprintf(out,size,"%s found, attributes missing",w->data_type);
	else snprintf(out,size,"%s: no answer",w->data_type);
}

/* One line for all of them once they are known, and one if that takes too long. */
static void sns_tell(uint64_t now){
	char text[ARRAY_SIZE(sns.wanted)][128];
	bool all=true;
	if(!sns.started||sns.told_all)return;
	for(unsigned i=0;i<ARRAY_SIZE(sns.wanted);i++)all&=sns.wanted[i].known;
	if(!all&&(sns.told||now<sns.answer_by))return;
	sns.told=true;
	sns.told_all=all;
	cancel_delayed_work(&sns.deadline);
	for(unsigned i=0;i<ARRAY_SIZE(sns.wanted);i++)sns_describe(&sns.wanted[i],text[i],sizeof(text[i]));
	log_info("sensors of the ADSP: %s; %s",text[0],text[1]);
	/* What was told by a report needs no response, and with no deadline left nobody would end the wait for one. */
	for(unsigned i=0;i<ARRAY_SIZE(sns.wanted);i++){
		qmi_txn_cancel(&sns.wanted[i].lookup_txn);
		qmi_txn_cancel(&sns.wanted[i].attributes_txn);
	}
}

/* Whether there is another service than the one which sent what could not be read. */
static bool sns_replaced(void){
	qrtr_service service[2];
	size_t count=ARRAY_SIZE(service);
	return !qrtr_lookup(SNS_SERVICE,SNS_VERSION,0,service,&count)&&count==1&&service[0].generation!=sns.generation;
}

static void sns_run(work_struct*work){
	uint64_t now=timer_read_milliseconds();
	int r;
	(void)work;
	if(sns.stopped&&!sns_replaced())return;
	sns.stopped=false;
	/* Reset once if the service was replaced, and then look for the one there is now. */
	if((r=qmi_handle_poll(sns.qmi,now))==ENETRESET){
		log_debug("service went away");
		sns_forget();
		r=qmi_handle_poll(sns.qmi,now);
	}
	/* Whoever sends what cannot be read would only do it again, until it was started anew. */
	if(r&&r!=ENOENT&&r!=EADDRINUSE&&r!=ENETRESET){
		log_warn("stopped listening to the ADSP's sensors: %s",strerror(r));
		sns_forget();
		sns.stopped=true;
		return;
	}
	if(!r&&!sns.started)sns_start();
	sns_tell(now);
}

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
void qcom_sns_test_state(sns_client_state*out){
	(void)flush_work(&sns.work);
	*out=(sns_client_state){.started=sns.started,.told_all=sns.told_all,.stopped=sns.stopped};
	for(unsigned i=0;i<ARRAY_SIZE(sns.wanted);i++)
		out->waiting+=(sns.wanted[i].lookup_txn.handle!=NULL)+(sns.wanted[i].attributes_txn.handle!=NULL);
}
#endif

/* On any machine: where no such service ever comes, nothing runs after this. */
static void qcom_sns_init(void){
	int r;
	INIT_WORK(&sns.work,sns_run);
	INIT_DELAYED_WORK(&sns.deadline,sns_deadline);
	if((r=qmi_handle_init(&sns.qmi,sizeof(qmi_header)+SNS_QMI_MESSAGE_MAX,sns_indication,NULL)))goto fail;
	if((r=qmi_add_lookup(sns.qmi,SNS_SERVICE,SNS_VERSION,0,QRTR_NODE_BCAST)))goto fail;
	/* Last: from here on the work may run. */
	if((r=qmi_handle_set_wake(sns.qmi,sns_wake,NULL)))goto fail;
	/* It may have come before anybody listened. */
	schedule_work(&sns.work);
	return;
fail:
	log_warn("sensors of the ADSP: %s",strerror(r));
	qmi_handle_release(sns.qmi);
	cancel_work_sync(&sns.work);
	sns.qmi=NULL;
}

REGISTER_TASK_INIT(qcom_sns_init);
