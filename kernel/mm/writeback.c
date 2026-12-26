/* SPDX-License-Identifier: LGPL-3.0-or-later */
#define TAG "writeback"
#include<defines.h>
#include<errno.h>
#include<kernel/core/initdata.h>
#include<kernel/core/kernel.h>
#include<kernel/core/log.h>
#include<kernel/ipc/ipcbus.h>
#include<kernel/mm/writeback.h>
#include<kernel/task/task-api.h>
#include<kernel/task/wait-event.h>
#include<kernel/time/timer.h>
#include<stdio.h>
#include<stdlib.h>
#include<string.h>

static mutex settings_lock=mutex_initiator("mm-writeback-settings");
static mutex queue_lock=mutex_initiator("mm-writeback-queue");
static mutex global_lock=mutex_initiator("mm-writeback-global");
static mutex domains_lock=mutex_initiator("mm-writeback-domains");
static mutex devices_lock=mutex_initiator("mm-writeback-devices");
static workqueue*writeback_queue;
static list*domains,*devices;
/* Dirty pages of the shared domain and the devices' together, and how many domains that is. */
static unsigned shared_pages,shared_domains;
/* Which reboot attempt is under way: a domain cut in an earlier one is written back again. */
static unsigned cut_attempt=1;
/* Domains of file systems without a disk, under devices_lock. */
static unsigned diskless_domains;
#define WRITEBACK_MAX_DISKLESS 8U
static writeback_domain global_domain;
static bool global_ready;
static unsigned expire_msecs=WRITEBACK_DEFAULT_EXPIRE_MSECS;
static unsigned interval_msecs=WRITEBACK_DEFAULT_INTERVAL_MSECS;
static unsigned limit_pages=WRITEBACK_DEFAULT_LIMIT_PAGES;
static ipcbus_kproperty*expire_property,*interval_property,*limit_property;
static void writeback_rearm(writeback_domain*wb);
#define WRITEBACK_WARN_MSECS 5000U

static void writeback_rearm_all(void){
	mutex_lock_uninterruptible(&domains_lock);
	for(list*node=list_first(domains);node;node=list_next(node)){
		writeback_domain*wb=container_of(node,writeback_domain,registry);
		writeback_rearm(wb);
	}
	mutex_unlock(&domains_lock);
}

unsigned dirty_expire_msecs(void){
	return __atomic_load_n(&expire_msecs,__ATOMIC_RELAXED);
}

unsigned dirty_writeback_msecs(void){
	return __atomic_load_n(&interval_msecs,__ATOMIC_RELAXED);
}

unsigned dirty_limit_pages(void){
	return __atomic_load_n(&limit_pages,__ATOMIC_RELAXED);
}

static int setting_read(ipcbus_writer*writer,const ipcbus_kread*read,void*private){
	(void)read;
	ipcbus_write_int(writer,__atomic_load_n((unsigned*)private,__ATOMIC_ACQUIRE));
	return writer->error;
}

static int setting_write(ipcbus_kproperty*property,ipcbus_view value,const ipcbus_sender*sender,void*private){
	int64_t number;
	(void)property;(void)sender;
	if(!ipcbus_view_int(value,&number)||number<0||number>600000)return -EINVAL;
	__atomic_store_n((unsigned*)private,(unsigned)number,__ATOMIC_RELEASE);
	writeback_rearm_all();
	return 0;
}

static int limit_write(ipcbus_kproperty*property,ipcbus_view value,const ipcbus_sender*sender,void*private){
	int64_t number;
	(void)property;(void)sender;(void)private;
	if(!ipcbus_view_int(value,&number)||number<1||number>UINT32_MAX)return -EINVAL;
	__atomic_store_n(&limit_pages,(unsigned)number,__ATOMIC_RELEASE);
	return 0;
}

