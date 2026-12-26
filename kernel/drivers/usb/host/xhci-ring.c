/*
 * Copyright (C) 2023-2026 BigfootACA <bigfoot@classfun.cn>
 * SPDX-License-Identifier: LGPL-3.0-or-later
 * xHCI producer and event-ring handling
 */

#define TAG "xhci"
#include<defines.h>
#include<assert.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<stdlib.h>
#include<string.h>
#include <kernel/core/log.h>
#include <kernel/core/boot-trace.h>
#include<kernel/soc/dma.h>
#include<kernel/mm/mmio.h>
#include<kernel/task/task.h>
#include<kernel/time/timer.h>
#include<platform.h>
#include"xhci.h"

bool xhci_failure_trace_allowed(enum xhci_failure_trace_kind kind)
{
	static unsigned int counts[XHCI_TRACE_KINDS];
	uintptr_t trace_base;
	size_t trace_size;
	unsigned int count;
	bool allowed = false;
	int saved_errno = errno;

	if ((unsigned int)kind >= XHCI_TRACE_KINDS ||
	    !boot_trace_get_range(&trace_base, &trace_size))
		goto out;
	count = __atomic_load_n(&counts[kind], __ATOMIC_RELAXED);
	while (count < 8U) {
		if (__atomic_compare_exchange_n(&counts[kind], &count, count + 1U,
						false, __ATOMIC_RELAXED,
						__ATOMIC_RELAXED)) {
			allowed = true;
			break;
		}
	}
out:
	errno = saved_errno;
	return allowed;
}

static void xhci_trace_command_failure(xhci_controller *xhci, const char *stage,
				       int error, uint64_t parameter,
				       uint32_t status, uint32_t control,
				       dma_addr_t command_dma, const xhci_trb *event)
{
	unsigned int type = XHCI_TRB_GET_TYPE(control);
	int saved_errno = errno;

	if (!error || !xhci ||
	    (type != XHCI_TRB_ENABLE_SLOT && type != XHCI_TRB_ADDRESS_DEVICE &&
	     type != XHCI_TRB_RESET_DEVICE) ||
	    !xhci_failure_trace_allowed(XHCI_TRACE_COMMAND))
		goto out;
	log_debug("xHCI command failure stage=%s error=%d bus=%d type=%u"
		 " slot=%u bsr=%u run=%u command=%#" FMT_H64
		 " parameter=%#" FMT_H64 " status=%#x control=%#x valid=%u"
		 " event=%#x/%#x/%#x/%#x cc=%u event-slot=%u",
		 stage, error, xhci->hcd.bus.busnum, type,
		 XHCI_TRB_SLOT(control), !!(control & BIT(9)), xhci->running,
		 command_dma, parameter, status, control, !!event,
		 event ? event->parameter_lo : 0, event ? event->parameter_hi : 0,
		 event ? event->status : 0, event ? event->control : 0,
		 event ? XHCI_TRB_CC(event->status) : 0,
		 event ? XHCI_TRB_SLOT(event->control) : 0);
out:
	errno = saved_errno;
}

static void xhci_trace_ring_range(xhci_controller *xhci, const xhci_ring *ring,
				  size_t size)
{
	int saved_errno = errno;

	if (xhci_failure_trace_allowed(XHCI_TRACE_ALLOC))
		log_debug("xHCI alloc failure stage=ring-dma-range bus=%d"
			 " dma=%#" FMT_H64 " size=%zu dma32=%u ac64=%u",
			 xhci->hcd.bus.busnum, ring->dma, size,
			 xhci->force_32bit_dma, !!(xhci->hcc_params & BIT(0)));
	errno = saved_errno;
}

static bool dma_fits(xhci_controller*xhci,dma_addr_t dma,size_t size){
	if(!xhci->force_32bit_dma&&(xhci->hcc_params&BIT(0)))return true;
	return dma<=UINT32_MAX&&(!size||size-1<=UINT32_MAX-dma);
}

