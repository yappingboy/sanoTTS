/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * sound.c -- render-then-playback engine (see sound.h for WHY).
 *
 * Transport (settled after reading mCore's audio.c/dma.c/timer.c and
 * empirically probing with dedicated ROMs; /tmp/pr*.pcm dumps):
 *
 *  - FIFO DMA IS the mechanism. mCore pops one FIFO ENTRY per timer0
 *    overflow, and re-arms DMA for exactly FOUR entries whenever a pop
 *    finds free > 4 (audio.c GBAAudioSampleFIFO). Push volume is
 *    demand-driven, so pump and drain can never race: the content clock
 *    is timer0 itself -- exact, by construction.
 *  - DAC: entries are uint32 holding FOUR int8 pcm samples (GBATEK
 *    packing, verified for mCore by the MCORE_AUD harness tap): each
 *    timer0 overflow pops one entry and the mixer feeds its bytes to the
 *    int8_t samples[] ring through the >>8 chain, one byte per overflow
 *    -- so the content clock is timer0 exactly (2097 = 8000.58 Hz) and
 *    the same buffer is hardware-correct. Getting this wrong produced
 *    the whole saga: cccc replication = 4x slow motion; int16 words =
 *    byte-truncated noise. Offset binary (0x80 center) under int8 is
 *    exactly centered.
 *  - CPU-written FIFO pumping (timer2 IRQ) was tried and REJECTED: mCore
 *    ignores byte/halfword FIFO writes entirely (io.c dispatch), and a
 *    u32 pump at the pop rate is a same-rate phase race -- measured tone
 *    237 Hz instead of 200 Hz from overwrite drops. DMA is immune.
 *  - DMA IRQ fires per 4-entry chunk (dma.c completion path runs after
 *    every re-armed chunk), which doubles as the progress counter. SAD
 *    mid-stream writes are ignored (nextSource latches only at enable),
 *    so the ping-pong halves are swapped by a full disable/re-enable --
 *    sub-microsecond in a busy loop, invisible behind the 16-entry FIFO.
 *
 * Pipeline:
 *   render:  float s16 @24k --[x2 gain]--> FIR [1,2,1]/4 (exact 3:1)
 *            --> pcm byte --> 4-bit mu-law nibble --> cart SRAM (0x0E000000)
 *   play:    nibbles expanded (DEC) into ping-pong IWRAM word buffers,
 *            DMA1 (FIFO mode, 32-bit, repeat, IRQ) drains them 4 words
 *            per timer0 pop at TM_RELOAD = 16.777216 MHz / 2097
 *            = 8000.58 Hz.
 */
#include "gba.h"
#include "sound.h"
#include <string.h>

#define PB_SRAM   ((volatile unsigned char *)0x0E000000) /* 32 KiB, autodefect */
#define PB_BYTES  32768u
#define PB_NIBS   (PB_BYTES * 2)

#ifndef TM_RELOAD
#define TM_RELOAD 2097 /* 16.777216 MHz / 2097 = 8000.58 Hz */
#endif

/* Ping-pong playback halves as FIFO WORDS: each u32 entry carries FOUR
 * consecutive int8 pcm samples (GBATEK packing; proven for mCore by the
 * MCORE_AUD FIFO tap and the walk-v8 `dma=` telemetry: 512 IRQs for a
 * 2048-word cccc half = 512 re-arm chunks of 4 entries). PB_HALF_W words
 * = 4x samples per half: 2560 words = 10240 samples = 1.28 s, fitting
 * the IWRAM budget between .data/.bss and the mode stacks (ld assert).
 * Plain .bss: it lands in IWRAM anyway (crt0-copied), and a data section
 * attribute here would collide with the .iwram *code* section above. */
#define PB_HALF_W  2560u
#define PB_HALF_S  (PB_HALF_W * 4u)
#define PB_SAMPLES_PER_IRQ 16u /* one re-arm chunk = 4 entries = 16 samples */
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
	REG_SOUNDBIAS = 0x0600;
	/* master enable FIRST: mGBA mangles SOUNDCNT_H writes that arrive
	 * while the audio block is powered down (observed: bits dropped). */
	REG_SOUNDCNT_X = SND_ENABLE;
	REG_SOUNDBIAS = 0x0600;
	REG_SOUNDCNT_H = SND_DMA_A_TIMER0 | SND_DMA_A_100 |
	                 SND_DMA_A_LEFT | SND_DMA_A_RIGHT;

	/* timer0 overflows pop FIFO A -> that IS the 8000.58 Hz content
	 * clock (mCore timer.c -> GBAAudioSampleFIFO; GBATEK agrees).
	 * The streaming-era reload (65536-32768 => 512 Hz) stretched audio
	 * 64x: "angry bees" round one. */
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
 * THE MODEL (internal/gba/audio.h + MCORE_AUD FIFO tap + walk telemetry;
 * every earlier guess cost a round of walks):
 *   - entries are uint32; the mixer ring is int8_t samples[];
 *   - timer0 overflow pops ONE entry; the mixer then feeds its four bytes
 *     to the DAC through the `internalSample >>= 8` chain, one int8 per
 *     overflow: FOUR SAMPLES PER ENTRY, consumed at the timer0 rate;
 *   - so one word packs FOUR consecutive pcm bytes, little-endian first
 *     (GBATEK's own packing -- real hardware pops the same 4 bytes at the
 *     same rate, so this buffer finally plays identically on both);
 *   - int8 reinterpretation of the offset-binary pcm byte is exactly
 *     centered (0x80 -> 0); cccc-replicated words play every sample four
 *     times (measured 4x slow-motion stretch); int16-valued words
 *     truncate to (c-128)<<6 mod 256: full-energy noise (2809 distinct
 *     dump levels instead of 15 -- the spk6/spk7 fingerprint). */
__attribute__((section(".iwram")))
static void expand_nibs(unsigned i0, unsigned n, unsigned *dst) {
	unsigned words = (n + 3u) >> 2;
	for (unsigned w = 0; w < words; w++) {
		unsigned word = 0;
		for (unsigned j = 0; j < 4u; j++) {
			unsigned k = i0 + (w << 2) + j;
			unsigned c = 0x80;
			if (k < pb_wp && k < i0 + n) {
				unsigned b = PB_SRAM[k >> 1];
				unsigned nib = (k & 1) ? (b >> 4) : (b & 0xF);
				c = DEC[nib];
			}
			word |= c << (8u * j);
		}
		dst[w] = word;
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
	/* 2.5 s staircase: all 16 DEC levels, 200 samples each = 40 Hz
	 * fundamental at 8000.58 Hz. Dump cycle time distinguishes every
	 * competing drain-clock hypothesis (2x/4x/8x stretch, 2.62x). */
	for (unsigned k = 0; k < 16u * 200u; k++)
		pb_put_nib(ENC[DEC[(k / 200u) & 15u]]);
	snd_play_all();
	snd_render_reset();
}
#endif