static int writeback_settings_init(void){
	int r=0;
	mutex_lock_uninterruptible(&settings_lock);
	if(!expire_property)r=ipcbus_kproperty_create_lazy("/kernel/mm","DirtyExpireMillis",
		IPCBUS_PROP_REVIEW,0644,setting_write,setting_read,&expire_msecs,&expire_property);
	if(!r&&!interval_property)r=ipcbus_kproperty_create_lazy("/kernel/mm","DirtyWritebackMillis",
		IPCBUS_PROP_REVIEW,0644,setting_write,setting_read,&interval_msecs,&interval_property);
	if(!r&&!limit_property)r=ipcbus_kproperty_create_lazy("/kernel/mm","DirtyLimitPages",
		IPCBUS_PROP_REVIEW,0644,limit_write,setting_read,&limit_pages,&limit_property);
	mutex_unlock(&settings_lock);
	return r;
}
REGISTER_IPCBUS_NAMESPACE(mm_writeback,"/kernel/mm",writeback_settings_init);

static uint64_t writeback_delay(uint64_t now,writeback_entry*entry){
	uint64_t expire=dirty_expire_msecs(),interval=dirty_writeback_msecs();
	uint64_t due=entry->retry_at?:entry->dirtied_at+expire;
	if(now>=due)return 0;
	return MIN(due-now,interval);
}

typedef bool(*writeback_match_fn)(writeback_entry*entry,void*private);

static bool writeback_match_all(writeback_entry*entry,void*private){
	(void)entry;(void)private;
	return true;
}

static bool writeback_match_scope(writeback_entry*entry,void*private){
	return entry->scope==private;
}

static int writeback_mark_dirty_scope(writeback_domain*wb,
	writeback_entry*entry,unsigned pages,writeback_fn write,void*private,
	void*scope);
static int writeback_sync_match(writeback_domain*wb,writeback_match_fn match,
	void*private);

static uint64_t next_delay_locked(writeback_domain*wb,uint64_t now);

static uint64_t scope_generation_locked(writeback_domain*wb,
	writeback_match_fn match,void*private){
	uint64_t generation=0;
	for(list*node=wb->dirty.head;node;node=node->next){
		writeback_entry*entry=container_of(node,writeback_entry,node);
		if(entry->queued&&match(entry,private))
			generation=MAX(generation,entry->generation);
	}
	return generation;
}

static bool has_pending_locked(writeback_domain*wb,writeback_match_fn match,
	void*private){
	for(list*node=wb->dirty.head;node;node=node->next){
		writeback_entry*entry=container_of(node,writeback_entry,node);
		if(entry->queued&&!entry->writing&&!entry->terminal&&match(entry,private))return true;
	}
	return false;
}

static void writeback_rearm_locked(writeback_domain*wb,uint64_t generation){
	uint64_t delay;
	bool pending;
	/*
	 * A work callback can finish while a new mark is being admitted.  Keep
	 * the generation check and the arm under the domain lock so its stale
	 * retry delay cannot overwrite the mark's earlier expiry.
	 */
	if(generation!=wb->generation&&wb->armed_generation==wb->generation)
		return;
	generation=wb->generation;
	if(!dirty_writeback_msecs()){
		cancel_delayed_work(&wb->work);
		wb->armed_generation=generation;
		return;
	}
	delay=next_delay_locked(wb,timer_read_milliseconds());
	pending=has_pending_locked(wb,writeback_match_all,NULL);
	if(pending&&delay!=UINT64_MAX)mod_delayed_work(wb->queue,&wb->work,delay);
	wb->armed_generation=generation;
}

static void writeback_rearm(writeback_domain*wb){
	mutex_lock_uninterruptible(&wb->lock);
	writeback_rearm_locked(wb,wb->generation);
	mutex_unlock(&wb->lock);
}

static bool entry_due(writeback_entry*entry,uint64_t now,bool force){
	return entry->queued&&!entry->writing&&!entry->terminal&&
		(force||!writeback_delay(now,entry));
}

static writeback_entry*pick_entry_locked(writeback_domain*wb,uint64_t now,bool force,
	writeback_match_fn match,void*private){
	for(list*node=wb->dirty.head;node;node=node->next){
		writeback_entry*entry=container_of(node,writeback_entry,node);
		if(entry_due(entry,now,force)&&match(entry,private))return entry;
	}
	return NULL;
}

static uint64_t next_delay_locked(writeback_domain*wb,uint64_t now){
	if(!dirty_writeback_msecs())return UINT64_MAX;
	uint64_t delay=UINT64_MAX;
	for(list*node=wb->dirty.head;node;node=node->next){
		writeback_entry*entry=container_of(node,writeback_entry,node);
		if(entry->queued&&!entry->writing&&!entry->terminal)
			delay=MIN(delay,writeback_delay(now,entry));
	}
	return delay==UINT64_MAX?0:delay;
}