int xhci_ring_alloc(xhci_controller*xhci,xhci_ring*ring,bool linked){
	size_t allocation_size;
	if(unlikely(!xhci||!ring))RET(EINVAL);
	memzero(ring,sizeof(*ring));
	allocation_size=xhci->trb_overfetch?2U*PAGE_SIZE:PAGE_SIZE;
	ring->trbs=dma_alloc_coherent(xhci->dev,allocation_size,&ring->dma);
	if(!ring->trbs)RET(ENOMEM);
	if(!dma_fits(xhci,ring->dma,allocation_size)){
		dev_warn(xhci->dev, "xHCI ring DMA overflow for %zu bytes",
			 allocation_size);
		xhci_trace_ring_range(xhci, ring, allocation_size);
		dma_free_coherent(xhci->dev,allocation_size,ring->trbs,ring->dma);
		memzero(ring,sizeof(*ring));
		RET(EOVERFLOW);
	}
	memzero(ring->trbs,allocation_size);
	ring->linked=linked;
	ring->cycle=1;
	ring->count=XHCI_TRBS_PER_RING-(linked?1U:0U);
	if(linked){
		xhci_trb*link=&ring->trbs[XHCI_TRBS_PER_RING-1];
		link->parameter_lo=(uint32_t)ring->dma;
		link->parameter_hi=(uint32_t)(ring->dma>>32);
		link->control=XHCI_TRB_TYPE(XHCI_TRB_LINK)|XHCI_TRB_TOGGLE|XHCI_TRB_CYCLE;
	}
	dma_sync_single_for_device(xhci->dev,ring->dma,allocation_size,DMA_BIDIRECTIONAL);
	return 0;
}

void xhci_ring_free(xhci_controller*xhci,xhci_ring*ring){
	size_t allocation_size;
	if(!xhci||!ring||!ring->trbs)return;
	allocation_size=xhci->trb_overfetch?2U*PAGE_SIZE:PAGE_SIZE;
	dma_free_coherent(xhci->dev,allocation_size,ring->trbs,ring->dma);
	memzero(ring,sizeof(*ring));
}

static void write64(void*reg,uint64_t value){
	mmio_write32(reg,(uint32_t)value);
	mmio_write32((uint8_t*)reg+4,(uint32_t)(value>>32));
}

static xhci_trb*ring_enqueue(
	xhci_controller*xhci,xhci_ring*ring,
	uint64_t parameter,uint32_t status,uint32_t control,dma_addr_t*trb_dma,
	bool staged
){
	xhci_trb*trb;
	dma_addr_t dma;
	if(unlikely(!xhci||!ring||!ring->trbs||!ring->linked||!ring->count))return NULL;
	if(ring->enqueue>=ring->count){
		xhci_trb*link=&ring->trbs[ring->count];
		uint32_t chain=ring->trbs[ring->count-1U].control&XHCI_TRB_CHAIN;
		link->control=XHCI_TRB_TYPE(XHCI_TRB_LINK)|XHCI_TRB_TOGGLE|
			chain|(ring->cycle?XHCI_TRB_CYCLE:0);
		dma_sync_single_for_device(xhci->dev,ring->dma+ring->count*sizeof(*link),sizeof(*link),DMA_TO_DEVICE);
		ring->enqueue=0;
		ring->cycle^=1;
	}
	trb=&ring->trbs[ring->enqueue];
	dma=ring->dma+ring->enqueue*sizeof(*trb);
	trb->parameter_lo=(uint32_t)parameter;
	trb->parameter_hi=(uint32_t)(parameter>>32);
	trb->status=status;
	mem_barrier();
	trb->control=control|((!!ring->cycle^staged)?XHCI_TRB_CYCLE:0);
	dma_sync_single_for_device(xhci->dev,dma,sizeof(*trb),DMA_TO_DEVICE);
	ring->enqueue++;
	if(trb_dma)*trb_dma=dma;
	return trb;
}

xhci_trb*xhci_ring_enqueue(
	xhci_controller*xhci,xhci_ring*ring,
	uint64_t parameter,uint32_t status,uint32_t control,dma_addr_t*trb_dma
){
	return ring_enqueue(xhci,ring,parameter,status,control,trb_dma,false);
}

xhci_trb*xhci_ring_enqueue_staged(
	xhci_controller*xhci,xhci_ring*ring,
	uint64_t parameter,uint32_t status,uint32_t control,dma_addr_t*trb_dma
){
	/* The opposite cycle keeps a live endpoint from observing a partial TD. */
	return ring_enqueue(xhci,ring,parameter,status,control,trb_dma,true);
}

