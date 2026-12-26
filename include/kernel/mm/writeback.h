/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef _KERNEL_MM_WRITEBACK_H
#define _KERNEL_MM_WRITEBACK_H
#include<stdbool.h>
#include<stdint.h>
#include<sys/types.h>
#include<list.h>
#include<kernel/task/sync.h>
#include<kernel/task/workqueue.h>

#ifdef __cplusplus
extern "C"{
#endif

typedef int(*writeback_fn)(void*private);
typedef void(*writeback_release_fn)(void*private);
typedef void(*writeback_lost_fn)(void*private,int error);

/* A dirty page-cache object owned by the caller. */
typedef struct writeback_entry{
	list node;
	writeback_fn write;
	void*private;
	void*scope;
	uint64_t generation;
	uint64_t dirtied_at;
	uint64_t retry_at;
	unsigned pages;
	unsigned attempts;
	int last_error;
	writeback_release_fn release;
	/* The entry is given up with its data unwritten. Called under the domain lock: it must not sleep. */
	writeback_lost_fn lost;
	/* The domain it was last queued in. */
	struct writeback_domain*domain;
	/* Pages captured by the callback currently in flight. */
	unsigned writing_pages;
	bool queued,writing,redirtied,terminal;
}writeback_entry;

/*
 * A sync asked of a domain's worker: of the domain's entries, or of owner, a file system on its device. The
 * domain and the file system hold one each for a reboot, which then needs no memory for it.
 */
typedef struct writeback_sync_request{
	struct writeback_sync_request*next;
	work_struct work;
	struct writeback_domain*domain;
	void*owner;
	int result;
	/* The asker and the worker, 0 once both are done with it. */
	unsigned refs;
	bool finished,skipped,allocated;
}writeback_sync_request;

/* One address space or backing device's delayed writeback domain. */
typedef struct writeback_domain{
	list registry;
	mutex lock;
	list_queue dirty;
	unsigned dirty_pages;
	workqueue*queue;
	delayed_work work;
	/* Woken as a write ends, finished counting them: what a sync waits on for another's write. */
	wait_queue written;
	uint64_t finished;
	/* Syncs asleep on it; nobody is woken while there is none. */
	unsigned waiters;
	uint64_t error_seq;
	uint64_t generation;
	uint64_t armed_generation;
	int last_error;
	/* Syncs under way; the domain stays while there is one. */
	unsigned syncers;
	bool registered;
	/* The shared domain or a device's: its dirty pages count in the total of them all. */
	bool shared;
	/* Of a device's domain: what it is found by, its holders, and its end. */
	list device;
	uint64_t key;
	/* The whole disk's number, 0 without a disk: where its progress shows. */
	dev_t dev;
	unsigned refs;
	work_struct destroy;
	writeback_sync_request reboot;
	/* The reboot attempt which gave up on the domain, if it is the current one. */
	unsigned cut;
}writeback_domain;

#define WRITEBACK_DEFAULT_EXPIRE_MSECS 2000U
#define WRITEBACK_DEFAULT_INTERVAL_MSECS 2000U
#define WRITEBACK_DEFAULT_LIMIT_PAGES 1024U
#define WRITEBACK_MAX_RETRIES 8U
#define WRITEBACK_MAX_BACKOFF_MSECS 60000U

extern unsigned dirty_expire_msecs(void);
extern unsigned dirty_writeback_msecs(void);
extern unsigned dirty_limit_pages(void);

extern int writeback_init(writeback_domain*wb);
extern int writeback_destroy(writeback_domain*wb);
/* Admission is bounded: EAGAIN means the dirty-page limit was reached. */
extern int writeback_mark_dirty(writeback_domain*wb,writeback_entry*entry,
	unsigned pages,writeback_fn write,void*private);
extern int writeback_clean(writeback_domain*wb,writeback_entry*entry);
/* Synchronously write every dirty entry, regardless of its age. */
extern int writeback_sync(writeback_domain*wb);
extern unsigned writeback_dirty_pages(writeback_domain*wb);
extern bool writeback_has_dirty(writeback_domain*wb);
/* The sequence advances for every callback error, including terminal ones. */
extern uint64_t writeback_error_sequence(writeback_domain*wb);
extern int writeback_last_error(writeback_domain*wb);
/* Retry an entry after its caller has repaired the backing store. */
extern int writeback_retry(writeback_domain*wb,writeback_entry*entry);

/*
 * The domain of one device, with a worker of its own so that a write which hangs holds up no other device's
 * background writeback. Made at the first call for a key and kept while referenced. Making it never reclaims,
 * and a task which is reclaiming makes none: NULL then, or without memory, and the caller uses the shared one.
 */
extern writeback_domain*writeback_bdi_get(uint64_t key,dev_t dev,const char*name);
extern void writeback_bdi_hold(writeback_domain*wb);
extern void writeback_bdi_put(writeback_domain*wb);
/* The device domain after previous, or the first, holding it and letting previous go. */
extern writeback_domain*writeback_bdi_next(writeback_domain*previous);
/* The domain of what belongs to no device; NULL when it cannot be made. */
extern writeback_domain*writeback_shared_domain(void);
/*
 * A reboot gives up on a domain: nothing more is written back from it and whoever syncs it gets ETIMEDOUT,
 * until writeback_cut_end() says that the system goes on running after all.
 */
extern void writeback_cut(writeback_domain*wb);
extern bool writeback_is_cut(const writeback_domain*wb);
extern void writeback_cut_end(void);
/* Dirty an entry in a device's domain, or in the shared one when wb is NULL. */
extern int writeback_domain_mark_dirty_scope(writeback_domain*wb,writeback_entry*entry,
	unsigned pages,writeback_fn write,void*private,void*scope);

/* The VFS uses one domain for dirty file handles without a page-cache inode. */
extern int writeback_global_mark_dirty(writeback_entry*entry,unsigned pages,
	writeback_fn write,void*private);
/* A scope lets VFS barriers drain one filesystem without unrelated errors. */
extern int writeback_global_mark_dirty_scope(writeback_entry*entry,
	unsigned pages,writeback_fn write,void*private,void*scope);
extern unsigned writeback_global_dirty_pages(void);
extern int writeback_global_sync(void);
extern int writeback_global_sync_scope(void*scope);
extern int writeback_global_clean(writeback_entry*entry);
extern int writeback_global_retry(writeback_entry*entry);

#ifdef __cplusplus
}
#endif
#endif