/* Give back pages, the domain lock held. */
static void writeback_uncharge(writeback_domain*wb,unsigned pages){
	wb->dirty_pages-=pages;
	if(wb->shared)__atomic_sub_fetch(&shared_pages,pages,__ATOMIC_RELAXED);
}

/*
 * Charge wb with pages if it may dirty them, its lock held. No domain exceeds the limit. Together they keep to it
 * too, but each shared one has a reserve which the others cannot use up, of an eighth of the limit or its share of
 * it, whichever is less, so that all of them never exceed twice the limit.
 */
static bool writeback_charge(writeback_domain*wb,unsigned pages){
	const unsigned limit=dirty_limit_pages();
	if(pages>limit||wb->dirty_pages>limit-pages)return false;
	if(wb->shared){
		const unsigned count=MAX(__atomic_load_n(&shared_domains,__ATOMIC_RELAXED),1U);
		const bool reserved=wb->dirty_pages+pages<=MIN(limit/8,limit/count);
		/* Other domains charge the total under their own locks: check and add in one. */
		unsigned total=__atomic_load_n(&shared_pages,__ATOMIC_RELAXED);
		do{
			if(!reserved&&total>limit-pages)return false;
		}while(!__atomic_compare_exchange_n(&shared_pages,&total,total+pages,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED));
	}
	wb->dirty_pages+=pages;
	return true;
}

static writeback_release_fn finish_entry_locked(writeback_domain*wb,
	writeback_entry*entry,int error,uint64_t now,void**release_private,
	bool*terminal){
	*release_private=NULL;
	*terminal=false;
	entry->writing=false;
	if(error){
		entry->writing_pages=0;
		entry->last_error=error;
		entry->attempts++;
		wb->last_error=error;
		wb->error_seq++;
		if(entry->attempts>=WRITEBACK_MAX_RETRIES){
			/* Drop terminal data so a failed entry cannot pin its owner forever. */
			/* Told first, so that no sync finds the entry gone and nothing recorded. */
			if(entry->lost)entry->lost(entry->private,error);
			list_queue_remove(&wb->dirty,&entry->node);
			entry->queued=false;
			writeback_uncharge(wb,entry->pages);
			entry->retry_at=0;
			entry->attempts=0;
			entry->terminal=false;
			*terminal=true;
			writeback_release_fn release=entry->release;
			*release_private=entry->private;
			entry->pages=0;
			entry->writing_pages=0;
			return release;
		}
		uint64_t delay=dirty_expire_msecs();
		for(unsigned attempt=1;attempt<entry->attempts;attempt++){
			if(delay>=WRITEBACK_MAX_BACKOFF_MSECS/2){
				delay=WRITEBACK_MAX_BACKOFF_MSECS;
				break;
			}
			delay=MIN(delay*2,(uint64_t)WRITEBACK_MAX_BACKOFF_MSECS);
		}
		entry->retry_at=now+delay;
		return NULL;
	}
	if(entry->redirtied){
		unsigned written=MIN(entry->writing_pages,entry->pages);
		writeback_uncharge(wb,written);
		entry->pages-=written;
		entry->writing_pages=0;
		entry->redirtied=false;
		entry->attempts=0;
		entry->last_error=0;
		entry->terminal=false;
		entry->retry_at=0;
		return NULL;
	}
	entry->writing_pages=0;
	list_queue_remove(&wb->dirty,&entry->node);
	entry->queued=false;
	writeback_uncharge(wb,entry->pages);
	entry->retry_at=0;
	entry->attempts=0;
	entry->last_error=0;
	entry->terminal=false;
	writeback_release_fn release=entry->release;
	*release_private=entry->private;
	entry->pages=0;
	entry->writing_pages=0;
	return release;
}

/* One warning of each kind per interval; a race only lets one more through. */
static bool writeback_may_warn(uint64_t*next,uint64_t now){
	if(now<__atomic_load_n(next,__ATOMIC_RELAXED))return false;
	__atomic_store_n(next,now+WRITEBACK_WARN_MSECS,__ATOMIC_RELAXED);
	return true;
}