bool xhci_ring_trb_is_staged(const xhci_ring*ring,dma_addr_t trb_dma,uint8_t producer_cycle){
	const xhci_trb*trb;
	dma_addr_t offset;
	if(unlikely(!ring||!ring->trbs||trb_dma<ring->dma))return false;
	offset=trb_dma-ring->dma;
	if(offset%sizeof(*trb)||offset/sizeof(*trb)>=ring->count)return false;
	trb=&ring->trbs[offset/sizeof(*trb)];
	return !!(trb->control&XHCI_TRB_CYCLE)!=!!producer_cycle;
}

static void ring_set_unowned(
	xhci_controller*xhci,xhci_ring*ring,xhci_trb*trb,bool hardware_cycle
){
	dma_addr_t dma=ring->dma+(dma_addr_t)(trb-ring->trbs)*sizeof(*trb);
	uint32_t control=trb->control;
	if(hardware_cycle)control&=~XHCI_TRB_CYCLE;
	else control|=XHCI_TRB_CYCLE;
	trb->control=control;
	dma_sync_single_for_device(xhci->dev,dma,sizeof(*trb),DMA_TO_DEVICE);
}

void xhci_ring_rollback(
	xhci_controller*xhci,xhci_ring*ring,unsigned enqueue,uint8_t cycle,
	dma_addr_t first,unsigned count
){
	xhci_trb*link;
	dma_addr_t offset;
	unsigned index;
	uint8_t slot_cycle;
	bool link_written;
	if(unlikely(!xhci||!ring||!ring->trbs||!count||first<ring->dma))return;
	offset=first-ring->dma;
	if(offset%sizeof(xhci_trb)||offset/sizeof(xhci_trb)>=ring->count)return;
	index=(unsigned)(offset/sizeof(xhci_trb));
	slot_cycle=cycle;
	link_written=enqueue>=ring->count;
	if(link_written)slot_cycle^=1;
	/* Turn the canceled TD and any Link TRB back into software-owned slots.
	 * The HC stops at the first unowned TRB, and a later transfer can only
	 * expose the rest after it has overwritten them. */
	for(unsigned i=0;i<count;i++){
		ring_set_unowned(xhci,ring,&ring->trbs[index],!!slot_cycle);
		if(++index>=ring->count){
			link_written=true;
			index=0;
			slot_cycle^=1;
		}
	}
	if(link_written){
		link=&ring->trbs[ring->count];
		ring_set_unowned(xhci,ring,link,!!cycle);
	}
	ring->enqueue=enqueue;
	ring->cycle=cycle;
}

int xhci_ring_publish(xhci_controller*xhci,xhci_ring*ring,dma_addr_t trb_dma){
	dma_addr_t offset;
	xhci_trb*trb;
	if(unlikely(!xhci||!ring||!ring->trbs||trb_dma<ring->dma))RET(EINVAL);
	offset=trb_dma-ring->dma;
	if(offset%sizeof(*trb)||offset/sizeof(*trb)>=ring->count)RET(EINVAL);
	trb=&ring->trbs[offset/sizeof(*trb)];
	dma_sync_single_for_cpu(xhci->dev,trb_dma,sizeof(*trb),DMA_TO_DEVICE);
	/* All following TRBs and a possible Link TRB are visible before ownership. */
	mem_barrier();
	trb->control^=XHCI_TRB_CYCLE;
	dma_sync_single_for_device(xhci->dev,trb_dma,sizeof(*trb),DMA_TO_DEVICE);
	return 0;
}

#define XHCI_POLL_FALLBACK_MS 10U
#define XHCI_PENDING_EVENTS_MAX 4096U

static bool event_peek(xhci_controller*xhci,xhci_trb*event){
	xhci_ring*ring=&xhci->event_ring;
	xhci_trb*source;
	dma_addr_t dma;
	if(unlikely(!ring->trbs||ring->dequeue>=ring->count))return false;
	dma=ring->dma+ring->dequeue*sizeof(*source);
	source=&ring->trbs[ring->dequeue];
	dma_sync_single_for_cpu(xhci->dev,dma,sizeof(*source),DMA_FROM_DEVICE);
	if(!!(source->control&XHCI_TRB_CYCLE)!=!!ring->cycle)return false;
	/* Ownership must precede payload reads, including for coherent DMA. */
	dma_sync_single_for_cpu(xhci->dev, dma, sizeof(*source), DMA_FROM_DEVICE);
	__atomic_signal_fence(__ATOMIC_ACQUIRE);
	*event=*source;
	return true;
}

