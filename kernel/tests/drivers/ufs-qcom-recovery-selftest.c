/* SPDX-License-Identifier: GPL-2.0 */
/* Qualcomm UFS error recovery against a fake controller. */
#include"../../drivers/storage/ufs/ufs-qcom/ufs-qcom.h"
#include<kernel/task/task-api.h>
#include<kernel/task/wait-event.h>
#include<kernel/tests/selftest.h>

#define FAKE_REGS 0x2000U
#define FAKE_TIMEOUT_MS 5U
#define FAKE_MCQCAP_OFFSET 2U
#define FAKE_MCQ_CONFIG (FAKE_MCQCAP_OFFSET*0x200U)

static const driver fake_driver={
	.id="ufs-recovery-test",.name="Qualcomm UFS recovery test",.type=DRIVER_GENERIC,
};

static const qcom_ufs_cfg fake_cfg={
	.firmware_managed=true,
	.generic=true,
};

typedef struct fake_ufs{
	qcom_ufs q;
	uint8_t registers[FAKE_REGS];
	scsi_host host;
	scsi_device device;
	scsi_command cmd;
	uint8_t data[512];
	/* Behaviour: how many commands are still swallowed, and whether clearing works. */
	unsigned hang;
	bool clear_fails;
	/* The next task management requests: ignored, refused abort, or a completion racing the query. */
	bool tm_dead,abort_refused,late;
	/* A reset leaves the logical unit with a UNIT ATTENTION to report once. */
	bool attention;
	unsigned issued,queries,aborts,lun_resets;
	/* The host reset: whether the controller comes back, and a caller arriving meanwhile. */
	bool hce_dead,hce_stuck,contend;
	unsigned resets;
	task*contender;
	scsi_command second;
	uint8_t second_data[512];
	uint8_t tree[1024];
	// of_node names a tree through a variable holding it
	fdt tree_at;
}fake_ufs;

typedef struct fake_test{
	unsigned passed,failed;
}fake_test;

static void fake_check(fake_test*t,bool ok,const char*what,bool mcq){
	if(ok)t->passed++;
	else t->failed++,log_error("FAIL: %s (%s)",what,mcq?"MCQ":"doorbell");
}

static uint32_t fake_get(fake_ufs*f,unsigned offset){
	return mmio_read32(f->registers+offset);
}

static void fake_set(fake_ufs*f,unsigned offset,uint32_t value){
	mmio_write32(f->registers+offset,value);
}

/* Answer the request in the only UCD as a healthy device would. */
static void fake_respond(fake_ufs*f){
	qcom_ufs*q=&f->q;
	memzero(q->response,QCOM_UFS_UPIU_SIZE);
	switch(q->request[0]&UFS_UPIU_TRANSACTION_MASK){
		case UFS_UPIU_NOP_OUT:
			q->response[0]=UFS_UPIU_NOP_IN;
			break;
		case UFS_UPIU_QUERY_REQ:
			q->response[0]=UFS_UPIU_QUERY_RSP;
			q->response[12]=q->request[12];
			q->response[13]=q->request[13];
			break;
		default:
			q->response[0]=UFS_UPIU_RESPONSE;
			q->response[2]=q->request[2];
			if(!f->attention)break;
			f->attention=false;
			q->response[7]=UFS_SCSI_STATUS_CHECK_CONDITION;
			q->response[11]=20;
			q->response[QCOM_UFS_RESPONSE_DATA_OFFSET+1U]=18;
			q->response[QCOM_UFS_SENSE_DATA_OFFSET]=0x70;
			q->response[QCOM_UFS_SENSE_DATA_OFFSET+2U]=0x06;
			q->response[QCOM_UFS_SENSE_DATA_OFFSET+7U]=10;
			break;
	}
}

static void fake_post_cqe(fake_ufs*f,uint8_t ocs){
	qcom_ufs*q=&f->q;
	unsigned offset=q->mcq_regions[QCOM_UFS_MCQ_CQD].offset+4U;
	uint32_t tail=fake_get(f,offset);
	qcom_ufs_cqe*cqe=&q->mcq_cq[tail/sizeof(*cqe)];
	memzero(cqe,sizeof(*cqe));
	cqe->command_desc_base=ufs_le64(q->descriptors_dma+QCOM_UFS_UCD_OFFSET);
	cqe->overall_status=ocs;
	fake_set(f,offset,(tail+sizeof(*cqe))%(q->mcq_depth*sizeof(*cqe)));
}

