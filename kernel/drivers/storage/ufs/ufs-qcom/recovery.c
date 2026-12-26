/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Error recovery for the single outstanding request, after Linux ufshcd. It
 * runs in the context of the caller of that request, under the host lock.
 */
#include"ufs-qcom.h"

#define QCOM_UFS_CLEAR_TIMEOUT_MS  1000U
#define QCOM_UFS_SQ_TIMEOUT_MS     500U
#define QCOM_UFS_QUERY_TASK_POLLS  100U

static uint64_t qcom_ufs_now(void){
	return timer_is_initialized()?timer_read_milliseconds():0;
}

static int qcom_ufs_sq_wait(qcom_ufs*q,uint32_t mask,uint32_t expected){
	uint64_t deadline=timer_is_initialized()?qcom_ufs_now()+QCOM_UFS_SQ_TIMEOUT_MS:0;
	uint64_t spins=(uint64_t)QCOM_UFS_SQ_TIMEOUT_MS*100000U;
	while((qcom_ufs_mcq_read(q,QCOM_UFS_MCQ_SQD,UFS_MCQ_SQ_RTS)&mask)!=expected){
		if((deadline&&qcom_ufs_now()>=deadline)||(!deadline&&!spins--))return ETIMEDOUT;
		cpu_relax();
	}
	return 0;
}

/* Have the controller drop the request from its submission queue. */
static int qcom_ufs_sq_cleanup(qcom_ufs*q,unsigned lun){
	uint64_t deadline,spins=(uint64_t)QCOM_UFS_CLEAR_TIMEOUT_MS*100000U;
	int r,result;
	if(q->mcq_regions[QCOM_UFS_MCQ_SQD].length<UFS_MCQ_SQD_SIZE)return ENOTSUP;
	qcom_ufs_mcq_write(q,QCOM_UFS_MCQ_SQD,UFS_MCQ_SQ_RTC,UFS_MCQ_SQ_STOP);
	if((r=qcom_ufs_sq_wait(q,UFS_MCQ_SQ_STOPPED,UFS_MCQ_SQ_STOPPED))!=0)return r;
	qcom_ufs_mcq_write(q,QCOM_UFS_MCQ_SQD,UFS_MCQ_SQ_CTI,lun<<8);
	qcom_ufs_mcq_write(q,QCOM_UFS_MCQ_SQD,UFS_MCQ_SQ_RTC,UFS_MCQ_SQ_STOP|UFS_MCQ_SQ_CLEANUP);
	r=qcom_ufs_sq_wait(q,UFS_MCQ_SQ_CLEANED,UFS_MCQ_SQ_CLEANED);
	qcom_ufs_mcq_write(q,QCOM_UFS_MCQ_SQD,UFS_MCQ_SQ_RTC,0);
	if(r||(r=qcom_ufs_sq_wait(q,UFS_MCQ_SQ_STOPPED,0))!=0)return r;
	/* Only its own CQE shows that no later one can arrive for this UCD. */
	deadline=timer_is_initialized()?qcom_ufs_now()+QCOM_UFS_CLEAR_TIMEOUT_MS:0;
	while(!qcom_ufs_reap(q,UFS_UTP_DIR_NONE,0,&result)){
		if((deadline&&qcom_ufs_now()>=deadline)||(!deadline&&!spins--))return ETIMEDOUT;
		cpu_relax();
	}
	return 0;
}

/* 0 once the controller no longer uses the slot, its UCD and the bounce buffer. */
int qcom_ufs_clear_slot(qcom_ufs*q,unsigned lun){
	int r;
	if(q->mcq_enabled)return q->mcq_inflight?qcom_ufs_sq_cleanup(q,lun):0;
	if(!q->legacy_inflight)return 0;
	qcom_ufs_write(q,UFS_REG_UTRL_CLEAR,~(uint32_t)BIT(0));
	if((r=qcom_ufs_wait(q,UFS_REG_UTRL_DOORBELL,BIT(0),0,QCOM_UFS_CLEAR_TIMEOUT_MS))!=0)return r;
	q->legacy_inflight=false;
	return 0;
}