static int writeback_one(writeback_domain*wb,writeback_entry*entry,bool*terminal){
	static uint64_t failed_warn_at,dropped_warn_at;
	int error=entry->write?entry->write(entry->private):EINVAL;
	uint64_t now=timer_read_milliseconds();
	void*release_private=NULL;
	writeback_release_fn release;
	*terminal=false;
	if(error&&writeback_may_warn(&failed_warn_at,now))
		log_warn("writeback callback failed: %s",strerror(error));
	mutex_lock_uninterruptible(&wb->lock);
	release=entry->queued?finish_entry_locked(wb,entry,error,now,&release_private,
		terminal):NULL;
	mutex_unlock(&wb->lock);
	/* The callback has recorded the error for those who sync; say that nothing retries it. */
	if(*terminal&&writeback_may_warn(&dropped_warn_at,now))
		log_warn("writeback given up after %u attempts: %s",WRITEBACK_MAX_RETRIES,strerror(error));
	if(release)release(release_private);
	/* After the release, so that a sync which waited returns with the owner let go. */
	mutex_lock_uninterruptible(&wb->lock);
	__atomic_add_fetch(&wb->finished,1,__ATOMIC_RELEASE);
	/* A sync counts itself under the lock while this write is still marked, so none is missed. */
	const bool wake=wb->waiters;
	mutex_unlock(&wb->lock);
	if(wake)(void)wait_queue_wake_all(&wb->written);
	return error;
}

static void writeback_work(work_struct*work){
	writeback_domain*wb=container_of(to_delayed_work(work),writeback_domain,work);
	uint64_t generation;
	mutex_lock_uninterruptible(&wb->lock);
	generation=wb->generation;
	mutex_unlock(&wb->lock);
	for(;;){
		if(writeback_is_cut(wb))return;
		uint64_t now=timer_read_milliseconds();
		mutex_lock_uninterruptible(&wb->lock);
		/* A pass under way when periodic writeback is disabled takes nothing more on. */
		writeback_entry*entry=dirty_writeback_msecs()?pick_entry_locked(wb,now,false,
			writeback_match_all,NULL):NULL;
		if(entry){
			entry->writing=true;
			entry->writing_pages=entry->pages;
		}
		mutex_unlock(&wb->lock);
		if(!entry)break;
		/* A failed entry is backed off independently; do not strand peers. */
		bool terminal=false;
		(void)writeback_one(wb,entry,&terminal);
	}
	mutex_lock_uninterruptible(&wb->lock);
	writeback_rearm_locked(wb,generation);
	mutex_unlock(&wb->lock);
}

static int ensure_queue(void){
	int r=0;
	mutex_lock_uninterruptible(&queue_lock);
	if(!writeback_queue)writeback_queue=alloc_ordered_workqueue("writeback",0);
	if(!writeback_queue)r=ENOMEM;
	mutex_unlock(&queue_lock);
	return r;
}

int writeback_init(writeback_domain*wb){
	if(!wb)return EINVAL;
	if(!dirty_limit_pages())return EINVAL;
	if(ensure_queue())return ENOMEM;
	*wb=(writeback_domain){.lock=mutex_initiator("writeback-domain"),
		.dirty=list_queue_initiator,.queue=writeback_queue,
		.written=wait_queue_initiator("writeback-written")};
	INIT_DELAYED_WORK(&wb->work,writeback_work);
	mutex_lock_uninterruptible(&domains_lock);
	list_obj_add(&domains,&wb->registry);
	wb->registered=true;
	mutex_unlock(&domains_lock);
	return 0;
}

static void writeback_share(writeback_domain*wb){
	wb->shared=true;
	__atomic_add_fetch(&shared_domains,1,__ATOMIC_RELAXED);
}

static int writeback_global_ensure(void){
	int r=0;
	if(__atomic_load_n(&global_ready,__ATOMIC_ACQUIRE))return 0;
	mutex_lock_uninterruptible(&global_lock);
	if(!global_ready){
		r=writeback_init(&global_domain);
		if(!r){
			writeback_share(&global_domain);
			__atomic_store_n(&global_ready,true,__ATOMIC_RELEASE);
		}
	}
	mutex_unlock(&global_lock);
	return r;
}

