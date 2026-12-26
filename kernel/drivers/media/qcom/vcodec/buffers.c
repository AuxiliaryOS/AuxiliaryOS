// SPDX-License-Identifier: GPL-2.0-only
/*
 * Device side of the session buffers (design §9). User slots are mapped
 * for one job: the pages the media core pins for it go into the VPU's
 * IOMMU, read only for a bitstream the VPU reads, writable for a frame it
 * writes, never past the slot's own pages; the mapping goes before the job
 * completes, which is only once the firmware returned the buffer, or the
 * VPU is halted (review items 4 and 5). Internal buffers are the driver's:
 * sized by bufsize-gen2.c on gen2, by the firmware's requirements on gen1.
 */
#define TAG "qcom-vcodec"
#include<defines.h>
#include<errno.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/core/log.h>
#include<kernel/media/core.h>
#include<kernel/mm/cache.h>
#include<kernel/mm/memory.h>
#include<kernel/mm/shmem.h>
#include<kernel/soc/dma.h>
#include<kernel/soc/iommu.h>
#include"bufsize.h"

/*
 * Device addresses are 32 bits and the top is the VPU's own: Linux masks venus (sdm845_res) and every iris VPU3x
 * platform to 0xe0000000.
 */
uint64_t vcodec_iova_limit(const vcodec_soc*soc){
	(void)soc;
	return 0xdfffffffULL;
}

static int hw_map(void*context,const dma_sg*sg,unsigned count,size_t span,unsigned prot,uint64_t*iova,size_t*left){
	vcodec_core*core=context;
	size_t mapped=0;
	int r;
	mutex_lock_uninterruptible(&core->map_lock);
	r=iommu_find_iova_device(core->dev,0x100000ULL,vcodec_iova_limit(core->soc),span,iova);
	if(!r)r=iommu_map_sg_device(core->dev,*iova,sg,count,prot,&mapped,NULL);
	if(r)*left=mapped;
	mutex_unlock(&core->map_lock);
	return r;
}

static size_t hw_unmap(void*context,uint64_t iova,size_t span){
	vcodec_core*core=context;
	size_t done;
	mutex_lock_uninterruptible(&core->map_lock);
	done=iommu_unmap_device(core->dev,iova,span);
	mutex_unlock(&core->map_lock);
	if(done!=span)dev_warn(core->dev,"unmapped %zu of %zu bytes at %#"FMT_H64,done,span,iova);
	return done;
}

static int hw_alloc(void*context,size_t size,uint64_t*iova,void**handle){
	vcodec_core*core=context;
	dma_addr_t dma;
	void*cpu=dma_alloc_noncontiguous(core->dev,size,&dma);
	if(!cpu)return errno?:ENOMEM;
	*iova=dma;
	*handle=cpu;
	return 0;
}

static void hw_free(void*context,void*handle,size_t size,uint64_t iova){
	vcodec_core*core=context;
	dma_free_coherent(core->dev,size,handle,(dma_addr_t)iova);
}

static const vcodec_map_ops hw_ops={
	.map=hw_map,
	.unmap=hw_unmap,
	.alloc=hw_alloc,
	.free=hw_free,
};

static const vcodec_map_ops*ops_of(vcodec_core*core,void**context){
	if(core->map){
		*context=core->map->context;
		return core->map;
	}
	*context=core;
	return &hw_ops;
}

/* Cap retained mappings per core so repeated IOMMU failures cannot pin unbounded pages. */
#define VCODEC_RETAINED_MAX 64U

/* A slot mapping which would not go away: its pages stay until it has. */
typedef struct vcodec_retained{
	struct vcodec_retained*next;
	uint64_t iova;
	size_t span;
	shmem_kmapping*pages;
}vcodec_retained;

static void keep(vcodec_core*core,vcodec_retained*m,bool added){
	mutex_lock_uninterruptible(&core->map_lock);
	m->next=core->retained;
	core->retained=m;
	if(added)core->retained_count++;
	mutex_unlock(&core->map_lock);
}

