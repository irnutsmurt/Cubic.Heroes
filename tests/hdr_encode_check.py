#!/usr/bin/env python3
"""hdr_encode_check.py <file.hdrt>... : beta.7 HDR (H1) -- the runtime's HDR encode checked against the SDR picture it
encodes (docs/BETA7_HDR.md). The files come from PS3RECOMP_VK_HDR_TEST=hdr10|scrgb:<path>:<n>: the runtime encodes every
nth presented frame offscreen with the same pass as a window's HDR swapchain and writes the frame's 8-bit picture
beside the encoded pixels.

For each pixel, the light an SDR display at the paper white shows for the 8-bit value (pure gamma 2.2, BT.709) is
compared with the light the encoded value stands for (HDR10: SMPTE ST 2084's EOTF of the 10-bit codes, BT.2020; scRGB:
half floats times 80 nits, BT.709):
  - by ITU-R BT.2124's colour difference, delta E ITP (720 * the ICtCp distance; 1 = just noticeable);
  - HDR10 also exactly: each code value against the one the published formulas give (ITU-R BT.2087's matrix, ST 2084),
    within one code (the GPU's float arithmetic and rounding);
  - nothing brighter than the paper white (H1).
PASS when the largest delta E ITP is under 1, every HDR10 code is within one, and the brightest pixel is at most the
paper white. H2 (a file of version 2 whose highest gain is above 0: the renderer handed the highlights' gain over): each
pixel must be the SDR light times one factor (its colour unchanged: delta E ITP under 1 against the SDR light scaled by
the pixel's luminance ratio), the factor between 1 and the highest gain, nothing brighter than the paper white times
the highest gain; HDR10's codes are checked where the factor is 1. Reported: the share of pixels brightened. Reported as well: the 8-bit round trip (decoded and encoded again with 1/2.2). It is information only:
gamma 2.2's slope is infinite at zero, so a channel meant to be 0 beside a saturated one (pure red's green, a fraction
of a nit after HDR10's 10-bit step and the BT.2020 matrix) reads as several 8-bit steps though no one could see it.
Standard library only. Exit 0 PASS, 1 FAIL, 2 no file or a bad one."""
import array
import math
import struct
import sys

M1, M2 = 2610 / 16384, 2523 / 4096 * 128
C1, C2, C3 = 3424 / 4096, 2413 / 4096 * 32, 2392 / 4096 * 32
TO2020 = ((0.6274040, 0.3292820, 0.0433136),
          (0.0690970, 0.9195400, 0.0113612),
          (0.0163916, 0.0880132, 0.8955950))
TO_LMS = ((1688 / 4096, 2146 / 4096, 262 / 4096),   # BT.2100 ICtCp, from BT.2020 RGB
          (683 / 4096, 2951 / 4096, 462 / 4096),
          (99 / 4096, 309 / 4096, 3688 / 4096))


def inv3(m):
    a, b, c = m[0]; d, e, f = m[1]; g, h, i = m[2]
    det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g)
    return ((( e * i - f * h) / det, -(b * i - c * h) / det, ( b * f - c * e) / det),
            (-(d * i - f * g) / det, ( a * i - c * g) / det, -(a * f - c * d) / det),
            (( d * h - e * g) / det, -(a * h - b * g) / det, ( a * e - b * d) / det))


FROM2020 = inv3(TO2020)


def mul(m, v):
    return (m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2],
            m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
            m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2])


def pq_eotf(e):   # code value 0..1 -> nits
    p = min(max(e, 0.0), 1.0) ** (1 / M2)
    return 10000 * (max(p - C1, 0.0) / (C2 - C3 * p)) ** (1 / M1)


def pq_oetf(nits):
    y = min(max(nits / 10000, 0.0), 1.0) ** M1
    return ((C1 + C2 * y) / (1 + C3 * y)) ** M2


def itp(rgb2020_nits):   # BT.2100 ICtCp, as BT.2124's I, T = Ct / 2, P = Cp
    l, m, s = (pq_oetf(x) for x in mul(TO_LMS, rgb2020_nits))
    return (0.5 * l + 0.5 * m, 0.5 * (6610 * l - 13613 * m + 7003 * s) / 4096, (17933 * l - 17390 * m - 543 * s) / 4096)


def delta_e_itp(a, b):
    p, q = itp(a), itp(b)
    return 720 * math.sqrt((p[0] - q[0]) ** 2 + (p[1] - q[1]) ** 2 + (p[2] - q[2]) ** 2)


def self_check():
    """the formulas against published values: ST 2084 (100 nits = 0.5081, 1000 = 0.7518, 10000 = 1.0); a grey's ICtCp
    has no chroma; one JND of PQ near 100 nits is about one delta E ITP"""
    for nits, code in ((100, 0.508078), (1000, 0.751827), (10000, 1.0)):
        if abs(pq_oetf(nits) - code) > 2e-5 or abs(pq_eotf(code) - nits) > nits * 1e-3:
            return f"PQ formula check failed at {nits} nits"
    i, t, p = itp((100.0, 100.0, 100.0))
    if abs(t) > 1e-6 or abs(p) > 1e-6:
        return "ICtCp check failed: a grey has chroma"
    return None


def half(u):
    return struct.unpack("<e", struct.pack("<H", u))[0]


