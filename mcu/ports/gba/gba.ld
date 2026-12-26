/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * gba.ld -- Game Boy Advance memory map for the sanoTTS port.
 *
 *   ROM   0x08000000  32 MB : code + rodata + int8 weight blobs (XIP)
 *   IWRAM 0x03000000  32 KB : globals, .bss statics, stacks, hot code
 *   EWRAM 0x02000000 252 KB : inference arena + audio buffers (NOLOAD)
 *   DBG   0x0203F000   4 KB : fixed-address debug mirror scraped headless
 *
 * The EWRAM regions are NOLOAD: they are scratch, never initialized, and
 * the arena peak measured on host (171 KB, golden fixture) sizes them.
 * The DBG region is a fixed address on purpose: the mGBA Lua harness reads
 * results out of it without parsing symbols.
 */
ENTRY(_start)

MEMORY {
	ROM   : ORIGIN = 0x08000000, LENGTH = 32M
	IWRAM : ORIGIN = 0x03000000, LENGTH = 32K
	EWRAM : ORIGIN = 0x02000000, LENGTH = 254K
	DBG   : ORIGIN = 0x0203F800, LENGTH = 2K
}

SECTIONS {
	. = 0x08000000;

	.text : {
		*(.romhead)            /* 0x00 branch + 0xC0 vector stubs */
		KEEP(*(.romhead))
		/* EXCLUDE_FILE is load-bearing, not cosmetic: ld assigns input
		 * sections to the FIRST output section whose pattern matches,
		 * so this catch-all must not name the objects the .iwram /
		 * .ewram_code rules below lift into RAM. (The .text.NAME
		 * spellings come from -ffunction-sections; matching only
		 * ".text" there lifted nothing -- the matvec ran XIP from ROM
		 * for the entire life of this port. Caught with nm.) */
		EXCLUDE_FILE (*snt_kernels_ref.o *snt_nano.o \
		              *_arm_mulsf3.o *_arm_addsubsf3.o *_arm_muldivsf3.o \
		              *_arm_cmpsf2.o *_arm_negsf2.o *_arm_fixsfsi.o \
		              *_arm_fixunssfsi.o *_arm_unordsf2.o) *(.text .text.*)
	} >ROM

	.rodata : ALIGN(4) {
		*(.rodata .rodata.*)
		*(.ARM.exidx* .gnu.linkonce.armexidx.*)
	} >ROM

	/* exception vectors that actually execute: VMA is exactly the hardware
	 * vector address; the BIOS-copied ROM table gets overwritten by the
	 * .iwram load in crt0. KEEP: nothing references these from C. */
	.vectors : AT(ADDR(.rodata) + SIZEOF(.rodata)) ALIGN(4) {
		KEEP(*(.vectors))
	} >IWRAM

	/* hot code: DMA block swap, IRQ path, reference matvec kernels.
	 * Copied to IWRAM by crt0; the kernels object is pulled in by name
	 * because we cannot annotate a vendored repo file. Pair with the
	 * EXCLUDE_FILE in .text above, and NOTE the .text.* spellings --
	 * -ffunction-sections means plain ".text" matches nothing there. */
	.iwram : AT(LOADADDR(.vectors) + SIZEOF(.vectors)) ALIGN(4) {
		__iwram_start = .;
		*(.iwram .iwram.*)
		*snt_kernels_ref.o(.text .text.* .rodata .rodata.*)
		/* soft-float helpers, extracted from libgcc by Makefile.gba: the
		 * frame loop calls one per float OPERATION, so the ROM prefetch
		 * miss at helper entry was paid thousands of times per frame.
		 * Relocation only -- identical code, identical rounding. */
		*_arm_mulsf3.o(.text .text.*)
		*_arm_addsubsf3.o(.text .text.*)
		*_arm_muldivsf3.o(.text .text.*)
		*_arm_cmpsf2.o(.text .text.*)
		*_arm_negsf2.o(.text .text.*)
		*_arm_fixsfsi.o(.text .text.*)
		*_arm_fixunssfsi.o(.text .text.*)
		*_arm_unordsf2.o(.text .text.*)
		. = ALIGN(4);
		__iwram_end = .;
	} >IWRAM

	/* the inference runtime lift (ROM -> EWRAM at boot) is BUDGET-REJECTED:
	 * arena peak 171,008 B + nano statics 83.5 K + stream buffer leave ~2.5 K
	 * free, and even the single hottest function (.text.snt_nano_synthesize,
	 * 17.4 K with switch tables) overflows. The word-copy in crt0 and the
	 * __ewram_code_* symbols stay wired for the day the arena shrinks;
	 * an empty section copies nothing. See README Known limits. */
	.ewram_code : AT(LOADADDR(.iwram) + SIZEOF(.iwram)) ALIGN(4) {
		__ewram_code_start = .;
		. = ALIGN(4);
		__ewram_code_end = .;
	} >EWRAM

	/* globals: copied to IWRAM by crt0 */
	.data : AT(LOADADDR(.ewram_code) + SIZEOF(.ewram_code)) ALIGN(4) {
		__data_start = .;
		*(.data .data.*)
		*(.got .got.plt)
		. = ALIGN(4);
		__data_end = .;
	} >IWRAM

	/* inference arena + vendored runtime scratch: NOLOAD scratch.
	 * IMPORTANT: this section must precede .bss in the script -- sections
	 * consume input in script order, and the snt_nano.o patterns here
	 * (per-frame static buffers, ~74 KB: iSTFT ring, filter memories,
	 * LUTs) must claim them before IWRAM's .bss wildcard does. EWRAM
	 * costs one wait state on hot loads, the only feasible trade. */
	.ewram (NOLOAD) : ALIGN(32) {
		__ewram_bss_start = .;
		*snt_nano.o(.bss .bss.* .gnu.linkonce.b.*)
		__ewram_bss_end = .;
		*(.ewram .ewram.*)
	} >EWRAM

	.bss (NOLOAD) : ALIGN(8) {
		__bss_start = .;
		*(.bss .bss.*)
		*(COMMON)
		. = ALIGN(8);
		__bss_end = .;
	} >IWRAM

	ASSERT(__bss_end <= 0x03006800,
	       "IWRAM overflow: .bss collides with mode stacks")

	ASSERT(__ewram_code_end <= __ewram_bss_start,
	       "EWRAM overflow: lifted runtime collides with arena/statics")

	.dbg (NOLOAD) : ALIGN(4) {
		*(.dbg .dbg.*)
	} >DBG

	_end = .;
}

/* crt0 copy-source addresses (ROM-side of the IWRAM images) */
__data_lma = LOADADDR(.data);
__iwram_lma = LOADADDR(.iwram);
__ewram_code_lma = LOADADDR(.ewram_code);

/* stacks pinned at the top of IWRAM (crt0 initializes banked SPs).
 * The system stack stops 64 bytes below the top: 0x03007FFC is the HLE-BIOS
 * IRQ handler slot and must survive any push. */
__stack_fiq_top = 0x03006C00;
__stack_irq_top = 0x03007000;
__stack_svc_top = 0x03007FC0;
