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
  - in-focus detail: the hero and the ground around, their fine structure against the 720p frame scaled up, within 3%
    of without the copy (the copy must not soften what is sharp);
  - the focus edge (the transition between focus and blur), each size:
    - the trees in focus: their interiors' fine structure within 3% of without the copy;
    - the ground from the hero's feet (in focus) down the screen (blurred), static: its in-focus rows within 3% of
      without the copy; its transition rows reduced to 720p at most --ratio as far from the 720p frame as without
      the copy (the transition as the game draws it); each 30-row band of the transition no further from it than
      without the copy (0.2 levels' allowance: a halo or a shifted blur in one band shows); the rows' stripes along
      the transition and the blur (the row-to-row variation of that difference) at most --ratio of without;
    - the animated water and the blurred stairs behind the trees: reported (their blur is what the copy corrects;
      the water's animation differs from run to run), not judged;
    - a self-check (--no-self-check skips it): the same items on the frames with injected faults -- the in-focus area
      softened slightly, a 4-level halo band in the transition, the stripes put back (the frames without the copy) --
      each must be caught, so the items can fail.
Pictures for review (with --keep): the foreground at 1:1 with and without, and the amplified differences from 720p.

NOT MEASURABLE ON THIS HARDWARE (beta.7 integration): a size above 720p whose drive ran to its end, but whose frame
captures did not keep up (the drive's "no whole frame" lines: every frame dumped at the full size, too slow on this
machine) so that fewer than four still frames were saved, is reported as not measurable here -- its comparisons are
not made, and the result is neither PASS nor FAIL: the last line says which sizes were not validated, and the exit
status is 3 (0 PASS, 1 FAIL). It is never a pass for those sizes. 720p (the reference) and the sizes given in
--required-sizes are never "not measurable": a missed precondition there is a FAIL (the Windows qualification requires
3840x2160 this way).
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

from statistics import pstdev

from PIL import Image, ImageChops, ImageFilter, ImageStat

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DRIVE = os.path.join(ROOT, "tests", "scripts", "dof_highres.drive")
# regions in the game's 1280x720 pixels (the castle front)
FOREGROUND = (40, 600, 740, 715)    # out of focus, static ground (the prompts' bar excluded)
FOCUS = (440, 300, 840, 470)        # the hero and the ground around: sharp
EDGE = (480, 255, 800, 335)         # trees in focus against the blurred water and stairs
TREES = ((490, 262, 533, 305), (683, 262, 727, 305), (747, 262, 790, 305))   # the trees' in-focus interiors
BEHIND = {"water": ((539, 255, 559, 302), (667, 255, 680, 302), (732, 255, 743, 295)),
          "stairs": ((567, 258, 660, 305),)}  # the blurred background between and behind them
GROUND_X = ((40, 540), (750, 1240))  # the ground left and right of the hero's column
GROUND_FOCUS = (380, 440)            # rows: in focus at the hero's feet
GROUND_TRANSITION = (440, 560)       # rows: focus to blur
GROUND_END = 710                     # the blurred rows end (the frame's last rows excluded)
PROMPTS_TOP = 620                    # the right side's rows stop at the prompts' bar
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
    """(drive done?, area copies made, the stills, the moving frames, the captures the drive missed)"""
    log = open(os.path.join(d, "drive.log"), encoding="utf-8", errors="replace").read() if d else ""
    rep = open(os.path.join(d, "ppfx_report.txt"), encoding="utf-8", errors="replace").read() if d else ""
    m = re.search(r"native area_copies (\d+)", rep)
    shots = sorted(glob.glob(os.path.join(d, "drive", "*.png"))) if d else []
    return ("[drive] done" in log, int(m.group(1)) if m else -1, [p for p in shots if "-still" in p],
            [p for p in shots if "-move" in p], len(re.findall(r"shot \S+: no whole frame", log)))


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


def ground_spans(y):
    return [GROUND_X[0]] + ([GROUND_X[1]] if y < PROMPTS_TOP else [])


def ground_detail(ref, ims, rows):
    return mean([detail(ref[i], ims[i], (x0, rows[0], x1, rows[1])) for i in range(len(ims)) for x0, x1 in GROUND_X])


def ground_rows(ref, ims):
    """per 720p row of the transition and the blur: the mean |frame reduced to 720p - the 720p frame|"""
    rows = {y: 0.0 for y in range(GROUND_TRANSITION[0], GROUND_END)}
    for i in range(len(ims)):
        d = ImageChops.difference(ims[i].resize((1280, 720), Image.BOX).convert("L"), ref[i].convert("L"))
        for y in rows:
            sp = ground_spans(y)
            rows[y] += sum(ImageStat.Stat(d.crop((x0, y, x1, y + 1))).mean[0] for x0, x1 in sp) / len(sp) / len(ims)
    return rows


def transition_items(ref, on, off, ratio):
    """the focus edge's items: [(ok, what, key)] -- key names the item (the self-check's faults target them)"""
    out = []
    v = {k: mean([sum(detail(ref[i], ims[i], b) for b in TREES) for i in range(len(ims))]) for k, ims in
         (("on", on), ("off", off))}
    out.append((abs(v["on"] - v["off"]) <= 0.03 * v["off"], f"focus edge: the trees in focus {v['on']:.3f} with the "
                f"copy, {v['off']:.3f} without (within 3%)", "trees"))
    g = {k: ground_detail(ref, ims, GROUND_FOCUS) for k, ims in (("on", on), ("off", off))}
    out.append((abs(g["on"] - g["off"]) <= 0.03 * g["off"], f"focus edge: the ground in focus at the hero's feet "
                f"{g['on']:.3f} with the copy, {g['off']:.3f} without (within 3%)", "ground_focus"))
    ro, rf = ground_rows(ref, on), ground_rows(ref, off)
    tr = range(*GROUND_TRANSITION)
    mo, mf = mean([ro[y] for y in tr]), mean([rf[y] for y in tr])
    out.append((mo <= ratio * mf, f"focus edge: the ground's transition reduced to 720p differs from 720p by {mo:.2f} "
                f"with the copy, {mf:.2f} without (at most {ratio:.2f} of it)", "transition"))
    bands = [(y, y + 30) for y in range(GROUND_TRANSITION[0], GROUND_TRANSITION[1], 30)]
    bo = [mean([ro[y] for y in range(*b)]) for b in bands]
    bf = [mean([rf[y] for y in range(*b)]) for b in bands]
    out.append((all(x <= y + 0.2 for x, y in zip(bo, bf)), "focus edge: each band of the transition (rows " +
                ", ".join(f"{b[0]}-{b[1]}: {x:.2f}/{y:.2f}" for b, x, y in zip(bands, bo, bf)) +
                ", with/without the copy) no further from 720p than without (+0.2)", "bands"))
    so = pstdev([ro[y + 1] - ro[y] for y in range(GROUND_TRANSITION[0], GROUND_END - 1)])
    sf = pstdev([rf[y + 1] - rf[y] for y in range(GROUND_TRANSITION[0], GROUND_END - 1)])
    out.append((so <= ratio * sf, f"focus edge: the stripes along the transition and the blur (row-to-row variation) "
                f"{so:.2f} with the copy, {sf:.2f} without (at most {ratio:.2f} of it)", "stripes"))
    return out


def behind_notes(ref, on, off):
    out = []
    for name, boxes in BEHIND.items():
        v = {k: mean([sum(detail(ref[i], ims[i], b) for b in boxes) for i in range(len(ims))]) for k, ims in
             (("on", on), ("off", off))}
        out.append(f"focus edge: the {name} behind the trees (blurred, reported) {v['on']:.3f} with the copy, "
                   f"{v['off']:.3f} without ({(v['on'] / v['off'] - 1) * 100:+.1f}%)")
    return out


def self_check(ref, on, off, ratio):
    """the items on the frames with injected faults: each fault must be caught by the items it targets"""
    def soften(im):
        return im.filter(ImageFilter.GaussianBlur(0.6 * im.size[0] / 1920.0))

    def halo(im):
        m = im.copy()
        s = m.size[0] / 1280.0
        y0, y1 = int(470 * s), int(500 * s)
        m.paste(m.crop((0, y0, m.size[0], y1)).point(lambda v: min(255, v + 4)), (0, y0))
        return m
    out = []
    for what, frames, keys in (("the in-focus area softened slightly (0.6-pixel blur)", [soften(m) for m in on],
                                {"trees", "ground_focus"}),
                               ("a 4-level halo band in the transition", [halo(m) for m in on], {"transition", "bands"}),
                               ("the stripes put back (the frames without the copy)", off, {"transition", "stripes"})):
        failed = [k for ok, _, k in transition_items(ref, frames, off, ratio) if not ok and k in keys]
        out.append((bool(failed), f"self-check: {what} -- caught by {', '.join(failed) if failed else 'nothing'}"))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--install", required=True, help="an installed Cubic.Heroes folder")
    ap.add_argument("--sizes", default="1920x1080,2560x1440,3840x2160")
    ap.add_argument("--ratio", type=float, default=0.90)
    ap.add_argument("--secs", type=int, default=240)
    ap.add_argument("--keep", help="a folder for the pictures")
    ap.add_argument("--no-self-check", action="store_true", help="skip the injected faults' check")
    ap.add_argument("--required-sizes", default="", help="sizes that must be measured here: their missed precondition "
                                                         "is a FAIL, never 'not measurable' (e.g. 3840x2160 on Windows)")
    a = ap.parse_args()
    install = os.path.abspath(a.install)
    required = {s.strip() for s in a.required_sizes.split(",") if s.strip()}
    fails, notes = [], []
    unmeasurable = {}   # size -> why its comparisons could not be made on this machine

    def check(ok, what):
        print(("PASS: " if ok else "FAIL: ") + what, flush=True)
        if not ok:
            fails.append(what)

    runs = {}
    for size in ["1280x720"] + [s.strip() for s in a.sizes.split(",") if s.strip()]:
        for area in (1, 0):
            d = run(install, size, area, f"dofhr-{size}-a{area}", a.secs)
            runs[(size, area)] = (d,) + outcome(d)
            ok, n, stills, moves, missed = runs[(size, area)][1:]
            what = (f"{size}, copy {'on' if area else 'off'}: the drive ran ({len(stills)} still frames, {len(moves)} "
                    f"moving{f'; {missed} captures missed' if missed else ''}){'' if d else ' -- no run directory'}")
            if ok and len(stills) < 4 and missed and size != "1280x720" and size not in required:
                unmeasurable.setdefault(size, []).append(what)
                print(f"NOT MEASURABLE: {what} -- the frame captures did not keep up on this machine", flush=True)
            else:
                check(ok and len(stills) >= 4, what)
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
        if size in unmeasurable:
            print(f"NOT MEASURABLE: {size}: its comparisons not made -- not validated on this hardware", flush=True)
            continue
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
        v = {k: mean([detail(ref[i], ims[k][i], FOCUS) for i in range(n)]) for k in ims}
        check(abs(v["on"] - v["off"]) <= 0.03 * v["off"],
              f"{size}: in-focus detail {v['on']:.3f} with the copy, {v['off']:.3f} without (within 3%)")
        r6, on6, off6 = ref[:n], ims["on"][:n], ims["off"][:n]
        for ok, what, _ in transition_items(r6, on6, off6, a.ratio):
            check(ok, f"{size}: {what}")
        for what in behind_notes(r6, on6, off6):
            print(f"NOTE: {size}: {what}", flush=True)
        if not a.no_self_check:
            for ok, what in self_check(r6, on6, off6, a.ratio):
                check(ok, f"{size}: {what}")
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
    if fails:
        print(f"dof highres: FAIL ({len(fails)})" + (f"; not measurable here: {', '.join(sorted(unmeasurable))}"
                                                     if unmeasurable else ""), flush=True)
        return 1
    if unmeasurable:
        print(f"dof highres: NOT MEASURABLE ON THIS HARDWARE at {', '.join(sorted(unmeasurable))} -- those sizes not "
              f"validated (not a pass); the other sizes PASS", flush=True)
        return 3
    print("dof highres: PASS", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
