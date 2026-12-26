/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * sound.c -- render-then-playback engine (see sound.h for WHY).
 *
 * TWO TRANSPORTS, because the models genuinely differ (this cost a
 * saga; everything below is measured, sources quoted in README):
 *
 *  - DEFAULT = EMULATOR TRANSPORT (mCore/mGBA, and the RetroArch cores
 *    most listeners actually use). mCore pop-models the FIFO: one fresh
 *    content byte per timer0 overflow through the entry's >>8 chain,
 *    ring geometry keyed off SOUNDBIAS bits 15:14. Measured over
 *    staircase probes: consecutive-byte words at an 8000.58 Hz timer
 *    give the right span (0.383 s for 0.400 s of content) AND clean
 *    15-level steps; cccc replication plays at tick/4 (4x slow) there.
 *    With SOUNDBIAS left at the BIOS 0x8200 the mixer finally reads
 *    what the buffer holds.
 *  - SNT_GBA_HW_MODE = HARDWARE REPLICA. The FIFO DAC on real units
 *    consumes one byte every 512 cycles -- a fixed 32768 B/s no timer
 *    controls (reference player clock ruling c32768 = 2^24/512,
 *    witnessed on two GBA units). Sub-32k content must therefore be
 *    REPLICATED: word = cccc, timer0 at the drain cadence (512-cycle
 *    reload), content = 32768/4 = 8192 Hz (+41 cents vs the 8000 Hz
 *    authoring -- the only sub-native clock the FIFO honors).
 *  - The two models are mutually incompatible on the same buffer by
 *    design (pop-rate vs drain-rate); shipping the emulator default
 *    with a compile-time hardware replica is the honest resolution.
 *    On real hardware, whichever core is verified first decides which
 *    becomes the default.
 *  - CPU-written FIFO pumping was tried and REJECTED: mCore ignores
 *    byte/halfword FIFO writes entirely (io.c dispatch), and a u32 pump
 *    at the pop rate is a same-rate phase race (probe tone 237 Hz
 *    instead of 200). DMA is immune.
 *  - Progress clock = timer0 IRQ ticks, NOT DMA chunk IRQs: mCore
 *    fires phantom completion IRQs when the FIFO re-trigger races a
 *    repeat re-arm, so IRQ counts outran real service. One tick = one
 *    content byte (emu) / four bytes (hw). DMA_IRQ stays off entirely.
 *  - DMA1 is armed EXACTLY ONCE per utterance over a contiguous EWRAM
 *    stream (the renderer arena, dead during play): count covers the
 *    whole stream, because count exhaustion under REPEAT reloads SAD
 *    (mCore and retail) and every mid-stream re-arm is a replay window
 *    (measured with per-half staging: ~736 B replayed per swap). The
 *    ping-pong halves remain only as a fallback for oversized streams.
 *
 * Pipeline:
 *   render:  float s16 @24k --[x2 gain]--> FIR [1,2,1]/4 (exact 3:1)
 *            --> pcm byte (s16 FIR >> 8) --> IMA-ADPCM 4-bit code --> cart SRAM (0x0E000000)
 *   play:    codes decoded (ima4, in stream order) into one contiguous EWRAM stream
 *            (arena loaned; consecutive x4 default / cccc in HW mode),
 *            DMA1 armed once (FIFO mode, 32-bit, repeat, no IRQ),
 *            timer0 = TM_RELOAD paces staging + completion by ticks.
 */
#include "gba.h"
#include "sound.h"
#include "ima4.h"
#include <string.h>

#define PB_SRAM   ((volatile unsigned char *)0x0E000000) /* 32 KiB, autodefect */

/* DMA count field latched at arm. mCore 0.10.5 REPLAYS from latched
 * nextSource on every REPEAT count-exhaustion while ALSO letting the
 * FIFO pop path schedule 4-entry chunks -- small counts race those two
 * schedulers and interleave replayed chunks with real ones (measured:
 * 16 B good / 16 B stale from the very first chunk at count 2560).
 * The control ROM streams cleanly at 32768. A/B knob. */
#ifndef DMA_ARM_COUNT
#define DMA_ARM_COUNT 32768u
#endif
#define PB_BYTES  32768u
#define PB_NIBS   (PB_BYTES * 2)