/* Whether the fake device answers what was just issued; only commands are counted or swallowed. */
static bool fake_accept(fake_ufs*f){
	if((f->q.request[0]&UFS_UPIU_TRANSACTION_MASK)==UFS_UPIU_COMMAND){
		f->issued++;
		if(f->hang){
			f->hang--;
			return false;
		}
	}
	fake_respond(f);
	return true;
}

static int fake_command(fake_ufs*f,scsi_command*cmd,uint8_t*data,uint8_t opcode){
	bool write=opcode==SCSI_OP_WRITE_10,flush=opcode==SCSI_OP_SYNCHRONIZE_CACHE;
	int r;
	*cmd=(scsi_command){
		.device=&f->device,.cdb={opcode},.cdb_len=10,
		.data=flush?NULL:data,.data_len=flush?0:sizeof(f->data),
		.direction=flush?SCSI_DATA_NONE:write?SCSI_DATA_TO_DEVICE:SCSI_DATA_FROM_DEVICE,
	};
	if(!flush)cmd->cdb[8]=1;
	if((r=mutex_lock(&f->host.lock))!=0)return r;
	r=f->host.template->queuecommand(cmd);
	mutex_unlock(&f->host.lock);
	return r;
}

static int fake_contender(void*argument){
	fake_ufs*f=argument;
	return fake_command(f,&f->second,f->second_data,SCSI_OP_READ_10);
}

/* A UIC command completes at once, with attributes a two lane HS-G2 link would report. */
static void fake_uic(fake_ufs*f,uint32_t command){
	uint32_t status=UFS_INT_UIC_COMMAND_COMPLETE;
	if(command==UFS_UIC_DME_SET&&fake_get(f,UFS_REG_UIC_ARG1)==ufs_uic_mib(UFS_PA_POWER_MODE)){
		status|=UFS_INT_UIC_POWER_MODE;
		fake_set(f,UFS_REG_CONTROLLER_STATUS,
			(fake_get(f,UFS_REG_CONTROLLER_STATUS)&~(7U<<8))|(UFS_HCS_PWR_LOCAL<<8));
	}
	fake_set(f,UFS_REG_UIC_ARG2,0);
	fake_set(f,UFS_REG_UIC_ARG3,2);
	fake_set(f,UFS_REG_INTERRUPT_STATUS,fake_get(f,UFS_REG_INTERRUPT_STATUS)|status);
}

static void fake_controller_enable(fake_ufs*f,uint32_t*value){
	/* A stuck controller cannot even be stopped. */
	if(f->hce_stuck)*value=UFS_HCE_ENABLE;
	if(!(*value&UFS_HCE_ENABLE)||f->hce_stuck)return;
	f->resets++;
	if(f->hce_dead)*value=0;
	if(!f->contend)return;
	f->contend=false;
	f->contender=task_create_kernel_ex("ufs-contender",fake_contender,f,TASK_PRIORITY_DEFAULT,false);
	if(f->contender&&task_start(f->contender))f->contender=NULL;
}

static void fake_complete(fake_ufs*f){
	qcom_ufs*q=&f->q;
	fake_respond(f);
	if(q->mcq_enabled)fake_post_cqe(f,UFS_OCS_SUCCESS);
	else{
		q->utrd->header[8]=UFS_OCS_SUCCESS;
		fake_set(f,UFS_REG_UTRL_DOORBELL,0);
	}
}

static void fake_task_management(fake_ufs*f){
	uint8_t*utmrd=(uint8_t*)f->q.descriptors+QCOM_UFS_UTMRD_OFFSET;
	uint8_t response=UFS_TM_COMPLETE;
	switch(utmrd[QCOM_UFS_UTMRD_REQUEST+5U]){
		case UFS_TM_QUERY_TASK:
			f->queries++;
			if(f->late)f->late=false,fake_complete(f);
			else response=UFS_TM_SUCCEEDED;
			break;
		case UFS_TM_ABORT_TASK:
			f->aborts++;
			if(f->abort_refused)response=0x05;
			break;
		case UFS_TM_LOGICAL_RESET:
			f->lun_resets++;
			f->attention=true;
			break;
	}
	utmrd[8]=UFS_OCS_SUCCESS;
	utmrd[QCOM_UFS_UTMRD_RESPONSE]=UFS_UPIU_TASK_RSP;
	utmrd[QCOM_UFS_UTMRD_RESPONSE+15U]=response;
}