/* The last holder may be one of its own releases, so another worker ends it. */
static void writeback_bdi_destroy(work_struct*work){
	writeback_domain*wb=container_of(work,writeback_domain,destroy);
	if(WARN_ON(writeback_destroy(wb)))return;
	destroy_workqueue(wb->queue);
	/* Its share is free once the worker is gone, not when the last holder let go. */
	if(wb->key>>63){
		mutex_lock_uninterruptible(&devices_lock);
		diskless_domains--;
		mutex_unlock(&devices_lock);
	}
	free(wb);
}

static writeback_domain*writeback_bdi_create(uint64_t key,dev_t dev,const char*name){
	char queue[24];
	writeback_domain*wb=zalloc(sizeof(*wb));
	if(!wb)return NULL;
	snprintf(queue,sizeof(queue),"wb-%s",name?:"");
	workqueue*own=alloc_ordered_workqueue(queue,0);
	if(!own||writeback_init(wb)){
		if(own)destroy_workqueue(own);
		free(wb);
		return NULL;
	}
	wb->queue=own;
	wb->key=key;
	wb->dev=dev;
	wb->refs=1;
	INIT_WORK(&wb->destroy,writeback_bdi_destroy);
	writeback_share(wb);
	list_obj_add(&devices,&wb->device);
	return wb;
}

writeback_domain*writeback_bdi_get(uint64_t key,dev_t dev,const char*name){
	task*current=task_current();
	writeback_domain*found=NULL;
	if(!current)return NULL;
	mutex_lock_uninterruptible(&devices_lock);
	for(list*node=list_first(devices);node&&!found;node=list_next(node)){
		writeback_domain*wb=container_of(node,writeback_domain,device);
		if(wb->key==key)found=wb,wb->refs++;
	}
	/*
	 * A task which is reclaiming allocates nothing here. Any other one must not
	 * come to reclaim either, as reclaim may wait for this very device's writes.
	 */
	if(!found&&!current->memalloc){
		current->memalloc=true;
		/*
		 * Devices are few, mounts without one need not be: past their share of workers they use the
		 * shared domain, and keep to it so that no later write looks again.
		 */
		if(!writeback_global_ensure())found=key>>63&&diskless_domains>=WRITEBACK_MAX_DISKLESS?
			&global_domain:writeback_bdi_create(key,dev,name);
		if(found&&found!=&global_domain&&key>>63)diskless_domains++;
		current->memalloc=false;
	}
	mutex_unlock(&devices_lock);
	return found;
}

void writeback_bdi_put(writeback_domain*wb){
	/* The shared domain is not counted: it stays. */
	if(!wb||wb==&global_domain)return;
	mutex_lock_uninterruptible(&devices_lock);
	const bool last=!--wb->refs;
	if(last)list_obj_strip(&devices,&wb->device);
	mutex_unlock(&devices_lock);
	if(last)(void)schedule_work(&wb->destroy);
}

void writeback_bdi_hold(writeback_domain*wb){
	if(wb==&global_domain)return;
	mutex_lock_uninterruptible(&devices_lock);
	wb->refs++;
	mutex_unlock(&devices_lock);
}

writeback_domain*writeback_shared_domain(void){
	return writeback_global_ensure()?NULL:&global_domain;
}

bool writeback_is_cut(const writeback_domain*wb){
	return __atomic_load_n(&wb->cut,__ATOMIC_ACQUIRE)==__atomic_load_n(&cut_attempt,__ATOMIC_ACQUIRE);
}

void writeback_cut(writeback_domain*wb){
	__atomic_store_n(&wb->cut,__atomic_load_n(&cut_attempt,__ATOMIC_ACQUIRE),__ATOMIC_RELEASE);
	(void)wait_queue_wake_all(&wb->written);
}

void writeback_cut_end(void){
	__atomic_add_fetch(&cut_attempt,1,__ATOMIC_ACQ_REL);
	writeback_rearm_all();
}

writeback_domain*writeback_bdi_next(writeback_domain*previous){
	mutex_lock_uninterruptible(&devices_lock);
	list*node=previous?list_next(&previous->device):list_first(devices);
	writeback_domain*wb=node?container_of(node,writeback_domain,device):NULL;
	if(wb)wb->refs++;
	mutex_unlock(&devices_lock);
	writeback_bdi_put(previous);
	return wb;
}