static void event_consume(xhci_controller*xhci){
	xhci_ring*ring=&xhci->event_ring;
	if(++ring->dequeue>=ring->count){
		ring->dequeue=0;
		ring->cycle^=1;
	}
	if(xhci->runtime)
		write64(xhci->runtime+0x38,(ring->dma+ring->dequeue*sizeof(xhci_trb))|BIT(3));
}

static bool event_pointer_in_td(const xhci_ring*ring,dma_addr_t first,
	dma_addr_t last,dma_addr_t pointer){
	unsigned first_index,last_index,index;
	if(!ring||!ring->trbs||pointer<ring->dma)return false;
	if((pointer-ring->dma)%sizeof(xhci_trb))return false;
	index=(unsigned)((pointer-ring->dma)/sizeof(xhci_trb));
	if(index>=ring->count||first<ring->dma||last<ring->dma)return false;
	if((first-ring->dma)%sizeof(xhci_trb)||(last-ring->dma)%sizeof(xhci_trb))return false;
	first_index=(unsigned)((first-ring->dma)/sizeof(xhci_trb));
	last_index=(unsigned)((last-ring->dma)/sizeof(xhci_trb));
	if(first_index>=ring->count||last_index>=ring->count)return false;
	index=first_index;
	for(unsigned visited=0;visited<ring->count;visited++){
		unsigned type=XHCI_TRB_GET_TYPE(ring->trbs[index].control);
		if(index==((pointer-ring->dma)/sizeof(xhci_trb)))
			return type==XHCI_TRB_NORMAL||type==XHCI_TRB_DATA;
		if(index==last_index)break;
		index=index+1U<ring->count?index+1U:0;
	}
	return false;
}

static bool event_matches(
	const xhci_trb*event,unsigned wanted,uint8_t slot,
	uint8_t dci,dma_addr_t expected,const xhci_ring*ring,
	dma_addr_t first,dma_addr_t last
){
	dma_addr_t pointer;
	if(XHCI_TRB_GET_TYPE(event->control)!=wanted)return false;
	pointer=(dma_addr_t)event->parameter_lo|((dma_addr_t)event->parameter_hi<<32);
	if(wanted==XHCI_TRB_COMMAND_COMPLETION)
		return !expected||(pointer&~0xfULL)==(expected&~0xfULL);
	if(wanted!=XHCI_TRB_TRANSFER_EVENT)return true;
	if(XHCI_TRB_SLOT(event->control)!=slot||XHCI_TRB_ENDPOINT(event->control)!=dci)return false;
	/* Ring underrun/overrun reports carry no TD pointer.  They describe an
	 * empty isochronous ring and must not complete the next submitted URB. */
	if(XHCI_TRB_CC(event->status)==XHCI_COMP_RING_UNDERRUN||XHCI_TRB_CC(event->status)==XHCI_COMP_RING_OVERRUN)return false;
	if(!expected||(pointer&~0xfULL)==(expected&~0xfULL))return true;
	if(XHCI_TRB_CC(event->status)==XHCI_COMP_SHORT_PACKET&&
	   event_pointer_in_td(ring,first,last,pointer&~0xfULL))return true;
	/* An error may identify the TRB which failed before the IOC TRB. */
	return XHCI_TRB_CC(event->status)!=XHCI_COMP_SUCCESS&&
		XHCI_TRB_CC(event->status)!=XHCI_COMP_SHORT_PACKET;
}

static bool pending_event_take(
	xhci_controller*xhci,unsigned wanted,uint8_t slot,
	uint8_t dci,dma_addr_t expected,const xhci_ring*ring,
	dma_addr_t first,dma_addr_t last,xhci_trb*event
){
	for(unsigned i=0;i<xhci->pending_event_count;i++)if(event_matches(
	   &xhci->pending_events[i],wanted,slot,dci,expected,ring,first,last)){
		*event=xhci->pending_events[i];
		if(i+1U<xhci->pending_event_count)
			memmove(&xhci->pending_events[i],&xhci->pending_events[i+1U],(xhci->pending_event_count-i-1U)*sizeof(*event));
		xhci->pending_event_count--;
		return true;
	}
	return false;
}

