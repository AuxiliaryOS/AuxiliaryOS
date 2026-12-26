/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Whether instructions can be fetched from an address, without running or
 * writing one: a hardware breakpoint there has a lower priority than the
 * abort of its fetch (DDI 0487, "Prioritization of Synchronous exceptions
 * taken to AArch64 state"). See arm64_fetch_probe().
 */
#include<asm.h>
#include<kernel/core/asm.h>

#define FRAME      224
#define F_OUT      96	/* where to say what happened, the address */
#define F_ADDRESS  104
#define F_EL0      112
#define F_STAGE    120
#define F_DAIF     128	/* DAIF, VBAR_EL1 */
#define F_VBAR     136
#define F_RETURN   144	/* SPSR_EL1, ELR_EL1 as they were */
#define F_PSTATE   160
#define F_CONTROL  176	/* MDSCR_EL1, OSLSR_EL1 */
#define F_FIRST    192	/* DBGBVR0_EL1, DBGBCR0_EL1 */
#define F_SECOND   208	/* DBGBVR1_EL1, DBGBCR1_EL1 */

/* fetch-probe.h has the same */
#define STAGE_STATE 1
#define STAGE_SAVE  2
#define STAGE_SET   3
#define STAGE_FETCH 4
#define STAGE_RESTORE 5

#define MDSCR_SS   (1<<0)
#define MDSCR_KDE  (1<<13)
#define MDSCR_MDE  (1<<15)
#define BREAK_EL1  0x1e3	/* enabled, EL1 only, the whole instruction */
#define BREAK_EL0  0x1e5	/* enabled, EL0 only */
#define SPSR_EL0T  0x3c0	/* every interrupt masked */

.text

/* void arm64_fetch_probe(uintn_t address,uint64_t el0,fetch_probe*out), on one CPU with interrupts masked */
DECL_ASM_FUNC(arm64_fetch_probe)
	stp x29, x30, [sp, #-FRAME]!
	stp x19, x20, [sp, #16]
	stp x21, x22, [sp, #32]
	stp x23, x24, [sp, #48]
	stp x25, x26, [sp, #64]
	stp x27, x28, [sp, #80]
	stp x2, x0, [sp, #F_OUT]
	mov x9, #STAGE_STATE
	stp x1, x9, [sp, #F_EL0]
	mrs x9, daif
	mrs x10, vbar_el1
	stp x9, x10, [sp, #F_DAIF]
	mrs x9, spsr_el1
	mrs x10, elr_el1
	stp x9, x10, [sp, #F_RETURN]
	msr daifset, #15
	/* from here on every exception of this CPU is ours */
	adrp x9, .Lvectors
	add x9, x9, :lo12:.Lvectors
	msr vbar_el1, x9
	isb
	/* an exception is the one way to read all of PSTATE */
	svc #0
	mov x9, #STAGE_SAVE
	str x9, [sp, #F_STAGE]
	mrs x9, mdscr_el1
	mrs x10, oslsr_el1
	stp x9, x10, [sp, #F_CONTROL]
	mrs x9, dbgbvr0_el1
	mrs x10, dbgbcr0_el1
	stp x9, x10, [sp, #F_FIRST]
	mrs x9, dbgbvr1_el1
	mrs x10, dbgbcr1_el1
	stp x9, x10, [sp, #F_SECOND]
	mov x9, #STAGE_SET
	str x9, [sp, #F_STAGE]
	msr dbgbcr0_el1, xzr
	msr dbgbcr1_el1, xzr
	msr oslar_el1, xzr
	isb
	ldr x0, [sp, #F_ADDRESS]
	ldr x1, [sp, #F_EL0]
	/* the address, and the start of its page, where a hypervisor may resume */
	msr dbgbvr0_el1, x0
	and x9, x0, #~0xfff
	msr dbgbvr1_el1, x9
	ldr x10, [sp, #F_CONTROL]
	bic x10, x10, #MDSCR_SS
	bic x10, x10, #MDSCR_KDE
	orr x10, x10, #MDSCR_MDE
	mov x11, #STAGE_FETCH
	cbnz x1, 1f
	orr x10, x10, #MDSCR_KDE
	mov x9, #BREAK_EL1
	msr dbgbcr0_el1, x9
	msr dbgbcr1_el1, x9
	msr mdscr_el1, x10
	str x11, [sp, #F_STAGE]
	msr daifclr, #8
	isb
	br x0
	dsb nsh
	isb
1:
	mov x9, #BREAK_EL0
	msr dbgbcr0_el1, x9
	msr dbgbcr1_el1, x9
	msr mdscr_el1, x10
	str x11, [sp, #F_STAGE]
	mov x9, #SPSR_EL0T
	msr spsr_el1, x9
	msr elr_el1, x0
	isb
	eret
	dsb nsh
	isb

.Lresume:
	ldp x9, x10, [sp, #F_RETURN]
	msr spsr_el1, x9
	msr elr_el1, x10
	ldr x9, [sp, #F_DAIF]
	ldp x19, x20, [sp, #16]
	ldp x21, x22, [sp, #32]
	ldp x23, x24, [sp, #48]
	ldp x25, x26, [sp, #64]
	ldp x27, x28, [sp, #80]
	ldp x29, x30, [sp], #FRAME
	msr daif, x9
	isb
	ret

.Lcaught:
	/* x9 is the number of the vector; SP_EL1 is where the function left it */
	ldr x10, [sp, #F_STAGE]
	/* even putting them back was refused: say so, and leave them */
	cmp x10, #STAGE_RESTORE
	b.ne 1f
	ldr x11, [sp, #F_OUT]
	str x10, [x11, #32]
	b 3f
1:
	cmp x10, #STAGE_STATE
	b.ne 2f
	mrs x12, spsr_el1
	str x12, [sp, #F_PSTATE]
	eret
	dsb nsh
	isb
2:
	ldr x11, [sp, #F_OUT]
	mrs x12, esr_el1
	mrs x13, elr_el1
	stp x12, x13, [x11]
	mrs x12, far_el1
	stp x12, x9, [x11, #16]
	str x10, [x11, #32]
	cmp x10, #STAGE_SET
	b.lo 3f
	mov x12, #STAGE_RESTORE
	str x12, [sp, #F_STAGE]
	msr dbgbcr0_el1, xzr
	msr dbgbcr1_el1, xzr
	isb
	ldp x12, x13, [sp, #F_FIRST]
	msr dbgbvr0_el1, x12
	msr dbgbcr0_el1, x13
	ldp x12, x13, [sp, #F_SECOND]
	msr dbgbvr1_el1, x12
	msr dbgbcr1_el1, x13
	ldp x12, x13, [sp, #F_CONTROL]
	msr mdscr_el1, x12
	/* OSLSR_EL1.OSLK is what OSLAR_EL1.OSLK sets */
	ubfx x13, x13, #1, #1
	msr oslar_el1, x13
3:
	ldr x12, [sp, #F_VBAR]
	msr vbar_el1, x12
	/* PSTATE as it was at the svc, whatever the exception made of it */
	ldr x12, [sp, #F_PSTATE]
	msr spsr_el1, x12
	adr x12, .Lresume
	msr elr_el1, x12
	isb
	eret
	dsb nsh
	isb
END_ASM_FUNC(arm64_fetch_probe)

.balign 2048
.Lvectors:
.set number, 0
.rept 16
.balign 128
	mov x9, #number
	b .Lcaught
.set number, number+1
.endr
.balign 128
