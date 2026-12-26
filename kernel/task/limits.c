/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * How many tasks there may be: threads-max on the machine, and RLIMIT_NPROC
 * for the tasks of each real user but root. A task counts until it is freed
 * rather than reaped as on Linux, as its kernel stack is kept until then, and
 * a pidfd can hold one for as long as it likes.
 *
 * A user's account is made before its id is given to a task, outside every
 * lock, and fork takes its parent's, so counting never allocates or fails.
 */
#include<defines.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<stdlib.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/kernel.h>
#include<kernel/core/spinlock.h>
#include<kernel/mm/memory.h>
#include<kernel/ns/capable.h>
#include<kernel/task/limits.h>
#include"task.h"

#define ACCOUNT_BUCKETS 64
#define THREADS_FLOOR 512
#define THREADS_RESERVE_MAX 128

struct user_account{
	struct user_account*next;
	uid_t uid;
	// who holds it, the last of whom frees it, and how many tasks are its user's
	size_t refs,tasks;
	// the pages of the pipes its tasks made
	size_t pipe_pages;
};

// the table and every step of refs from or to zero
static spinlock account_lock=spinlock_initiator;
static struct user_account*accounts[ACCOUNT_BUCKETS];
static size_t threads_live;

static uint64_t threads_max;
REGISTER_EARLY_CMDLINE(threads_max){
	.key="threads_max=",.type=cmd_cb_unsigned,
	.target.ptr=&threads_max,.val_len=sizeof(threads_max),
	.min.uint64=20,.max.uint64=UINT32_MAX,
};

/* As Linux, the stacks of all of them take no more than an eighth of memory. */
uint64_t task_threads_max(void){
	// worked out once, as counting the pages takes the allocator's lock and fork asks
	static size_t fit;
	if(threads_max)return threads_max;
	size_t max=__atomic_load_n(&fit,__ATOMIC_RELAXED);
	if(!max){
		const uint64_t pages=mm_page_total_count();
		max=(size_t)MAX(pages*PAGE_SIZE/(KERNEL_STACK_SIZE*8),(uint64_t)THREADS_FLOOR);
		__atomic_store_n(&fit,max,__ATOMIC_RELAXED);
	}
	return max;
}

bool task_threads_admit(uint64_t live,uint64_t max,bool privileged){
	const uint64_t reserve=MIN(max/16,(uint64_t)THREADS_RESERVE_MAX);
	return live<=(privileged?max:max-reserve);
}

void task_account_new(task*t){
	t->counted=true;
	__atomic_add_fetch(&threads_live,1,__ATOMIC_RELAXED);
}

static struct user_account*account_find_locked(uid_t uid){
	struct user_account*account=accounts[uid%ACCOUNT_BUCKETS];
	while(account&&account->uid!=uid)account=account->next;
	return account;
}

int task_account_prepare(uid_t uid,struct user_account**out){
	struct user_account*found,*fresh;
	*out=NULL;
	if(!uid)return 0;
	spinlock_lock(&account_lock);
	if((found=account_find_locked(uid)))__atomic_add_fetch(&found->refs,1,__ATOMIC_RELAXED);
	spinlock_unlock(&account_lock);
	if(!found){
		if(!(fresh=zalloc(sizeof(*fresh))))return EAGAIN;
		fresh->uid=uid;
		fresh->refs=1;
		spinlock_lock(&account_lock);
		if((found=account_find_locked(uid)))__atomic_add_fetch(&found->refs,1,__ATOMIC_RELAXED);
		else{
			fresh->next=accounts[uid%ACCOUNT_BUCKETS];
			accounts[uid%ACCOUNT_BUCKETS]=found=fresh;
		}
		spinlock_unlock(&account_lock);
		if(found!=fresh)free(fresh);
	}
	*out=found;
	return 0;
}

