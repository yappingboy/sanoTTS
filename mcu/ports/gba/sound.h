/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * sound.h -- 8-bit FIFO streamer for the GBA port.
 *
 * The engine accepts the runtime's float PCM at 24 kHz, resamples it to the
 * DAC's fixed 32768 Hz (timer0-clocked FIFO A) by linear interpolation, and
 * streams it through a double-buffered DMA chain. Underruns play silence
 * instead of glitching: a pre-filled 0x80 block keeps the FIFO fed whenever
 * no ready block exists -- on this machine synthesis is slower than playback,
 * so speech emerges in bursts separated by silence, which is honest.
 */
#ifndef SOUND_H
#define SOUND_H

void snd_init(void);

/* Reset stream/resampler state after snd_init(); call before each utterance. */
void snd_reset(void);

/* Convert n float samples (-1..1, 24 kHz) to 8-bit @32768 Hz and enqueue.
 * Blocks only when both DMA buffers are busy (playback drains fast). */
void snd_write_float(const float *in, int n);

/* Pad the tail block with silence, arm it, and wait until every sample has
 * actually been popped by the DAC. */
void snd_flush(void);

/* Output samples (32768/s) popped since snd_reset(); for UI and CI. */
unsigned snd_consumed(void);

/* DMA3 IRQ: block-boundary swap. Called from the crt0 dispatcher. */
void snd_irq(void);

#endif /* SOUND_H */
