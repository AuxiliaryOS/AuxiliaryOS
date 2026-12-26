/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * The count of a user's tasks against RLIMIT_NPROC, who is exempt from it,
 * and the threads-max reserve.
 */
#include<defines.h>
#include<errno.h>
#include<kernel/core/log.h>
#include<stdint.h>
#include<stdlib.h>
#include<string.h>
#include<kernel/tests/selftest.h>
#include<kernel/ns/capable.h>
#include<kernel/ns/namespace.h>
#include<kernel/ns/nsproxy.h>
#include<kernel/ns/user.h>
#include<kernel/task/limits.h>
#include"../../task/task.h"

#define TEST_UID 0x7ffff100U
#define CHECK(_ok) do{if(!(_ok)){log_error("check failed: %s",#_ok);r=EINVAL;goto out;}}while(0)

static int user_limits_selftest(void){
	nsproxy*saved_proxy=NULL,*fake_proxy=NULL;
	struct user_namespace fake_child={0};
	struct user_account*account=NULL;
	task*t=task_current(),*child=NULL;
	bool moved=false,swapped=false;
	int r=0;
	if(!t||t->uid||t->account)return ESRCH;
	const uint64_t saved_caps=t->cap_effective;
	const struct task_rlimit saved_limit=t->rlimits[TASK_RLIMIT_NPROC];

	CHECK(task_threads_admit(960,1024,false));
	CHECK(!task_threads_admit(961,1024,false));
	CHECK(task_threads_admit(1024,1024,true));
	CHECK(!task_threads_admit(1025,1024,true));
	CHECK(task_threads_admit(UINT32_MAX,UINT64_MAX,false));
	CHECK(task_threads_max()>=20);

	if(!(child=kvzalloc(sizeof(*child)))){r=ENOMEM;goto out;}
	CHECK(!task_account_prepare(0,&account)&&!account);
	CHECK(!task_account_prepare(TEST_UID,&account)&&account);
	t->uid=TEST_UID;
	t->rlimits[TASK_RLIMIT_NPROC].cur=2;
	task_account_move(t,&account);
	moved=true;
	CHECK(!account&&!t->nproc_exceeded&&task_account_tasks(TEST_UID)==1);
	t->cap_effective=0;
	CHECK(!task_account_fork(child,t)&&task_account_tasks(TEST_UID)==2);
	task_account_release(child);
	CHECK(task_account_tasks(TEST_UID)==1);
	t->rlimits[TASK_RLIMIT_NPROC].cur=1;
	CHECK(task_account_fork(child,t)==EAGAIN);
	task_account_release(child);
	CHECK(task_account_tasks(TEST_UID)==1);
	t->cap_effective=NS_CAP_FULL;
	CHECK(!task_account_fork(child,t));
	task_account_release(child);

	/* A user's pipes: far more pages than any limit are ENFILE, and nothing is left counted. */
	struct user_account*pipes=NULL;
	t->cap_effective=0;
	CHECK(!user_pipe_charge(t,1,&pipes)&&pipes&&user_pipe_pages(pipes)==1);
	struct user_account*more=NULL;
	CHECK(user_pipe_charge(t,SIZE_MAX/2,&more)==ENFILE&&!more&&user_pipe_pages(pipes)==1);
	user_pipe_uncharge(pipes,1);
	CHECK(!user_pipe_pages(t->account));
	t->cap_effective=NS_CAP_FULL;

	/* The same capabilities in a child user namespace exempt nobody. */
	fake_child.ns.type=ns_type_by_index(NS_USER);
	fake_child.ns.state=NS_LIVE;
	fake_child.ns.refs=1;
	fake_child.ns.parent=ns_initial(NS_USER);
	saved_proxy=task_nsproxy_get(t);
	CHECK(saved_proxy&&!nsproxy_replace(saved_proxy,NS_USER,&fake_child.ns,&fake_proxy)&&fake_proxy);
	CHECK(!task_nsproxy_install(t,fake_proxy));
	fake_proxy=NULL;
	swapped=true;
	CHECK(task_account_fork(child,t)==EAGAIN);
	task_account_release(child);

	/* set*uid() beyond the limit succeeds, and the execve after it is refused. */
	CHECK(!task_account_prepare(TEST_UID,&account));
	t->rlimits[TASK_RLIMIT_NPROC].cur=0;
	task_account_move(t,&account);
	user_account_put(account);
	account=NULL;
	CHECK(t->nproc_exceeded&&task_account_exec(t)==EAGAIN);
	/* A privileged fork hands that on to the child. */
	CHECK(!task_nsproxy_install(t,saved_proxy));
	saved_proxy=NULL,swapped=false;
	CHECK(!task_account_fork(child,t)&&!t->nproc_exceeded&&child->nproc_exceeded);
	CHECK(task_account_exec(child)==EAGAIN);
	task_account_release(child);
	child->nproc_exceeded=false;
	t->rlimits[TASK_RLIMIT_NPROC].cur=1;
	CHECK(!task_account_exec(t)&&!t->nproc_exceeded);
out:
	if(swapped&&!task_nsproxy_install(t,saved_proxy))saved_proxy=NULL;
	nsproxy_put(fake_proxy);
	nsproxy_put(saved_proxy);
	t->cap_effective=saved_caps;
	if(moved){
		t->uid=0;
		task_account_move(t,&account);
	}
	user_account_put(account);
	t->rlimits[TASK_RLIMIT_NPROC]=saved_limit;
	kvfree(child);
	if(!r&&task_account_tasks(TEST_UID))r=EBUSY;
	return r;
}

REGISTER_DRIVER_SELFTEST(user_limits,"user-limits",
	"per user task count and its limit",user_limits_selftest,SELFTEST_DEFAULT);
