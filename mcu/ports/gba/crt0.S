/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * crt0.S -- Game Boy Advance startup for the sanoTTS port.
 *
 * ROM layout obligations (all linker-provided symbols):
 *   - entry at 0x08000000: branch to reset
 *   - 0x0004..0x00BF: header space (Nintendo logo left zero: emulators and
 *     flash carts that patch the BIOS boot do not verify it; a retail BIOS
 *     with logo checking enabled would reject the cart -- see README)
 *   - 0x00C0..0x00DF: exception vector stubs the BIOS copies to 0x03000000;
 *     we immediately overwrite them with the real table below
 *   - copies .data (globals), .iwram (hot code: kernels + soft-float) and
 *     .ewram_code (the snt_nano runtime) from ROM into RAM before main
 *     from ROM into IWRAM, clears .bss, installs vectors, sets conservative
 *     gamepak wait states with prefetch, jumps to main.
 */
	.cpu	arm7tdmi
	.arch	armv4t
	.arm

	.section .romhead, "a"
	.global	_start
_start:
	b	reset
	.space	0xBC		/* 0x0004..0x00BB: logo/title area (gbafix fills) */

vectors_rom:
	/* ldr pc,= is mandatory here: IWRAM is ~84 MB away from ROM in signed
	 * branch range, so `b irq_entry` from 0x080000D8 cannot encode. */
	ldr	pc, =reset	/* 0x00C0 Reset        */
	ldr	pc, =hang	/* 0x00C4 Undefined    */
	ldr	pc, =hang	/* 0x00C8 SWI          */
	ldr	pc, =hang	/* 0x00CC Prefetch abort */
	ldr	pc, =hang	/* 0x00D0 Data abort   */
	ldr	pc, =hang	/* 0x00D4 Reserved     */
	ldr	pc, =irq_entry	/* 0x00D8 IRQ          */
	ldr	pc, =hang	/* 0x00DC FIQ          */

	/* ---- the vector table that actually executes ------------------------
	 * Linked at exactly 0x03000000 (see gba.ld): the BIOS pre-copies the
	 * ROM-side ldr-pc table above to this address, then crt0's .iwram load
	 * overwrites it with this one -- all entries branch only to IWRAM
	 * stubs, because ROM (0x08000000) is outside the +/-32 MB branch range
	 * from here, and pc-relative literals would dangle after any copy.
	 * Reset/undef/SWI/aborts are never expected once we are running; IRQ
	 * is the live one. */
	.section .vectors, "a"
	.arm
vectors:
	b	hang_iwram	/* 0x03000000 Reset (superseded: unused post-boot) */
	b	hang_iwram	/* 0x03000004 Undefined */
	b	hang_iwram	/* 0x03000008 SWI       */
	b	hang_iwram	/* 0x0300000C Prefetch abort */
	b	hang_iwram	/* 0x03000010 Data abort */
	b	hang_iwram	/* 0x03000014 Reserved  */
	b	irq_entry	/* 0x03000018 IRQ       */
	b	hang_iwram	/* 0x0300001C FIQ       */

	.arm
	.section .text
	.global	reset
	.hidden	hang
reset:
	/* mask interrupts (MSR form: cpsid is ARMv5), master disable (IME=0) */
	msr	cpsr_c, #0x1F | 0xC0
	ldr	r0, =0x04000208
	mov	r1, #0
	str	r1, [r0]

	/* per-mode stacks: IRQ/FIQ need their own banked SP before any IRQ can
	 * arrive; SVC/system SP also serves main. */
	msr	cpsr_c, #0x12		/* IRQ mode   */
	ldr	sp, =__stack_irq_top
	msr	cpsr_c, #0x11		/* FIQ mode   */
	ldr	sp, =__stack_fiq_top
	msr	cpsr_c, #0x17		/* ABT mode   */
	ldr	sp, =__stack_svc_top
	msr	cpsr_c, #0x1B		/* UND mode   */
	ldr	sp, =__stack_svc_top
	msr	cpsr_c, #0x1F		/* SYS mode   */
	ldr	sp, =__stack_svc_top

	/* copy .data: ROM -> IWRAM */
	ldr	r0, =__data_lma
	ldr	r1, =__data_start
	ldr	r2, =__data_end
1:	cmp	r1, r2
	bhs	2f
	ldrb	r3, [r0], #1
	strb	r3, [r1], #1
	b	1b
2:
	/* copy .iwram hot code: ROM -> IWRAM */
	ldr	r0, =__iwram_lma
	ldr	r1, =__iwram_start
	ldr	r2, =__iwram_end
3:	cmp	r1, r2
	bhs	4f
	ldrb	r3, [r0], #1
	strb	r3, [r1], #1
	b	3b
4:
	/* copy .ewram_code (the inference runtime, see gba.ld): ROM -> EWRAM.
	 * Word loop: this is ~20 KB and the whole point is not stalling on
	 * it -- a boot-time copy that itself pays prefetch-miss ROM fetches
	 * per byte would be a bad joke. LMA chains right after .iwram. */
	ldr	r0, =__ewram_code_lma
	ldr	r1, =__ewram_code_start
	ldr	r2, =__ewram_code_end
7:	cmp	r1, r2
	bhs	8f
	ldr	r3, [r0], #4
	str	r3, [r1], #4
	b	7b
8:
	/* clear .bss (IWRAM) */
	ldr	r1, =__bss_start
	ldr	r2, =__bss_end
	mov	r3, #0
5:	cmp	r1, r2
	bhs	6f
	strb	r3, [r1], #1
	b	5b