static void fake_sq_control(fake_ufs*f,unsigned sqd,uint32_t value){
	uint32_t status=0;
	if(value&UFS_MCQ_SQ_STOP)status|=UFS_MCQ_SQ_STOPPED;
	if(value&UFS_MCQ_SQ_CLEANUP){
		status|=UFS_MCQ_SQ_CLEANED;
		if(!f->clear_fails)fake_post_cqe(f,0x06);
	}
	fake_set(f,sqd+UFS_MCQ_SQ_RTS,status);
}

static void fake_write(qcom_ufs*q,uint8_t*address,uint32_t value){
	fake_ufs*f=container_of(q,fake_ufs,q);
	unsigned offset=(unsigned)(address-f->registers);
	if(q->mcq_enabled){
		unsigned sqd=q->mcq_regions[QCOM_UFS_MCQ_SQD].offset;
		if(offset==sqd+UFS_MCQ_SQ_TAIL){
			/* Fetched at once. */
			fake_set(f,sqd+UFS_MCQ_SQ_HEAD,value);
			fake_set(f,offset,value);
			if(fake_accept(f))fake_post_cqe(f,UFS_OCS_SUCCESS);
			return;
		}
		if(offset==sqd+UFS_MCQ_SQ_RTC)fake_sq_control(f,sqd,value);
	}
	switch(offset){
		case UFS_REG_UIC_COMMAND:
			fake_uic(f,value);
			break;
		case UFS_REG_CONTROLLER_ENABLE:
			fake_controller_enable(f,&value);
			break;
		case UFS_REG_UTMRL_DOORBELL:
			if(!f->tm_dead){
				fake_task_management(f);
				value=0;
			}
			break;
		case UFS_REG_UTMRL_CLEAR:
			fake_set(f,UFS_REG_UTMRL_DOORBELL,fake_get(f,UFS_REG_UTMRL_DOORBELL)&value);
			return;
		case UFS_REG_UTRL_DOORBELL:
			if(fake_accept(f)){
				q->utrd->header[8]=UFS_OCS_SUCCESS;
				value=0;
			}
			break;
		case UFS_REG_UTRL_CLEAR:
			if(!f->clear_fails)
				fake_set(f,UFS_REG_UTRL_DOORBELL,fake_get(f,UFS_REG_UTRL_DOORBELL)&value);
			return;
		case UFS_REG_INTERRUPT_STATUS:
			value=fake_get(f,offset)&~value;
			break;
	}
	fake_set(f,offset,value);
}

static void fake_free(fake_ufs*f){
	qcom_ufs*q=&f->q;
	if(!q->dev){
		free(f);
		return;
	}
	q->mcq_enabled=false,q->mcq_inflight=false;
	qcom_ufs_release_mcq(q);
	if(q->mcq_cq)dma_free_coherent(q->dev,sizeof(*q->mcq_cq)*QCOM_UFS_MCQ_DEPTH,q->mcq_cq,q->mcq_cq_dma);
	if(q->mcq_sq)dma_free_coherent(q->dev,sizeof(*q->mcq_sq)*QCOM_UFS_MCQ_DEPTH,q->mcq_sq,q->mcq_sq_dma);
	if(q->bounce)dma_free_coherent(q->dev,QCOM_UFS_BOUNCE_SIZE,q->bounce,q->bounce_dma);
	if(q->descriptors)dma_free_coherent(q->dev,QCOM_UFS_DESC_SIZE,q->descriptors,q->descriptors_dma);
	device_mem_free_all(q->dev);
	free(q->dev);
	free(f);
}

