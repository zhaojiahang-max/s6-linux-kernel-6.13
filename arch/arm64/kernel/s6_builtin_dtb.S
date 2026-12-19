/* SPDX-License-Identifier: GPL-2.0 */
	.section .init.rodata, "a"
	.balign 8
	.global s6_builtin_dtb_start
s6_builtin_dtb_start:
	.incbin "s6_builtin.dtb"
	.global s6_builtin_dtb_end
s6_builtin_dtb_end:
