// SPDX-License-Identifier: LGPL-3.0-or-later
#define TAG "dma-strand"
#include "dma-private.h"
#include<kernel/task/sync.h>
#include<kernel/task/workqueue.h>
#include<kernel/time/timer.h>

/*
 * What a failed unmap left in a device's reach is stranded. A domain with
 * anything stranded takes no new mapping; it does again once every retry has
 * succeeded, or the device whose page has no record is detached.
 *
 * The strand functions are called under their callers' spinlocks, so they log
 * nothing: they fill a note for dma_strand_report() once those are dropped.
 */

/* Retries of the worker, the first after STRAND_FIRST_MS and each twice as late. */
#define STRAND_TRIES 8U
#define STRAND_FIRST_MS 10U
/* Once it has stopped, a refused map asks for a round, a domain no more often. */
#define STRAND_KICK_MS 1000U
/* When to say how much one device has stranded. Not a limit: what was mapped
 * before the fault can still strand, and has to stay while it is reachable. */
#define STRAND_REPORT_COUNT 64U
#define STRAND_REPORT_BYTES ((size_t)16U<<20)

/* Innermost: nothing else is taken under it but what timers take. */
static spinlock strand_lock=spinlock_initiator;
static dma_strand*strands;
/* Written under strand_lock; the count is also read without it. */
static unsigned int strand_count;
static size_t strand_bytes;
static unsigned long strand_retries;
/* One round of retries at a time. */
static mutex strand_retry_lock=mutex_initiator("dma-strand-retry");

static void strand_work_fn(work_struct*work);
static DECLARE_DELAYED_WORK(strand_work,strand_work_fn);
#ifdef CONFIG_SELFTEST
static bool strand_held;
#else
#define strand_held false
#endif

static bool strand_same(const dma_strand*s,device*dev,const iommu_domain*domain){
	return s->domain==domain&&(domain||s->dev==dev);
}

/* With a record to retry it by, and no owner left to do that. */
static bool strand_retryable(const dma_strand*s){
	return s->kind==DMA_STRAND_STREAM||s->kind==DMA_STRAND_COHERENT;
}

void dma_strand_add(dma_strand*s,device*dev,const iommu_domain*domain,
	dma_strand_kind kind,size_t bytes,dma_strand_note*note){
	uint64_t now=timer_read_milliseconds();
	unsigned int count=1;
	size_t total=bytes;
	bool first=true;
	uintn_t flags=spinlock_lock_irqsave(&strand_lock);
	if(s->listed){
		/* Its owner has given it up since. */
		if(s->kind==DMA_STRAND_HELD&&kind==DMA_STRAND_COHERENT){
			s->kind=kind;
			if(!strand_held)queue_delayed_work(system_wq,&strand_work,STRAND_FIRST_MS);
		}
		spinlock_unlock_irqrestore(&strand_lock,flags);
		return;
	}
	for(dma_strand*o=strands;o;o=o->next){
		if(strand_same(o,dev,domain))first=false;
		if(o->dev==dev)count++,total+=o->bytes;
	}
	*s=(dma_strand){.next=strands,.dev=dev,.domain=domain,.kind=kind,
		.bytes=bytes,.since=now,.listed=true};
	strands=s;
	__atomic_store_n(&strand_count,strand_count+1U,__ATOMIC_RELEASE);
	strand_bytes+=bytes;
	if(strand_retryable(s)&&!strand_held)
		queue_delayed_work(system_wq,&strand_work,STRAND_FIRST_MS);
	spinlock_unlock_irqrestore(&strand_lock,flags);
	*note=(dma_strand_note){.dev=dev,.count=count,.bytes=total,.faulted=first,
		.large=count==STRAND_REPORT_COUNT+1U||
			(total>STRAND_REPORT_BYTES&&total-bytes<=STRAND_REPORT_BYTES)};
}

