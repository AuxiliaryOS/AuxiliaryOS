/* SPDX-License-Identifier: LGPL-3.0-or-later */
	.section .rodata.aux_ui_latin,"a",%progbits
	.balign 16
	.global aux_medium, aux_medium_end
aux_medium:
	.incbin "user/gui/fonts/aux-latin-medium.ttf"
aux_medium_end:
	.balign 16
	.global aux_bold, aux_bold_end
aux_bold:
	.incbin "user/gui/fonts/aux-latin-bold.ttf"
aux_bold_end:
	.section .note.GNU-stack,"",%progbits