#ifndef TM_RELOAD
#ifdef SNT_GBA_HW_MODE
/* Hardware-replica build (see README "Two transports"): timer0 at the
 * DAC's measured 32768 Hz drain cadence -- the exact reload the
 * reference player (pattch-openclaw/gba-sound-player, witnessed on two
 * GBA units) runs: TM1_RELOAD = 0 - CHUNK, CHUNK 512 at c32768. */
#define TM_RELOAD 512u
#else
/* Emulator transport (default): mCore pop-models the FIFO -- measured
 * ~1 fresh content byte per timer0 overflow regardless of packing
 * (staircase probes: 8355 B/s at an 8000 Hz timer; cccc runs at
 * tick/4). Consecutive bytes + this timer = right speed on mCore,
 * mGBA and the RetroArch cores that descend from it. */
#define TM_RELOAD 2097u /* 16.777216 MHz / 2097 = 8000.58 Hz */
#endif
#endif

/* Ping-pong playback halves as FIFO WORDS. Default packing: FOUR
 * signed pcm bytes per word (little-endian first) -- the mCore pop
 * model advances one byte per timer tick through the entry's >>8
 * chain, so the timer IS the content clock. HW mode: one sample
 * replicated cccc for the fixed 32768 B/s drain. Walk telemetry
 * confirms the mCore push shape: IRQs per half = words/4 re-arm
 * chunks of 4 entries. Plain .bss lands in IWRAM anyway. */
#define PB_HALF_W  2560u
#ifdef SNT_GBA_HW_MODE
#define PB_HALF_S  PB_HALF_W
#define PB_SAMPLES_PER_IRQ 4u  /* one re-arm chunk = 4 entries = 4 samples */
#define SAMPLE_TO_WORD(s) (s) /* hw: one replicated word per sample */
#else
#define PB_HALF_S  (PB_HALF_W * 4u)
#define PB_SAMPLES_PER_IRQ 16u /* one re-arm chunk = 4 entries = 16 samples */
#define SAMPLE_TO_WORD(s) ((s) >> 2) /* emu: four samples per FIFO word */
#endif
static unsigned pb_half[2][PB_HALF_W] __attribute__((aligned(32)));

/* Contiguous-stream playback buffer (EWRAM arena, registered by main).
 * In emulator mode one FIFO word carries FOUR consecutive samples, so
 * the whole max-length clip (PB_NIBS/2 = 65536 samples) is 64 KiB --
 * the arena always fits. Playing one monotonic stream means the DMA is
 * armed EXACTLY ONCE: no mid-stream SAD writes (mCore latches the
 * source at the enable edge and keeps streaming from it while the ROM
 * is busy), no re-arm windows for its FIFO re-trigger scheduler to
 * race, no replay of half-starts. Measured with per-half staging:
 * every swap replayed ~736 bytes (~90 ms stutter per half) because
 * the 722-tick SRAM staging outran nothing -- the pop stream happily
 * walked off the half end while the ROM was still staging. */
static unsigned *sbuf;
static unsigned sbuf_words;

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

/* Production SRAM codec: IMA 4-bit ADPCM (see ima4.h for the choice).
 * Storage is unchanged -- two codes per SRAM byte, 8.2 s cap -- but the
 * codes are step-adaptive instead of level-quantized: 23.6 dB SNR vs
 * 13.8 dB measured on the fixture FIR stream (tools/codec_snr_study.py),
 * which is the difference between "clipped" and "clear" on loud speech.
 * Encoder state advances at render time; decoder state walks the code
 * stream in order at staging time (always monotonic from 0 -- both the
 * stream path and the ping-pong fallback stage sequentially). */
static ima4_state g_ima_enc;
static ima4_state g_ima_dec;

__attribute__((section(".iwram")))
void snd_dma_irq(void) {
	++dma_chunks; /* one 4-entry chunk reached the FIFO */
}

/* Progress clock: one timer0 overflow = exactly one content byte
 * consumed in the emulator pop model (timer.c fires the FIFO sample
 * per overflow), and TM_RELOAD is the drain cadence in HW mode, so
 * ticks track bytes played in BOTH transports. DMA chunk IRQs are NOT
 * trustworthy for progress: mCore's FIFO-triggered re-arm scheduler
 * races the repeat-replay path (audio.c sets nextCount=4 + reschedules
 * per trigger while count-exhaustion replays from the latched
 * source), producing phantom DMA1 IRQs. Measured on the quick clip:
 * the ROM counted 640 IRQs per half after only 520 real 4-word
 * services (120 phantoms), swapped 1920 samples early, and the FIFO
 * stream jumped +1920 bytes mid-sentence (ring scrape vs mirror:
 * exact-match frac 1.00 with a delta-+1920 step at mirror idx 8320).
 * The DMA IRQ line is now unwired; the timer clock owns progress. */
