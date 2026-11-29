"""Issue #19 (beta.7): the depth of field above the game's size. The game's post-effects reduce the frame to 640x360
and blur that; drawn at a larger rendering resolution, the reduction's taps (at the game's texel offsets) read only
some of the frame's pixels and fine regular detail folded into wide stripes in the blur. The renderer now makes those
reductions read an area-filtered copy at the game's size (port/native/render/ppfx_render.cpp, area_copy; turned off by
DOTHEROES_PPFX_AREA_COPY=0).

On an installed game (--install), offscreen, tests/scripts/dof_highres.drive (the castle front from a fixed save) at
1280x720 and at each of --sizes, the copy on (the default) and off. Checks, the static blurred foreground and the
in-focus centre compared with the 720p frames:
  - 1280x720: no area copy is ever made (so the renderer's work is unchanged there), and the frames' static region
    differs between the two runs by at most one level -- the game animates its final colour matrix over time, so two
    runs' frames are never bit-identical; one level is that run-to-run variation, nothing of the copy's;
  - each size: copies made with it on, none with it off;
  - stripes: the foreground area-reduced to 1280x720 against the 720p frame -- the mean absolute difference with the
    copy at most --ratio (0.90) of without it (wide stripes survive the reduction; real fine detail averages out);
  - in-focus detail and the focus edge: their fine structure against the 720p frame scaled up, within 3% of without
    the copy (the copy must not soften what is sharp).
Pictures for review (with --keep): the foreground at 1:1 with and without, and the amplified differences from 720p.
Not a judgement by itself: the pictures and the moving frames are looked at too.

  py -3 tests/dof_highres_check.py --install <Cubic.Heroes> [--sizes 1920x1080,2560x1440,3840x2160] [--keep]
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
DRIVE = os.path.join(ROOT, "tests", "scripts", "dof_highres.drive")
# regions in the game's 1280x720 pixels (the castle front)
FOREGROUND = (40, 600, 740, 715)    # out of focus, static ground (the prompts' bar excluded)
FOCUS = (440, 300, 840, 470)        # the hero and the ground around: sharp
EDGE = (480, 255, 800, 335)         # trees in focus against the blurred water and stairs
LAP = ImageFilter.Kernel((3, 3), [0, 1, 0, 1, -4, 1, 0, 1, 0], scale=1, offset=128)


def run(install, size, area, tag, secs):
    env = dict(os.environ, INSTALLED=install, PS3_SAVEDATA_PICKER="0", DOTHEROES_RENDER_RES=size,
               INSTALLED_KEEP="DOTHEROES_RENDER_RES,PS3RECOMP_VK_DUMP,PS3RECOMP_VK_DUMP_EVERY,PS3_SAVEDATA_PICKER",
               DRIVE=DRIVE, RUN_TAG=tag, ALSOFT_DRIVERS="null", WINDOW="0", VISIBLE="0", TOPMOST="0",
               KEEP_RUNS=str(max(int(os.environ.get("KEEP_RUNS", "0") or 0), 40)))   # this check's runs all kept until compared
    if not area:
        env["DOTHEROES_PPFX_AREA_COPY"] = "0"
    else:
        env.pop("DOTHEROES_PPFX_AREA_COPY", None)
    subprocess.run([sys.executable, os.path.join(ROOT, "tests", "boot_smoke.py"), str(secs)], cwd=ROOT, env=env,
                   stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    d = sorted(glob.glob(os.path.join(ROOT, "build", "test", f"boot-*-{tag}")))
    return d[-1] if d else None


def outcome(d):
    """(drive done?, area copies made, the stills, the moving frames)"""
    log = open(os.path.join(d, "drive.log"), encoding="utf-8", errors="replace").read() if d else ""
    rep = open(os.path.join(d, "ppfx_report.txt"), encoding="utf-8", errors="replace").read() if d else ""
    m = re.search(r"native area_copies (\d+)", rep)
    shots = sorted(glob.glob(os.path.join(d, "drive", "*.png"))) if d else []
    return ("[drive] done" in log, int(m.group(1)) if m else -1, [p for p in shots if "-still" in p],
            [p for p in shots if "-move" in p])


def energy(im):
    g = im.convert("L").filter(LAP)
    return ImageStat.Stat(ImageChops.difference(g, Image.new("L", g.size, 128))).mean[0]


def detail(ref, im, reg):
    """fine structure of reg at im's size against the 720p frame's scaled up smoothly"""
    s = im.size[0] / 1280.0
    box = tuple(round(v * s) for v in reg)
    up = ref.crop(reg).resize((box[2] - box[0], box[3] - box[1]), Image.BICUBIC)
    return energy(im.crop(box)) / max(energy(up), 1e-6)


def reduced_diff(ref, im, reg):
    """the region of im area-reduced to 1280x720 against the 720p frame: mean absolute difference, and the picture"""
    small = im.resize((1280, 720), Image.BOX).crop(reg)
    d = ImageChops.difference(small, ref.crop(reg)).convert("L")
    return ImageStat.Stat(d).mean[0], d


def mean(v):
    return sum(v) / len(v) if v else 0.0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--install", required=True, help="an installed Cubic.Heroes folder")
    ap.add_argument("--sizes", default="1920x1080,2560x1440,3840x2160")
    ap.add_argument("--ratio", type=float, default=0.90)
    ap.add_argument("--secs", type=int, default=240)
    ap.add_argument("--keep", help="a folder for the pictures")
    a = ap.parse_args()
    install = os.path.abspath(a.install)
    fails, notes = [], []

    def check(ok, what):
        print(("PASS: " if ok else "FAIL: ") + what, flush=True)
        if not ok:
            fails.append(what)

    runs = {}
    for size in ["1280x720"] + [s.strip() for s in a.sizes.split(",") if s.strip()]:
        for area in (1, 0):
            d = run(install, size, area, f"dofhr-{size}-a{area}", a.secs)
            runs[(size, area)] = (d,) + outcome(d)
            ok, n, stills, moves = runs[(size, area)][1:]
            check(ok and len(stills) >= 4, f"{size}, copy {'on' if area else 'off'}: the drive ran ({len(stills)} still "
                                            f"frames, {len(moves)} moving){'' if d else ' -- no run directory'}")
    ref = [Image.open(p).convert("RGB") for p in runs[("1280x720", 0)][3]]
    if not ref:
        print("FAIL: no 720p frames")
        return 1
    # 720p: nothing changes
    on720 = [Image.open(p).convert("RGB") for p in runs[("1280x720", 1)][3]]
    check(runs[("1280x720", 1)][2] == 0 and runs[("1280x720", 0)][2] == 0,
          f"1280x720: no area copy made (on {runs[('1280x720', 1)][2]}, off {runs[('1280x720', 0)][2]})")
    most = [max(hi for lo, hi in ImageChops.difference(x.crop(FOREGROUND), y.crop(FOREGROUND)).getextrema())
            for x, y in zip(on720, ref)]
    check(bool(most) and max(most) <= 1, f"1280x720: the static region with the switch on and off differs by at most "
                                         f"{max(most) if most else '-'} level(s) (the run-to-run variation: at most 1)")
    for size in [s.strip() for s in a.sizes.split(",") if s.strip()]:
        on, off = runs[(size, 1)], runs[(size, 0)]
        check(on[2] > 0 and off[2] == 0, f"{size}: area copies made with it on ({on[2]}), none off ({off[2]})")
        ims = {k: [Image.open(p).convert("RGB") for p in r[3]] for k, r in (("on", on), ("off", off))}
        n = min(len(ref), len(ims["on"]), len(ims["off"]))
        if not n:
            continue
        st = {k: mean([reduced_diff(ref[i], ims[k][i], FOREGROUND)[0] for i in range(n)]) for k in ims}
        check(st["on"] <= a.ratio * st["off"],
              f"{size}: stripes -- the foreground reduced to 720p differs from 720p by {st['on']:.2f} with the copy, "
              f"{st['off']:.2f} without (at most {a.ratio:.2f} of it)")
        for name, reg in (("in-focus detail", FOCUS), ("focus edge", EDGE)):
            v = {k: mean([detail(ref[i], ims[k][i], reg) for i in range(n)]) for k in ims}
            check(abs(v["on"] - v["off"]) <= 0.03 * v["off"],
                  f"{size}: {name} {v['on']:.3f} with the copy, {v['off']:.3f} without (within 3%)")
        if a.keep:
            os.makedirs(a.keep, exist_ok=True)
            s = ims["on"][0].size[0] / 1280.0
            box = tuple(round(v * s) for v in FOREGROUND)
            for k in ("off", "on"):
                ims[k][0].crop(box).save(os.path.join(a.keep, f"{size}-foreground-{k}-1to1.png"))
                reduced_diff(ref[0], ims[k][0], FOREGROUND)[1].point(lambda x: min(255, x * 8)).save(
                    os.path.join(a.keep, f"{size}-difference-from-720p-{k}-x8.png"))
            for k, r in (("off", off), ("on", on)):
                for j, p in enumerate(r[4][:6]):
                    m = Image.open(p).convert("RGB")
                    m.crop(box).save(os.path.join(a.keep, f"{size}-moving{j}-{k}-1to1.png"))
    if not a.keep:
        for r in runs.values():
            if r[0]:
                shutil.rmtree(r[0], ignore_errors=True)
    print("dof highres:", "PASS" if not fails else f"FAIL ({len(fails)})", flush=True)
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
