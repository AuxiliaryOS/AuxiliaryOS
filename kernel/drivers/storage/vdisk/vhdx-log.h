/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef KERNEL_DRIVERS_STORAGE_VDISK_VHDX_LOG_H
#define KERNEL_DRIVERS_STORAGE_VDISK_VHDX_LOG_H
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include"vdisk-private.h"

/*
 * The log of a VHDX that was not closed: changes of its tables that may not be in their places yet. The file stays as it
 * is. Whoever reads a table reads it through the log.
 */
typedef struct vhdx_log vhdx_log;

/* The log that the header names by guid. *out is NULL if there is nothing in it. EUCLEAN if it is damaged. */
extern int vhdx_log_open(vdisk_source*source,const uint8_t guid[16],uint64_t offset,uint32_t length,vhdx_log**out);
extern void vhdx_log_close(vhdx_log*log);

/* What the file has at offset once the log is applied. log may be NULL. */
extern int vhdx_log_read(const vhdx_log*log,vdisk_source*source,uint64_t offset,void*buffer,size_t length);

/* The nth change is of these bytes of the file. False behind the last one. */
extern bool vhdx_log_change(const vhdx_log*log,uint32_t n,uint64_t*offset,uint64_t*length);
#endif