static volatile unsigned snd_t0_ticks;
#ifndef SNT_GBA_HW_MODE
#define SAMPLE_TICKS 1u /* emu: 1 tick = 1 content byte popped      */
#else
#define SAMPLE_TICKS 4u /* hw: timer runs at the 32768 B/s drain = 4
	                     * replicated-byte ticks per content sample */
#endif
__attribute__((section(".iwram")))
void snd_timer0_irq(void) {
	++snd_t0_ticks;
}

/* Arm FIFO DMA over one half-buffer (PB_HALF_W words), IRQ per chunk.
 * Full disable->enable edge is required: mCore latches DMA source only
 * at start, and FIFO mode is detected by the destination. REPEAT keeps
 * SAD reloading per chunk; per-half swaps re-arm with a fresh edge. */
__attribute__((section(".iwram")))
static void arm_half(int h) {
	REG_DMA1CNT = 0;
	REG_DMA1SAD = (unsigned)pb_half[h];
	REG_DMA1DAM = 0x040000A0u; /* Sound A FIFO */
	REG_DMA1CNT = DMA_ENABLE | DMA_REPEAT | DMA_32BIT |
	              DMA_START_SPECIAL | (1u << 21) /* dest fixed */ |
	              DMA_ARM_COUNT; /* count is nominal: every re-arm overrides
	                     * nextCount to 4 entries (audio.c); nonzero keeps
	                     * the event loop servicing the channel, and on
	                     * RETAIL this field is the real entry budget --
	                     * same value, right reason. No DMA_IRQ: phantom
	                     * chunk IRQs (see snd_timer0_irq) made IRQ-count
	                     * progress race ahead of real service count. */
	dma_chunks = 0;
}

void snd_init(void) {
	g_ima_enc.pred = 0; g_ima_enc.idx = 0;
	g_ima_dec.pred = 0; g_ima_dec.idx = 0;
	/* SOUNDBIAS 0x8200 = BIOS default (bit9 fast-amp ON, initial code
	 * 0x200). Writing 0x0600 -- as this file used to -- zeroes bits
	 * 15:14, and mCore DERIVES ITS ENTIRE DAC RING FROM THEM:
	 *   sampleInterval = 0x200 >> resolution;  maxSample = 2 << resolution
	 * With resolution 0 the "ring" is 2 slots and the mixer consumes
	 * slot 0 -- which FIFO writes never touch (pops stamp the TOP slots
	 * only): half the output stream is stale forever. That was the
	 * "angry bees" the listener heard in mGBA -- not the packing, not
	 * the timer. Retail BIOS leaves 0x8200 -- but under HLE boot there
	 * is NO BIOS: mCore resets soundbias to 0x200 (resolution 0) and a
	 * ROM that never writes the register runs on the 2-slot ring too.
	 * So write 0x8200 explicitly on every boot; retail sees a no-op. */
	/* master enable FIRST: mGBA mangles SOUNDCNT_H writes that arrive
	 * while the audio block is powered down (observed: bits dropped). */
	REG_SOUNDCNT_X = SND_ENABLE;
	REG_SOUNDBIAS = (short)0x8200; /* res-2 ring (8 slots), fast amp on */
	REG_SOUNDCNT_H = SND_DMA_A_TIMER0 | SND_DMA_A_100 |
	                 SND_DMA_A_LEFT | SND_DMA_A_RIGHT;

	/* timer0 cadence = TM_RELOAD (see definition): 8000.58 Hz default
	 * emulator transport, 32768 Hz in SNT_GBA_HW_MODE. First bee round:
	 * a streaming-era reload ran timer0 at 512 Hz -- 64x slow motion. */
	REG_TM0CNT_L = (short)(65536 - TM_RELOAD);
	REG_TM0CNT_H = TM_ENABLE | TM_PRESC_1; /* TM_IRQ added only during
	        * playback: the tick clock doubles as the progress IRQ, and
	        * idling the demo at 8000 IRQ/s buys nothing. */

	snd_render_reset();
}

