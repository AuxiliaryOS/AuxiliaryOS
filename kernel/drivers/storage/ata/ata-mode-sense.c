/*
 * Copyright (C) 2023 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: LGPL-3.0-or-later
 * MODE SENSE for ATA disks, which have no mode pages of their own
 */

#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<string.h>
#include"../scsi/scsi-internal.h"
#include"ata-mode-sense.h"

#define MODE_PAGE_ERROR_RECOVERY 0x01U
#define MODE_PAGE_CACHING 0x08U
#define MODE_PAGE_CONTROL 0x0aU
#define MODE_PAGE_ALL 0x3fU
#define MODE_SUBPAGE_ALL 0xffU
#define MODE_CHANGEABLE 1U
#define MODE_SAVED 3U

ata_cache_state ata_parse_cache_state(uint16_t enabled,uint16_t valid){
	if((valid&0xc000U)!=0x4000U)return (ata_cache_state){0};
	return (ata_cache_state){
		.write_cache=!!(enabled&BIT(5)),
		.look_ahead=!!(enabled&BIT(6)),
	};
}

/* As libata, without what MODE SELECT could change: there is none here. */
int ata_mode_sense(scsi_command*cmd,const ata_cache_state*cache,uint32_t sector_size){
	bool ten=cmd->cdb[0]==SCSI_OP_MODE_SENSE_10,descriptor=!(cmd->cdb[1]&0x08U);
	unsigned control=cmd->cdb[2]>>6,page=cmd->cdb[2]&0x3fU;
	bool changeable=control==MODE_CHANGEABLE,all=page==MODE_PAGE_ALL;
	unsigned header=ten?8U:4U;
	size_t at=header+(descriptor?8U:0U),length;
	uint8_t reply[8+8+12+20+12]={0};
	if(unlikely(!cmd->data||cmd->direction!=SCSI_DATA_FROM_DEVICE))RET(EINVAL);
	if(control==MODE_SAVED)RET(ENOTSUP);
	if(cmd->cdb[3]&&cmd->cdb[3]!=MODE_SUBPAGE_ALL)RET(ENOTSUP);
	if(!all&&page!=MODE_PAGE_ERROR_RECOVERY&&page!=MODE_PAGE_CACHING&&page!=MODE_PAGE_CONTROL)RET(ENOTSUP);
	if(descriptor){
		reply[ten?7:3]=8U;
		scsi_put_be32(reply+header+4,sector_size&0xffffffU);
	}
	if(all||page==MODE_PAGE_ERROR_RECOVERY){
		reply[at]=MODE_PAGE_ERROR_RECOVERY,reply[at+1]=10U;
		/* AWRE: the disk moves bad sectors by itself. */
		if(!changeable)reply[at+2]=0x80U;
		at+=12U;
	}
	if(all||page==MODE_PAGE_CACHING){
		reply[at]=MODE_PAGE_CACHING,reply[at+1]=18U;
		/* WCE, and DRA for a disk that does not read ahead. */
		if(!changeable&&cache->write_cache)reply[at+2]=0x04U;
		if(!changeable&&!cache->look_ahead)reply[at+12]=0x20U;
		at+=20U;
	}
	if(all||page==MODE_PAGE_CONTROL){
		reply[at]=MODE_PAGE_CONTROL,reply[at+1]=10U;
		/* GLTSD, the longest busy timeout, and 30 s for an extended self test. */
		if(!changeable)reply[at+2]=0x02U,reply[at+8]=reply[at+9]=0xffU,reply[at+11]=30U;
		at+=12U;
	}
	/* No DPOFUA: a write with FUA is a write and a flush here, which the block layer does too. */
	if(ten)scsi_put_be16(reply,(uint16_t)(at-2U));
	else reply[0]=(uint8_t)(at-1U);
	length=MIN(at,cmd->data_len);
	memzero(cmd->data,cmd->data_len);
	memcpy(cmd->data,reply,length);
	cmd->resid=cmd->data_len-length;
	return 0;
}
