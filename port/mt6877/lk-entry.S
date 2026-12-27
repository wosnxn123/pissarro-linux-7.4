/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * LK may expand the image at the start of RAM or at +512 KiB, but
 * enters at +512 KiB in both cases. v7.4 itself requires 2 MiB alignment.
 * Preserve x0 (FDT), with MMU and data caches off per the boot protocol.
 */
.text
.global _start
_start:
	b	entry
	nop
	.quad	0x80000
	.quad	0x180000 + KERNEL_SIZE
	.quad	0xa			// LE, 4 KiB, relocatable
	.space	24
	.ascii	"ARMd"
	.long	0

	.org	0x1000
entry:
	adr	x4, _start
	and	x5, x4, #0x1fffff
	cmp	x5, #0x80, lsl #12
	b.eq	ready
	cbnz	x5, bad_layout

	/* Expand the overlapping copy from high to low addresses. */
	add	x6, x4, #0x180, lsl #12
	add	x7, x4, #0x200, lsl #12
	ldr	x8, [x6, #16]
	add	x8, x8, x7
	cmp	x0, x7
	b.lo	copy
	cmp	x0, x8
	b.lo	bad_layout
copy:
	ldr	x8, image_bytes
	add	x9, x6, x8
	add	x10, x7, x8
1:
	ldp	x11, x12, [x9, #-16]!
	stp	x11, x12, [x10, #-16]!
	cmp	x9, x6
	b.hi	1b
	dsb	sy
	ic	iallu
	dsb	sy
	isb
	b	boot
ready:
	add	x7, x4, #0x180, lsl #12
boot:
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x7
bad_layout:
	wfe
	b	bad_layout
	.balign 8
image_bytes:
	.quad	image_end - image

	.org	0x80000
	b	entry
	.org	0x180000
image:
	.incbin "work/out/arch/arm64/boot/Image"
	.balign 16
image_end:
