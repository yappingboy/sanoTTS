#!/usr/bin/env python3
"""gba_bake_quick_pcm.py -- bake golden row 0 as PCM8 for instant playback.

Offline mirror of the ROM render chain (snd_render_write):
    float32 fixture -> v = (int)(f * 65534.0) clamp s16   (gain x2)
    -> FIR [1,2,1]/4, emit at g>=1 && g%3==1, y = (left+2*c+right+2)>>2
    -> pre-quantization byte b = (y >> 8) & 0xFF           (the PCM8 sample)
    -> ENC[(y >> 8) + 128]                                 (mu-law nibble)

The ENC is rebuilt from DEC exactly as enc_init() does (nearest center,
ties -> lowest nibble). SAFETY GATE: the packed nibble stream this mirror
produces MUST equal data/quick_nibbles.c byte-for-byte -- if it does not,
the mirror (or the fixture) drifted and the PCM output is not trustworthy.

PCM8 quick play skips ENC/DEC entirely: the FIFO is signed int8, so the
pre-quantization byte drops straight into the stream. 8-bit linear vs
4-bit mu-law: ~16 steps vs ~255 -- the codec was the audible "compressed"
quality on quiet speech.
"""
import numpy as np
import struct
import sys
import os

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = os.path.abspath(os.path.join(HERE, ".."))
MCU = os.path.abspath(os.path.join(PORT, "..", ".."))

FIX = os.path.join(MCU, "test", "fixtures", "en_us_e12nano", "r00_audio.bin")
DEC = [0x80, 0x86, 0x8C, 0x98, 0xAC, 0xC8, 0xE4, 0xFE,
       0x80, 0x7A, 0x74, 0x68, 0x54, 0x38, 0x1C, 0x02]
PAD = 16  # silence words appended to the stream


def build_enc():
    enc = []
    for lvl in range(256):
        best, be = 0, 0x7FFFFFFF
        for n in range(16):
            d = abs(DEC[n] - lvl)
            if d < be:
                be, best = d, n
        enc.append(best)
    return enc


def main():
    audio = np.fromfile(FIX, dtype="<f4")
    v = audio.astype(np.float64) * 65534.0
    v = np.clip(np.trunc(v), -32768, 32767).astype(np.int32)  # (int) cast truncates
    enc = build_enc()

    r0 = r1 = r2 = 0
    pcm = bytearray()
    nibs = bytearray()
    for g in range(len(v)):
        r0, r1, r2 = r1, r2, int(v[g])
        if g >= 1 and (g % 3) == 1:
            left = r1 if g == 1 else r0
            y = (left + 2 * r1 + r2 + 2) >> 2
            y &= 0xFFFF
            if y >= 0x8000:
                y -= 0x10000
            b = (y >> 8) & 0xFF  # arithmetic shift, two's-complement byte
            pcm.append(b)
            nibs.append(enc[((y >> 8) + 128) & 0xFF])

    assert len(pcm) == 35328, f"expected 35328 samples, got {len(pcm)}"

    # ---- mirror fidelity gate against the shipped nibble bake ----
    src = open(os.path.join(PORT, "data", "quick_nibbles.c")).read()
    import re
    body = src[src.index("{") + 1:src.rindex("}")].replace("\n", "")
    want = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", body)]
    packed = [nibs[i] | (nibs[i + 1] << 4) for i in range(0, len(nibs), 2)]
    if packed != want:
        bad = next(i for i in range(len(want)) if packed[i] != want[i])
        print(f"MIRROR MISMATCH at byte {bad}: got 0x{packed[bad]:02X} want 0x{want[bad]:02X}",
              file=sys.stderr)
        sys.exit(1)
    print(f"mirror verified: {len(want)} nibble bytes == quick_nibbles.c")

    # quantization gain stats (why this is clearer)
    q = np.array([DEC[n] - 0x80 for n in nibs], dtype=np.int8)
    p = np.array(pcm, dtype=np.int8)
    sq_sig = float((p.astype(np.float64) ** 2).sum())
    sq_err = float(((q - p).astype(np.float64) ** 2).sum())
    print(f"4-bit mu-law SNR vs PCM8 here: {10 * np.log10(sq_sig / max(sq_err, 1e-9)):.1f} dB")

    pcm += bytes(PAD)  # silence tail: the DMA count covers it, no staging
    out = os.path.join(PORT, "data", "quick_pcm.c")
    with open(out, "w") as f:
        f.write("/* SPDX-License-Identifier: MIT\n"
                " * Copyright (c) 2026 Ampixa\n"
                " *\n"
                " * quick_pcm.c -- golden row 0 baked at build time by the offline\n"
                " * render-chain mirror (tools/gba_bake_quick_pcm.py), PRE mu-law\n"
                " * quantization: straight 8-bit signed FIFO bytes, 16 silence bytes\n"
                " * appended for the stream tail. Quick play streams this from ROM\n"
                " * XIP with one monotonic DMA -- the codec skipped is the reason it\n"
                " * sounds clearer than the nibble path (16 levels vs 255).\n"
                " */\n"
                "#include \"../quick.h\"\n\n"
                "const unsigned char quick_pcm[QUICK_PCM_BYTES] __attribute__((aligned(4))) = {\n")
        for i in range(0, len(pcm), 16):
            f.write("\t" + ",".join(f"0x{b:02X}" for b in pcm[i:i + 16]) + ",\n")
        f.write("};\n")
    print(f"wrote {out} ({len(pcm)} bytes incl {PAD} pad)")


if __name__ == "__main__":
    main()
