/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef _KERNEL_LOCKCHECK_H
#define _KERNEL_LOCKCHECK_H

#include<stdbool.h>
#include<stdint.h>
#include<kernel/core/spinlock.h>

#ifdef CONFIG_DEBUG_LOCKCHECK
// before s is taken, or once a trylock has; at is who takes it
extern void lockcheck_acquire(const spinlock*s,bool trylock,void*at);
// after s is given back: what was found is printed here once nothing is held
extern void lockcheck_release(const spinlock*s);
// for the self test: count what involves the class of s instead of printing it
extern void lockcheck_test_quiet(const spinlock*s);
extern unsigned lockcheck_test_reports(void);
#endif

#endif
