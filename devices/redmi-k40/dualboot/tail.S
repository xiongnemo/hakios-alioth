/*
 * The tail's entry, at 0x40 of the Image (tail.ld): code0 (`b 0x40`) lands here with ABL's handoff -- x0 the FDT,
 * x1..x3 zero, MMU off, EL1. Everything is PC-relative: the Image runs wherever ABL put it.
 *
 *   Android: sp back, x0 = the FDT, x1..x3 = 0, `b code1` -- the Image's original `b stext`, moved there by mkdualboot
 *            (the layout of Project-Aloha's DualBootKernelPatcher, MIT; this code is ours).
 *   iOS:     tail_main() has copied the FD and the XNUP container; the I-cache is invalidated (XBL's UEFI ran at the
 *            FD's base before), x0 = the FDT as prebuilt/BootShim.bin leaves it, and the UEFI is entered.
 */
#define DB_STACK_OFF 72                 /* offsetof(struct db_params, stack_off): asserted in tail.c */

	.section .text.entry, "ax"
	.global _tail
_tail:
	mov	x19, x0                 /* the FDT */
	mov	x20, sp                 /* ABL's */
	adr	x21, _tail
	sub	x21, x21, #0x40         /* the Image's first byte */
	adr	x9, db_params
	ldr	x10, [x9, #DB_STACK_OFF]
	add	x10, x21, x10
	and	x10, x10, #~15
	mov	sp, x10
	mov	x0, x21
	mov	x1, x19
	mov	x2, x20
	bl	tail_main
	cbnz	x0, 1f
	/* Android */
	mov	sp, x20
	mov	x0, x19
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	b	code1
1:	/* iOS */
	mov	x22, x0
	dsb	sy
	ic	iallu
	dsb	sy
	isb
	mov	x0, x19
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x22
