/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef _KERNEL_DRIVERS_STORAGE_ATA_MODE_SENSE_H
#define _KERNEL_DRIVERS_STORAGE_ATA_MODE_SENSE_H
#include<stdint.h>
#include<stdbool.h>
#include<kernel/storage/scsi.h>

/* What words 85 and 87 of IDENTIFY say is turned on. */
typedef struct ata_cache_state{
	bool write_cache;
	bool look_ahead;
}ata_cache_state;

/* Both words in the byte order of the CPU. */
extern ata_cache_state ata_parse_cache_state(uint16_t enabled,uint16_t valid);
extern int ata_mode_sense(scsi_command*cmd,const ata_cache_state*cache,uint32_t sector_size);

#endif
