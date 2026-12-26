/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * How many tasks there may be: threads-max on the machine. A task counts until
 * it is freed rather than reaped as on Linux, as its kernel stack is kept until
 * then, and a pidfd can hold one for as long as it likes.
 */
#include<defines.h>
#include<errno.h>
#include<limits.h>
#include<stdint.h>
#include<kernel/core/cmdline.h>
#include<kernel/core/kernel.h>
#include<kernel/mm/memory.h>
#include<kernel/ns/capable.h>
#include<kernel/task/limits.h>
#include"task.h"

#define THREADS_FLOOR 512
#define THREADS_RESERVE_MAX 128

static size_t threads_live;

static uint64_t threads_max;
REGISTER_EARLY_CMDLINE(threads_max){
	.key="threads_max=",.type=cmd_cb_unsigned,
	.target.ptr=&threads_max,.val_len=sizeof(threads_max),
	.min.uint64=20,.max.uint64=UINT32_MAX,
};

/* As Linux, the stacks of all of them take no more than an eighth of memory. */
uint64_t task_threads_max(void){
	if(threads_max)return threads_max;
	const uint64_t fit=(uint64_t)mm_page_total_count()*PAGE_SIZE/(KERNEL_STACK_SIZE*8);
	return MAX(fit,(uint64_t)THREADS_FLOOR);
}

bool task_threads_admit(uint64_t live,uint64_t max,bool privileged){
	const uint64_t reserve=MIN(max/16,(uint64_t)THREADS_RESERVE_MAX);
	return live<=(privileged?max:max-reserve);
}

void task_account_new(task*t){
	t->counted=true;
	__atomic_add_fetch(&threads_live,1,__ATOMIC_RELAXED);
}

void task_account_release(task*t){
	if(!t->counted)return;
	t->counted=false;
	__atomic_sub_fetch(&threads_live,1,__ATOMIC_RELAXED);
}

// capabilities of the initial user namespace only, so no one gets them by unsharing
static bool fork_privileged(const task*t){
	return !t->uid||task_capable_noaudit(t,NS_CAP_SYS_RESOURCE)||
		task_capable_noaudit(t,NS_CAP_SYS_ADMIN);
}

int task_account_fork(task*child,task*parent){
	// counted when it was made
	(void)child;
	const uint64_t live=__atomic_load_n(&threads_live,__ATOMIC_RELAXED);
	const uint64_t max=task_threads_max();
	if(!task_threads_admit(live,max,false)&&!task_threads_admit(live,max,fork_privileged(parent)))return EAGAIN;
	return 0;
}
