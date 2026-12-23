/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * snt_port_gba.c -- the Game Boy Advance implementation of snt_port.h.
 *
 * Kernels: the vendored scalar reference kernels define the exact integer
 * semantics every port must reproduce, and snt_weights_resident() from that
 * file returns 1 for flat-memory machines -- on the GBA all cartridge ROM is
 * pointer-readable (XIP), so no weight staging happens and the arena is left
 * for activations. The kernels themselves are linker-relocated into IWRAM
 * (see gba.ld), which is a pure speed decision, not a semantic one.
 *
 * Clock: timer1 free-runs at 16.777216 MHz (= 2^24 Hz) with an overflow IRQ
 * extending the count to 64 bits. 62499/2^20 approximates 1e6/2^24 with
 * 8e-6 relative error -- profiling only, per the port contract.
 */
#include "gba.h"
#include "snt_port.h"

/* overflow chunks of the 16-bit timer1 counter */
static volatile uint32_t g_timer1_ovf;

/* called from the IWRAM IRQ dispatcher: must itself be IWRAM-resident
 * (BL range does not reach ROM from 0x03000000) */
__attribute__((section(".iwram")))
void snt_port_timer1_irq(void) { g_timer1_ovf++; }

void snt_port_clock_start(void) {
	g_timer1_ovf = 0;
	REG_TM1CNT_L = 0;                    /* counts up from 0 */
	REG_TM1CNT_H = TM_ENABLE | TM_IRQ | TM_PRESC_1;
}

int64_t snt_now_us(void) {
	/* hi/lo snapshot must be atomic against the overflow IRQ */
	uint16_t im = REG_IME;
	REG_IME = 0;
	uint32_t hi = g_timer1_ovf;
	uint32_t lo = REG_TM1CNT_L;
	REG_IME = im;

	uint64_t ticks = ((uint64_t)hi << 16) | lo;
	return (int64_t)((ticks * 62499ULL) >> 20);
}

/* single-core machine: serial execution is the correct parallelism */
void snt_par_run(snt_par_fn f, int n, void *ctx) { f(0, n, ctx); }

int snt_scratch_id(void) { return 0; }
