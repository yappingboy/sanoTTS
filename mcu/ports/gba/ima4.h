/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * ima4.h -- IMA 4-bit ADPCM, encode+decode, shared by the GBA firmware
 * (production SRAM storage) and host verification tests. One source of
 * truth on purpose: the encoder MUST update predictor/step-index exactly
 * as the decoder does, and a drift between the two is invisible in SNR
 * and fatal in playback.
 *
 * Why not the old 4-bit mu-law (16-level DEC table): measured 13.8-14.1
 * dB SNR on the fixture's FIR stream (tools/codec_snr_study.py) -- that
 * is the "clipped" sound on loud speech: step-edge distortion on big
 * samples. IMA at the same 4 bits/sample: 23.4-24.2 dB, because the
 * adaptive step tracks the signal envelope instead of its level.
 *
 * Why not GBA hardware ADPCM: the hardware decoder force-shifts the
 * output right by 1 bit every 128 samples (GBATEK's famous bug note),
 * which is an entire DC-drift saga. Software decode costs ~15 cycles
 * per sample, has no such defect, and staging keeps 2048-sample
 * runways of slack.
 *
 * Signal domain: s16 FIR samples in, FIFO bytes (pred>>8, clamped s8)
 * out. Predictor is s16 with standard IMA clamp.
 */
#ifndef IMA4_H
#define IMA4_H

#include <stdint.h>

static const uint16_t IMA4_STEP[89] = {
	    7,    8,    9,   10,   11,   12,   13,   14,   16,   17,
	   19,   21,   23,   25,   28,   31,   34,   37,   41,   45,
	   50,   55,   60,   66,   73,   80,   88,   97,  107,  118,
	  130,  143,  157,  173,  190,  209,  230,  253,  279,  307,
	  337,  371,  408,  449,  494,  544,  598,  658,  724,  797,
	  876,  963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
	 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
	 5894, 6484, 7132, 7845, 8630, 9493,10442,11487,12635,13899,
	15289,16818,18499,20349,22385,24623,27086,29794,32000
};

/* step-index deltas (note: int(prev*1.1) STALLS at 7 -- int(7*1.1)==7;
 * a generator bug here once pronounced IMA "noise" at 0.7 dB. Use the
 * canonical table above verbatim.) */
static const int8_t IMA4_IDX[8] = { -1, -1, -1, -1, 2, 4, 8, 16 };

typedef struct {
	int32_t pred; /* s16 domain, clamped */
	int idx;      /* 0..88 */
} ima4_state;

/* Apply one 4-bit code to the decoder state. */
static inline void ima4_decode_step(ima4_state *st, unsigned code) {
	uint32_t step = IMA4_STEP[st->idx];
	int32_t d = (int32_t)(step >> 3);
	if (code & 4u) d += (int32_t)step;
	if (code & 2u) d += (int32_t)(step >> 1);
	if (code & 1u) d += (int32_t)(step >> 2);
	st->pred += (code & 8u) ? -d : d;
	if (st->pred > 32767) st->pred = 32767;
	if (st->pred < -32768) st->pred = -32768;
	st->idx += IMA4_IDX[code & 7u];
	if (st->idx < 0) st->idx = 0;
	else if (st->idx > 88) st->idx = 88;
}

/* Encode one s16 sample, return its 4-bit code. Predictor update is the
 * decoder's update -- bit-identical by construction. */
static inline unsigned ima4_encode(ima4_state *st, int32_t x) {
	int32_t diff = x - st->pred;
	unsigned code = (diff < 0) ? 8u : 0u;
	int32_t adiff = (diff < 0) ? -diff : diff;
	uint32_t step = IMA4_STEP[st->idx];
	int32_t t;
	t = adiff - (int32_t)step;
	if (t >= 0) { code |= 4u; adiff = t; }
	t = adiff - (int32_t)(step >> 1);
	if (t >= 0) { code |= 2u; adiff = t; }
	t = adiff - (int32_t)(step >> 2);
	if (t >= 0) { code |= 1u; }
	ima4_state dec = *st; /* same update path, no second implementation */
	ima4_decode_step(&dec, code);
	*st = dec;
	return code;
}

/* Current state as a FIFO byte: s16 predictor scaled to signed s8. */
static inline unsigned ima4_byte(const ima4_state *st) {
	int32_t b = st->pred >> 8;
	if (b > 127) b = 127;
	if (b < -128) b = -128;
	return (unsigned)b & 0xFFu;
}

#endif /* IMA4_H */
