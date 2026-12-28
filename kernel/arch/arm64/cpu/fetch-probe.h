/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Whether a page of memory may be run, asked without running or writing any
 * of it: only the fetch of one instruction is tried, and a breakpoint stops
 * it there.
 */
#ifndef ARM64_FETCH_PROBE_H
#define ARM64_FETCH_PROBE_H
#include<stdint.h>
#include<stdbool.h>
#include<stddef.h>
#include<defines.h>

/* fetch-probe.S has the same */
#define FETCH_STAGE_FETCH 4U	/* any other: the debug registers cannot be used */

/* The exception that ended the fetch. */
typedef struct fetch_probe{
	uint64_t esr;
	uint64_t elr;
	uint64_t far;
	uint64_t vector;
	uint64_t stage;
}fetch_probe;

typedef enum fetch_result{
	FETCH_RUNS,	/* stopped at the address by the breakpoint */
	FETCH_REFUSED,	/* aborted, or was sent elsewhere: not to be run */
	FETCH_UNKNOWN,	/* no breakpoint can be set, or something else came */
}fetch_result;

/*
 * On one CPU, with interrupts masked. The second form asks about count pages in
 * a row: each is put in entry, the last-level entry of the page of address,
 * first being the descriptor of the first; the last one stays there. The page
 * behind that of address has to be ours, for a fetch that a hypervisor skips
 * all the way. out is zeroed: when the debug registers cannot be used, only the
 * first is written.
 */
extern void arm64_fetch_probe_pages(uintn_t address,uint64_t el0,fetch_probe*out,uint64_t*entry,uint64_t first,uint64_t count);
header_func void arm64_fetch_probe(uintn_t address,uint64_t el0,fetch_probe*out){
	arm64_fetch_probe_pages(address,el0,out,NULL,0,1);
}
/* What the exception says of a fetch from address, by EL1 or by EL0. */
extern fetch_result fetch_probe_result(const fetch_probe*probe,uint64_t address,bool el0);
#endif
