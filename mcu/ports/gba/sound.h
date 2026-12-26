/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * sound.h -- render-then-playback audio for the GBA port.
 *
 * E12-nano synthesizes ~180x slower than real time under mCore (which is
 * also what desktop mGBA runs -- there is no GBA JIT). A stream-from-model
 * design therefore underruns the FIFO ~180:1 and the speaker pumps silence:
 * the "angry bees" build. The honest architecture for this target (the same
 * class the repo assigns the ESP32-C3: offline/near-real-time) is:
 *
 *   render the whole utterance  ->  mu-law nibble buffer in cart SRAM
 *   then playback               ->  nibbles expanded into ping-pong IWRAM
 *                                   word buffers, FIFO-mode DMA1 pushed
 *                                   4 words per timer0 pop (the transport
 *                                   truth of mCore AND GBATEK; see
 *                                   sound.c header for the evidence).
 *
 * Buffer math: 32 KiB SRAM @ 8 kHz mu-law = 8.2 s cap; longest fixture row
 * is 6.70 s (26.8 KiB) -- every row fits with 20% margin. Playback rate is
 * exactly 8000.6 Hz (timer0 reload 2097).
 */
#ifndef SOUND_H
#define SOUND_H

void snd_init(void);

/* Reset render state + write pointer; call before each utterance. */
void snd_render_reset(void);

/* Consume n float samples (-1..1, 24 kHz): FIR [1,2,1]/4 decimation to
 * 8 kHz, G.711 mu-law, packed as nibbles into the SRAM buffer. Never
 * blocks; sets the overflow flag if the row does not fit. */
void snd_render_write(const float *in, int n);

/* Nonzero if the utterance exceeded the buffer (row too long). */
int snd_overflow(void);

/* Decode the buffer and play every sample; returns only after the DAC has
 * popped the final byte. */
void snd_play_all(void);

/* Playback bytes popped by the DAC since snd_render_reset(). */
unsigned snd_consumed(void);

/* Load pre-rendered mu-law nibbles into the playback SRAM buffer, as
 * produced by snd_render_write's packing (even sample -> low nibble).
 * Returns the nibble count staged, 0 on oversize. */
unsigned snd_load_nibbles(const unsigned char *src, unsigned nbytes);
void snd_load_pcm(const unsigned char *p, unsigned n);

/* DMA1 chunk IRQ: 64 playback samples reached the FIFO. Called from the
 * crt0 dispatcher. */
void snd_dma_irq(void);
void snd_timer0_irq(void);
void snd_stream_buf(void *p, unsigned bytes);

#endif /* SOUND_H */