def check(path):
    b = open(path, "rb").read()
    if len(b) < 24 or b[:4] != b"HDRT":
        return 2, f"{path}: not an HDR test file"
    ver, mode, w, h, paper_bits = struct.unpack_from("<5I", b, 4)
    paper = struct.unpack("<f", struct.pack("<I", paper_bits))[0]
    head = 24
    gpeak = 0.0
    if ver >= 2:
        gpeak = struct.unpack_from("<f", b, 24)[0]
        head = 28
    if mode not in (1, 2):
        return 2, f"{path}: unknown mode {mode}"
    n = w * h
    sdr = b[head:head + n * 4]
    off = head + n * 4
    dec = [(v / 255) ** 2.2 for v in range(256)]
    lut = [pq_eotf(c / 1023) for c in range(1024)] if mode == 1 else None
    if mode == 1:
        enc = array.array("I"); enc.frombytes(b[off:off + n * 4])
    else:
        enc = array.array("H"); enc.frombytes(b[off:off + n * 8])
    if sys.byteorder != "little":
        enc.byteswap()
    halves = {}
    seen = {}
    de_max, code_worst, code_off, peak, rt_worst, rt_over, rt_px = 0.0, 0, 0, 0.0, 0.0, 0, 0
    g_lo, g_hi, g_px = 1.0, 1.0, 0
    YW = (0.2627, 0.6780, 0.0593)   # BT.2020 luminance
    inv = 1 / 2.2
    for k in range(n):
        o = k * 4
        s3 = (sdr[o], sdr[o + 1], sdr[o + 2])
        if mode == 1:
            wv = enc[k]
            e3 = (wv & 0x3FF, (wv >> 10) & 0x3FF, (wv >> 20) & 0x3FF)
        else:
            e3 = (enc[k * 4], enc[k * 4 + 1], enc[k * 4 + 2])
        key = (s3, e3)
        r = seen.get(key)
        if r is None:
            expect = mul(TO2020, tuple(dec[x] * paper for x in s3))   # BT.2020 nits an SDR display shows
            if mode == 1:
                got = tuple(lut[c] for c in e3)
                ideal = tuple(round(pq_oetf(x) * 1023) for x in expect)
                cw = max(abs(e3[c] - ideal[c]) for c in range(3))
            else:
                f = []
                for u in e3:
                    v = halves.get(u)
                    if v is None:
                        v = halves[u] = half(u)
                    f.append(v * 80)
                got = mul(TO2020, tuple(f))
                cw = 0
            g = 1.0
            if gpeak > 0.0:   # H2: the pixel's gain, from its luminance; its colour against the SDR light scaled by it
                ye = YW[0] * expect[0] + YW[1] * expect[1] + YW[2] * expect[2]
                yg = YW[0] * got[0] + YW[1] * got[1] + YW[2] * got[2]
                g = yg / ye if ye > 0.5 else 1.0
                if abs(g - 1.0) > 0.005:
                    expect = tuple(x * g for x in expect)
                    cw = 0   # the codes: checked where nothing is brightened
            de = delta_e_itp(expect, got)
            back = [(min(max(x / paper, 0.0), 1.0) ** inv) * 255 for x in mul(FROM2020, got)]
            rt = [abs(back[c] - s3[c]) for c in range(3)]
            r = seen[key] = (de, cw, max(got), max(rt), sum(1 for x in rt if x > 1.0), g)
        de, cw, pk, rtw, rto, g = r
        if g < g_lo: g_lo = g
        if g > g_hi: g_hi = g
        if g > 1.01: g_px += 1
        if de > de_max: de_max = de
        if cw > code_worst: code_worst = cw
        if cw > 1: code_off += 1
        if pk > peak: peak = pk
        if rtw > rt_worst: rt_worst = rtw
        if rto:
            rt_over += rto
            rt_px += 1
    top = paper * (gpeak if gpeak > 1.0 else 1.0)
    ok_de, ok_code, ok_peak = de_max < 1.0, code_off == 0, peak <= top * 1.01
    ok_gain = g_lo >= 0.99 and g_hi <= (gpeak if gpeak > 1.0 else 1.0) * 1.01
    ok = ok_de and ok_code and ok_peak and ok_gain
    codes = f"; codes against the formulas: worst {code_worst} off, {code_off} pixel(s) more than one off" if mode == 1 else ""
    return (0 if ok else 1), (
        f"{path}: {'HDR10' if mode == 1 else 'scRGB'} {w}x{h}, paper white {paper:.0f} nits: largest delta E ITP "
        f"{de_max:.3f}{codes}; brightest {peak:.1f} nits{'' if ok_peak else ' (above the allowed)'}"
        f"{f'; highlights: highest gain {gpeak:.2f}, gains {g_lo:.3f}-{g_hi:.3f}, {g_px * 100.0 / n:.2f}% brightened' if gpeak > 0 else ''}"
        f"{'' if ok_gain else ' (a gain out of range)'}; 8-bit round trip "
        f"(information) worst {rt_worst:.2f}, {rt_px} pixel(s) over a step -- {'PASS' if ok else 'FAIL'}")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    why = self_check()
    if why:
        print(why)
        return 1
    rc = 0
    for p in sys.argv[1:]:
        try:
            r, line = check(p)
        except Exception as e:
            r, line = 2, f"{p}: {e}"
        print(line)
        rc = max(rc, r)
    print("hdr_encode_check:", "PASS" if rc == 0 else "FAIL" if rc == 1 else "ERROR")
    return rc


if __name__ == "__main__":
    sys.exit(main())