/* Every shared domain in turn. One with nothing of the scope queued is passed without waiting. */
static int writeback_shared_sync(writeback_match_fn match,void*private){
	if(writeback_global_ensure())return ENOMEM;
	int first=writeback_sync_match(&global_domain,match,private);
	for(writeback_domain*wb=NULL;(wb=writeback_bdi_next(wb));){
		const int r=writeback_sync_match(wb,match,private);
		if(r&&!first)first=r;
	}
	return first;
}

int writeback_domain_mark_dirty_scope(writeback_domain*wb,writeback_entry*entry,unsigned pages,
	writeback_fn write,void*private,void*scope){
	if(!wb){
		const int r=writeback_global_ensure();
		if(r)return r;
		wb=&global_domain;
	}
	return writeback_mark_dirty_scope(wb,entry,pages,write,private,scope);
}

int writeback_global_mark_dirty_scope(writeback_entry*entry,unsigned pages,
	writeback_fn write,void*private,void*scope){
	return writeback_domain_mark_dirty_scope(NULL,entry,pages,write,private,scope);
}

int writeback_global_mark_dirty(writeback_entry*entry,unsigned pages,
	writeback_fn write,void*private){
	return writeback_global_mark_dirty_scope(entry,pages,write,private,NULL);
}

unsigned writeback_global_dirty_pages(void){
	return __atomic_load_n(&shared_pages,__ATOMIC_RELAXED);
}

int writeback_global_sync(void){
	return writeback_shared_sync(writeback_match_all,NULL);
}

int writeback_global_sync_scope(void*scope){
	return writeback_shared_sync(writeback_match_scope,scope);
}

int writeback_global_clean(writeback_entry*entry){
	if(!entry||writeback_global_ensure())return ENOMEM;
	return writeback_clean(entry->domain?:&global_domain,entry);
}

int writeback_global_retry(writeback_entry*entry){
	if(!entry||writeback_global_ensure())return ENOMEM;
	return writeback_retry(entry->domain?:&global_domain,entry);
}

int writeback_destroy(writeback_domain*wb){
	if(!wb||!wb->queue)return EINVAL;
	mutex_lock_uninterruptible(&domains_lock);
	mutex_lock_uninterruptible(&wb->lock);
	bool busy=!list_queue_empty(&wb->dirty)||wb->syncers;
	mutex_unlock(&wb->lock);
	if(busy){
		mutex_unlock(&domains_lock);
		return EBUSY;
	}
	cancel_delayed_work_sync(&wb->work);
	if(wb->shared){
		__atomic_sub_fetch(&shared_domains,1,__ATOMIC_RELAXED);
		wb->shared=false;
	}
	if(wb->registered){
		list_obj_strip(&domains,&wb->registry);
		wb->registered=false;
	}
	mutex_unlock(&domains_lock);
	return 0;
}

/*
 * A queued entry stays in its domain until it leaves the queue: lock that one, else wb. The caller serializes
 * the marks of an entry, so only its leaving a queue can happen meanwhile.
 */
static writeback_domain*writeback_lock_entry(writeback_domain*wb,writeback_entry*entry){
	for(;;){
		writeback_domain*at=__atomic_load_n(&entry->queued,__ATOMIC_ACQUIRE)?entry->domain:wb;
		mutex_lock_uninterruptible(&at->lock);
		if(entry->queued?entry->domain==at:at==wb)return at;
		mutex_unlock(&at->lock);
	}
}

