#!/usr/bin/env python3
"""hdr_mask_check.py OUT_DIR NAME=file.hdrt...: beta.7 HDR H2 -- where the highlights' gain applied, from captures of
tests/scripts/hdr_mask.drive run with DOTHEROES_HDR_HIGHLIGHTS_TEST=flat (the renderer's gain the strength's highest
wherever the finished picture is still the composite's, or a uniform fade of it; 1 elsewhere).

Per capture: each pixel's gain, the light of H2's encode over the light of its 8-bit picture at the paper white (BT.709
luminance; pixels under 1 nit not judged), classed as applied (within 2 % of the highest gain), not applied (within 1 %
of 1) or between; a picture OUT_DIR/NAME-mask.png -- white applied, black not applied, red between, dark grey not
judged -- and the shares. FAIL when a capture has pixels between beyond 0.5 % of those judged (a mask that is not
all-or-nothing outside fades), when the plain scene's applied share is under 50 %, or when a capture's not-applied
share is under 1 % (its HUD, the menu's text, icons and outlines must be excluded). A dark translucent panel darkens
the picture under it uniformly: the gain is kept there, the panel dimming the highlights with the rest (the menu's
panels, the HUD's boxes) -- the pictures show it. The names: plain, menu, map, fade (the fade is reported, not
judged). Standard library only."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hdr_compare  # noqa: E402

YW = hdr_compare.YW


def classify(path):
    w, h, paper, gpeak, sdr, h2 = hdr_compare.read(path)
    dec = [(v / 255) ** 2.2 for v in range(256)]
    n = w * h
    img = bytearray(n * 3)
    cnt = {"applied": 0, "not": 0, "between": 0, "unjudged": 0}
    for k in range(n):
        o = k * 4
        y1 = paper * (YW[0] * dec[sdr[o]] + YW[1] * dec[sdr[o + 1]] + YW[2] * dec[sdr[o + 2]])
        l2 = h2[k]
        y2 = YW[0] * l2[0] + YW[1] * l2[1] + YW[2] * l2[2]
        if y1 < 1.0:
            c, col = "unjudged", (40, 40, 40)
        else:
            g = y2 / y1
            if abs(g - gpeak) <= gpeak * 0.02:
                c, col = "applied", (255, 255, 255)
            elif abs(g - 1.0) <= 0.01:
                c, col = "not", (0, 0, 0)
            else:
                c, col = "between", (230, 30, 30)
        cnt[c] += 1
        img[k * 3:k * 3 + 3] = bytes(col)
    judged = n - cnt["unjudged"]
    share = {c: (cnt[c] * 100.0 / judged if judged else 0.0) for c in ("applied", "not", "between")}
    return w, h, gpeak, img, share


def main():
    a = sys.argv[1:]
    if len(a) < 2:
        print(__doc__)
        return 2
    out = a[0]
    os.makedirs(out, exist_ok=True)
    res, ok = {}, True
    for item in a[1:]:
        name, _, path = item.partition("=")
        w, h, gpeak, img, share = classify(path)
        hdr_compare.png(os.path.join(out, name + "-mask.png"), w, h, img)
        res[name] = share
        bad = share["between"] > 0.5 and name != "fade"
        ui = share["not"] < 1.0 and name != "fade"
        ok = ok and not bad and not ui
        print(f"{name}: highest gain {gpeak:.2f}; applied {share['applied']:.1f}%, not applied {share['not']:.1f}%, "
              f"between {share['between']:.2f}%{' (FAIL: not all-or-nothing)' if bad else ''}"
              f"{' (FAIL: nothing excluded -- the HUD or menu brightened)' if ui else ''}")
    if "plain" in res and res["plain"]["applied"] < 50.0:
        ok = False
        print("FAIL: the plain scene: the gain should apply to most of it")
    print("hdr mask:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