/* Remove what is left of a range: an unmap may get only part of the way. */
static bool remove_range(vcodec_core*core,uint64_t*iova,size_t*span){
	void*context;
	const vcodec_map_ops*ops=ops_of(core,&context);
	size_t done=ops->unmap(context,*iova,*span);
	if(done>*span||*iova>UINT64_MAX-done){
		dev_error(core->dev,"invalid unmap return %zu for %zu bytes at %#"FMT_H64": keeping mapping",
			done,*span,*iova);
		return false;
	}
	*iova+=done;
	*span-=done;
	return !*span;
}

/* The record was allocated with the mapping: taking the pages over cannot fail for want of one. */
static void retain(vcodec_core*core,vcodec_retained*m,media_job*job,void*kva,uint64_t iova,size_t span){
	dev_warn(core->dev,"slot mapping %#"FMT_H64" of %zu bytes retained: the VPU may still reach it",iova,span);
	*m=(vcodec_retained){.iova=iova,.span=span,.pages=media_job_slot_take(job,kva)};
	keep(core,m,true);
}

/* The IOMMU may refuse other removals until a failed one has been finished. */
static void retry_retained(vcodec_core*core){
	vcodec_retained*list,*m;
	mutex_lock_uninterruptible(&core->map_lock);
	list=core->retained;
	core->retained=NULL;
	mutex_unlock(&core->map_lock);
	while((m=list)){
		list=m->next;
		if(!remove_range(core,&m->iova,&m->span)){
			keep(core,m,false);
			continue;
		}
		mutex_lock_uninterruptible(&core->map_lock);
		if(core->retained_count)core->retained_count--;
		mutex_unlock(&core->map_lock);
		shmem_kunmap(m->pages);
		free(m);
	}
}

/* The VPU is halted: one more try. What stays mapped keeps its pages for good. */
void vcodec_buffers_drain_retained(vcodec_core*core){
	retry_retained(core);
	mutex_lock_uninterruptible(&core->map_lock);
	for(vcodec_retained*m=core->retained;m;m=m->next)
		dev_warn(core->dev,"slot mapping %#"FMT_H64" of %zu bytes still mapped: its pages stay",m->iova,m->span);
	mutex_unlock(&core->map_lock);
}

/* The slot's pages, one scatter entry per page: the media core pinned them for the job. */
static int page_list(void*kva,size_t span,dma_sg*sg,unsigned max,unsigned*count){
	unsigned n=0;
	for(size_t at=0;at<span;at+=PAGE_SIZE){
		uintn_t phys=mm_virt_to_phys((uintn_t)kva+at);
		if(phys==UINTN_MAX)return EFAULT;
		if(n&&sg[n-1].addr+sg[n-1].len==phys){
			sg[n-1].len+=PAGE_SIZE;
			continue;
		}
		if(n>=max)return E2BIG;
		sg[n++]=(dma_sg){.addr=phys,.len=PAGE_SIZE};
	}
	*count=n;
	return 0;
}