void user_account_put(struct user_account*account){
	if(!account)return;
	size_t refs=__atomic_load_n(&account->refs,__ATOMIC_RELAXED);
	while(refs>1)if(__atomic_compare_exchange_n(&account->refs,&refs,refs-1,false,
		__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return;
	spinlock_lock(&account_lock);
	const bool last=!__atomic_sub_fetch(&account->refs,1,__ATOMIC_ACQ_REL);
	if(last){
		struct user_account**link=&accounts[account->uid%ACCOUNT_BUCKETS];
		while(*link!=account)link=&(*link)->next;
		*link=account->next;
	}
	spinlock_unlock(&account_lock);
	if(last)free(account);
}

static bool account_over(const task*t,uint64_t limit){
	return t->account&&__atomic_load_n(&t->account->tasks,__ATOMIC_ACQUIRE)>limit;
}

void task_account_move(task*t,struct user_account**account){
	struct user_account*old=t->account;
	if(old)__atomic_sub_fetch(&old->tasks,1,__ATOMIC_ACQ_REL);
	t->account=*account;
	*account=old;
	if(t->account)__atomic_add_fetch(&t->account->tasks,1,__ATOMIC_ACQ_REL);
	// as Linux, set*uid() itself does not fail, the execve after it does
	t->nproc_exceeded=account_over(t,t->rlimits[TASK_RLIMIT_NPROC].cur);
}

void task_account_release(task*t){
	if(t->account){
		__atomic_sub_fetch(&t->account->tasks,1,__ATOMIC_ACQ_REL);
		user_account_put(t->account);
		t->account=NULL;
	}
	if(!t->counted)return;
	t->counted=false;
	__atomic_sub_fetch(&threads_live,1,__ATOMIC_RELAXED);
}

/* As Linux's pipe-user-pages-soft, but refusing: a pipe here has nothing smaller to fall back to. */
static uint64_t pipe_user_pages=16384;
REGISTER_EARLY_CMDLINE(pipe_user_pages){
	.key="pipe_user_pages=",.type=cmd_cb_unsigned,
	.target.ptr=&pipe_user_pages,.val_len=sizeof(pipe_user_pages),
	.min.uint64=16,.max.uint64=UINT32_MAX,
};

// capabilities of the initial user namespace only, so no one gets them by unsharing
static bool account_privileged(const task*t){
	return !t->uid||task_capable_noaudit(t,NS_CAP_SYS_RESOURCE)||
		task_capable_noaudit(t,NS_CAP_SYS_ADMIN);
}

int task_account_fork(task*child,task*parent){
	const uint64_t live=__atomic_load_n(&threads_live,__ATOMIC_RELAXED);
	const uint64_t max=task_threads_max();
	if(!task_threads_admit(live,max,false)&&!task_threads_admit(live,max,account_privileged(parent)))return EAGAIN;
	// the parent holds it while this runs, so neither step can reach zero
	if((child->account=parent->account)){
		__atomic_add_fetch(&child->account->refs,1,__ATOMIC_RELAXED);
		__atomic_add_fetch(&child->account->tasks,1,__ATOMIC_ACQ_REL);
		if(account_over(child,parent->rlimits[TASK_RLIMIT_NPROC].cur)&&!account_privileged(parent))return EAGAIN;
	}
	// as Linux, the child still answers for it in its execve
	child->nproc_exceeded=parent->nproc_exceeded;
	parent->nproc_exceeded=false;
	return 0;
}

int user_pipe_charge(const task*t,size_t pages,struct user_account**out){
	*out=NULL;
	struct user_account*account=t?t->account:NULL;
	if(!account)return 0;
	if(__atomic_add_fetch(&account->pipe_pages,pages,__ATOMIC_ACQ_REL)>pipe_user_pages&&!account_privileged(t)){
		__atomic_sub_fetch(&account->pipe_pages,pages,__ATOMIC_ACQ_REL);
		return ENFILE;
	}
	// the task holds it, so it cannot reach zero meanwhile
	__atomic_add_fetch(&account->refs,1,__ATOMIC_RELAXED);
	*out=account;
	return 0;
}

void user_pipe_uncharge(struct user_account*account,size_t pages){
	if(!account)return;
	__atomic_sub_fetch(&account->pipe_pages,pages,__ATOMIC_ACQ_REL);
	user_account_put(account);
}

uint64_t user_pipe_pages(const struct user_account*account){
	return account?__atomic_load_n(&account->pipe_pages,__ATOMIC_ACQUIRE):0;
}

int task_account_exec(task*t){
	if(t->nproc_exceeded&&account_over(t,t->rlimits[TASK_RLIMIT_NPROC].cur))return EAGAIN;
	t->nproc_exceeded=false;
	return 0;
}

uint64_t task_account_tasks(uid_t uid){
	spinlock_lock(&account_lock);
	const struct user_account*account=account_find_locked(uid);
	const uint64_t tasks=account?__atomic_load_n(&account->tasks,__ATOMIC_ACQUIRE):0;
	spinlock_unlock(&account_lock);
	return tasks;
}
