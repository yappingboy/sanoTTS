/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * sound.c -- render-then-playback engine (see sound.h for WHY).
 *
 * Transport (settled after reading mCore's audio.c/dma.c/timer.c, the
 * pattch-openclaw/gba-sound-player clock ruling, and empirical probes):
 *
 *  - HARDWARE TRUTH: the FIFO DAC consumes one byte every 512 cycles --
 *    a fixed 32768 B/s -- no matter what any timer thinks. A word of
 *    FOUR CONSECUTIVE samples therefore plays 4x fast-forward on real
 *    hardware (this was the "angry bees": chipmunk speed, confirmed by
 *    the reference player's clock profile c32768 = 2^24/512, measured
 *    on two GBA units). The hardware-correct buffer holds each pcm
 *    sample REPLICATED FOUR TIMES (word = cccc, GBATEK hold): content
 *    rate = 32768/4 = 8192 Hz. The timer refills 4 bytes per tick at
 *    the DAC's own 32768 Hz -- the reference player's cadence too --
 *    so the FIFO never gaps and hardware flow control absorbs it.
 *  - mCORE TRUTH: pops one FIFO ENTRY per timer0 overflow and injects
 *    one fresh byte per tick into its 256-slot ring (audio.c). At the
 *    32768 Hz timer every ring slot is fresh -- no stale replay -- and
 *    content advances at 32768/4 = 8192 Hz there too. Same buffer, same
 *    rate, both cores.
 *  - The 1.024x wrinkle: content is rendered at 8000 Hz (FIR 3:1 from
 *    24k) but played at 8192 Hz on both cores -- 1.024x fast, +41
 *    cents. The GBA FIFO has exactly one clock per replication factor;
 *    32768/4 = 8192 is the closest to 8000. Documented, not hidden
 *    (the reference repo's Q14 pitch ruling says the same).
 *  - CPU-written FIFO pumping (timer2 IRQ) was tried and REJECTED: mCore
 *    ignores byte/halfword FIFO writes entirely (io.c dispatch), and a
 *    u32 pump at the pop rate is a same-rate phase race -- measured tone
 *    237 Hz instead of 200 Hz from overwrite drops. DMA is immune.
 *  - DMA IRQ fires per 4-entry chunk (dma.c completion path runs after
 *    every re-armed chunk), which doubles as the progress counter --
 *    with cccc words that is 4 samples per IRQ. SAD mid-stream writes
 *    are ignored (nextSource latches only at enable), so the ping-pong
 *    halves are swapped by a full disable/re-enable -- sub-microsecond
 *    in a busy loop, invisible behind the 16-entry FIFO.
 *
 * Pipeline:
 *   render:  float s16 @24k --[x2 gain]--> FIR [1,2,1]/4 (exact 3:1)
 *            --> pcm byte --> 4-bit mu-law nibble --> cart SRAM (0x0E000000)
 *   play:    nibbles expanded (DEC) to cccc FIFO words in ping-pong
 *            IWRAM buffers, DMA1 (FIFO mode, 32-bit, repeat, IRQ) feeds
 *            4 words per timer0 overflow; timer0 runs at the DAC's own
 *            32768 Hz so every mixer slot gets a fresh byte (no stale
 *            replay on mCore, no FIFO gap on hardware). Content rate
 *            32768/4 = 8192 Hz on both cores.
 */
#include "gba.h"
#include "sound.h"
#include <string.h>

#define PB_SRAM   ((volatile unsigned char *)0x0E000000) /* 32 KiB, autodefect */
#define PB_BYTES  32768u
#define PB_NIBS   (PB_BYTES * 2)

#ifndef TM_RELOAD
#define TM_RELOAD 512u /* 512 cycles/tick at 16.777216 MHz = 32768 Hz --
	                     * the DAC's own drain rate and the exact timer
	                     * the reference player uses (TM1_RELOAD = -CHUNK
	                     * with CHUNK=512 samples at c32768). Each tick
	                     * refills 4 identical bytes (cccc): content rate
	                     * is 32768/4 = 8192 Hz on BOTH cores -- hardware
	                     * by drain, mCore by pop (one fresh byte/tick).
	                     * Slower timers starve mCore's ring (stale-slot
	                     * replay, measured 0.31 samples/tick at 8192). */
