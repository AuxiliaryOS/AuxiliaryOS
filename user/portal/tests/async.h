/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef AUXILIARYOS_PORTAL_TEST_ASYNC_H
#define AUXILIARYOS_PORTAL_TEST_ASYNC_H
#include"../portal.h"

/* One more than a user may have running at once. */
#define PORTAL_TEST_STUCK 5U

/* uid and gid are of a user other than root. */
extern void portal_test_async(portal*s,uid_t uid,gid_t gid,void(*report)(bool,const char*));
#endif