6:
	/* clear the runtime statics that the linker parked in EWRAM: same
	 * .bss semantics, different region (arena itself needs no init) */
	ldr	r1, =__ewram_bss_start
	ldr	r2, =__ewram_bss_end
	mov	r3, #0
9:	cmp	r1, r2
	bhs	8f
	strb	r3, [r1], #1
	b	9b
8:
	/* ---- register the IRQ handler the way HLE-BIOS emulators find it -----
	 * Emulators running with BIOS skip (mGBA's hleBios, others) do not
	 * execute the real AGB IRQ dispatcher; their trampoline fetches the
	 * handler address from the LAST WORD of a work-RAM region. devkitARM
	 * honors the same contract (IntrMain pointer at 0x02FFFFFC). Write it
	 * into both candidate slots so the ROM works with real BIOS, HLE BIOS,
	 * and the direct 0x03000018 vector alike. */
	ldr	r0, =irq_entry
	ldr	r1, =0x02FFFFFC
	str	r0, [r1]
	ldr	r1, =0x03007FFC		/* note: SYS stack top stays below this */
	str	r0, [r1]

	/* wait states: NS=1 (2S 1N), SROM=2, prefetch ON. Prefetch is the
	 * whole ballgame for XIP weight reads: the matvec loop streams the
	 * int8 rows sequentially, and with prefetch armed a 32-bit ROM line
	 * costs one access instead of two+ (miss penalty only on jumps).
	 * Safe for any 32MHz 32Mbit-equivalent flash cart. (This store used
	 * to be 0x4D00 while the comment claimed prefetch -- bit 6 was
	 * never actually set.) */
	ldr	r0, =0x04000204
	ldr	r1, =0x4F00
	strh	r1, [r0]

	/* unmask CPSR.I (MSR form); REG_IME still gates interrupts until the
	 * C side arms them */
	msr	cpsr_c, #0x1F | 0x40	/* SYS mode, IRQ enabled, FIQ masked */

	bl	main
hang:
	b	hang

	.section .iwram
	.align 2
	.hidden	hang_iwram
hang_iwram:
	b	hang_iwram

	/* ---- IRQ dispatcher (ARMv4T, period-correct) -----------------------
	 * ARM7TDMI has NO cps/srs/rfe (ARMv5 idioms; binutils rightly refuses
	 * them). Classic pattern instead: stash the return link and SPSR in
	 * IRQ-banked r8/r9 (invisible to the interrupted program; FIQ is
	 * masked so they can't be clobbered), MSR-switch to system mode with
	 * interrupts masked, save the caller-saved registers INCLUDING lr
	 * (the interrupted program's lr is scratch and we are about to bl),
	 * call the C dispatcher, then return via `movs pc, lr` in IRQ mode,
	 * which restores CPSR from the SPSR we wrote back. */
	.section .iwram
	.align 2
	.global	irq_entry
irq_entry:
	/* r8-r12 are NOT banked in IRQ mode (only FIQ banks them) -- stashing
	 * the link/status there and calling C in SYS mode hands the C compiler
	 * a license to shred them (it did). Private state goes on the IRQ
	 * stack instead, popped last, before the mode-dependent return.
	 * lr as a contract marker:
	 *   - mGBA hleBios irqBase: lr = 0x00000194, the stub's OWN epilogue
	 *     address, stub frame ({r0-r3,r12,lr}) still on the IRQ stack.
	 *   - direct vector [0x03000018]: lr = interrupted PC + 4, no frame. */
	push	{r8, r9, lr}		/* private stash, IRQ-banked stack */
	mrs	r9, spsr
	mov	r8, lr
	msr	cpsr_c, #0x1F | 0xC0	/* system mode, IRQ+FIQ masked */
	push	{r0-r3, r12, lr}		/* interrupted scratch, incl. user lr */
	ldr	r1, =0x04000202		/* REG_IF (mCore halfword map: 0x200 IE,
	                         * 0x202 IF, 0x204 WAITCNT, 0x208 IME). MUST be
	                         * halfword: a 32-bit store here is rounded down
	                         * to 0x200 by GBAStore32, so the latch value
	                         * lands in IE -- the enable register then
	                         * oscillates to whatever bit just fired and
	                         * roughly half of all timer0 IRQs vanish (the
	                         * progress clock ran at 3.6 kHz, playback
	                         * stretched 2x, DMA overran the FIFO). */
	ldrh	r0, [r1]
	strh	r0, [r1]			/* write-1-clear acknowledged */
	push	{r0}
	bl	irq_handler			/* C: void irq_handler(uint32_t) */
	add	r13, r13, #4		/* discard latch value */
	pop	{r0-r3, r12, lr}		/* restore interrupted scratch */
	msr	cpsr_c, #0x92 | 0xC0	/* back to IRQ mode, masked */
	ldmfd	sp!, {r8, r9, lr}	/* user's real r8/r9 + the contract link */
	cmp	lr, #0x400
	blo	hle_return
	sub	lr, lr, #4		/* direct vector: undo the ARM +8 skew */
	msr	spsr_cxsf, r9
	movs	pc, lr				/* CPSR <= SPSR: exception return */
hle_return:
	/* Complete the HLE stub's epilogue: IRQ SP still points exactly at its
	 * frame (our frames all lived above it). Popping restores the
	 * interrupted scratch AND the true return link the stub saved before
	 * overwriting lr with 0x194. `subs pc, lr, #4` in IRQ mode moves
	 * SPSR -> CPSR: mode + masks restored, PC home. */
	ldmfd	sp!, {r0-r3, r12, lr}
	subs	pc, lr, #4

