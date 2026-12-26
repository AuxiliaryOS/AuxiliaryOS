/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * The threads-max reserve.
 */
#include<defines.h>
#include<errno.h>
#include<stdint.h>
#include<kernel/core/log.h>
#include<kernel/tests/selftest.h>
#include<kernel/task/limits.h>

#define CHECK(_ok) do{if(!(_ok)){log_error("check failed: %s",#_ok);return EINVAL;}}while(0)

static int user_limits_selftest(void){
	CHECK(task_threads_admit(960,1024,false));
	CHECK(!task_threads_admit(961,1024,false));
	CHECK(task_threads_admit(1024,1024,true));
	CHECK(!task_threads_admit(1025,1024,true));
	CHECK(task_threads_admit(UINT32_MAX,UINT64_MAX,false));
	CHECK(task_threads_max()>=20);
	return 0;
}

REGISTER_DRIVER_SELFTEST(user_limits,"user-limits",
	"task limits",user_limits_selftest,SELFTEST_DEFAULT);
