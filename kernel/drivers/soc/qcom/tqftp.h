/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KERNEL_QCOM_TQFTP_H
#define KERNEL_QCOM_TQFTP_H

#include<stdbool.h>
#include<stddef.h>
#include<stdint.h>

#define TQFTP_PATH_MAX 256U

typedef enum tqftp_access{
	TQFTP_REFUSED,
	/* A firmware file, read only; name is relative to the firmware directory. */
	TQFTP_FIRMWARE,
	/* What a processor wrote itself since the start, in our memory; name is the key there. */
	TQFTP_MEMORY,
}tqftp_access;

/*
 * What a QRTR node gets for a path it asks for: nothing unless it is a
 * processor of the SoC (qrtr_processor_generation()), and nothing that is not named here.
 */
extern tqftp_access tqftp_judge(bool soc,uint32_t node,const char*path,char name[TQFTP_PATH_MAX]);
struct file;
extern bool tqftp_is_firmware(const struct file*fo);

#if defined(CONFIG_FULL_SELFTEST)&&CONFIG_FULL_SELFTEST
struct firmware;
/* The nodes of the test: no processor has these numbers. */
#define TQFTP_TEST_NODE 61U
#define TQFTP_TEST_NODES 2U
/* Finds firmware for those instead of the partitions. */
typedef int(*tqftp_test_open_fn)(const char*name,const struct firmware**out,size_t max);
/* Uses the service there is, or starts one. What follows is only about the sessions of those nodes. */
extern int tqftp_test_start(tqftp_test_open_fn open);
extern void tqftp_test_stop(void);
/* Until the service did what it was sent: its sessions, and the bytes of firmware they hold. */
extern void tqftp_test_state(unsigned*sessions,size_t*held);
/* As if so much time had passed. */
extern void tqftp_test_age(uint64_t ms);
#endif

#endif
