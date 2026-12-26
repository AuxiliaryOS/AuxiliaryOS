/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Per-CPU page caches. Whoever needs every free page in the free lists, to
 * claim a run of them, to move or remove memory or before giving up on an
 * allocation, holds the caches off meanwhile.
 */

#include"page-allocator-private.h"

static unsigned page_cache_off;

void mm_page_cache_disable(void){
	__atomic_add_fetch(&page_cache_off,1U,__ATOMIC_SEQ_CST);
}

void mm_page_cache_enable(void){
	unsigned off=__atomic_fetch_sub(&page_cache_off,1U,__ATOMIC_SEQ_CST);
	WARN_ON(!off);
}
