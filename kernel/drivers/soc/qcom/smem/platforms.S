/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include<defines.h>
#include<kernel/core/asm.h>
.section .rodata,"a"

/* The text with a NUL behind it. */
DECL_ASM_VAR(qcom_platform_names)
	.incbin "kernel/drivers/soc/qcom/smem/platforms.txt"
	.byte 0
END_ASM_VAR(qcom_platform_names)