void dma_strand_remove(dma_strand*s,dma_strand_note*note){
	bool faulty=false,retryable=false;
	dma_strand**at;
	uintn_t flags;
	if(!__atomic_load_n(&s->listed,__ATOMIC_ACQUIRE))return;
	flags=spinlock_lock_irqsave(&strand_lock);
	for(at=&strands;*at&&*at!=s;at=&(*at)->next);
	if(!*at){
		spinlock_unlock_irqrestore(&strand_lock,flags);
		return;
	}
	*at=s->next;
	s->listed=false;
	__atomic_store_n(&strand_count,strand_count-1U,__ATOMIC_RELEASE);
	strand_bytes-=s->bytes;
	for(dma_strand*o=strands;o;o=o->next){
		if(strand_same(o,s->dev,s->domain))faulty=true;
		if(strand_retryable(o))retryable=true;
	}
	if(!retryable)cancel_delayed_work(&strand_work);
	*note=(dma_strand_note){.dev=s->dev,.count=strand_count,.bytes=strand_bytes,
		.retries=strand_retries,.since=s->since,.cleared=!faulty};
	spinlock_unlock_irqrestore(&strand_lock,flags);
}

void dma_strand_report(const dma_strand_note*note){
	const char*name=note->dev?note->dev->id:"unknown";
	if(note->faulted)log_warn(
		"DMA of %s could not be unmapped: its IOMMU domain takes no new mapping",name);
	if(note->large)log_warn("%u mappings, %zu bytes, of %s are stranded",
		note->count,note->bytes,name);
	if(note->cleared)log_info("DMA of %s unmapped after %llu ms: its domain takes mappings again;"
		" %u (%zu bytes) stranded elsewhere, %lu retries so far",name,
		(unsigned long long)(timer_read_milliseconds()-note->since),
		note->count,note->bytes,note->retries);
}

bool dma_strand_faulty(device*dev,const iommu_domain*domain){
	bool faulty=false;
	uintn_t flags;
	if(likely(!__atomic_load_n(&strand_count,__ATOMIC_ACQUIRE)))return false;
	flags=spinlock_lock_irqsave(&strand_lock);
	for(dma_strand*s=strands;s&&!faulty;s=s->next)faulty=strand_same(s,dev,domain);
	spinlock_unlock_irqrestore(&strand_lock,flags);
	return faulty;
}

/* The claimed one goes to the end, so a domain's next round starts elsewhere. */
dma_strand*dma_strand_take(dma_strand_kind kind,bool(*claim)(dma_strand*)){
	dma_strand**at,*s;
	uintn_t flags=spinlock_lock_irqsave(&strand_lock);
	for(at=&strands;(s=*at)&&!(s->due&&s->kind==kind&&claim(s));at=&s->next);
	if(s){
		s->due=false;
		strand_retries++;
		*at=s->next;
		while(*at)at=&(*at)->next;
		*at=s;
		s->next=NULL;
	}
	spinlock_unlock_irqrestore(&strand_lock,flags);
	return s;
}

/* A failure ends the round for its domain: each further one may wait as long. */
void dma_strand_failed(device*dev,const iommu_domain*domain){
	uintn_t flags=spinlock_lock_irqsave(&strand_lock);
	for(dma_strand*s=strands;s;s=s->next)
		if(strand_same(s,dev,domain))s->due=false;
	spinlock_unlock_irqrestore(&strand_lock,flags);
}

/* Under strand_retry_lock. */
static void strand_retry_due(void){
	dma_stream_retry_stranded();
	dma_coherent_retry_stranded();
}

/* Under strand_retry_lock: one of the worker's tries, and what a map asked for. */
static void strand_round(void){
	uintn_t flags=spinlock_lock_irqsave(&strand_lock);
	for(dma_strand*s=strands;s;s=s->next)
		if(strand_retryable(s)&&s->tries<STRAND_TRIES)s->tries++,s->due=true;
	spinlock_unlock_irqrestore(&strand_lock,flags);
	strand_retry_due();
}

static void strand_work_fn(work_struct*work){
	unsigned int tries=STRAND_TRIES;
	uintn_t flags;
	(void)work;
	mutex_lock_uninterruptible(&strand_retry_lock);
	if(!strand_held)strand_round();
	flags=spinlock_lock_irqsave(&strand_lock);
	for(dma_strand*s=strands;s;s=s->next)
		if(strand_retryable(s)&&s->tries<tries)tries=s->tries;
	if(tries<STRAND_TRIES&&!strand_held)
		queue_delayed_work(system_wq,&strand_work,(uint64_t)STRAND_FIRST_MS<<tries);
	spinlock_unlock_irqrestore(&strand_lock,flags);
	mutex_unlock(&strand_retry_lock);
}

