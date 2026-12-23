/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * sound.c -- implementation notes:
 *
 * Rate math: 24000/32768 = 0.732421875 EXACTLY, and 0.732421875 * 65536 =
 * 48000. The resampler advances a Q16 read position by a constant 48000 per
 * output sample -- no division, no drift. Per output sample: one Q16 add,
 * one shift, a two-entry s16 cache, an integer lerp.
 *
 * DMA shape: timer0 at 32768 Hz serves as BOTH the DAC clock (FIFO A,
 * timer0-clocked, pops 1 sample per overflow) and the DMA1 (sound) trigger. Each
 * trigger moves ONE BYTE into FIFO A (CNT_H bits 27-26 = 10 selects 8-bit
 * transfers: one push, one sample) so push and pop rates are equal and the
 * 16-byte FIFO never drifts. DMA runs in repeat mode with count = block
 * size; snd_irq() re-points SAD at every block boundary -- a ready buffer or
 * a pre-filled silence buffer -- and counts consumption.
 */
#include "gba.h"
#include "sound.h"
#include <string.h>

#define SND_BLOCK 8192 /* output bytes per DMA block (~0.25 s @ 32768 Hz) */

#define ST_FILL 0
#define ST_READY 1
#define ST_PLAYING 2

/* DMA buffers ride in IWRAM: zero wait states for the FIFO pump, and the
 * silence block MUST be data (not const) -- a const designated-init here
 * got placed in .rodata next to the linker glue stubs, and the FIFO
 * obediently streamed linker stubs and model weights as audio. */
static unsigned char snd_block[2][SND_BLOCK];
static unsigned char snd_silent[SND_BLOCK];

static volatile unsigned char snd_state[2];
static volatile int snd_play;            /* -1: silence block is current */
static volatile unsigned snd_consumed_v; /* samples popped by the DAC */
static unsigned snd_total;               /* bytes enqueued by producer */
static int snd_fill_idx;                 /* producer block */
static int snd_fill_off;
static int snd_alt;                      /* candidate picker during silence */

/* resampler stream state */
static unsigned snd_ph;   /* Q16 read position, virtual stream coordinates */
static short snd_prev;    /* last input sample of previous chunk, s16 */

static inline short cvt(float v) {
	int s = (int)(v * 32767.0f);
	if (s > 32767) s = 32767;
	if (s < -32768) s = -32768;
	return (short)s;
}

__attribute__((section(".iwram")))
void snd_irq(void) {
	snd_consumed_v += SND_BLOCK;
	if (snd_play >= 0) {
		snd_state[snd_play] = ST_FILL;
		int cand = snd_play ^ 1;
		if (snd_state[cand] == ST_READY) {
			snd_state[cand] = ST_PLAYING;
			REG_DMA1SAD = (unsigned)snd_block[cand];
			snd_play = cand;
		} else {
			REG_DMA1SAD = (unsigned)snd_silent;
			snd_play = -1;
		}
	} else {
		/* during silence: take whichever block armed first */
		int c0 = snd_alt, c1 = snd_alt ^ 1;
		if (snd_state[c0] == ST_READY) {
			snd_state[c0] = ST_PLAYING;
			REG_DMA1SAD = (unsigned)snd_block[c0];
			snd_play = c0;
		} else if (snd_state[c1] == ST_READY) {
			snd_state[c1] = ST_PLAYING;
			REG_DMA1SAD = (unsigned)snd_block[c1];
			snd_play = c1;
		}
		snd_alt ^= 1;
	}
}

void snd_init(void) {
	memset(snd_silent, 0x80, sizeof(snd_silent)); /* signed silence */
	REG_SOUNDBIAS = 0x0600;
	/* master enable FIRST: mGBA mangles SOUNDCNT_H writes that arrive
	 * while the audio block is powered down (observed: bit 11 dropped). */
	REG_SOUNDCNT_X = SND_ENABLE;
	REG_SOUNDBIAS = 0x0600;
	REG_SOUNDCNT_H = SND_DMA_A_TIMER0 | SND_DMA_A_100 |
	                 SND_DMA_A_LEFT | SND_DMA_A_RIGHT | SND_FIFO_A_ENABLE;

	REG_TM0CNT_L = (short)(65536 - 32768); /* DAC clock, no IRQ */
	REG_TM0CNT_H = TM_ENABLE | TM_PRESC_1;

	snd_reset();
}