static bool pending_event_needs_slot(const xhci_trb*event){
	unsigned type=XHCI_TRB_GET_TYPE(event->control);
	unsigned code=XHCI_TRB_CC(event->status);
	if(type!=XHCI_TRB_COMMAND_COMPLETION&&type!=XHCI_TRB_TRANSFER_EVENT)return false;
	if(type==XHCI_TRB_TRANSFER_EVENT&&(code==XHCI_COMP_RING_UNDERRUN||code==XHCI_COMP_RING_OVERRUN))return false;
	return true;
}

static bool pending_event_ensure_space(xhci_controller*xhci){
	unsigned next_capacity;
	xhci_trb*grown;
	if(xhci->pending_event_count<xhci->pending_event_capacity)return true;
	if(!xhci->pending_events_owned||xhci->pending_event_capacity>=XHCI_PENDING_EVENTS_MAX)return false;
	next_capacity=xhci->pending_event_capacity
		?MIN(xhci->pending_event_capacity*2U,XHCI_PENDING_EVENTS_MAX)
		:MIN(xhci->event_ring.count?:XHCI_TRBS_PER_RING,XHCI_PENDING_EVENTS_MAX);
	if(next_capacity<=xhci->pending_event_capacity)return false;
	grown=realloc(xhci->pending_events,sizeof(*grown)*next_capacity);
	if(!grown)return false;
	xhci->pending_events=grown;
	xhci->pending_event_capacity=next_capacity;
	return true;
}

static void xhci_warn_polling_fallback(xhci_controller*xhci){
	if(xhci->dev)
		dev_warn(xhci->dev,"xHCI interrupt delivery not observed; falling back to polling");
	else
		log_warn("xHCI interrupt delivery not observed; falling back to polling");
}

static int pending_event_store(xhci_controller*xhci,const xhci_trb*event,bool*stored){
	unsigned type=XHCI_TRB_GET_TYPE(event->control);
	if(type==XHCI_TRB_PORT_STATUS){
		usb_hcd_notify_event(&xhci->hcd,true);
		return 0;
	}
	if(!pending_event_needs_slot(event))return 0;
	if(!pending_event_ensure_space(xhci))RET(ENOSPC);
	xhci->pending_events[xhci->pending_event_count++]=*event;
	if(stored)*stored=true;
	return 0;
}

