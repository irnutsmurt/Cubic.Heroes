"""Texture filtering changed live in the in-game menu (beta.7 G5): on an installed game (--install), offscreen,
tests/scripts/texture_filtering_live.drive at --size: three frames at Game default, then the menu (Display & Graphics
> Texture filtering, right four times, as a controller drives it) to 16x, three frames. Checks:
  - the drive ran, and the renderer's report counts texture units bound with the player's anisotropy;
  - the oblique grass of the castle front gets sharper (its fine structure up by at least --min-gain);
  - the HUD's own pixels (its opaque text) unchanged: the HUD's 2D draws never take the setting;
  - no pipeline built in play (samplers only: a change makes no pipeline);
  - the menu saved DOTHEROES_TEXTURE_FILTERING=16, which this check then sets back to game.

  py -3 tests/texture_filtering_check.py --install <Cubic.Heroes> [--size 1280x720]
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys

from PIL import Image, ImageChops, ImageFilter, ImageStat

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import launcher_dof_setting as setting  # noqa: E402

KEY = "DOTHEROES_TEXTURE_FILTERING"
GRASS = (40, 340, 1240, 470)      # the field's grass seen at an angle, in the game's 1280x720 pixels
HUD = (96, 58, 300, 112)          # the LIFE and MAGIC labels
LAP = ImageFilter.Kernel((3, 3), [0, 1, 0, 1, -4, 1, 0, 1, 0], scale=1, offset=128)


def box(im, b):
    s = im.size[0] / 1280.0
    return im.crop(tuple(round(v * s) for v in b))


def detail(path):
    g = box(Image.open(path).convert("L"), GRASS).filter(LAP)
    return ImageStat.Stat(ImageChops.difference(g, Image.new("L", g.size, 128))).mean[0]


def hud_text_diff(a, b):
    """the largest difference at the HUD labels' opaque (near-white) pixels of frame a"""
    ga, gb = box(Image.open(a).convert("L"), HUD), box(Image.open(b).convert("L"), HUD)
    pa, pb = ga.load(), gb.load()
    worst, n = 0, 0
    for y in range(ga.size[1]):
        for x in range(ga.size[0]):
            if pa[x, y] >= 235:
                n += 1
                worst = max(worst, abs(pa[x, y] - pb[x, y]))
    return worst, n


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--install", required=True)
    ap.add_argument("--size", default="1280x720")
    ap.add_argument("--min-gain", type=float, default=1.05)
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()
    install = os.path.abspath(a.install)
    fails = []

    def check(ok, what):
        print(("PASS: " if ok else "FAIL: ") + what, flush=True)
        if not ok:
            fails.append(what)

    def reset():
        subprocess.run([setting.worker(install), "--worker", "settings", "--install", install, "--set", f"{KEY}=game"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    reset()
    env = dict(os.environ, INSTALLED=install, PS3_SAVEDATA_PICKER="0", DOTHEROES_RENDER_RES=a.size,
               INSTALLED_KEEP="DOTHEROES_RENDER_RES,PS3RECOMP_VK_DUMP,PS3RECOMP_VK_DUMP_EVERY,PS3_SAVEDATA_PICKER",
               DRIVE=os.path.join(ROOT, "tests", "scripts", "texture_filtering_live.drive"), RUN_TAG="texfilter",
               ALSOFT_DRIVERS="null", WINDOW="0", VISIBLE="0", TOPMOST="0", KEEP_RUNS="40")
    env.pop(KEY, None)
    subprocess.run([sys.executable, os.path.join(ROOT, "tests", "boot_smoke.py"), "300"], cwd=ROOT, env=env,
                   stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    runs = sorted(glob.glob(os.path.join(ROOT, "build", "test", "boot-*-texfilter")))
    d = runs[-1] if runs else None

    def read(name):
        p = os.path.join(d, name) if d else ""
        return open(p, encoding="utf-8", errors="replace").read() if d and os.path.exists(p) else ""

    log, rep, err = read("drive.log"), read("ppfx_report.txt"), read("stderr.log")
    check("[drive] done" in log, "the drive ran" + ("" if d else " (no run directory)"))
    m = re.search(r"native texture_filtering units (\d+)", rep)
    units = int(m.group(1)) if m else 0
    check(units > 0, f"the renderer's report: {units} texture units bound with the player's anisotropy")
    shots = {k: sorted(glob.glob(os.path.join(d, "drive", f"*-{k}-*.png"))) if d else [] for k in ("tfgame", "tf16")}
    det = {k: sum(detail(p) for p in v) / len(v) if v else 0.0 for k, v in shots.items()}
    check(all(shots.values()) and det["tf16"] > a.min_gain * det["tfgame"],
          f"the oblique grass sharper at 16x: fine structure {det['tfgame']:.3f} -> {det['tf16']:.3f} "
          f"(x{det['tf16'] / det['tfgame'] if det['tfgame'] else 0:.3f}; at least x{a.min_gain})")
    if all(shots.values()):
        worst, n = hud_text_diff(shots["tfgame"][0], shots["tf16"][0])
        check(n > 50 and worst <= 2, f"the HUD's text unchanged: {n} opaque pixels, the largest difference {worst} "
                                     f"(at most 2)")
    m = re.search(r"pipelines built in play (\d+)", err)
    check(m is not None and m.group(1) == "0", f"no pipeline built in play ({m.group(1) if m else 'no line'})")
    v = setting.saved(install, KEY)
    check(v == "16", f"the in-game menu saved {KEY}={v or 'nothing'} (16 expected)")
    reset()
    check(setting.saved(install, KEY) in ("", "game"), "set back to game")
    if d and not a.keep and not fails:
        shutil.rmtree(d, ignore_errors=True)
    print("texture filtering:", "PASS" if not fails else f"FAIL ({len(fails)})", flush=True)
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