int vcodec_buffers_map_slot(vcodec_inst*inst,media_job*job,uint16_t slot,bool device_writes,uint64_t need,
	vcodec_slot_map*out){
	vcodec_core*core;
	const vcodec_map_ops*ops;
	uint64_t size=0;
	void*context,*kva=NULL;
	vcodec_retained*record=NULL;
	dma_sg*sg;
	unsigned count=0;
	size_t span,left=0;
	int r;
	if(!inst||!(core=inst->core)||!job||!out)return EINVAL;
	memset(out,0,sizeof(*out));
	if((r=media_job_slot_size(job,slot,&size)))return r;
	/* What the firmware may touch must lie inside the slot (review item 4). */
	if(!size||size<need||size>VCODEC_SLOT_MAX)return EINVAL;
	if((r=media_job_slot_map(job,slot,device_writes,&kva)))return r;
	span=round_up((size_t)size,PAGE_SIZE);
	if(!(sg=calloc(span/PAGE_SIZE,sizeof(*sg))))return ENOMEM;
	r=page_list(kva,span,sg,(unsigned)(span/PAGE_SIZE),&count);
	if(!r&&!(record=malloc(sizeof(*record))))r=ENOMEM;
	if(!r){
		/* The CPU wrote the bitstream; a frame must have no dirty line left to land over the VPU's. */
		if(device_writes)cache_wb_inv_data(kva,span);
		else cache_wb_data(kva,span);
		retry_retained(core);
		mutex_lock_uninterruptible(&core->map_lock);
		bool full=core->retained_count>=VCODEC_RETAINED_MAX;
		mutex_unlock(&core->map_lock);
		if(full){
			dev_warn(core->dev,"refusing slot map: %u retained mappings at limit",VCODEC_RETAINED_MAX);
			r=ENOSPC;
		}else{
			ops=ops_of(core,&context);
			r=ops->map(context,sg,count,span,device_writes?IOMMU_WRITE:IOMMU_READ,&out->iova,&left);
		}
	}
	free(sg);
	if(r){
		uint64_t at=out->iova;
		if(left&&!remove_range(core,&at,&left))retain(core,record,job,kva,at,left);
		else free(record);
		return r;
	}
	*out=(vcodec_slot_map){.iova=out->iova,.span=span,.size=size,.kva=kva,.job=job,.record=record,
		.write=device_writes,.mapped=true};
	__atomic_add_fetch(&core->mapped_slots,1,__ATOMIC_RELAXED);
	return 0;
}

void vcodec_buffers_unmap_slot(vcodec_inst*inst,vcodec_slot_map*m){
	uint64_t at;
	size_t left;
	if(!inst||!inst->core||!m||!m->mapped)return;
	retry_retained(inst->core);
	at=m->iova;
	left=m->span;
	if(!remove_range(inst->core,&at,&left))retain(inst->core,m->record,m->job,m->kva,at,left);
	else free(m->record);
	m->record=NULL;
	/* What the VPU wrote is in memory; drop stale lines before the owner reads it. */
	if(m->write)cache_inv_data(m->kva,m->span);
	m->mapped=false;
	__atomic_sub_fetch(&inst->core->mapped_slots,1,__ATOMIC_RELAXED);
}

static int ibuf_add(vcodec_inst*inst,vcodec_buf_kind kind,uint32_t size){
	vcodec_core*core=inst->core;
	const vcodec_map_ops*ops;
	vcodec_ibuf*b;
	void*context;
	int r;
	if(!size)return 0;
	/* Rounding a larger one up to a page could wrap to nothing. */
	if(size>UINT32_MAX-(PAGE_SIZE-1U))return EINVAL;
	if(inst->nibuf>=ARRAY_SIZE(inst->ibuf))return ENOSPC;
	b=&inst->ibuf[inst->nibuf];
	*b=(vcodec_ibuf){.kind=kind,.size=(uint32_t)round_up(size,PAGE_SIZE)};
	ops=ops_of(core,&context);
	if((r=ops->alloc(context,b->size,&b->iova,&b->handle)))return r;
	inst->nibuf++;
	return 0;
}

/* Gen1 HFI 4xx internal buffers, and how venus names them. */
static const vcodec_buf_kind gen1_kinds[]={
	VCODEC_BUF_SCRATCH,VCODEC_BUF_SCRATCH_1,VCODEC_BUF_SCRATCH_2,VCODEC_BUF_PERSIST,VCODEC_BUF_PERSIST_1,
};

/* Linux sm8550 tables: VPSS on the input, the rest on the output, ARP persistent. */
static const vcodec_buf_kind gen2_enc_kinds[]={
	VCODEC_BUF_ARP,VCODEC_BUF_VPSS,VCODEC_BUF_BIN,VCODEC_BUF_COMV,VCODEC_BUF_NON_COMV,VCODEC_BUF_LINE,VCODEC_BUF_SCRATCH_2,
};