static int wait_event(
	xhci_controller*xhci,unsigned wanted,uint8_t slot,
	uint8_t dci,dma_addr_t expected,const xhci_ring*ring,
	dma_addr_t first,dma_addr_t last,xhci_trb*event,usb_urb*urb,
	unsigned timeout_ms
){
	uint64_t deadline;
	unsigned spins;
	bool timed=timeout_ms!=USB_NO_TIMEOUT;
	bool waited_for_irq=false;
	int r;
	deadline=timed&&timer_is_initialized()?timer_read_milliseconds()+timeout_ms:0;
	spins=timed?(timeout_ms?timeout_ms*200000U:200000U):UINT_MAX;
	while(true){
		xhci_trb current;
		bool stored=false;
		bool backpressure=false;
		bool fallback_warn=false;
		uint64_t generation=__atomic_load_n(&xhci->hcd.event_wait.generation,__ATOMIC_ACQUIRE);
		if((r=mutex_lock_uninterruptible(&xhci->event_lock))!=0)return r;
		if(pending_event_take(xhci,wanted,slot,dci,expected,ring,first,last,event)){
			mutex_unlock(&xhci->event_lock);
			return 0;
		}
		while(event_peek(xhci,&current)){
			if(waited_for_irq&&xhci->irq.registered&&
			   __atomic_load_n(&xhci->irq_enabled,__ATOMIC_ACQUIRE)&&
			   !__atomic_load_n(&xhci->irq_observed,__ATOMIC_ACQUIRE)){
				if(!__atomic_exchange_n(&xhci->irq_polling_fallback,true,__ATOMIC_ACQ_REL))
					fallback_warn=true;
			}
			if(event_matches(&current,wanted,slot,dci,expected,ring,first,last)){
				event_consume(xhci);
				*event=current;
				mutex_unlock(&xhci->event_lock);
				if(stored)usb_hcd_notify_event(&xhci->hcd,false);
				if(fallback_warn)xhci_warn_polling_fallback(xhci);
				return 0;
			}
			if(pending_event_needs_slot(&current)&&!pending_event_ensure_space(xhci)){
				backpressure=true;
				break;
			}
			event_consume(xhci);
			(void)pending_event_store(xhci,&current,&stored);
		}
		mutex_unlock(&xhci->event_lock);
		if(stored||backpressure)usb_hcd_notify_event(&xhci->hcd,false);
		if(fallback_warn)xhci_warn_polling_fallback(xhci);
		if(urb&&usb_urb_cancelled(urb)){
			r=ECANCELED;
			break;
		}
		if(!__atomic_load_n(&xhci->running,__ATOMIC_ACQUIRE)||
		   __atomic_load_n(&xhci->dead,__ATOMIC_ACQUIRE)){
			r=ENODEV;
			break;
		}
		if(xhci->op){
			uint32_t status=mmio_read32(xhci->op+4);
			if(status==UINT32_MAX){
				r=ENODEV;
				break;
			}
			if(status&XHCI_STS_FATAL){
				r=EIO;
				break;
			}
		}
		uint64_t remaining=0;
		if(timed){
			if(deadline){
				uint64_t now=timer_read_milliseconds();
				if(now>=deadline){
					r=ETIMEDOUT;
					break;
				}
				remaining=deadline-now;
			}else if(!--spins){
				r=ETIMEDOUT;
				break;
			}
		}
		if(!backpressure&&urb&&xhci->irq.registered&&
		   __atomic_load_n(&xhci->irq_enabled,__ATOMIC_ACQUIRE)&&
		   sched_is_enabled()&&(!timed||deadline)){
			bool irq_proven=__atomic_load_n(&xhci->irq_observed,__ATOMIC_ACQUIRE)&&
				!__atomic_load_n(&xhci->irq_polling_fallback,__ATOMIC_ACQUIRE);
			bool wait_timed=timed||!irq_proven;
			uint64_t wait_ms=remaining;
			wait_queue_entry entry;
			if(!irq_proven)
				wait_ms=timed?MIN(remaining,(uint64_t)XHCI_POLL_FALLBACK_MS):XHCI_POLL_FALLBACK_MS;
			if(wait_queue_prepare_uninterruptible(
				&entry,&xhci->hcd.event_wait,wait_ms,wait_timed
			)==0){
				if(
					__atomic_load_n(&xhci->hcd.event_wait.generation,__ATOMIC_ACQUIRE)!=generation||
					usb_urb_cancelled(urb)||
					!__atomic_load_n(&xhci->running,__ATOMIC_ACQUIRE)||
					__atomic_load_n(&xhci->dead,__ATOMIC_ACQUIRE)||
					!__atomic_load_n(&xhci->irq_enabled,__ATOMIC_ACQUIRE)
				){
					wait_queue_cancel_prepared();
					continue;
				}
				(void)wait_queue_sleep_prepared();
				if(!irq_proven&&
				   __atomic_load_n(&xhci->hcd.event_wait.generation,__ATOMIC_ACQUIRE)==generation)
					waited_for_irq=true;
				continue;
			}
		}
		usb_hcd_wait_event(&xhci->hcd,1);
	}
	return r;
}

static bool event_owned_by(const xhci_trb*event,uint8_t slot,uint8_t dci){
	return XHCI_TRB_GET_TYPE(event->control)==XHCI_TRB_TRANSFER_EVENT&&
		XHCI_TRB_SLOT(event->control)==slot&&(!dci||XHCI_TRB_ENDPOINT(event->control)==dci);
}

static int discard_transfer_events(xhci_controller*xhci,uint8_t slot,uint8_t dci){
	xhci_trb event;
	unsigned write=0;
	bool stored=false;
	int r;
	if((r=mutex_lock_uninterruptible(&xhci->event_lock))!=0)return r;
	for(unsigned i=0;i<xhci->pending_event_count;i++){
		event=xhci->pending_events[i];
		if(event_owned_by(&event,slot,dci))continue;
		xhci->pending_events[write++]=event;
	}
	xhci->pending_event_count=write;
	while(event_peek(xhci,&event)){
		if(event_owned_by(&event,slot,dci)){
			event_consume(xhci);
			continue;
		}
		if(pending_event_needs_slot(&event)&&!pending_event_ensure_space(xhci)){
			r=ENOSPC;
			break;
		}
		event_consume(xhci);
		(void)pending_event_store(xhci,&event,&stored);
	}
	mutex_unlock(&xhci->event_lock);
	if(stored)usb_hcd_notify_event(&xhci->hcd,false);
	return r;
}

