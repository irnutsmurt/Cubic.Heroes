#!/usr/bin/env python3
"""hdr_compare.py OUT_DIR NAME=file.hdrt... [--title TEXT]: beta.7 HDR H2 -- the original SDR picture, H1's HDR output
(the SDR picture at the paper white) and H2's (with the highlights) side by side, viewable on an SDR screen, with each
scene's light measured (docs/BETA7_HDR.md section 3).

The files come from PS3RECOMP_VK_HDR_TEST=scrgb|hdr10:<path>:<n> (n 0: the frame after each `touch hdrtest.trigger`):
each holds a presented frame's 8-bit picture and the runtime's HDR encode of it -- with the highlights' gain when the
renderer handed one over (version 2's highest gain above 0). H1's output is computed from the 8-bit picture exactly as the
encode does without a gain (pure gamma 2.2, times the paper white); H2's is the file's encode, read back to nits.

Per scene, in OUT_DIR (game-derived pictures: kept private, never committed):
  NAME-closeup.png  240 x 135 pixels around the pixel H2 brightened most, doubled: H1 | H2 | H2's light;
  NAME.png        four panels: the SDR picture as stored; H1 and H2 through one fixed tone mapping for SDR screens
                  (luminance, hue kept: the paper white at 53 % of the SDR range's light, 4x the paper white at its top,
                  extended Reinhard -- the same for both, so brighter highlights read brighter); and H2's light: grey
                  up to the paper white, then bands -- yellow to 1.5x, orange to 2x, red to 3x, magenta beyond;
  stats.json      the figures below, per scene;
  index.html      the panels and a table: for H1 and H2, the brightest pixel, the 99.9th and 99th percentiles and the
                  mean (the frame's average light) in nits, and the share of the frame above the paper white, above
                  1.5x and above 2x; with H2, the share brightened at all (gain over 1 %).
Luminance: BT.709's Y of the linear light. Standard library only."""
import html
import json
import math
import os
import struct
import sys
import zlib

M1, M2 = 2610 / 16384, 2523 / 4096 * 128
C1, C2, C3 = 3424 / 4096, 2413 / 4096 * 32, 2392 / 4096 * 32
FROM2020 = ((1.6604910, -0.5876411, -0.0728499), (-0.1245505, 1.1328999, -0.0083494), (-0.0181508, -0.1005789, 1.1187297))
YW = (0.2126, 0.7152, 0.0722)


def pq_eotf(e):
    p = min(max(e, 0.0), 1.0) ** (1 / M2)
    return 10000 * (max(p - C1, 0.0) / (C2 - C3 * p)) ** (1 / M1)


def png(path, w, h, rgb):
    raw = b"".join(b"\0" + bytes(rgb[y * w * 3:(y + 1) * w * 3]) for y in range(h))
    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def read(path):
    b = open(path, "rb").read()
    if b[:4] != b"HDRT":
        raise ValueError("not an HDR test file")
    ver = struct.unpack_from("<I", b, 4)[0]
    if ver == 1:
        _, mode, w, h, pb = struct.unpack_from("<5I", b, 4)
        gb, off = 0, 24
    else:
        _, mode, w, h, pb, gb = struct.unpack_from("<6I", b, 4)
        off = 28
    paper = struct.unpack("<f", struct.pack("<I", pb))[0]
    gpeak = struct.unpack("<f", struct.pack("<I", gb))[0]
    n = w * h
    sdr = b[off:off + n * 4]
    enc = b[off + n * 4:]
    if mode == 2:
        vals = struct.unpack("<%de" % (n * 4), enc[:n * 8])
        h2 = [(vals[k * 4] * 80.0, vals[k * 4 + 1] * 80.0, vals[k * 4 + 2] * 80.0) for k in range(n)]
    else:
        words = struct.unpack("<%dI" % n, enc[:n * 4])
        lut = [pq_eotf(c / 1023) for c in range(1024)]
        h2 = []
        for wv in words:
            c = (lut[wv & 0x3FF], lut[(wv >> 10) & 0x3FF], lut[(wv >> 20) & 0x3FF])
            h2.append(tuple(FROM2020[i][0] * c[0] + FROM2020[i][1] * c[1] + FROM2020[i][2] * c[2] for i in range(3)))
    return w, h, paper, gpeak, sdr, h2


