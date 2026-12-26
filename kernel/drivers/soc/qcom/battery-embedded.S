/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include<defines.h>
#include<kernel/core/asm.h>
.section .rodata,"a"

.macro incbin dir, file
	.incbin "\dir\file"
.endm

.balign 8
DECL_ASM_VAR(battery_embedded_data)
	incbin OUTDIR /data/battery/embedded.bin
.Lbattery_embedded_end:
END_ASM_VAR(battery_embedded_data)
.balign 8
DECL_ASM_VAR64(battery_embedded_size,(.Lbattery_embedded_end - battery_embedded_data))