/* The task list is only started once something has to be managed. */
static int qcom_ufs_start_task_list(qcom_ufs*q){
	dma_addr_t list=q->descriptors_dma+QCOM_UFS_UTMRD_OFFSET;
	int r;
	if(qcom_ufs_read(q,UFS_REG_UTMRL_RUN_STOP)&1U)return 0;
	qcom_ufs_write(q,UFS_REG_UTMRL_BASE_L,(uint32_t)list);
	qcom_ufs_write(q,UFS_REG_UTMRL_BASE_H,(uint32_t)(list>>32));
	r=qcom_ufs_wait(q,UFS_REG_CONTROLLER_STATUS,UFS_HCS_UTMRL_READY,UFS_HCS_UTMRL_READY,QCOM_UFS_TM_TIMEOUT_MS);
	if(r)return r;
	qcom_ufs_write(q,UFS_REG_UTMRL_RUN_STOP,1);
	return 0;
}

/*
 * One task management request about task tag 0, the only tag in use. None of
 * the functions accepted changes what the device stores.
 */
int qcom_ufs_tm(qcom_ufs*q,uint8_t function,uint8_t lun,uint8_t*response){
	uint8_t*utmrd=(uint8_t*)q->descriptors+QCOM_UFS_UTMRD_OFFSET;
	uint32_t parameter=ufs_be32(lun);
	int r;
	if(function!=UFS_TM_QUERY_TASK&&function!=UFS_TM_ABORT_TASK&&function!=UFS_TM_LOGICAL_RESET)return EINVAL;
	if((r=qcom_ufs_start_task_list(q))!=0)return r;
	if(qcom_ufs_read(q,UFS_REG_UTMRL_DOORBELL)&BIT(0))return EBUSY;
	memzero(utmrd,QCOM_UFS_UTMRD_SIZE);
	utmrd[3]=1;
	utmrd[8]=UFS_OCS_INVALID;
	utmrd[QCOM_UFS_UTMRD_REQUEST]=UFS_UPIU_TASK_REQ;
	utmrd[QCOM_UFS_UTMRD_REQUEST+2U]=lun;
	utmrd[QCOM_UFS_UTMRD_REQUEST+5U]=function;
	memcpy(utmrd+QCOM_UFS_UTMRD_REQUEST+12U,&parameter,sizeof(parameter));
	dma_sync_single_for_device(q->dev,q->descriptors_dma,QCOM_UFS_DESC_SIZE,DMA_BIDIRECTIONAL);
	mem_barrier();
	qcom_ufs_write(q,UFS_REG_UTMRL_DOORBELL,BIT(0));
	if((r=qcom_ufs_wait(q,UFS_REG_UTMRL_DOORBELL,BIT(0),0,QCOM_UFS_TM_TIMEOUT_MS))!=0){
		qcom_ufs_write(q,UFS_REG_UTMRL_CLEAR,~(uint32_t)BIT(0));
		return r;
	}
	dma_sync_single_for_cpu(q->dev,q->descriptors_dma,QCOM_UFS_DESC_SIZE,DMA_BIDIRECTIONAL);
	if((utmrd[8]&0x0fU)!=UFS_OCS_SUCCESS||utmrd[QCOM_UFS_UTMRD_RESPONSE]!=UFS_UPIU_TASK_RSP)return EIO;
	/* The service response is the low byte of the first output parameter. */
	*response=utmrd[QCOM_UFS_UTMRD_RESPONSE+15U];
	return 0;
}

/* As ufshcd_try_to_abort_task: ask first, the command may still be on its way. */
static int qcom_ufs_abort_task(qcom_ufs*q,uint8_t lun,unsigned direction,size_t length,int*result,bool*completed){
	uint8_t response=0;
	unsigned polls=QCOM_UFS_QUERY_TASK_POLLS;
	int r;
	/* A submission the controller never fetched cannot be aborted in the device. */
	if(q->mcq_enabled&&qcom_ufs_mcq_read(q,QCOM_UFS_MCQ_SQD,UFS_MCQ_SQ_HEAD)!=
		qcom_ufs_mcq_read(q,QCOM_UFS_MCQ_SQD,UFS_MCQ_SQ_TAIL))return EBUSY;
	for(;;){
		r=qcom_ufs_tm(q,UFS_TM_QUERY_TASK,lun,&response);
		if((*completed=qcom_ufs_reap(q,direction,length,result)))return 0;
		if(r)return r;
		if(response==UFS_TM_SUCCEEDED)break;
		if(response!=UFS_TM_COMPLETE)return EIO;
		if(!--polls)return EBUSY;
		usleep(100);
	}
	if((r=qcom_ufs_tm(q,UFS_TM_ABORT_TASK,lun,&response))!=0)return r;
	if((*completed=qcom_ufs_reap(q,direction,length,result)))return 0;
	if(response!=UFS_TM_COMPLETE)return EIO;
	return qcom_ufs_clear_slot(q,lun);
}