#endif

/* Ping-pong playback halves as FIFO WORDS: one pcm sample per u32, the
 * cccc replication the hardware DAC needs (see header). Walk telemetry
 * confirms the mCore push shape: 512 IRQs for a 2048-word half = 512
 * re-arm chunks of 4 entries. PB_HALF_W words = PB_HALF_W samples:
 * 2560 samples = 0.3125 s per half; plain .bss lands in IWRAM anyway. */
#define PB_HALF_W  2560u
#define PB_HALF_S  PB_HALF_W
#define PB_SAMPLES_PER_IRQ 4u /* one re-arm chunk = 4 entries = 4 samples */
static unsigned pb_half[2][PB_HALF_W] __attribute__((aligned(32)));

/* render state */
static unsigned pb_wp;                   /* nibbles stored */
static unsigned pb_lo;                   /* pending low nibble */
static int pb_ovf;
static unsigned rn_cnt;                  /* global input sample count */
static short r0, r1, r2;                 /* input ring: x[g-2], x[g-1], x[g] */

/* play state */
static volatile unsigned dma_chunks;     /* DMA chunk IRQs on current half */
static volatile unsigned snd_consumed_v; /* samples played since boot      */

/* Flash-cart / loader save-type hint: carts and emulators that string-scan
 * the ROM map 0x0E000000 as 32 KiB SRAM when they see this. mCore also
 * autodefects on first access, so the emulator path never depends on it. */
__attribute__((used)) const char snd_sram_hint[] = "SRAM PASSWORD";

/* 4-bit mu-law decode: pcm byte per nibble (0..7 = +, 8..15 = -) */
static const unsigned char DEC[16] = {
	0x80, 0x86, 0x8C, 0x98, 0xAC, 0xC8, 0xE4, 0xFE,
	0x80, 0x7A, 0x74, 0x68, 0x54, 0x38, 0x1C, 0x02,
};
/* pcm byte -> nibble, built at init from DEC (nearest center) */
static unsigned char ENC[256];

static void enc_init(void) {
	for (int lvl = 0; lvl < 256; lvl++) {
		int best = 0, be = 0x7FFFFFFF;
		for (int n = 0; n < 16; n++) {
			int d = DEC[n] - lvl;
			if (d < 0) d = -d;
			if (d < be) { be = d; best = n; }
		}
		ENC[lvl] = (unsigned char)best;
	}
}

__attribute__((section(".iwram")))
void snd_dma_irq(void) {
	++dma_chunks; /* one 4-entry chunk reached the FIFO */
}

/* Arm FIFO DMA over one half-buffer (PB_HALF_W words), IRQ per chunk.
 * Full disable->enable edge is required: mCore latches DMA source only
 * at start, and FIFO mode is detected by the destination. REPEAT keeps
 * SAD reloading per chunk; per-half swaps re-arm with a fresh edge. */
static void dbg_content_take(int h);

__attribute__((section(".iwram")))
static void arm_half(int h) {
	REG_DMA1CNT = 0;
	REG_DMA1SAD = (unsigned)pb_half[h];
	REG_DMA1DAM = 0x040000A0u; /* Sound A FIFO */
	REG_DMA1CNT = DMA_ENABLE | DMA_IRQ | DMA_REPEAT | DMA_32BIT |
	              DMA_START_SPECIAL | (1u << 21) /* dest fixed */ |
	              2560u; /* count is nominal: every re-arm overrides
	                     * nextCount to 4 entries (audio.c); nonzero keeps
	                     * the event loop servicing the channel, and on
	                     * RETAIL this field is the real entry budget --
	                     * same value, right reason. */
	dma_chunks = 0;
}