static int writeback_mark_dirty_scope(writeback_domain*wb,writeback_entry*entry,unsigned pages,
	writeback_fn write,void*private,void*scope){
	bool rearm=false;
	if(!wb||!entry||!pages||!write)return EINVAL;
	wb=writeback_lock_entry(wb,entry);
	if(entry->queued){
		bool writing=entry->writing;
		if(writing){
			if(!writeback_charge(wb,pages)){
				mutex_unlock(&wb->lock);
				return EAGAIN;
			}
			entry->pages+=pages;
			entry->write=write;
			entry->private=private;
			entry->scope=scope;
			entry->redirtied=true;
		}else{
			if(!writeback_charge(wb,pages)){
				mutex_unlock(&wb->lock);
				return EAGAIN;
			}
			entry->pages+=pages;
			entry->write=write;
			entry->private=private;
			entry->scope=scope;
			/* A second dirtying must not postpone expiry or hide an I/O error. */
			entry->retry_at=0;
			entry->attempts=0;
			entry->terminal=false;
			rearm=true;
		}
		wb->generation++;
		entry->generation=wb->generation;
		mutex_unlock(&wb->lock);
		if(rearm)writeback_rearm(wb);
		return 0;
	}
	if(!writeback_charge(wb,pages)){
		mutex_unlock(&wb->lock);
		return EAGAIN;
	}
	writeback_release_fn release=entry->release;
	writeback_lost_fn lost=entry->lost;
	*entry=(writeback_entry){.write=write,.private=private,.scope=scope,
		.generation=wb->generation+1,.pages=pages,.domain=wb,
		.dirtied_at=timer_read_milliseconds(),.queued=true,.release=release,.lost=lost};
	list_queue_push(&wb->dirty,&entry->node);
	wb->generation++;
	mutex_unlock(&wb->lock);
	writeback_rearm(wb);
	return 0;
}

int writeback_mark_dirty(writeback_domain*wb,writeback_entry*entry,unsigned pages,
	writeback_fn write,void*private){
	return writeback_mark_dirty_scope(wb,entry,pages,write,private,NULL);
}

int writeback_clean(writeback_domain*wb,writeback_entry*entry){
	writeback_release_fn release;
	void*release_private;
	if(!wb||!entry)return EINVAL;
	mutex_lock_uninterruptible(&wb->lock);
	if(!entry->queued){
		mutex_unlock(&wb->lock);
		return 0;
	}
	if(entry->writing){
		mutex_unlock(&wb->lock);
		return EBUSY;
	}
	list_queue_remove(&wb->dirty,&entry->node);
	entry->queued=false;
	writeback_uncharge(wb,entry->pages);
	entry->retry_at=0;
	entry->attempts=0;
	entry->last_error=0;
	entry->terminal=false;
	release=entry->release;
	release_private=entry->private;
	entry->pages=0;
	mutex_unlock(&wb->lock);
	if(release)release(release_private);
	return 0;
}

