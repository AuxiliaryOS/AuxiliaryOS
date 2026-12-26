/* SPDX-License-Identifier: GPL-2.0 */
/* Qualcomm UFS error recovery against a fake controller. */
#include"../../drivers/storage/ufs/ufs-qcom/ufs-qcom.h"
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

/* Whether the fake device answers the command that was just issued. */
static bool fake_accept(fake_ufs*f){
	f->issued++;
	if(f->hang){
		f->hang--;
		return false;
	}
	fake_respond(f);
	return true;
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
	fake_set(f,UFS_REG_CONTROLLER_STATUS,UFS_HCS_UTRL_READY|UFS_HCS_UTMRL_READY|UFS_HCS_UIC_READY);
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
	int r;
	f->cmd=(scsi_command){
		.device=&f->device,.cdb={SCSI_OP_READ_10},.cdb_len=10,
		.data=f->data,.data_len=sizeof(f->data),.direction=SCSI_DATA_FROM_DEVICE,
	};
	f->cmd.cdb[8]=1;
	if((r=mutex_lock(&f->host.lock))!=0)return r;
	r=f->host.template->queuecommand(&f->cmd);
	mutex_unlock(&f->host.lock);
	return r;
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
	f->hang=1,f->tm_dead=true,f->issued=0;
	fake_check(t,fake_read(f)==EIO&&f->issued==1U,"an unanswered task management request fails the read",mcq);
	memset(f->q.request,0xa5,32);
	fake_check(t,fake_read(f)==EBUSY&&f->issued==1U&&f->q.request[0]==0xa5,
		"the slot that was never given back is not reused",mcq);
	fake_free(f);
}

static int ufs_recovery_selftest(void){
	fake_test t={0};
	for(unsigned mode=0;mode<2;mode++){
		fake_test_basic(&t,!!mode);
		fake_test_abort(&t,!!mode);
	}
	log_info("=== Qualcomm UFS recovery self test: %u passed, %u failed ===",t.passed,t.failed);
	return t.failed?EIO:0;
}

REGISTER_DRIVER_SELFTEST(ufs_qcom_recovery,"ufs-qcom-recovery",
	"Qualcomm UFS error recovery",ufs_recovery_selftest,SELFTEST_DEFAULT);
