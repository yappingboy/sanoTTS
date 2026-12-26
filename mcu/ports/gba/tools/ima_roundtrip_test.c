/* ima_roundtrip_test.c -- host verification of the firmware IMA codec.
 *
 * Compiles the SAME ima4.h the GBA build uses, mirrors the ROM FIR chain
 * over a fixture's float audio, encodes to 4-bit codes, decodes them in
 * stream order, and prints SNR against the true (y>>8) bytes. Expected
 * to agree with tools/codec_snr_study.py (23.4-24.2 dB on rows 0/3/6,
 * mu-law reference 13.8-14.1 dB). PASS at >= 20 dB.
 *
 * build: cc -O2 -I.. ima_roundtrip_test.c -lm -o /tmp/ima_rt
 * run:   /tmp/ima_rt ../../../test/fixtures/en_us_e12nano/r00_audio.bin
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../ima4.h"

int main(int argc, char **argv) {
	if (argc < 2) { fprintf(stderr, "usage: %s <rNN_audio.bin> [...]\n", argv[0]); return 2; }
	int fails = 0;
	for (int a = 1; a < argc; a++) {
		FILE *f = fopen(argv[a], "rb");
		if (!f) { fprintf(stderr, "open fail %s\n", argv[a]); return 2; }
		fseek(f, 0, SEEK_END);
		long nf = ftell(f) / 4;
		fseek(f, 0, SEEK_SET);
		float *in = malloc((size_t)nf * 4);
		if (fread(in, 4, (size_t)nf, f) != (size_t)nf) { fprintf(stderr, "short read\n"); return 2; }
		fclose(f);

		/* FIR mirror (identical to snd_render_write) + encode */
		long cap = nf / 3 + 2;
		unsigned char *codes = malloc((size_t)cap);
		unsigned char *truth = malloc((size_t)cap);
		ima4_state enc = { 0, 0 };
		long r0 = 0, r1 = 0, r2 = 0, k = 0;
		for (long g = 0; g < nf; g++) {
			double vd = (double)in[g] * 65534.0;
			long v = (long)(vd); /* C truncation, matches (int) cast */
			if (v > 32767) v = 32767;
			if (v < -32768) v = -32768;
			r0 = r1; r1 = r2; r2 = v;
			if (g >= 1 && (g % 3) == 1) {
				long left = (g == 1) ? r1 : r0;
				short y = (short)((left + 2 * r1 + r2 + 2) >> 2);
				long b = y >> 8;
				if (b > 127) b = 127;
				if (b < -128) b = -128;
				truth[k] = (unsigned char)b;
				codes[k] = (unsigned char)ima4_encode(&enc, y);
				k++;
			}
		}
		free(in);

		/* decode in stream order */
		ima4_state dec = { 0, 0 };
		double se = 0.0, sig = 0.0;
		for (long i = 0; i < k; i++) {
			ima4_decode_step(&dec, codes[i] & 0xF);
			unsigned cb = ima4_byte(&dec);
			long cs = (signed char)cb;
			long ts = (signed char)truth[i];
			double d = (double)(cs - ts);
			se += d * d;
			sig += (double)ts * ts;
		}
		double snr = 10.0 * log10(sig / (se > 1e-9 ? se : 1e-9));
		int ok = snr >= 20.0;
		printf("%s: %ld samples, SNR %.1f dB -- %s\n", argv[a], k, snr,
		       ok ? "PASS" : "FAIL");
		if (!ok) fails++;
		free(codes);
		free(truth);
	}
	return fails ? 1 : 0;
}