void snd_init(void) {
	enc_init();
	/* SOUNDBIAS 0x8200 = BIOS default (bit9 fast-amp ON, initial code
	 * 0x200). Writing 0x0600 -- as this file used to -- zeroes bits
	 * 15:14, and mCore DERIVES ITS ENTIRE DAC RING FROM THEM:
	 *   sampleInterval = 0x200 >> resolution;  maxSample = 2 << resolution
	 * With resolution 0 the "ring" is 2 slots and the mixer consumes
	 * slot 0 -- which FIFO writes never touch (pops stamp the TOP slots
	 * only): half the output stream is stale forever. That was the
	 * "angry bees" the listener heard in mGBA -- not the packing, not
	 * the timer. Retail games leave 0x8200; so do we. */
	REG_SOUNDBIAS = (short)0x8200;
	/* master enable FIRST: mGBA mangles SOUNDCNT_H writes that arrive
	 * while the audio block is powered down (observed: bits dropped). */
	REG_SOUNDCNT_X = SND_ENABLE;
	REG_SOUNDBIAS = (short)0x8200;
	REG_SOUNDCNT_H = SND_DMA_A_TIMER0 | SND_DMA_A_100 |
	                 SND_DMA_A_LEFT | SND_DMA_A_RIGHT;

	/* timer0 at 32768 Hz -- the DAC's own cadence, matching the
	 * reference player (TM reload = -512). Hardware drains 32768 B/s
	 * and cccc words make that 8192 content samples/s; mCore pops one
	 * fresh byte per tick into the ring. (First bee round: reload
	 * 65536-32768 ran timer0 at 512 Hz -- a 64x slow-motion stretch.) */
	REG_TM0CNT_L = (short)(65536 - TM_RELOAD);
	REG_TM0CNT_H = TM_ENABLE | TM_PRESC_1;

	snd_render_reset();
}

void snd_render_reset(void) {
	pb_wp = 0;
	pb_lo = 0;
	pb_ovf = 0;
	rn_cnt = 0;
	r0 = r1 = r2 = 0;
}

int snd_overflow(void) { return pb_ovf; }

__attribute__((section(".iwram")))
static inline void pb_put_nib(unsigned nib) {
	if (pb_wp + 2 > PB_NIBS) { pb_ovf = 1; return; }
	if (pb_wp & 1) {
		PB_SRAM[pb_wp >> 1] = (unsigned char)(pb_lo | (nib << 4));
	} else {
		pb_lo = nib;
	}
	++pb_wp;
}

__attribute__((section(".iwram")))
void snd_render_write(const float *in, int n) {
	for (int i = 0; i < n; i++) {
		int v = (int)(in[i] * 65534.0f); /* gain x2 (fixture audio peaks 0.31) */
		if (v > 32767) v = 32767;
		if (v < -32768) v = -32768;
		r0 = r1; r1 = r2; r2 = (short)v;
		unsigned g = rn_cnt++; /* index of the sample just pushed */
		if (g >= 1 && (g % 3u) == 1u) {
			/* center = x[g-1] = r1; exact 3:1 decimation with [1,2,1]/4
			 * whose null sits exactly at 4 kHz (out Nyquist); g==1
			 * clamps the missing left tap. */
			int left = (g == 1) ? r1 : r0;
			short y = (short)((left + 2 * (int)r1 + (int)r2 + 2) >> 2);
			pb_put_nib(ENC[(unsigned)((y >> 8) + 128)]);
		}
	}
}

/* Expand nibbles [i0, i0+n) into FIFO words at dst (n <= PB_HALF_S).
 * THE MODEL (hardware + mCore, see header):
 *   - the DAC consumes one byte every 512 cycles (32768 B/s) -- GBATEK,
 *     and the reference player's measured clock (2^24/512, two units);
 *   - so a word holds ONE sample replicated FOUR TIMES (cccc): content
 *     runs at 32768/4 = 8192 Hz with the timer refilling 4 B/tick;
 *   - mCore pops one entry per timer overflow and injects one fresh
 *     byte per pop: at the same 8192 Hz timer it advances one sample
 *     per tick -- the same buffer, the same rate, both cores;
 *   - int8 of the offset-binary pcm byte is exactly centered (0x80 ->
 *     0). Wrong guesses, all measured in dumps: four CONSECUTIVE bytes
 *     per word played 4x fast on hardware (the "angry bees"); int16-
 *     valued words truncate to (c-128)<<6 mod 256 = full-energy noise
 *     (2809 distinct dump levels instead of 15 -- the spk6/spk7
 *     fingerprint). */
