/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef ARM64_FETCH_SCAN_H
#define ARM64_FETCH_SCAN_H
#include<stdint.h>
#include<stddef.h>
#include<mmu.h>
#include<fetch-handoff.h>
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
	unsigned levels;	/* asked for each page: 1 EL1, 2 EL0 */
	unsigned run_count;
	fetch_scan_run runs[FETCH_SCAN_RUNS];
}fetch_scan;

/* Counts a page, and notes one that may not be run or cannot be told. Pages come in ascending order. */
extern void fetch_scan_add(fetch_scan*to,uint64_t base,fetch_result result);
/* Reserves what was found, in at most so many ranges; an error if some of it would still be given away. */
#define FETCH_WITHHOLD_RANGES 16U
extern int fetch_scan_withhold(const fetch_scan*from,int(*reserve)(uint64_t base,uint64_t size),fetch_scan_owned owned,void*context);
/* The record of <fetch-handoff.h>. */
extern void fetch_scan_encode(const fetch_scan*from,uint8_t*record);

/* With interrupts masked for so many at a time. */
#define FETCH_WINDOW_BATCH 64U
/*
 * For each level the address where pages take turns, and behind it a page of
 * our own. The two begin at an even page, so one last-level table has both: the
 * entry of ours keeps it from being freed while the other one is empty.
 */
#define FETCH_WINDOW (4U*PAGE_SIZE)

typedef struct fetch_window{
	uint8_t*area;	/* one page longer, to begin at an even one */
	uint8_t*at;
	page*own;	/* all BRK */
	size_t mapped;
	table_desc own_entry[2];	/* how our own page is mapped for each level */
	table_desc*entry[2];	/* of the address where pages take turns */
	fetch_probe probes[FETCH_WINDOW_BATCH];
}fetch_window;

extern int fetch_window_open(fetch_window*window);
extern void fetch_window_close(fetch_window*window);
/* Finds the levels that can be asked for, before the usable pages of ranges of our memory are looked at. */
extern int fetch_scan_begin(fetch_scan*to,fetch_window*window);
extern int fetch_scan_range(fetch_scan*to,fetch_window*window,uint64_t base,uint64_t size);
#endif