static bool held(const vcodec_inst*inst,vcodec_buf_kind kind){
	for(unsigned i=0;i<inst->nibuf;i++)if(inst->ibuf[i].kind==kind)return true;
	return false;
}

/* The kinds not held yet: all of them at first, those sized for the old stream after a change of it. */
int vcodec_buffers_alloc_internal(vcodec_inst*inst){
	static const vcodec_buf_kind gen2_kinds[]={
		VCODEC_BUF_BIN,VCODEC_BUF_COMV,VCODEC_BUF_NON_COMV,VCODEC_BUF_LINE,VCODEC_BUF_PERSIST,
	};
	int r=0;
	if(!inst||!inst->core)return EINVAL;
	unsigned before=inst->nibuf;
	if(inst->core->soc->hfi==VCODEC_HFI_GEN2&&inst->direction==VCODEC_ENCODE){
		/* One each (iris_vpu_buf_count); an empty kind, VPSS without scaling, is not given. */
		for(size_t i=0;!r&&i<ARRAY_SIZE(gen2_enc_kinds);i++){
			uint32_t size=vcodec_gen2_enc_size(&inst->enc,gen2_enc_kinds[i]);
			if(size)r=ibuf_add(inst,gen2_enc_kinds[i],size);
		}
	}else if(inst->core->soc->hfi==VCODEC_HFI_GEN2){
		for(size_t i=0;!r&&i<ARRAY_SIZE(gen2_kinds);i++)
			for(uint32_t n=held(inst,gen2_kinds[i])?0:vcodec_gen2_dec_count(&inst->geom,gen2_kinds[i]);!r&&n;n--)
				r=ibuf_add(inst,gen2_kinds[i],vcodec_gen2_dec_size(&inst->geom,gen2_kinds[i]));
	}else{
		for(size_t i=0;!r&&i<ARRAY_SIZE(gen1_kinds);i++)
			for(unsigned q=held(inst,gen1_kinds[i])?inst->nreq:0;!r&&q<inst->nreq;q++){
				const vcodec_buf_req*req=&inst->req[q];
				if(req->kind!=gen1_kinds[i]||!req->size)continue;
				for(uint32_t n=req->count_actual?:req->count_min;!r&&n;n--)r=ibuf_add(inst,req->kind,req->size);
			}
	}
	/* Only what this call added: the firmware may hold the rest. */
	if(r){
		void*context;
		const vcodec_map_ops*ops=ops_of(inst->core,&context);
		while(inst->nibuf>before){
			vcodec_ibuf*b=&inst->ibuf[--inst->nibuf];
			ops->free(context,b->handle,b->size,b->iova);
		}
	}
	return r;
}

int vcodec_buffers_alloc_dpb(vcodec_inst*inst,uint32_t count,uint32_t size){
	int r=0;
	if(!inst||!inst->core)return EINVAL;
	while(!r&&count--)r=ibuf_add(inst,VCODEC_BUF_DPB,size);
	return r;
}

/* Drop the internal buffers of one kind (all when kind<0); the firmware must have let go of them. */
void vcodec_buffers_free_kind(vcodec_inst*inst,int kind){
	const vcodec_map_ops*ops;
	void*context;
	unsigned keep=0;
	if(!inst||!inst->core)return;
	ops=ops_of(inst->core,&context);
	for(unsigned i=0;i<inst->nibuf;i++){
		vcodec_ibuf*b=&inst->ibuf[i];
		if(kind>=0&&b->kind!=(vcodec_buf_kind)kind){
			inst->ibuf[keep++]=*b;
			continue;
		}
		ops->free(context,b->handle,b->size,b->iova);
	}
	inst->nibuf=keep;
}

void vcodec_buffers_free_internal(vcodec_inst*inst){
	vcodec_buffers_free_kind(inst,-1);
}