static fake_ufs*fake_new(bool mcq){
	fake_ufs*f=zalloc(sizeof(*f));
	qcom_ufs*q;
	if(!f)return NULL;
	q=&f->q;
	q->dev=device_create_by_driver(&fake_driver);
	q->cfg=&fake_cfg;
	q->base=f->registers;
	q->length=sizeof(f->registers);
	q->hci_version=UFS_HCI_VERSION_20;
	q->test_write=fake_write;
	q->test_timeout_ms=FAKE_TIMEOUT_MS;
	q->mmio_active=true;
	if(!q->dev||qcom_ufs_alloc_dma(q))goto fail;
	if(fdt_create_empty_tree(f->tree,sizeof(f->tree)))goto fail;
	f->tree_at=f->tree;
	q->dev->of=(of_node){.fdt=&f->tree_at,.node=0};
	fake_set(f,UFS_REG_CONTROLLER_STATUS,
		UFS_HCS_DEVICE_PRESENT|UFS_HCS_UTRL_READY|UFS_HCS_UTMRL_READY|UFS_HCS_UIC_READY);
	fake_set(f,UFS_REG_VERSION,UFS_HCI_VERSION_20);
	fake_set(f,UFS_REG_CAPABILITIES,mcq?UFS_CAP_MCQ:0);
	if(mcq){
		q->capabilities=UFS_CAP_MCQ;
		fake_set(f,UFS_REG_MCQ_CAPABILITIES,FAKE_MCQCAP_OFFSET<<16);
		fake_set(f,FAKE_MCQ_CONFIG+UFS_MCQ_REG_SQDAO,0x500U);
		fake_set(f,FAKE_MCQ_CONFIG+UFS_MCQ_REG_SQISAO,0x540U);
		fake_set(f,FAKE_MCQ_CONFIG+UFS_MCQ_REG_CQDAO,0x580U);
		fake_set(f,FAKE_MCQ_CONFIG+UFS_MCQ_REG_CQISAO,0x5c0U);
	}
	if(qcom_ufs_setup_lists(q)||q->mcq_enabled!=mcq)goto fail;
	f->host.template=&qcom_ufs_scsi_template;
	f->host.hostdata=q;
	f->host.max_lun=SCSI_MAX_LUNS;
	f->host.online=true;
	mutex_init(&f->host.lock,"ufs-recovery-test");
	f->device.host=&f->host;
	f->device.sector_size=512;
	f->device.online=true;
	q->host=&f->host;
	q->online=true;
	return f;
fail:
	fake_free(f);
	return NULL;
}

static int fake_read(fake_ufs*f){
	return fake_command(f,&f->cmd,f->data,SCSI_OP_READ_10);
}

static void fake_test_basic(fake_test*t,bool mcq){
	fake_ufs*f=fake_new(mcq);
	if(!f){
		fake_check(t,false,"set up the fake controller",mcq);
		return;
	}
	fake_check(t,!fake_read(f)&&f->issued==1U,"a healthy read completes",mcq);
	fake_free(f);
}

static void fake_test_abort(fake_test*t,bool mcq){
	fake_ufs*f=fake_new(mcq);
	if(!f){
		fake_check(t,false,"set up the fake controller",mcq);
		return;
	}
	f->hang=1;
	fake_check(t,!fake_read(f)&&f->issued==2U&&f->queries==1U&&f->aborts==1U&&!f->lun_resets,
		"a timed out read is aborted and issued again",mcq);
	f->hang=1,f->late=true,f->issued=f->aborts=0;
	fake_check(t,!fake_read(f)&&f->issued==1U&&!f->aborts,"a completion racing the timeout is kept",mcq);
	f->hang=1,f->abort_refused=true,f->issued=0;
	fake_check(t,!fake_read(f)&&f->lun_resets==1U&&f->issued==3U,
		"a refused abort resets the logical unit and eats its UNIT ATTENTION",mcq);
	f->abort_refused=false,f->hang=3,f->issued=0;
	fake_check(t,fake_read(f)==EIO&&f->issued==3U,"the number of repeats is bounded",mcq);
	fake_free(f);
}