void snd_render_reset(void) {
	pb_wp = 0;
	pb_lo = 0;
	pb_ovf = 0;
	rn_cnt = 0;
	r0 = r1 = r2 = 0;
	g_ima_enc.pred = 0;
	g_ima_enc.idx = 0;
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
			pb_put_nib(ima4_encode(&g_ima_enc, (int32_t)y));
		}
	}
}

/* Expand nibbles [i0, i0+n) into FIFO words at dst (n <= PB_HALF_S).
 * Default (emulator) packing: four CONSECUTIVE pcm bytes per word,
 * little-endian first. Measured mCore behavior: each timer0 overflow
 * advances exactly one byte through the entry's >>8 chain, so content
 * advances one sample per tick -- the timer IS the content clock there,
 * and staircase probes with this packing at 8000.58 Hz finally came
 * out at the right span (0.383 s for 0.400 s of content).
 * SNT_GBA_HW_MODE packing: one sample replicated cccc -- the hold
 * model for a DAC that consumes a fixed 32768 B/s (reference player,
 * two GBA units witnessed); pairs with TM_RELOAD 512.
 * FIFO BYTE DOMAIN = SIGNED int8, center 0x00 (NOT the 0x80-centered
 * offset-binary the SRAM nibbles carry). The mCore mixer ring is
 * `int8_t samples[]` (internal/gba/audio.h:39) -- feeding offset-binary
 * bytes folds every above-center sample into negative territory (x ->
 * x-256 for x>=128), which is exactly the corr~0.10 garbage mGBA
 * reported on-device; the old mu-law codec kept offset-binary nibbles
 * in SRAM and converted here. GBATEK's FIFO is signed PCM too (00h-7Fh
 * positive, 80h-FFh negative), so the same byte domain serves hardware.
 * (The IMA-ADPCM codec decodes straight into this signed domain.)
 * The packing that is definitively WRONG everywhere: int16-valued
 * words (truncate to (c-128)<<6 mod 256: full-energy noise -- the
 * spk6/spk7 fingerprint of 2809 distinct dump levels). */
__attribute__((section(".iwram")))
static void expand_nibs(unsigned i0, unsigned n, unsigned *dst) {
	/* Codes are ADPCM deltas: the decode state must advance one code at
	 * a time, in stream order, from index 0 (snd_play_all resets it).
	 * Positions past pb_wp are stream padding: silence WITHOUT a state
	 * step -- they were never encoded. */
#ifdef SNT_GBA_HW_MODE
	for (unsigned i = 0; i < n; i++) {
		unsigned k = i0 + i;
		unsigned c = 0x00; /* signed silence */
		if (k < pb_wp) {
			unsigned b = PB_SRAM[k >> 1];
			unsigned nib = (k & 1) ? (b >> 4) : (b & 0xF);
			ima4_decode_step(&g_ima_dec, nib);
			c = ima4_byte(&g_ima_dec);
		}
		dst[i] = c * 0x01010101u;
	}
#else
	unsigned words = (n + 3u) >> 2;
	for (unsigned w = 0; w < words; w++) {
		unsigned word = 0;
		for (unsigned j = 0; j < 4u; j++) {
			unsigned k = i0 + (w << 2) + j;
			unsigned c = 0x00; /* signed silence */
			if (k < pb_wp) {
				unsigned b = PB_SRAM[k >> 1];
				unsigned nib = (k & 1) ? (b >> 4) : (b & 0xF);
				ima4_decode_step(&g_ima_dec, nib);
				c = ima4_byte(&g_ima_dec);
			}
			word |= c << (8u * j);
		}
		dst[w] = word;
	}
#endif
}

/* Optional HUD hook (ROM sets it; we are IWRAM so calls go through a
 * pointer). Fired at play start and after every staged half. */
void (*snd_play_hook)(unsigned done, unsigned total);

/* PCM8 quick-play path: pre-quantization signed bytes stream straight
 * to the FIFO -- the production codec is skipped (~14 dB was the old
 * mu-law, ~23.6 dB is IMA; linear 8-bit beats both, and only the baked
 * path has ROM capacity to carry it -- measured by
 * tools/gba_bake_quick_pcm.py and tools/codec_snr_study.py).
 * Emulator transport: the array (4-aligned, 16 zero bytes padded) IS
 * the little-endian word stream, so DMA sources it from ROM XIP -- no
 * staging, no SRAM. HW transport expands to cccc in the stream buffer
 * (4 bytes/sample at the 32768 B/s drain costs the same either way;
 * bit depth does not). */
