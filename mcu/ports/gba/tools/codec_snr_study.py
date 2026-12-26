#!/usr/bin/env python3
"""Offline SNR study: 4-bit mu-law (current) vs IMA-ADPCM on the FIR
byte stream the production path stores. s16-domain IMA, canonical
89-entry step table, greedy encoder that simulates its own decoder
(what a ROM encoder would do per sample)."""
import sys, os, numpy as np
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gba_bake_quick_pcm as G
DEC = G.DEC
ENC = G.build_enc()
FIXDIR = os.path.abspath(os.path.join(HERE, "..", "..", "..", "test", "fixtures", "en_us_e12nano"))

# canonical IMA 89-entry step table (the int(prev*1.1) generator STALLS at 7:
# int(7*1.1)==7 -- a bug that cost this study one false "IMA is noise" verdict)
STEP = [7,8,9,10,11,12,13,14,16,17,
        19,21,23,25,28,31,34,37,41,45,
        50,55,60,66,73,80,88,97,107,118,
        130,143,157,173,190,209,230,253,279,307,
        337,371,408,449,494,544,598,658,724,797,
        876,963,1060,1166,1282,1411,1552,1707,1878,2066,
        2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,
        5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,
        15289,16818,18499,20349,22385,24623,27086,29794,32000]
IDX = [-1, -1, -1, -1, 2, 4, 8, 16]

def fir_s16(path):
    a = np.fromfile(path, dtype="<f4")
    v = np.clip(np.trunc(a.astype(np.float64) * 65534.0), -32768, 32767)
    r0 = r1 = r2 = 0
    out = array_out = np.empty((len(v) + 1) // 3, dtype=np.int32)
    k = 0
    for g in range(len(v)):
        r0, r1, r2 = r1, r2, int(v[g])
        if g >= 1 and g % 3 == 1:
            left = r1 if g == 1 else r0
            y = (left + 2 * r1 + r2 + 2) >> 2
            out[k] = y
            k += 1
    return out[:k]

def ima_roundtrip(xs):
    """greedy encoder simulating its decoder; returns reconstructed bytes"""
    pred = 0
    sidx = 0
    recon = np.empty(len(xs), dtype=np.int32)
    for i in range(len(xs)):
        x = int(xs[i])
        step = STEP[sidx]
        best_code, best_err, best_pred, best_nidx = 0, 1 << 30, 0, 0
        for code in range(16):
            d = step >> 3
            if code & 4: d += step
            if code & 2: d += step >> 1
            if code & 1: d += step >> 2
            p = pred - d if (code & 8) else pred + d
            nidx = sidx + IDX[code & 7]
            nidx = 0 if nidx < 0 else (88 if nidx > 88 else nidx)
            err = abs(x - p)
            if err < best_err:
                best_err, best_code, best_pred, best_nidx = err, code, p, nidx
        pred, sidx = best_pred, best_nidx
        b = pred >> 8
        recon[i] = -128 if b < -128 else (127 if b > 127 else b)
    return recon

def mulaw_roundtrip(ys):
    nibs = [ENC[((y >> 8) + 128) & 0xFF] for y in ys]
    return np.array([DEC[n] - 0x80 for n in nibs], dtype=np.int32)

def snr(orig_bytes, rec):
    e = ((rec - orig_bytes) ** 2).sum()
    s = (orig_bytes.astype(np.float64) ** 2).sum()
    return 10 * np.log10(s / max(e, 1e-9))

def main():
    rows = sys.argv[1:] or ["r00", "r03", "r06"]
    print("row   mu-law4   IMA-4bit")
    for row in rows:
        y = fir_s16(os.path.join(FIXDIR, f"{row}_audio.bin"))
        ob = (y >> 8)  # true bytes (s16 FIR >> 8)
        ob = np.clip(ob, -128, 127)
        s1 = snr(ob, mulaw_roundtrip(y))
        s2 = snr(ob, ima_roundtrip(y))
        print(f"{row}  {s1:5.1f} dB  {s2:5.1f} dB")

if __name__ == "__main__":
    main()