void snd_reset(void) {
	snd_state[0] = snd_state[1] = ST_FILL;
	snd_play = -1;
	snd_consumed_v = 0;
	snd_total = 0;
	snd_fill_idx = 0;
	snd_fill_off = 0;
	snd_alt = 0;
	snd_ph = 0;
	snd_prev = 0;

	/* arm the sound DMA (channel 1 = FIFO A in hardware; DMA3 special-
	 * start is NDS folklore and silently discarded by mGBA's DMA_TIMING_
	 * CUSTOM switch) on the silence block BEFORE the FIFO runs. In FIFO
	 * mode the unit is hardware-forced to 8-bit (bit 26 stays 0), repeat
	 * reloads the block count, start=3 + FIFO dest = timer0-clocked; SAD
	 * is re-pointed by snd_irq at every block boundary. */
	/* one 32-bit CNT write: count in the low half, control in the high */
	REG_DMA1SAD = (unsigned)snd_silent;
	REG_DMA1DAM = (unsigned)&REG_FIFO_A;
	REG_DMA1CNT = (unsigned)SND_BLOCK |
	              (unsigned)(DMA_REPEAT | DMA_START_SPECIAL | DMA_8BIT |
	                         DMA_IRQ | DMA_ENABLE);
}

unsigned snd_consumed(void) { return snd_consumed_v; }

__attribute__((section(".iwram")))
static void snd_put(unsigned char v) {
	snd_block[snd_fill_idx][snd_fill_off++] = v;
	if (snd_fill_off == SND_BLOCK) {
		snd_total += SND_BLOCK;
		snd_state[snd_fill_idx] = ST_READY;
		/* move to the other block; wait until snd_irq marks it free */
		snd_fill_idx ^= 1;
		snd_fill_off = 0;
		while (snd_state[snd_fill_idx] != ST_FILL) { /* IRQ-driven */ }
	}
}

__attribute__((section(".iwram")))
void snd_write_float(const float *in, int n) {
	if (n <= 0) return;
	/* Virtual input stream: index 0 = snd_prev (last sample of the previous
	 * chunk), index k>=1 = in[k-1]. Outputs are produced whenever their
	 * bracketing pair exists, so the state carried across chunks is just
	 * (prev, ph - n<<16) -- seamless at chunk boundaries. */
	unsigned ph = snd_ph;
	short prev = snd_prev;

	/* two-entry virtual cache: pair lookups are non-decreasing in k */
	int ci_a = -1, ci_b = -1;
	short cv_a = 0, cv_b = 0;

	for (int i = 1; i <= n; i++) { /* i: newest available virtual index */
		while (ph < (unsigned)i << 16) {
			unsigned k = ph >> 16;          /* left index of the pair */
			short a, b;
			if ((int)k == ci_a) a = cv_a;
			else if ((int)k == ci_b) a = cv_b;
			else { a = (k == 0) ? prev : cvt(in[k - 1]);
			       ci_a = ci_b; cv_a = cv_b; ci_b = (int)k; cv_b = a; }
			unsigned k1 = k + 1;
			if ((int)k1 == ci_a) b = cv_a;
			else if ((int)k1 == ci_b) b = cv_b;
			else { b = ((int)k1 == i - 1) ? cvt(in[i - 1]) : cvt(in[k1 - 1]);
			       /* k1 <= i guaranteed by the while condition */
			       ci_a = ci_b; cv_a = cv_b; ci_b = (int)k1; cv_b = b; }

			unsigned frac = ph & 0xFFFFu;
			int out = a + (int)(((long)(b - a) * (long)frac) >> 16);
			snd_put((unsigned char)((out >> 8) + 128));
			ph += 48000u;
		}
	}
	snd_prev = cvt(in[n - 1]);
	snd_ph = ph - ((unsigned)n << 16); /* remainder carried to next chunk */
}

void snd_flush(void) {
	while (snd_fill_off < SND_BLOCK) /* pad the tail block with silence */
		snd_block[snd_fill_idx][snd_fill_off++] = 0x80;
	snd_total += SND_BLOCK;
	snd_state[snd_fill_idx] = ST_READY;
	snd_fill_idx ^= 1;
	snd_fill_off = 0;
	while (snd_consumed_v < snd_total + 32) { /* drain: FIFO depth margin */ }
}
