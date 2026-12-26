/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef AUXILIARYOS_PORTAL_TEST_FUSE_STORE_H
#define AUXILIARYOS_PORTAL_TEST_FUSE_STORE_H

/*
 * Mount on target for the caller's real ids, write a byte to ready once it is
 * there and serve it until unmounted. It holds "doc" with the text "fuse".
 *
 * With hung >= 0 it never answers some requests: opening "hang-open", listing
 * "hang-dir" and renaming onto "hang-rename". It writes the letter after "hang-"
 * to hung when it starts to hold one.
 */
extern int portal_test_fuse_serve(const char*target,int ready,int hung);
#endif
