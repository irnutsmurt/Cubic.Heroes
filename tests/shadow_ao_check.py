"""Shadow detail and Ambient occlusion switched live in the in-game menu (beta.7 G6), with the Vulkan validation layer:
on an installed game (--install), offscreen, at --size, two runs.
  A. tests/scripts/shadow_ao_on.drive from the defaults (Standard, Off): three frames; the menu (Display & Graphics >
     Shadow detail right: High; Ambient occlusion right: On, as a controller drives it); three frames. Checks:
     - the drive ran; the menu saved DOTHEROES_SHADOW_DETAIL=high and DOTHEROES_SHADOW_OCCLUSION=on;
     - the renderer's report: one switch each; the shadow maps made at the game's size and at twice it, only the
       larger alive at the end; the occlusion drawn (runs, none failed), its two images alive;
     - the picture changed where shadows and occlusion belong -- the trees' bases, where they meet the ground (contact
       shadows) -- by at least 1.0 grey level; the open ground below them (flat, nothing near it to occlude it) by at
       most 0.2 (false occlusion on flat ground: the beta.7 review's banding on NVIDIA gave 0.45-0.75 there); the
       HUD's text not at all. The whole static ground's change is reported, not checked (its old 0.5 floor, over a
       region mostly open ground, was met only with that banding).
  B. tests/scripts/shadow_ao_off.drive from those saved settings (persistent: the game starts with High and On):
     three frames; the menu (Shadow detail left: Standard; Ambient occlusion left: Off); three frames. Checks:
     - the drive ran; the game started with both (its log); the menu saved standard and off;
     - the report: the shadow maps made at twice the size and at the game's, only the game's alive at the end; the
       occlusion drawn before the switch, its two images released after it, none alive;
     - the picture back to run A's start (the same region, within --tolerance levels), the HUD unchanged.
  Both runs: no Vulkan validation error (PS3RECOMP_VK_VALIDATION=1; the layer's known warning for the depth-only shadow
  pass shows it was active). The installation's settings start and end at the defaults.

  py -3 tests/shadow_ao_check.py --install <Cubic.Heroes> [--size 1280x720]
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys

from PIL import Image, ImageChops, ImageStat

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import launcher_dof_setting as setting  # noqa: E402

KEYS = {"DOTHEROES_SHADOW_DETAIL": "standard", "DOTHEROES_SHADOW_OCCLUSION": "off"}
SCENE = (40, 320, 1240, 600)      # the static ground below the water: the trees' bases and shadows, the hero's feet,
                                  # the grass (the game's 1280x720 pixels; the water above changes every frame)
CONTACT = (40, 320, 1240, 390)    # its upper band: the trees' bases where they meet the ground, their shadows
OPEN = (40, 390, 1240, 600)       # the rest: open flat ground and grass, nothing near it to occlude it
HUD = (96, 58, 300, 112)          # the LIFE and MAGIC labels


def box(im, b):
    s = im.size[0] / 1280.0
    return im.crop(tuple(round(v * s) for v in b))


def mean_diff(a, b, region):
    return ImageStat.Stat(ImageChops.difference(box(Image.open(a).convert("L"), region),
                                                box(Image.open(b).convert("L"), region))).mean[0]


def hud_text_diff(a, b):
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
    ap.add_argument("--tolerance", type=float, default=0.3, help="run B's end against run A's start, mean levels")
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()
    install = os.path.abspath(a.install)
    fails = []

    def check(ok, what):
        print(("PASS: " if ok else "FAIL: ") + what, flush=True)
        if not ok:
            fails.append(what)

    def set_defaults():
        cmd = [setting.worker(install), "--worker", "settings", "--install", install]
        for k, v in KEYS.items():
            cmd += ["--set", f"{k}={v}"]
        subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def run(drive, tag):
        env = dict(os.environ, INSTALLED=install, PS3_SAVEDATA_PICKER="0", DOTHEROES_RENDER_RES=a.size,
                   PS3RECOMP_VK_VALIDATION="1",
                   INSTALLED_KEEP="DOTHEROES_RENDER_RES,PS3RECOMP_VK_DUMP,PS3RECOMP_VK_DUMP_EVERY,PS3_SAVEDATA_PICKER,"
                                  "PS3RECOMP_VK_VALIDATION",
                   DRIVE=os.path.join(ROOT, "tests", "scripts", drive), RUN_TAG=tag, ALSOFT_DRIVERS="null",
                   WINDOW="0", VISIBLE="0", TOPMOST="0", KEEP_RUNS="40")
        for k in KEYS:
            env.pop(k, None)   # the installation's saved settings decide
        subprocess.run([sys.executable, os.path.join(ROOT, "tests", "boot_smoke.py"), "300"], cwd=ROOT, env=env,
                       stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        runs = sorted(glob.glob(os.path.join(ROOT, "build", "test", f"boot-*-{tag}")))
        return runs[-1] if runs else None

    def read(d, name):
        p = os.path.join(d, name) if d else ""
        return open(p, encoding="utf-8", errors="replace").read() if d and os.path.exists(p) else ""

    def shots(d, k):
        return sorted(glob.glob(os.path.join(d, "drive", f"*-{k}-*.png"))) if d else []

    def validation(d, label):
        err = read(d, "stderr.log")
        errors = len(re.findall(r"^\[vulkan\] error:", err, re.M))
        warnings = len(re.findall(r"^\[vulkan\] warning:", err, re.M))
        check(errors == 0 and warnings > 0, f"{label}: no Vulkan validation error ({errors}; the layer active: "
                                            f"{warnings} warning(s))")

    def shadow_line(rep):
        m = re.search(r"native shadow_maps x(\d+) \(switches (\d+)\): made(.*?) live now:(.*)", rep)
        if not m:
            return None
        return (int(m.group(1)), int(m.group(2)), re.findall(r"(\d+)x\d+ \(game", m.group(3)),
                re.findall(r"(\d+)x\d+;", m.group(4)))

    def ao_line(rep):
        m = re.search(r"native ao (\d+)% \((\w+) resolution\): runs (\d+), failed (\d+); switches (\d+), images released "
                      r"(\d+), live now (\d+)", rep)
        return tuple(int(m.group(i)) if i != 2 else m.group(2) for i in range(1, 8)) if m else None

    set_defaults()
    # A: on
    da = run("shadow_ao_on.drive", "shadowao-on")
    log, rep = read(da, "drive.log"), read(da, "ppfx_report.txt")
    check("[drive] done" in log, "A: the drive ran" + ("" if da else " (no run directory)"))
    got = {k: setting.saved(install, k) for k in KEYS}
    check(got == {"DOTHEROES_SHADOW_DETAIL": "high", "DOTHEROES_SHADOW_OCCLUSION": "on"},
          f"A: the in-game menu saved {', '.join(f'{k}={v or chr(45)}' for k, v in got.items())} (high, on expected)")
    sh = shadow_line(rep)
    check(sh is not None and sh[0] == 2 and sh[1] == 1 and len(set(sh[2])) == 2 and len(sh[3]) == 1 and
          int(sh[3][0]) == 2 * min(int(v) for v in sh[2]),
          f"A: shadow maps -- {sh and f'x{sh[0]}, switches {sh[1]}, made {sh[2]}, alive at the end {sh[3]}'} "
          f"(High: made at both sizes, the twice-size one alive)")
    ao = ao_line(rep)
    check(ao is not None and ao[0] == 100 and ao[1] == "half" and ao[2] > 0 and ao[3] == 0 and ao[4] == 1 and ao[6] == 2,
          f"A: ambient occlusion -- {ao and f'{ao[0]}% {ao[1]}, runs {ao[2]}, failed {ao[3]}, switches {ao[4]}, alive {ao[6]}'} "
          f"(on: drawn at half resolution, its two images alive)")
    sa, so = shots(da, "start"), shots(da, "on")
    if sa and so:
        def change(region):
            return sum(mean_diff(x, y, region) for x, y in zip(sa, so)) / min(len(sa), len(so))
        ct, op = change(CONTACT), change(OPEN)
        check(ct >= 1.0, f"A: contact shadows -- the trees' bases changed by {ct:.2f} levels (at least 1.0)")
        check(op <= 0.2, f"A: no false occlusion -- the open flat ground changed by {op:.2f} levels (at most 0.2)")
        print(f"     (the whole static ground: {change(SCENE):.2f} levels; reported, not checked)", flush=True)
        worst, n = hud_text_diff(sa[0], so[0])
        check(n > 50 and worst <= 2, f"A: the HUD's text unchanged: {n} opaque pixels, the largest difference {worst}")
    else:
        check(False, "A: the frames")
    validation(da, "A")
    # B: off, from the saved High and On
    db = run("shadow_ao_off.drive", "shadowao-off")
    log, rep, err = read(db, "drive.log"), read(db, "ppfx_report.txt"), read(db, "stderr.log")
    check("[drive] done" in log, "B: the drive ran" + ("" if db else " (no run directory)"))
    check("[ppfx] shadow detail: high" in err and "[ppfx] ambient occlusion (DOTHEROES_SHADOW_OCCLUSION): strength 100%" in err,
          "B: the game started with the saved High and On (its log)")
    got = {k: setting.saved(install, k) for k in KEYS}
    check(got == KEYS, f"B: the in-game menu saved {', '.join(f'{k}={v or chr(45)}' for k, v in got.items())} "
                       f"(standard, off expected)")
    sh = shadow_line(rep)
    check(sh is not None and sh[0] == 1 and sh[1] == 1 and len(set(sh[2])) == 2 and len(sh[3]) == 1 and
          int(sh[3][0]) == min(int(v) for v in sh[2]),
          f"B: shadow maps -- {sh and f'x{sh[0]}, switches {sh[1]}, made {sh[2]}, alive at the end {sh[3]}'} "
          f"(Standard: the twice-size one released, the game's size alive)")
    ao = ao_line(rep)
    check(ao is not None and ao[0] == 0 and ao[2] > 0 and ao[3] == 0 and ao[4] == 1 and ao[5] == 2 and ao[6] == 0,
          f"B: ambient occlusion -- {ao and f'{ao[0]}%, runs {ao[2]}, failed {ao[3]}, switches {ao[4]}, released {ao[5]}, alive {ao[6]}'} "
          f"(drawn before the switch; off: its two images released, none alive)")
    sb = shots(db, "off")
    if sa and sb:
        back = sum(mean_diff(x, y, SCENE) for x, y in zip(sa, sb)) / min(len(sa), len(sb))
        check(back <= a.tolerance, f"B: the picture back to the defaults' (run A's start): mean {back:.2f} levels in the "
                                   f"scene region (at most {a.tolerance})")
        worst, n = hud_text_diff(sa[0], sb[0])
        check(n > 50 and worst <= 2, f"B: the HUD's text unchanged: {n} opaque pixels, the largest difference {worst}")
    else:
        check(False, "B: the frames")
    validation(db, "B")
    set_defaults()
    check(all(setting.saved(install, k) in ("", v) for k, v in KEYS.items()), "the settings set back to the defaults")
    if not a.keep and not fails:
        for d in (da, db):
            if d:
                shutil.rmtree(d, ignore_errors=True)
    print("shadow and ao live:", "PASS" if not fails else f"FAIL ({len(fails)})", flush=True)
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