def view(lin, paper):
    """linear nits -> 8-bit SDR for viewing: extended Reinhard on luminance (white 4x the paper white); hue kept -- a
    colour that would leave the range is scaled down as a whole, never clipped channel by channel"""
    y = (YW[0] * lin[0] + YW[1] * lin[1] + YW[2] * lin[2]) / paper
    if y <= 0:
        return (0, 0, 0)
    k = (1 + y / 16.0) / (1 + y)
    v = [max(c / paper * k, 0.0) for c in lin]
    m = max(v)
    if m > 1.0:   # one factor for the three channels: never a channel clipped alone (the hue kept, as in the output)
        v = [x / m for x in v]
    return tuple(int(round(255 * x ** (1 / 2.2))) for x in v)


BANDS = ((1.5, (255, 230, 60)), (2.0, (255, 150, 30)), (3.0, (235, 40, 40)), (1e9, (230, 60, 230)))


def heat(lin, paper):
    y = (YW[0] * lin[0] + YW[1] * lin[1] + YW[2] * lin[2]) / paper
    if y <= 1.0:
        g = int(round(255 * 0.55 * max(y, 0.0) ** (1 / 2.2)))
        return (g, g, g)
    for lim, col in BANDS:
        if y <= lim:
            return col
    return BANDS[-1][1]


def stats(ys, paper, n):
    s = sorted(ys)
    def pct(p):
        return s[min(n - 1, int(n * p / 100))]
    above = lambda f: sum(1 for v in ys if v > paper * f) * 100.0 / n
    return {"max": s[-1], "p999": pct(99.9), "p99": pct(99), "mean": sum(ys) / n,
            "above1": above(1.0), "above15": above(1.5), "above2": above(2.0)}