static int writeback_sync_match(writeback_domain*wb,writeback_match_fn match,void*private){
	int first=0;
	if(!wb||!wb->queue)return EINVAL;
	/*
	 * Syncs run side by side, no lock held over a write: an entry's writing flag
	 * gives it to one of them, so a write which hangs holds up only the syncs of
	 * its own scope. A scope with nothing queued, dirty or in its write, returns
	 * at once: an entry stays queued until its write is done with.
	 */
	mutex_lock_uninterruptible(&wb->lock);
	bool queued=false;
	for(list*node=wb->dirty.head;node&&!queued;node=node->next){
		writeback_entry*item=container_of(node,writeback_entry,node);
		queued=item->queued&&match(item,private);
	}
	if(!queued){
		mutex_unlock(&wb->lock);
		return 0;
	}
	if(writeback_is_cut(wb)){
		mutex_unlock(&wb->lock);
		return ETIMEDOUT;
	}
	wb->syncers++;
	/* An explicit sync is also the production recovery point for terminal I/O. */
	uint64_t retry_now=timer_read_milliseconds();
	for(list*node=wb->dirty.head;node;node=node->next){
		writeback_entry*item=container_of(node,writeback_entry,node);
		if(!item->queued||!item->terminal||!match(item,private))continue;
		item->terminal=false;
		item->attempts=0;
		item->retry_at=0;
		item->dirtied_at=retry_now;
		wb->generation++;
		item->generation=wb->generation;
	}
	uint64_t scope_generation=scope_generation_locked(wb,match,private);
	mutex_unlock(&wb->lock);
	for(;;){
		bool pending;
		for(;;){
			bool writing=false;
			int terminal=0;
			mutex_lock_uninterruptible(&wb->lock);
			/* A reboot gave up on the device meanwhile: issue nothing more. */
			if(writeback_is_cut(wb)){
				wb->syncers--;
				mutex_unlock(&wb->lock);
				return ETIMEDOUT;
			}
			for(list*node=wb->dirty.head;node;node=node->next){
				writeback_entry*item=container_of(node,writeback_entry,node);
				if(!item->queued)continue;
				if(match(item,private)&&item->writing)writing=true;
				else if(match(item,private)&&item->terminal&&!terminal)
					terminal=item->last_error;
				else if(match(item,private)&&item->last_error&&!first)
					first=item->last_error;
			}
			/* Another's write does not stop this sync from doing the rest meanwhile. */
			writeback_entry*entry=pick_entry_locked(
				wb,timer_read_milliseconds(),true,match,private);
			if(entry){
				entry->writing=true;
				entry->writing_pages=entry->pages;
			}
			const uint64_t finished=wb->finished;
			if(!entry&&writing)wb->waiters++;
			mutex_unlock(&wb->lock);
			if(terminal&&!first)first=terminal;
			if(entry){
				bool terminal_error=false;
				int error=writeback_one(wb,entry,&terminal_error);
				if(error&&!first)first=error;
				if(terminal_error&&!first)first=error;
				continue;
			}
			if(writing){
				(void)wait_event_uninterruptible(&wb->written,
					__atomic_load_n(&wb->finished,__ATOMIC_ACQUIRE)!=finished||writeback_is_cut(wb));
				mutex_lock_uninterruptible(&wb->lock);
				wb->waiters--;
				mutex_unlock(&wb->lock);
				continue;
			}
			break;
		}
		mutex_lock_uninterruptible(&wb->lock);
		pending=false;
		for(list*node=wb->dirty.head;node;node=node->next){
			writeback_entry*item=container_of(node,writeback_entry,node);
			if(item->queued&&!item->terminal&&match(item,private)){
				pending=true;
				break;
			}
		}
		if(pending){
			scope_generation=scope_generation_locked(wb,match,private);
			mutex_unlock(&wb->lock);
			continue;
		}
		bool changed=false;
		for(list*node=wb->dirty.head;node;node=node->next){
			writeback_entry*item=container_of(node,writeback_entry,node);
			if(item->queued&&match(item,private)&&
				item->generation>scope_generation){
				changed=true;
				break;
			}
		}
		if(changed){
			scope_generation=scope_generation_locked(wb,match,private);
			mutex_unlock(&wb->lock);
			continue;
		}
		/* No dirty or in-flight entry was added during this barrier. */
		wb->syncers--;
		mutex_unlock(&wb->lock);
		break;
	}
	return first;
}

int writeback_sync(writeback_domain*wb){
	if(!wb||!wb->queue)return EINVAL;
	return writeback_sync_match(wb,writeback_match_all,NULL);
}

unsigned writeback_dirty_pages(writeback_domain*wb){
	if(!wb)return 0;
	mutex_lock_uninterruptible(&wb->lock);
	unsigned pages=wb->dirty_pages;
	mutex_unlock(&wb->lock);
	return pages;
}

bool writeback_has_dirty(writeback_domain*wb){
	return writeback_dirty_pages(wb)!=0;
}

uint64_t writeback_error_sequence(writeback_domain*wb){
	if(!wb)return 0;
	mutex_lock_uninterruptible(&wb->lock);
	uint64_t sequence=wb->error_seq;
	mutex_unlock(&wb->lock);
	return sequence;
}

int writeback_last_error(writeback_domain*wb){
	if(!wb)return EINVAL;
	mutex_lock_uninterruptible(&wb->lock);
	int error=wb->last_error;
	mutex_unlock(&wb->lock);
	return error;
}

int writeback_retry(writeback_domain*wb,writeback_entry*entry){
	if(!wb||!entry)return EINVAL;
	mutex_lock_uninterruptible(&wb->lock);
	if(!entry->queued){
		mutex_unlock(&wb->lock);
		return ENOENT;
	}
	if(entry->writing){
		mutex_unlock(&wb->lock);
		return EBUSY;
	}
	entry->terminal=false;
	entry->redirtied=false;
	entry->attempts=0;
	entry->last_error=0;
	entry->retry_at=0;
	entry->dirtied_at=timer_read_milliseconds();
	wb->generation++;
	entry->generation=wb->generation;
	mutex_unlock(&wb->lock);
	writeback_rearm(wb);
	return 0;
}
