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

#endif