int xhci_discard_endpoint_events(xhci_controller*xhci,uint8_t slot,uint8_t dci){
	if(unlikely(!xhci||!slot||!dci))RET(EINVAL);
	return discard_transfer_events(xhci,slot,dci);
}

int xhci_discard_slot_events(xhci_controller*xhci,uint8_t slot){
	if(unlikely(!xhci||!slot))RET(EINVAL);
	return discard_transfer_events(xhci,slot,0);
}

int xhci_collect_events(xhci_controller*xhci){
	xhci_trb event;
	bool stored=false;
	bool backpressure=false;
	int r=0;
	if(unlikely(!xhci))RET(EINVAL);
	if((r=mutex_lock_uninterruptible(&xhci->event_lock))!=0)return r;
	while(event_peek(xhci,&event)){
		if(pending_event_needs_slot(&event)&&!pending_event_ensure_space(xhci)){
			backpressure=true;
			break;
		}
		event_consume(xhci);
		(void)pending_event_store(xhci,&event,&stored);
	}
	mutex_unlock(&xhci->event_lock);
	if(stored||backpressure)usb_hcd_notify_event(&xhci->hcd,false);
	return 0;
}

int xhci_command(
	xhci_controller*xhci,uint64_t parameter,
	uint32_t status,uint32_t control,xhci_trb*completion
){
	xhci_trb event;
	dma_addr_t command_dma = 0;
	const char *stage = "controller-stopped";
	bool event_valid = false;
	dma_addr_t event_dma;
	uint8_t code;
	uint8_t slot;
	int r;
	if(unlikely(!xhci||!xhci->running))RET(ENODEV);
	if((r=mutex_lock_uninterruptible(&xhci->command_lock))!=0)return r;
	if(!xhci->running){
		r=ENODEV;
		goto done;
	}
	if(!xhci_ring_enqueue(xhci,&xhci->command_ring,parameter,status,control,&command_dma)){
		stage = "command-enqueue";
		r=ENOSPC;
		goto done;
	}
	mem_barrier();
	mmio_write32(xhci->doorbells,0);
	r=wait_event(xhci,XHCI_TRB_COMMAND_COMPLETION,0,0,command_dma,
		NULL,0,0,&event,NULL,USB_DEFAULT_TIMEOUT_MS);
	if(r!=0){
		stage = "command-wait";
		xhci_mark_stopped(xhci);
		goto done;
	}
	event_valid = true;
	stage = "completion-pointer";
	event_dma=(dma_addr_t)event.parameter_lo|((dma_addr_t)event.parameter_hi<<32);
	if((event_dma&~0xfULL)!=(command_dma&~0xfULL)){
		xhci_mark_stopped(xhci);
		r=EPROTO;
		goto done;
	}
	stage = "completion-slot";
	slot=XHCI_TRB_SLOT(control);
	if(slot&&XHCI_TRB_SLOT(event.control)!=slot){
		xhci_mark_stopped(xhci);
		r=EPROTO;
		goto done;
	}
	if(completion)*completion=event;
	stage = "completion-code";
	code=XHCI_TRB_CC(event.status);
	if(code==XHCI_COMP_SUCCESS)r=0;
	else{
		r=usb_hcd_result_from_cc(code);
		if(!r)r=EPROTO;
	}
done:
	mutex_unlock(&xhci->command_lock);
	if (r) {
		dev_warn(xhci->dev, "xHCI %s command failed: %s",
			 stage, strerror(r));
		xhci_trace_command_failure(xhci, stage, r, parameter, status,
					   control, command_dma, event_valid ? &event : NULL);
	}
	return r;
}

int xhci_wait_transfer(
	xhci_controller*xhci,uint8_t slot,uint8_t dci,
	dma_addr_t expected,const xhci_ring*ring,dma_addr_t first,dma_addr_t last,
	xhci_trb*event,usb_urb*urb,unsigned timeout_ms
){
	xhci_trb current;
	int r;
	if(unlikely(!xhci||!event||!slot||!dci))RET(EINVAL);
	r=wait_event(xhci,XHCI_TRB_TRANSFER_EVENT,slot,dci,expected,ring,first,last,
		&current,urb,timeout_ms?:USB_DEFAULT_TIMEOUT_MS);
	if(r!=0)return r;
	*event=current;
	return usb_hcd_result_from_cc(XHCI_TRB_CC(current.status));
}
