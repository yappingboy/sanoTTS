/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * quick.h -- baked golden utterance for instant playback demos.
 */
#ifndef QUICK_H
#define QUICK_H

/* 35,328 mu-law nibbles = 4.42 s @ 8 kHz: golden row 0 rendered by the
 * offline mirror of the ROM chain (bit-identical to a golden-gate run,
 * which the golden gate itself cross-checks at c>=0.98). */
#define QUICK_NIB_BYTES 17664u

extern const unsigned char quick_nibbles[QUICK_NIB_BYTES];

/* The same utterance PRE quantization: 8-bit signed FIFO bytes,
 * DMA-streamable from ROM XIP as-is (16 silence bytes appended). The
 * production codec (now IMA-ADPCM at ~23.6 dB on this content; the old
 * mu-law managed 13.8 -- both measured by tools/codec_snr_study.py)
 * still costs audible resolution the ROM does not need to pay. */
#define QUICK_PCM_SAMPLES 35328u
#define QUICK_PCM_BYTES   (QUICK_PCM_SAMPLES + 16u)

extern const unsigned char quick_pcm[QUICK_PCM_BYTES] __attribute__((aligned(4)));

#endif