static void fake_test_host_reset(fake_test*t,bool mcq){
	fake_ufs*f=fake_new(mcq);
	if(!f){
		fake_check(t,false,"set up the fake controller",mcq);
		return;
	}
	fake_check(t,!fake_command(f,&f->cmd,f->data,SCSI_OP_WRITE_10),"a healthy write completes",mcq);
	f->hang=1,f->tm_dead=true,f->contend=true,f->issued=0;
	fake_check(t,!fake_read(f)&&f->resets==1U&&!f->q.dead,
		"a host reset follows failed task management and the read is issued again",mcq);
	/* The reset's queries went through the same UCD as the command. */
	fake_check(t,f->issued>=2U&&f->q.request[0]==UFS_UPIU_COMMAND&&f->q.request[16]==SCSI_OP_READ_10,
		"the command UPIU is rebuilt after a reset",mcq);
	fake_check(t,f->contender&&!kthread_stop(f->contender)&&f->issued==3U,
		"a request arriving during the reset is served after it",mcq);
	f->tm_dead=false;
	fake_check(t,fake_command(f,&f->cmd,f->data,SCSI_OP_SYNCHRONIZE_CACHE)==EIO&&
		!fake_command(f,&f->cmd,f->data,SCSI_OP_SYNCHRONIZE_CACHE),
		"the flush after the reset reports the lost writes once",mcq);
	__atomic_store_n(&f->q.fatal,true,__ATOMIC_RELEASE);
	f->resets=0;
	fake_check(t,!fake_read(f)&&f->resets==1U,"a fatal interrupt resets the host before the next request",mcq);
	f->hang=1,f->tm_dead=true,f->hce_dead=true,f->issued=0;
	fake_check(t,fake_read(f)==EIO&&f->q.dead,"a host that does not come back is given up",mcq);
	memset(f->q.request,0xa5,32);
	fake_check(t,fake_read(f)==EIO&&f->issued==1U&&f->q.request[0]==0xa5,
		"a dead controller fails requests at once",mcq);
	fake_free(f);
}

static unsigned fake_evictions;

static int fake_program(blk_crypto_profile*profile,const blk_crypto_key*key,unsigned slot){
	(void)profile,(void)key,(void)slot;
	return 0;
}

static int fake_evict(blk_crypto_profile*profile,const blk_crypto_key*key,unsigned slot){
	(void)profile,(void)key,(void)slot;
	fake_evictions++;
	return 0;
}

/* A request the controller never gives back keeps its key in the keyslot. */
static void fake_test_keyslot(fake_test*t,bool mcq){
	static const uint8_t raw[64]={1,[32]=2};
	blk_crypto_keyslot*slot=NULL;
	blk_crypto_key key;
	fake_ufs*f=fake_new(mcq);
	qcom_ufs*q;
	if(!f){
		fake_check(t,false,"set up the fake controller",mcq);
		return;
	}
	q=&f->q;
	if(blk_crypto_profile_init(&q->crypto_profile,2)){
		fake_check(t,false,"set up a keyslot profile",mcq);
		fake_free(f);
		return;
	}
	q->crypto_profile.ll_ops=(blk_crypto_ll_ops){.keyslot_program=fake_program,.keyslot_evict=fake_evict};
	q->crypto_profile.private=q;
	q->crypto_profile.max_dun_bytes_supported=8;
	q->crypto_profile.key_types_supported=BLK_CRYPTO_KEY_TYPE_RAW;
	q->crypto_profile.modes_supported[BLK_ENCRYPTION_MODE_AES_256_XTS]=512;
	q->crypto_initialized=true;
	fake_evictions=0;
	fake_check(t,!blk_crypto_init_key(&key,raw,sizeof(raw),BLK_CRYPTO_KEY_TYPE_RAW,
		BLK_ENCRYPTION_MODE_AES_256_XTS,8,512)&&!blk_crypto_get_keyslot(&q->crypto_profile,&key,&slot),
		"program a key",mcq);
	if(slot){
		f->hang=1,f->tm_dead=true,f->clear_fails=true,f->hce_stuck=true;
		f->cmd=(scsi_command){
			.device=&f->device,.cdb={SCSI_OP_READ_10},.cdb_len=10,.data=f->data,.data_len=sizeof(f->data),
			.direction=SCSI_DATA_FROM_DEVICE,.crypt_key=&key,.crypt_keyslot=slot,
		};
		if(!mutex_lock(&f->host.lock)){
			fake_check(t,f->host.template->queuecommand(&f->cmd)==EIO&&q->dead&&q->pinned_keyslot==slot,
				"the keyslot of an unreturned request is pinned",mcq);
			mutex_unlock(&f->host.lock);
		}
		blk_crypto_put_keyslot(slot);
		fake_check(t,blk_crypto_evict_key(&q->crypto_profile,&key)==EBUSY&&
			blk_crypto_evict_key_sync(&q->crypto_profile,&key)==EBUSY&&!fake_evictions,
			"an eviction neither clears a pinned keyslot nor waits for it",mcq);
		/* Once the controller stops, the deferred eviction runs. */
		f->hce_stuck=false,f->clear_fails=false;
		fake_check(t,!qcom_ufs_quiesce(q)&&!q->pinned_keyslot&&fake_evictions==1U,
			"stopping the controller releases the pinned keyslot",mcq);
	}
	q->crypto_initialized=false;
	fake_check(t,!blk_crypto_profile_destroy(&q->crypto_profile),"destroy the keyslot profile",mcq);
	fake_free(f);
}

