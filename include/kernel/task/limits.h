/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Limits on the number of tasks, see kernel/task/limits.c
 */
#ifndef _KERNEL_TASK_LIMITS_H
#define _KERNEL_TASK_LIMITS_H
#include<stdint.h>
#include<stdbool.h>
#ifdef __cplusplus
extern "C"{
#endif
struct task;

/* How many tasks the machine takes, which threads_max= sets. */
extern uint64_t task_threads_max(void);
/* Whether a fork may leave live tasks, the last part of max being kept for the privileged. */
extern bool task_threads_admit(uint64_t live,uint64_t max,bool privileged);
/* A task exists, and counts until task_account_release(). */
extern void task_account_new(struct task*t);
extern void task_account_release(struct task*t);
/* Whether the fork parent is doing may keep the child it made: 0 or EAGAIN. */
extern int task_account_fork(struct task*child,struct task*parent);
#ifdef __cplusplus
}
#endif
#endif
