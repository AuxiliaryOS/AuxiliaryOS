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

/* What the processor on a QRTR node gets for a path it asks for. Everything not named here is refused. */
extern tqftp_access tqftp_judge(uint32_t node,const char*path,char name[TQFTP_PATH_MAX]);
struct file;
extern bool tqftp_is_firmware(const struct file*fo);

#endif
