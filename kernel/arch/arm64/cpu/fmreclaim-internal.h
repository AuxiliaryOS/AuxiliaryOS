/* SPDX-License-Identifier: LGPL-3.0-or-later */
/* fmreclaim's steps, with the hardware behind them replaceable for tests. */
#ifndef ARM64_FMRECLAIM_INTERNAL_H
#define ARM64_FMRECLAIM_INTERNAL_H
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<libfdt.h>
#include"fetch-probe.h"
#include"previous-masters.h"

/*
 * /chosen auxiliaryos,shared-memory, from whoever handed the machine over:
 * the memory another owner (the secure world, another VM) may write while
 * AuxOS can access it too, which no access can tell. Big-endian: u32
 * version, u32 count, u32 checksum (previous_list_whole()), u32 zero, then
 * per entry u64 base and u64 length in bytes, 0 where only the address is
 * known. An empty list says there is none; no property, or a version this
 * kernel does not know, says nothing.
 */
#define FMR_SHARED_PROP "auxiliaryos,shared-memory"
#define FMR_SHARED_VERSION 2U
#define FMR_SHARED_HEADER 16U
#define FMR_SHARED_MAX 1024U

/* A hole of this many pages or more stays: it takes one entry of the next OS's map. */
#define FMR_HOLE_PAGES 64U

typedef enum fmr_state{
	FMR_HELD,	/* accessible, holds the pattern */
	FMR_SHARED,	/* on the old system's list */
	FMR_DEVICE,	/* in the memory region of a device with no IOMMU, or no longer RAM in the physical map */
	FMR_LENT,	/* a page of it aborted on a read: not in our stage 2 */
	FMR_READ_ONLY,	/* a page of it aborted on a write only */
	FMR_NO_EXECUTE,	/* a page of it cannot be run at EL1 or EL0: lent, though we may read and perhaps write it */
	FMR_WRITTEN,	/* held, and then changed by someone else */
	FMR_UNTRIED,	/* the run stopped before it */
	FMR_TAKEN,	/* zeroed, and RAM like any other */
	FMR_STATES
}fmr_state;

typedef struct fmr_hole{
	uint64_t base;
	uint16_t pages;
	uint8_t state;
}fmr_hole;

typedef struct fmr_ops{
	/* Maps the hole at window: as device memory to try it, else as normal non-cacheable memory. */
	int(*map)(void*window,uint64_t phys,size_t len,bool device);
	void(*unmap)(void*window,size_t len);
	/* 0 when the access completed, nonzero when it aborted */
	int(*read)(const volatile uint64_t*addr,uint64_t*out);
	int(*write)(volatile uint64_t*addr,uint64_t value);
	/* whether the last abort is what a page outside our stage 2 gives */
	bool(*expected_abort)(const volatile uint64_t*addr);
	/* Why the next one cannot be trusted here, or NULL. */
	const char*(*fetch_ready)(void*window);
	/* Whether the page may be run, by EL1 and by EL0; neither runs nor writes it. Nothing is mapped at window. */
	fetch_result(*fetch)(void*window,uint64_t phys);
	void(*clean_invalidate)(void*window,size_t len);
	/* Makes a zeroed hole RAM like any other; EBUSY if it is something else by now, any other error may pass. */
	int(*take)(uint64_t phys,size_t len);
}fmr_ops;

typedef struct fmr_change{
	uint64_t phys;
	uint64_t value;
	uint64_t seconds;
}fmr_change;
#define FMR_CHANGES 32U
/* holes one answer lists: at most 24 bytes each, of IPCBUS_PAYLOAD_MAX */
#define FMR_TAKEN_SHOWN 32768U

typedef struct fmr_run{
	const fmr_ops*ops;
	void*window;	/* FMR_HOLE_PAGES of address space */
	fmr_hole*holes;
	size_t count;
	const previous_region*regions;	/* never to be touched */
	size_t region_count;
	const char*stopped;	/* why nothing, or nothing more, was tried */
	const char*failed;	/* why the last fmr_take() ended early, which the next may not */
	uint64_t abort_esr;
	fmr_change changes[FMR_CHANGES];
	size_t changed;		/* pages, also those past the array */
	bool tried;		/* else stopped says what to wait for */
	bool take;		/* fmreclaim=2: the holes may be taken back */
	bool cleared;		/* the held ones read as zero now, not as their pattern */
}fmr_run;

/* 0 with a list (also an empty one), ENOENT without, EBADMSG when it does not hold together. */
extern int fmr_shared_check(const void*prop,int len,uint32_t*count);
extern bool fmr_shared_hit(const void*prop,uint32_t count,uint64_t base,uint64_t len);
extern uint64_t fmr_pattern(uint64_t phys);
/* Tries every hole and gives the accessible ones the pattern. */
extern void fmr_try(fmr_run*run,const void*shared,uint32_t shared_count);
/* Checks the pattern of the held holes; gives the pages found changed this time. */
extern size_t fmr_verify(fmr_run*run);
/*
 * Checks every held hole once more, then zeroes them and gives them back;
 * gives the pages taken. One changed word, ever, says a writer is left that
 * nobody knows of: no hole is taken then.
 */
extern size_t fmr_take(fmr_run*run);
/* fmr_take() on this boot's run; does nothing the second time. */
extern size_t fmr_take_now(void);
#ifdef CONFIG_FULL_SELFTEST
/* test: a hole's pages do not get their mapping */
extern bool fmr_test_unmapped;
/* test: called with interrupts off as a hole is taken, before it is given to the allocator or not */
extern void(*fmr_test_in_take)(void);
#endif
/* The first enabled IOMMU of the tree that does not serve here, or NULL. */
extern const char*fmr_unclaimed_iommu(fdt tree);
/* The holes under FMR_HOLE_PAGES in the tree's banks; NULL holes only counts them. */
extern size_t fmr_find(fdt tree,fmr_hole*holes,size_t cap);
/* This boot's run, tried now if it was not yet; NULL without fmreclaim= or a handover. */
extern fmr_run*fmr_measure_now(void);
#endif
