"""The depth of field's strength changed live in the in-game menu (beta.7, issue #18): on an installed game
(--install), offscreen, tests/scripts/dof_strength_live.drive at --size: three frames at 100% (the default), then the
menu (Display & Graphics > Depth of field, left five times, as a controller drives it) to 50%, three frames, then to
0%, three frames. Checks:
  - the drive ran, and the renderer's report counts composites mixed (50%) and skipped (0%);
  - the blurred foreground gets sharper at each step (its fine structure: 0% > 50% > 100%, by at least 5% each);
  - the menu saved the last value (DOTHEROES_DOF_STRENGTH=0), which this check then sets back to 100.

  py -3 tests/dof_strength_check.py --install <Cubic.Heroes> [--size 1280x720]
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

FOREGROUND = (40, 600, 740, 715)    # the castle front's blurred foreground, in the game's 1280x720 pixels
LAP = ImageFilter.Kernel((3, 3), [0, 1, 0, 1, -4, 1, 0, 1, 0], scale=1, offset=128)


def detail(path):
    im = Image.open(path).convert("L")
    s = im.size[0] / 1280.0
    g = im.crop(tuple(round(v * s) for v in FOREGROUND)).filter(LAP)
    return ImageStat.Stat(ImageChops.difference(g, Image.new("L", g.size, 128))).mean[0]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--install", required=True)
    ap.add_argument("--size", default="1280x720")
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()
    install = os.path.abspath(a.install)
    fails = []

    def check(ok, what):
        print(("PASS: " if ok else "FAIL: ") + what, flush=True)
        if not ok:
            fails.append(what)

    subprocess.run([setting.worker(install), "--worker", "settings", "--install", install, "--set",
                    f"{setting.KEY}=100"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    env = dict(os.environ, INSTALLED=install, PS3_SAVEDATA_PICKER="0", DOTHEROES_RENDER_RES=a.size,
               INSTALLED_KEEP="DOTHEROES_RENDER_RES,PS3RECOMP_VK_DUMP,PS3RECOMP_VK_DUMP_EVERY,PS3_SAVEDATA_PICKER",
               DRIVE=os.path.join(ROOT, "tests", "scripts", "dof_strength_live.drive"), RUN_TAG="dofstrength",
               ALSOFT_DRIVERS="null", WINDOW="0", VISIBLE="0", TOPMOST="0", KEEP_RUNS="40")
    env.pop(setting.KEY, None)
    subprocess.run([sys.executable, os.path.join(ROOT, "tests", "boot_smoke.py"), "300"], cwd=ROOT, env=env,
                   stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    runs = sorted(glob.glob(os.path.join(ROOT, "build", "test", "boot-*-dofstrength")))
    d = runs[-1] if runs else None
    log = open(os.path.join(d, "drive.log"), encoding="utf-8", errors="replace").read() if d else ""
    rep = open(os.path.join(d, "ppfx_report.txt"), encoding="utf-8", errors="replace").read() if d else ""
    check("[drive] done" in log, "the drive ran" + ("" if d else " (no run directory)"))
    m = re.search(r"dof_composites skipped (\d+) mixed (\d+)", rep)
    sk, mx = (int(x) for x in m.groups()) if m else (0, 0)
    check(mx > 0 and sk > 0, f"the renderer's report: composites mixed {mx} (50%), skipped {sk} (0%)")
    shots = {k: sorted(glob.glob(os.path.join(d, "drive", f"*-{k}-*.png"))) if d else [] for k in ("s100", "s50", "s0")}
    det = {k: sum(detail(p) for p in v) / len(v) if v else 0.0 for k, v in shots.items()}
    check(all(shots.values()) and det["s50"] > 1.05 * det["s100"] and det["s0"] > 1.05 * det["s50"],
          f"the blurred foreground sharper at each step: 100% {det['s100']:.3f}, 50% {det['s50']:.3f}, "
          f"0% {det['s0']:.3f}")
    v = setting.saved(install)
    check(v == "0", f"the in-game menu saved {setting.KEY}={v or 'nothing'} (0 expected)")
    subprocess.run([setting.worker(install), "--worker", "settings", "--install", install, "--set",
                    f"{setting.KEY}=100"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    check(setting.saved(install) == "100", "set back to 100")
    if d and not a.keep and not fails:
        shutil.rmtree(d, ignore_errors=True)
    print("dof strength:", "PASS" if not fails else f"FAIL ({len(fails)})", flush=True)
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