static const unsigned char *pcm_ptr;
static unsigned pcm_n;

void snd_load_pcm(const unsigned char *p, unsigned n) {
	pcm_ptr = p;
	pcm_n = n;
	pb_wp = 0; /* SRAM nibbles disowned until the next render */
}

static void snd_play_pcm(void) {
	unsigned n = pcm_n;
	REG_TM0CNT_H = TM_ENABLE | TM_PRESC_1 | TM_IRQ; /* progress clock ON */
#ifdef SNT_GBA_HW_MODE
	if (!sbuf || n + 16u > sbuf_words || n + 16u >= 0x10000u) { pcm_n = 0; return; }
	unsigned *dst = sbuf;
	for (unsigned i = 0; i < n; i++)
		dst[i] = (unsigned)pcm_ptr[i] * 0x01010101u;
	for (unsigned i = n; i < n + 16u; i++) dst[i] = 0;
	const unsigned char *src = (const unsigned char *)sbuf;
	unsigned words = n + 16u;
#else
	const unsigned char *src = pcm_ptr; /* ROM XIP: bytes ARE the words */
	unsigned words = (n + 16u) >> 2;
#endif
	REG_DMA1CNT = 0;
	REG_DMA1SAD = (unsigned)src;
	REG_DMA1DAM = 0x040000A0u;
	REG_DMA1CNT = DMA_ENABLE | DMA_REPEAT | DMA_32BIT |
	              DMA_START_SPECIAL | (1u << 21) | words; /* one arm, full count */
	unsigned base = snd_t0_ticks;
	if (snd_play_hook) snd_play_hook(0, n);
	unsigned hud = 0;
	while (snd_t0_ticks - base < n * SAMPLE_TICKS) {
		unsigned d = (snd_t0_ticks - base) / SAMPLE_TICKS;
		if (d >= hud + 2048u) { hud = d; if (snd_play_hook) snd_play_hook(d, n); }
	}
	REG_DMA1CNT = 0;
	REG_TM0CNT_H = TM_ENABLE | TM_PRESC_1; /* progress clock OFF */
	snd_consumed_v += n;
	if (snd_play_hook) snd_play_hook(n, n);
	pcm_n = 0;
}

