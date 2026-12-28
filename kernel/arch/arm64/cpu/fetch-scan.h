/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef ARM64_FETCH_SCAN_H
#define ARM64_FETCH_SCAN_H
#include<stdint.h>
#include<stddef.h>
#include<mmu.h>
#include<kernel/mm/page.h>
#include"fetch-probe.h"

#define FETCH_SCAN_RUNS 512U

typedef struct fetch_scan_run{
	uint64_t base;
	uint64_t pages;
	fetch_result result;
}fetch_scan_run;

typedef struct fetch_scan{
	uint64_t pages;
	uint64_t refused;
	uint64_t unknown;
	uint64_t milliseconds;
	uint64_t dropped;	/* runs that had no place below; their pages are counted */
	int error;	/* why it ended early: nothing is known of the rest */
	unsigned run_count;
	fetch_scan_run runs[FETCH_SCAN_RUNS];
}fetch_scan;

/* Counts a page, and notes one that may not be run or cannot be told. Pages come in ascending order. */
extern void fetch_scan_add(fetch_scan*to,uint64_t base,fetch_result result);

/* Addresses to look at memory through: for EL1 and then for EL0, each with one page more that stays our own. */
#define FETCH_WINDOW_PAGES 512U
#define FETCH_WINDOW (2U*(FETCH_WINDOW_PAGES+1U)*PAGE_SIZE)

typedef struct fetch_window{
	uint8_t*at;
	page*own;	/* all BRK */
	size_t mapped;
	table_desc entry[2];	/* how our own page is mapped for each level */
	table_desc**entries;	/* where that is said, FETCH_WINDOW_PAGES for each: a lookup finds valid ones only */
}fetch_window;

extern int fetch_window_open(fetch_window*window);
extern void fetch_window_close(fetch_window*window);
/* Looks at the usable pages of a range of our memory. */
extern int fetch_scan_range(fetch_scan*to,const fetch_window*window,uint64_t base,uint64_t size);
#endif