def scene(out, name, path):
    w, h, paper, gpeak, sdr, h2 = read(path)
    n = w * h
    dec = [(v / 255) ** 2.2 for v in range(256)]
    panels = [bytearray(w * h * 3) for _ in range(4)]
    y1, y2 = [0.0] * n, [0.0] * n
    gained = 0
    for k in range(n):
        o = k * 4
        s3 = (sdr[o], sdr[o + 1], sdr[o + 2])
        l1 = (dec[s3[0]] * paper, dec[s3[1]] * paper, dec[s3[2]] * paper)
        l2 = h2[k]
        a = YW[0] * l1[0] + YW[1] * l1[1] + YW[2] * l1[2]
        b = YW[0] * l2[0] + YW[1] * l2[1] + YW[2] * l2[2]
        y1[k], y2[k] = a, b
        if a > 0.05 and b > a * 1.01:
            gained += 1
        q = k * 3
        panels[0][q:q + 3] = bytes(s3)
        panels[1][q:q + 3] = bytes(view(l1, paper))
        panels[2][q:q + 3] = bytes(view(l2, paper))
        panels[3][q:q + 3] = bytes(heat(l2, paper))
    # the four panels at half size, two by two: SDR | H1 / H2 | H2's light
    hw, hh = w // 2, h // 2
    big = bytearray(hw * 2 * hh * 2 * 3)
    for pi, (px, py) in enumerate(((0, 0), (hw, 0), (0, hh), (hw, hh))):
        src = panels[pi]
        for yy in range(hh):
            for xx in range(hw):
                s0 = ((yy * 2) * w + xx * 2) * 3
                d0 = ((py + yy) * hw * 2 + px + xx) * 3
                big[d0:d0 + 3] = src[s0:s0 + 3]
    png(os.path.join(out, name + ".png"), hw * 2, hh * 2, big)
    # the close-up: 240 x 135 around the pixel H2 brightened most (none: the brightest), doubled, H1 | H2 | H2's light
    best, at = 0.0, 0
    for k in range(n):
        g = y2[k] / y1[k] if y1[k] > 1.0 else 1.0
        v = g * 1000.0 + y2[k] / 1000.0
        if v > best:
            best, at = v, k
    cw, ch = min(240, w), min(135, h)
    cx = min(max(at % w - cw // 2, 0), w - cw)
    cy = min(max(at // w - ch // 2, 0), h - ch)
    crop = bytearray(cw * 2 * 3 * ch * 2 * 3)
    for pi, src in enumerate((panels[1], panels[2], panels[3])):
        for yy in range(ch * 2):
            for xx in range(cw * 2):
                s0 = ((cy + yy // 2) * w + cx + xx // 2) * 3
                d0 = (yy * cw * 2 * 3 + pi * cw * 2 + xx) * 3
                crop[d0:d0 + 3] = src[s0:s0 + 3]
    png(os.path.join(out, name + "-closeup.png"), cw * 2 * 3, ch * 2, crop)
    return {"name": name, "paper": paper, "gpeak": gpeak, "w": w, "h": h, "h1": stats(y1, paper, n),
            "h2": stats(y2, paper, n), "gained": gained * 100.0 / n}


def main():
    a = [x for x in sys.argv[1:] if not x.startswith("--")]
    title = "beta.7 HDR: SDR, H1 and H2"
    if "--title" in sys.argv:
        title = sys.argv[sys.argv.index("--title") + 1]
        a = [x for x in a if x != title]
    if len(a) < 2:
        print(__doc__)
        return 2
    out = a[0]
    os.makedirs(out, exist_ok=True)
    rows = []
    for item in a[1:]:
        name, _, path = item.partition("=")
        r = scene(out, name, path)
        rows.append(r)
        f1, f2 = r["h1"], r["h2"]
        print(f"{name}: paper {r['paper']:.0f} nits, highest gain {r['gpeak']:.2f}; H1 max {f1['max']:.0f} p99.9 "
              f"{f1['p999']:.0f} mean {f1['mean']:.1f}; H2 max {f2['max']:.0f} p99.9 {f2['p999']:.0f} p99 {f2['p99']:.0f} "
              f"mean {f2['mean']:.1f}, above paper {f2['above1']:.2f}% 1.5x {f2['above15']:.2f}% 2x {f2['above2']:.2f}%, "
              f"brightened {r['gained']:.2f}%")
    with open(os.path.join(out, "index.html"), "w", encoding="utf-8") as f:
        f.write("<!doctype html><meta charset=utf-8><title>%s</title><style>body{font:14px sans-serif;margin:16px;"
                "background:#202020;color:#ddd}img{max-width:100%%;border:1px solid #444}table{border-collapse:collapse;"
                "margin:6px 0 28px}td,th{padding:3px 8px;border:1px solid #444;text-align:right}th{background:#333}"
                "</style><h1>%s</h1><p>Each scene: top left the SDR picture as the game makes it; top right H1 (the SDR "
                "picture at the paper white) and bottom left H2 (with the highlights), both through the same tone mapping "
                "for SDR screens -- the paper white at about 75 %% of the screen's range, 4x the paper white at its top; "
                "bottom right H2's light: grey up to the paper white, then yellow (to 1.5x), orange (to 2x), red (to 3x), "
                "magenta (beyond). Figures in nits (BT.709 luminance of the light the display is asked for).</p>\n"
                % (html.escape(title), html.escape(title)))
        for r in rows:
            f.write("<h2>%s</h2><img src='%s.png'><br><img src='%s-closeup.png'>\n<table><tr><th></th><th>brightest</th><th>99.9th</th><th>99th</th>"
                    "<th>mean</th><th>&gt; paper</th><th>&gt; 1.5x</th><th>&gt; 2x</th><th>brightened</th></tr>\n"
                    % (html.escape(r["name"]), html.escape(r["name"]), html.escape(r["name"])))
            for lab, s, g in (("H1", r["h1"], "--"), ("H2", r["h2"], "%.2f %%" % r["gained"])):
                f.write("<tr><th>%s</th><td>%.0f</td><td>%.0f</td><td>%.0f</td><td>%.1f</td><td>%.2f %%</td>"
                        "<td>%.2f %%</td><td>%.2f %%</td><td>%s</td></tr>\n" % (lab, s["max"], s["p999"], s["p99"],
                                                                              s["mean"], s["above1"], s["above15"],
                                                                              s["above2"], g))
            f.write("</table><p>paper white %.0f nits; highest gain %.2f; %ux%u</p>\n" % (r["paper"], r["gpeak"], r["w"], r["h"]))
    with open(os.path.join(out, "stats.json"), "w", encoding="utf-8") as f:
        json.dump(rows, f, indent=1)
    print("hdr_compare: %d scene(s) in %s" % (len(rows), out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