void snd_play_all(void) {
	if (pcm_n) { snd_play_pcm(); return; }
	unsigned nibs = pb_wp;
	if (!nibs) return;
	g_ima_dec.pred = 0; g_ima_dec.idx = 0; /* staging walks codes from 0 */
	REG_TM0CNT_H = TM_ENABLE | TM_PRESC_1 | TM_IRQ; /* progress clock ON */

	/* --- contiguous stream: DMA armed once, never re-armed --- */
	unsigned pad = 16u;
#ifdef SNT_GBA_HW_MODE
	unsigned words = (nibs + 1u) >> 1; /* cccc: one word per sample */
#else
	unsigned words = (nibs + 3u) >> 2; /* four consecutive bytes/word */
#endif
	if (sbuf && words + pad <= sbuf_words && words + pad < 0x10000u) {
		unsigned staged = (nibs < PB_HALF_S) ? nibs : PB_HALF_S;
		expand_nibs(0, staged, sbuf);
		REG_DMA1CNT = 0;
		REG_DMA1SAD = (unsigned)sbuf;
		REG_DMA1DAM = 0x040000A0u;
		REG_DMA1CNT = DMA_ENABLE | DMA_REPEAT | DMA_32BIT |
		              DMA_START_SPECIAL | (1u << 21) | (words + pad);
		/* count == the ENTIRE stream: FIFO-mode count exhaustion reloads
		 * SAD under REPEAT (mCore and retail alike), so a short count
		 * re-plays the stream head mid-utterance -- the exact replay bug
		 * this single-arm design exists to kill. The 16-bit field caps
		 * ~64K words; bigger buffers fall through to ping-pong. */
		unsigned base = snd_t0_ticks;
		if (snd_play_hook) snd_play_hook(0, nibs);
		/* Stage the next chunk while the pop stream still has
		 * STAGE_MARGIN samples of runway. Staging costs ~722 timer
		 * ticks per 10240 samples (SRAM read waits); the runway
		 * covers it with ~1.5x headroom. */
		const unsigned STAGE_MARGIN = 2048u;
		while (staged < nibs) {
			while (snd_t0_ticks - base <
			       (staged - STAGE_MARGIN) * SAMPLE_TICKS) { }
			unsigned k = (nibs - staged < PB_HALF_S) ? (nibs - staged)
			                                         : PB_HALF_S;
			expand_nibs(staged, k, sbuf + SAMPLE_TO_WORD(staged));
			staged += k;
			if (snd_play_hook) {
				unsigned d = snd_t0_ticks - base;
				snd_play_hook(d / SAMPLE_TICKS > nibs ? nibs
				                                    : d / SAMPLE_TICKS, nibs);
			}
		}
		for (unsigned w = words; w < words + pad; w++) sbuf[w] = 0;
		while (snd_t0_ticks - base < nibs * SAMPLE_TICKS) { }
		REG_DMA1CNT = 0;
		REG_TM0CNT_H = TM_ENABLE | TM_PRESC_1; /* progress clock OFF */
		snd_consumed_v += nibs;
		if (snd_play_hook) snd_play_hook(nibs, nibs);
		return;
	}

	/* --- fallback (no stream buffer registered): per-half ping-pong --- */
	unsigned total = ((nibs + PB_SAMPLES_PER_IRQ - 1) / PB_SAMPLES_PER_IRQ) * PB_SAMPLES_PER_IRQ;

	int h = 0;
	unsigned i = 0;
	expand_nibs(0, PB_HALF_S, pb_half[0]); /* pads with silence */
	arm_half(0);
	unsigned base = snd_t0_ticks;
	if (snd_play_hook) snd_play_hook(0, nibs);

	while (i < total) {
		unsigned remain = total - i;
		unsigned s = (remain < PB_HALF_S) ? remain : PB_HALF_S;

		/* Stage the NEXT half first, then arm, then take the base stamp:
		 * staging is ~90 ms of SRAM reads, and mCore FIFO DMA keeps
		 * streaming from the latched source while the ROM is busy (count
		 * never exhausts: every audio re-arm sets nextCount=4). Staging
		 * into pb_half[h^1] is only safe BEFORE the DMA walks off the end
		 * of pb_half[h] -- so stage first, arm immediately after (zero
		 * lead-in consumption between them), and sample base right at the
		 * arm. The wait then equals exactly one half of playback and the
		 * re-arm lands at the byte the pop stream already expects. */
		while (snd_t0_ticks - base < s * SAMPLE_TICKS) { /* tick-driven */ }
		snd_consumed_v += s;
		if (snd_play_hook) {
			unsigned d = (snd_consumed_v > nibs) ? nibs : snd_consumed_v;
			snd_play_hook(d, nibs);
		}
		i += s;
		if (i >= total) break;
		if (i < total) {
			unsigned rem2 = total - i;
			expand_nibs(i, (rem2 < PB_HALF_S) ? rem2 : PB_HALF_S,
			            pb_half[h ^ 1]);
		}
		h ^= 1;
		arm_half(h);
		base = snd_t0_ticks;
	}
	REG_DMA1CNT = 0;
	REG_TM0CNT_H = TM_ENABLE | TM_PRESC_1; /* progress clock OFF */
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

/* Register the contiguous-stream playback buffer (call once at boot,
 * before any playback; the EWRAM arena is dead space during play). */
void snd_stream_buf(void *p, unsigned bytes) {
	sbuf = (unsigned *)p;
	sbuf_words = bytes >> 2;
}

#ifdef SNT_GBA_PROBE
volatile unsigned pump_direct;
/* Must be called AFTER REG_IME=1: snd_play_all busy-waits on IRQs. */
void snd_probe_run(void) {
	/* 2.5 s staircase: the old mu-law DEC levels as PCM8, 200 samples
	 * each = 40.96 Hz fundamental at 8192 Hz. Dump cycle time
	 * distinguishes every competing drain-clock hypothesis (2x/4x/8x
	 * stretch, 2.62x). PCM8 so the codec cannot color the probe. */
	static const signed char LVL[16] = { 0, 6, 12, 24, 44, 72, 100, 126,
	                                     0, -6, -12, -24, -44, -72, -100, -126 };
	static unsigned char stair[16u * 200u + 16u] __attribute__((aligned(4)));
	for (unsigned k = 0; k < 16u * 200u; k++)
		stair[k] = (unsigned char)(unsigned char)LVL[(k / 200u) & 15u];
	snd_load_pcm(stair, 16u * 200u);
	snd_play_all();
}
#endif
