/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef KERNEL_QCOM_SNS_PROTO_H
#define KERNEL_QCOM_SNS_PROTO_H

#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>

/*
 * The few protobuf messages of the sensor service on Qualcomm's ADSP which are
 * used here. What it sends is not trusted: every length is checked against what
 * is left, nothing recurses, and nothing points outside the message.
 */

/* Message ids; one means what it does only for the sensor it came from. */
#define SNS_MSG_ATTR_REQ 1U
#define SNS_MSG_ATTR_EVENT 128U
#define SNS_MSG_ERROR_EVENT 130U
#define SNS_MSG_SUID_REQ 512U
#define SNS_MSG_SUID_EVENT 768U

#define SNS_SUID_LOOKUP UINT64_C(0xabababababababab)
#define SNS_SUIDS_MAX 8U
#define SNS_NAME_MAX 32U

typedef struct sns_suid{
	uint64_t low,high;
}sns_suid;

typedef struct sns_writer{
	uint8_t*data;
	size_t size,used;
	bool failed;
}sns_writer;

extern void sns_put_varint(sns_writer*w,unsigned field,uint64_t value);
extern void sns_put_fixed32(sns_writer*w,unsigned field,uint32_t value);
extern void sns_put_fixed64(sns_writer*w,unsigned field,uint64_t value);
extern void sns_put_bytes(sns_writer*w,unsigned field,const void*data,size_t size);

typedef enum sns_wire{SNS_VARINT=0,SNS_FIXED64=1,SNS_BYTES=2,SNS_FIXED32=5}sns_wire;

typedef struct sns_reader{
	const uint8_t*at;
	size_t left;
}sns_reader;

typedef struct sns_field{
	uint32_t number;
	sns_wire wire;
	/* The number of the first two and the last kind, or the bytes. */
	uint64_t value;
	const uint8_t*data;
	size_t size;
}sns_field;

/* 0 and the next field, ENOENT at the end, EBADMSG if it is none. */
extern int sns_next(sns_reader*r,sns_field*field);

/* A request to suid with a message of its own, or none. */
extern int sns_request(void*buffer,size_t size,size_t*used,const sns_suid*suid,uint32_t id,
	const void*payload,size_t payload_size);
extern int sns_lookup_request(void*buffer,size_t size,size_t*used,const char*data_type);

typedef void(*sns_event_fn)(void*priv,const sns_suid*from,uint32_t id,const void*payload,size_t size);
/* Checks a whole report first, and then gives each of its events to fn. */
extern int sns_report(const void*data,size_t size,sns_event_fn fn,void*priv);

typedef struct sns_lookup{
	char data_type[SNS_NAME_MAX];
	sns_suid suid[SNS_SUIDS_MAX];
	/* How many there are, which may be more than fit. */
	unsigned count;
}sns_lookup;
extern int sns_lookup_event(const void*data,size_t size,sns_lookup*out);

typedef struct sns_attributes{
	char name[SNS_NAME_MAX],vendor[SNS_NAME_MAX];
	unsigned rates;
	/* The lowest and the highest one, in thousandths of a Hz. */
	uint64_t rate_min,rate_max;
}sns_attributes;
extern int sns_attributes_event(const void*data,size_t size,sns_attributes*out);

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
/* What the client is at, once it did all there is to do now; waiting is how many responses are still to come. */
typedef struct sns_client_state{
	bool started,told_all,stopped;
	unsigned waiting;
}sns_client_state;
extern void qcom_sns_test_state(sns_client_state*out);
#endif

/* The bits of a float that is not negative, times 1000 and rounded down. ERANGE for any other. */
extern int sns_float_milli(uint32_t bits,uint64_t*out);

#endif