/* For a refused map, which waits for none of it. */
static void strand_kick(device*dev,const iommu_domain*domain){
	uint64_t now=timer_read_milliseconds();
	bool wanted=true,due=false;
	uintn_t flags=spinlock_lock_irqsave(&strand_lock);
	for(dma_strand*s=strands;s;s=s->next){
		/* The worker still has a round to make. */
		if(strand_retryable(s)&&s->tries<STRAND_TRIES)wanted=false;
		if(strand_same(s,dev,domain)&&s->kicked&&now-s->kicked<STRAND_KICK_MS)wanted=false;
	}
	if(wanted)for(dma_strand*s=strands;s;s=s->next)
		if(strand_same(s,dev,domain)&&strand_retryable(s))
			s->kicked=now,s->due=due=true;
	if(due&&!strand_held)queue_delayed_work(system_wq,&strand_work,0);
	spinlock_unlock_irqrestore(&strand_lock,flags);
}

bool dma_strand_refuses(device*dev){
	const iommu_domain*domain;
	if(likely(!__atomic_load_n(&strand_count,__ATOMIC_ACQUIRE)))return false;
	domain=iommu_device_domain(dev);
	if(!dma_strand_faulty(dev,domain))return false;
	strand_kick(dev,domain);
	return true;
}

/* Only its own can be under a retry that a caller for dev would run into. */
bool dma_strand_pending(device*dev){
	bool pending=false;
	uintn_t flags;
	if(likely(!__atomic_load_n(&strand_count,__ATOMIC_ACQUIRE)))return false;
	flags=spinlock_lock_irqsave(&strand_lock);
	for(dma_strand*s=strands;s&&!pending;s=s->next)
		pending=s->dev==dev&&strand_retryable(s);
	spinlock_unlock_irqrestore(&strand_lock,flags);
	return pending;
}

int dma_strand_try_hold(void){
	return mutex_trylock(&strand_retry_lock)?EBUSY:0;
}

void dma_strand_release(void){
	mutex_unlock(&strand_retry_lock);
}

void dma_strand_retry_held(device*dev){
	uintn_t flags=spinlock_lock_irqsave(&strand_lock);
	for(dma_strand*s=strands;s;s=s->next)
		if(s->dev==dev&&strand_retryable(s))s->due=true;
	spinlock_unlock_irqrestore(&strand_lock,flags);
	strand_retry_due();
}

void dma_strand_retry_device(device*dev){
	if(likely(!dma_strand_pending(dev)))return;
	mutex_lock_uninterruptible(&strand_retry_lock);
	dma_strand_retry_held(dev);
	mutex_unlock(&strand_retry_lock);
}

/*
 * A detached device reaches nothing: its pages without a record fault no one,
 * and go back. One caller at a time for a device.
 */
void dma_strand_forget(device*dev){
	for(;;){
		dma_strand_note note={0};
		dma_strand*s;
		uintn_t flags=spinlock_lock_irqsave(&strand_lock);
		for(s=strands;s&&(s->dev!=dev||s->kind!=DMA_STRAND_BOUNCE);s=s->next);
		spinlock_unlock_irqrestore(&strand_lock,flags);
		if(!s)return;
		dma_strand_remove(s,&note);
		dma_strand_report(&note);
		dma_bounce_forget(s);
	}
}

#ifdef CONFIG_SELFTEST
void dma_strand_test_hold(bool held){
	uintn_t flags;
	mutex_lock_uninterruptible(&strand_retry_lock);
	flags=spinlock_lock_irqsave(&strand_lock);
	strand_held=held;
	if(held)cancel_delayed_work(&strand_work);
	else if(strands)queue_delayed_work(system_wq,&strand_work,STRAND_FIRST_MS);
	spinlock_unlock_irqrestore(&strand_lock,flags);
	mutex_unlock(&strand_retry_lock);
}

void dma_strand_test_round(void){
	mutex_lock_uninterruptible(&strand_retry_lock);
	strand_round();
	mutex_unlock(&strand_retry_lock);
}

unsigned int dma_strand_test_stats(size_t*bytes){
	uintn_t flags=spinlock_lock_irqsave(&strand_lock);
	unsigned int count=strand_count;
	*bytes=strand_bytes;
	spinlock_unlock_irqrestore(&strand_lock,flags);
	return count;
}
#endif
