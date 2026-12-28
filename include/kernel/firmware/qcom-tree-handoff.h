/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * What the boot firmware tells the TrustZone driver of Windows (QcTrEE, QCOMF10D), in the memory resource of its _CRS:
 * the kind of TPM and of storage. Without it that driver takes the storage for UFS, and starts none of its services
 * before the RPMB of the inbox UFS driver is there. With other storage it neither waits for an RPMB nor uses one.
 *
 * The layout is the TREE_HANDSHAKE_BUFFER of that driver: little endian, in a region of exactly 8 KiB which it maps
 * uncached, and reads again after a sleep.
 */
#ifndef KERNEL_FIRMWARE_QCOM_TREE_HANDOFF_H
#define KERNEL_FIRMWARE_QCOM_TREE_HANDOFF_H

#include<errno.h>
#include<stddef.h>
#include<stdint.h>
#include<defines.h>

#define QCOM_TREE_HANDOFF_SIZE 0x2000U
#define QCOM_TREE_HANDOFF_START 0xCAFED00DU
#define QCOM_TREE_HANDOFF_END 0xD0D0CACAU
#define QCOM_TREE_HANDOFF_VERSION 1U
#define QCOM_TREE_TPM_FIRMWARE 0x6654504DU  /* "fTPM", what the driver assumes without a region */
#define QCOM_TREE_STORAGE_NOT_UFS 0xFBU     /* its STORAGE_TYPE_NVME_OR_SPINOR */

typedef struct qcom_tree_handoff{
	uint32_t start_marker;
	uint32_t version;
	uint32_t tpm_type;
	uint32_t storage_type;
	uint64_t carveout_address;  /* none: 0 */
	uint64_t carveout_length;
	uint32_t end_marker;
}qcom_tree_handoff;

_Static_assert(offsetof(qcom_tree_handoff,carveout_address)==0x10,"TrEE handoff layout");
_Static_assert(offsetof(qcom_tree_handoff,end_marker)==0x20,"TrEE handoff layout");

#if defined(CONFIG_QCOM_SCM)&&!defined(ACPI_DT_HOST)
/*
 * For the ACPI tables: the region, below 4 GiB, reserved and filled, on a boot where winvdisks takes the UFS over.
 * ENOTSUP on any other, where the driver is to go on as it does without one.
 */
extern int qcom_tree_handoff_describe(uint64_t*physical);
#else
header_func int qcom_tree_handoff_describe(uint64_t*physical){(void)physical;return ENOTSUP;}
#endif

#endif