__attribute__((section(".iwram")))
static void expand_nibs(unsigned i0, unsigned n, unsigned *dst) {
	for (unsigned i = 0; i < n; i++) {
		unsigned k = i0 + i;
		unsigned c = 0x80;
		if (k < pb_wp) {
			unsigned b = PB_SRAM[k >> 1];
			unsigned nib = (k & 1) ? (b >> 4) : (b & 0xF);
			c = DEC[nib];
		}
		dst[i] = c * 0x01010101u;
	}
}

/* Optional HUD hook (ROM sets it; we are IWRAM so calls go through a
 * pointer). Fired at play start and after every staged half. */
void (*snd_play_hook)(unsigned done, unsigned total);

void snd_play_all(void) {
	unsigned nibs = pb_wp;
	if (!nibs) return;
	unsigned total = ((nibs + PB_SAMPLES_PER_IRQ - 1) / PB_SAMPLES_PER_IRQ) * PB_SAMPLES_PER_IRQ;

	int h = 0;
	unsigned i = 0;
	expand_nibs(0, PB_HALF_S, pb_half[0]); /* pads with silence */
	dbg_content_take(0);
	arm_half(0);
	if (snd_play_hook) snd_play_hook(0, nibs);

	while (i < total) {
		unsigned remain = total - i;
		unsigned s = (remain < PB_HALF_S) ? remain : PB_HALF_S;

		/* stage the other half with what is left while this one plays */
		if (i + s < total) {
			unsigned rem2 = total - i - s;
			expand_nibs(i + s, (rem2 < PB_HALF_S) ? rem2 : PB_HALF_S,
			            pb_half[h ^ 1]);
		}
		while (dma_chunks < s / PB_SAMPLES_PER_IRQ) { /* IRQ-driven progress */ }
		snd_consumed_v += s;
		if (snd_play_hook) {
			unsigned d = (snd_consumed_v > nibs) ? nibs : snd_consumed_v;
			snd_play_hook(d, nibs);
		}
		i += s;
		if (i >= total) break;
		h ^= 1;
		arm_half(h);
	}
	REG_DMA1CNT = 0;
}

unsigned snd_consumed(void) { return snd_consumed_v; }

/* Load pre-rendered nibbles straight into the SRAM buffer (baked-audio
 * path: demo playback on-device with zero synth wait). Returns nibble
 * count stored (0x80-padded overflow is refused, not truncated). */
unsigned snd_load_nibbles(const unsigned char *src, unsigned nbytes) {
	if (nbytes > PB_BYTES) return 0;
	snd_render_reset();
	for (unsigned i = 0; i < nbytes; i++) PB_SRAM[i] = src[i];
	pb_wp = nbytes * 2u;
	return pb_wp;
}

unsigned snd_dbg_chunks(void) { return dma_chunks; }

/* Content assertion: after each expand, checksum the NEXT-to-play half
 * (first 64 words + nibble count + SRAM head) so the ROM itself vouches
 * for what it queued, independent of any emulator-side tap. */
static unsigned dbg_sum, dbg_sram0, dbg_nibs;
unsigned snd_dbg_content(unsigned *sram0, unsigned *nibs) {
	*sram0 = dbg_sram0; *nibs = dbg_nibs; return dbg_sum;
}

static void dbg_content_take(int h) {
	unsigned s = 0;
	for (unsigned i = 0; i < 64u; i++) s += pb_half[h][i];
	dbg_sum = s;
	dbg_sram0 = (unsigned)(PB_SRAM[0] | (PB_SRAM[1] << 8) |
	                       (PB_SRAM[2] << 16) | (PB_SRAM[3] << 24));
	dbg_nibs = pb_wp;
}

#ifdef SNT_GBA_PROBE
volatile unsigned pump_direct;
extern unsigned char probe_pat[512];
/* Must be called AFTER REG_IME=1: snd_play_all busy-waits on IRQs. */
void snd_probe_run(void) {
	/* 2.5 s staircase: all 16 DEC levels, 200 samples each = 40.96 Hz
	 * fundamental at 8192 Hz. Dump cycle time distinguishes every
	 * competing drain-clock hypothesis (2x/4x/8x stretch, 2.62x). */
	for (unsigned k = 0; k < 16u * 200u; k++)
		pb_put_nib(ENC[DEC[(k / 200u) & 15u]]);
	snd_play_all();
	snd_render_reset();
}
#endif