/*
 * Read-only mode: a recovery may set the volatile fDeviceInit again, and resets
 * nothing once a key is bound.
 */
static void fake_test_readonly(fake_test*t,bool mcq){
	fake_ufs*f=fake_new(mcq);
	qcom_ufs*q;
	if(!f){
		fake_check(t,false,"set up the fake controller",mcq);
		return;
	}
	q=&f->q;
	blk_readonly_init(&q->readonly);
	q->readonly.enabled=true,q->readonly_init_set=true;
	f->hang=1,f->tm_dead=true;
	fake_check(t,!fake_read(f)&&f->resets==1U&&!q->dead&&!blk_readonly_stopped(&q->readonly),
		"a read-only host reset passes the firewall",mcq);
	q->readonly_bound=true,f->resets=0;
	fake_check(t,qcom_ufs_host_reset(q)==EPERM&&!f->resets&&!blk_readonly_stopped(&q->readonly),
		"a bound key forbids the host reset",mcq);
	q->readonly_bound=false;
	fake_free(f);
}

/* A command or a recovery in progress keeps the controller from being handed over. */
static void fake_test_handoff(fake_test*t,bool mcq){
	fake_ufs*f=fake_new(mcq);
	if(!f){
		fake_check(t,false,"set up the fake controller",mcq);
		return;
	}
	f->q.dev->data=&f->q;
	if(!mutex_lock(&f->host.lock)){
		fake_check(t,qcom_ufs_handoff_drain(f->q.dev)==EBUSY&&
			qcom_ufs_handoff_stop(f->q.dev)==EBUSY,"a held host lock refuses the handoff",mcq);
		mutex_unlock(&f->host.lock);
	}
	fake_check(t,qcom_ufs_handoff_drain(f->q.dev)==0&&!mutex_is_locked(&f->host.lock),
		"an idle controller drains, and its host goes on",mcq);
	f->q.dev->data=NULL;
	fake_free(f);
}

/* One block to the device with the given opcode. */
static int fake_send(fake_ufs*f,uint8_t opcode){
	int r;
	f->cmd=(scsi_command){
		.device=&f->device,.cdb={opcode},.cdb_len=10,
		.data=f->data,.data_len=sizeof(f->data),.direction=SCSI_DATA_TO_DEVICE,
	};
	if((r=mutex_lock(&f->host.lock))!=0)return r;
	r=f->host.template->queuecommand(&f->cmd);
	mutex_unlock(&f->host.lock);
	return r;
}

/* Only a command that may run twice is issued again after a recovery. */
static void fake_test_resend_policy(fake_test*t,bool mcq){
	fake_ufs*f=fake_new(mcq);
	if(!f){
		fake_check(t,false,"set up the fake controller",mcq);
		return;
	}
	f->hang=1;
	fake_check(t,!fake_send(f,SCSI_OP_UNMAP)&&f->issued==2U&&f->q.unflushed_luns==BIT(0),
		"an aborted UNMAP is issued again and still awaits a flush",mcq);
	f->hang=1,f->issued=0;
	fake_check(t,fake_send(f,0x3b)==EIO&&f->issued==1U&&!f->q.dead,
		"an aborted WRITE BUFFER is not issued again",mcq);
	fake_free(f);
}

static int ufs_recovery_selftest(void){
	fake_test t={0};
	for(unsigned mode=0;mode<2;mode++){
		fake_test_basic(&t,!!mode);
		fake_test_abort(&t,!!mode);
		fake_test_host_reset(&t,!!mode);
		fake_test_keyslot(&t,!!mode);
		fake_test_readonly(&t,!!mode);
		fake_test_handoff(&t,!!mode);
		fake_test_resend_policy(&t,!!mode);
	}
	log_info("=== Qualcomm UFS recovery self test: %u passed, %u failed ===",t.passed,t.failed);
	return t.failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(ufs_qcom_recovery,"ufs-qcom-recovery",
	"Qualcomm UFS error recovery",ufs_recovery_selftest,SELFTEST_DEFAULT);
