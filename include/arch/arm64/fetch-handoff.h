/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef ARM64_FETCH_HANDOFF_H
#define ARM64_FETCH_HANDOFF_H
#include<stdint.h>
#include<stdbool.h>

/*
 * Which of our memory may not be run (kernel/arch/arm64/cpu/fetch-scan.c), as
 * found with fetch_scan=2 once every device has stopped, for the next system.
 * Little-endian, version 1:
 *   +0 u32 magic "AXFS"   +4 u16 version (1)   +6 u16 runs in use
 *   +8 u64 pages looked at   +16 u64 that may not be run   +24 u64 unknown
 *   +32 u32 milliseconds   +36 s32 error (an errno, 0 = all were looked at)
 *   +40 u32 runs left out   +44 u32 levels asked for: 1 EL1, 2 EL0
 *   +48 16 bytes zero
 * then FETCH_HANDOFF_RUNS runs of 16 bytes, unused ones all zero:
 *   +0 u64 physical address   +8 u32 pages   +12 u32 1 may not be run, 2 unknown
 */
#define FETCH_HANDOFF_MAGIC UINT32_C(0x53465841)
#define FETCH_HANDOFF_RUNS 120U
#define FETCH_HANDOFF_SIZE (64U+FETCH_HANDOFF_RUNS*16U)

extern bool arm64_fetch_scan_at_handoff(void);
/* Allocates nothing. On the last CPU to do anything, or with all others idle. */
extern void arm64_fetch_scan_handoff(uint8_t*record);
/* Whether the loader has any of this memory. */
typedef bool(*fetch_scan_owned)(uint64_t base,uint64_t size,void*context);
/*
 * With fetch_scan=4 reserves what may not be run, which makes the memory map
 * stale; once all that was lent is back. An error if some of it would still be
 * given to the next system.
 */
extern int arm64_fetch_scan_withhold(fetch_scan_owned owned,void*context);
#endif
