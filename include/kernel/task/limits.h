/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Limits on the number of tasks, see kernel/task/limits.c
 */
#ifndef _KERNEL_TASK_LIMITS_H
#define _KERNEL_TASK_LIMITS_H
#include<stdint.h>
#include<stdbool.h>
#include<stddef.h>
#include<sys/types.h>
#ifdef __cplusplus
extern "C"{
#endif
struct task;
struct user_account;

/* How many tasks the machine takes, which threads_max= sets. */
extern uint64_t task_threads_max(void);
/* Whether a fork may leave live tasks, the last part of max being kept for the privileged. */
extern bool task_threads_admit(uint64_t live,uint64_t max,bool privileged);
/* A task exists, and counts until task_account_release(). */
extern void task_account_new(struct task*t);
extern void task_account_release(struct task*t);
/*
 * Count child as a task of parent's real user: EAGAIN beyond threads-max or
 * the parent's RLIMIT_NPROC. What was counted goes with the child.
 */
extern int task_account_fork(struct task*child,struct task*parent);
/*
 * Before uid becomes a task's real user id, and outside every lock: its
 * account, referenced, NULL for root, or EAGAIN without memory for one.
 */
extern int task_account_prepare(uid_t uid,struct user_account**out);
/*
 * t's real user id changed to the one *account was prepared for: it counts
 * there, whatever the limit. *account is what it left, for the caller to put.
 */
extern void task_account_move(struct task*t,struct user_account**account);
extern void user_account_put(struct user_account*account);
/*
 * Count a pipe's pages against the user of t, whose task it is: ENFILE past
 * pipe_user_pages=. *out, NULL for root, goes back to user_pipe_uncharge().
 */
extern int user_pipe_charge(const struct task*t,size_t pages,struct user_account**out);
extern void user_pipe_uncharge(struct user_account*account,size_t pages);
extern uint64_t user_pipe_pages(const struct user_account*account);
/* EAGAIN for execve of a task which took a user beyond its RLIMIT_NPROC. */
extern int task_account_exec(struct task*t);
/* How many tasks are counted for uid, which is never any for root. */
extern uint64_t task_account_tasks(uid_t uid);
#ifdef __cplusplus
}
#endif
#endif