static int qcom_ufs_reset_lun(qcom_ufs*q,uint8_t lun){
	uint8_t response=0;
	int r=qcom_ufs_tm(q,UFS_TM_LOGICAL_RESET,lun,&response);
	if(r)return r;
	if(response!=UFS_TM_COMPLETE)return EIO;
	return qcom_ufs_clear_slot(q,lun);
}

/*
 * Reset the device and the controller and bring the link back as it was. Not
 * in read-only mode once a key is bound or a write window used: that state does
 * not survive a reset. The caller holds the host lock.
 */
int qcom_ufs_host_reset(qcom_ufs*q){
	int r=EIO;
	if(q->readonly.enabled&&(blk_readonly_stopped(&q->readonly)||qcom_ufs_readonly_pinned(q)))return EPERM;
	q->recovering=true;
	qcom_ufs_irq_reset(q,true);
	q->command_timeout_ms=QCOM_UFS_QUERY_TIMEOUT_MS;
	for(unsigned attempt=0;attempt<QCOM_UFS_HOST_RESETS&&r;attempt++)r=qcom_ufs_hw_init(q);
	q->command_timeout_ms=0;
	qcom_ufs_irq_reset(q,false);
	q->recovering=false;
	if(r)return r;
	q->lost_luns|=q->unflushed_luns;
	q->unflushed_luns=0;
	/* The reset device wants its RPMB startup sense read once more. */
	if(q->rpmb_sense_done&&!q->rpmb_sense_error)q->rpmb_sense_done=false;
	return 0;
}

/* Nothing works any more: stop the controller's DMA and fail every request. */
static void qcom_ufs_give_up(qcom_ufs*q){
	if(q->dead)return;
	q->dead=true;
	dev_error(q->dev,"UFS recovery failed, giving up: every further request fails");
	(void)qcom_ufs_quiesce(q);
}

/*
 * Get the slot of a timed out command back, or recover from a fatal error.
 * *completed is set when the command finished after all, with its transport
 * status in *result; otherwise, on success, it may be issued (again).
 */
int qcom_ufs_recover(qcom_ufs*q,const scsi_command*cmd,unsigned direction,int*result,bool*completed){
	uint64_t start=qcom_ufs_now();
	uint8_t lun=(uint8_t)cmd->device->lun;
	bool fatal=__atomic_load_n(&q->fatal,__ATOMIC_ACQUIRE);
	const char*stage="completed late";
	uint32_t lost=q->lost_luns;
	int r=0;
	*completed=false;
	if(!fatal&&(*completed=qcom_ufs_reap(q,direction,cmd->data_len,result)))goto done;
	stage="given up";
	if(q->recoveries>=QCOM_UFS_MAX_RECOVERIES){
		r=EIO;
		goto done;
	}
	q->recoveries++;
	dev_warn(q->dev,"recovering from a %s: LUN %#x CDB %#x tag 0",
		fatal?"fatal controller error":"timeout",lun,cmd->cdb[0]);
	r=EIO;
	if(!fatal){
		stage="task abort";
		if(cmd->device->lun!=UFS_UPIU_REPORT_LUNS_WLUN)
			r=qcom_ufs_abort_task(q,lun,direction,cmd->data_len,result,completed);
		/* A well known unit takes no logical unit reset. */
		if(r&&cmd->device->lun<SCSI_MAX_LUNS){
			dev_debug(q->dev,"task abort failed: %s",strerror(r));
			stage="logical unit reset";
			r=qcom_ufs_reset_lun(q,lun);
		}
	}
	/* A fatal error raised meanwhile spoils the result of everything above. */
	if(r||__atomic_load_n(&q->fatal,__ATOMIC_ACQUIRE)){
		dev_debug(q->dev,"resetting the host after %s: %s",stage,strerror(r?:EIO));
		stage="host reset";
		*completed=false;
		r=qcom_ufs_host_reset(q);
	}
	if(!r)qcom_ufs_sync_for_cpu(q,direction,cmd->data_len);
done:
	dev_warn(q->dev,"recovery of LUN %#x CDB %#x tag 0: %s %s after %llu ms%s",
		lun,cmd->cdb[0],stage,r?"failed":"succeeded",(unsigned long long)(qcom_ufs_now()-start),
		q->lost_luns!=lost?", unflushed writes may be lost: the next flush fails":"");
	if(r)qcom_ufs_give_up(q);
	return r;
}
