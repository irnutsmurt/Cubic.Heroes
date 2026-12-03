#!/usr/bin/env python3
"""HDR switched live (beta.7 H1): on an installed game (--install), windowed on a display with Windows' HDR on, on
screen -- run only with the owner's approval in force (tests/desktop_guard.py allow MINUTES "WHAT"); Windows only.
tests/scripts/hdr_live.drive turns HDR on in the in-game menu, the brightness up to 400 nits and back to "Match
Windows", HDR off, on and off again. From the game's log (ps3recomp 0182-0186):
  - the window's display reported with Windows' HDR on;
  - the window's swapchains, in order: SDR (the start), HDR10, SDR, HDR10, SDR -- each switch followed at once; every
    SDR swapchain in the start's format, every HDR10 one A2B10G10R10 / A2R10G10B10;
  - the paper white: Windows' SDR white level at each HDR start ("Match Windows"), 400 nits reached, Windows' level
    again after the way back;
  - no game pipeline built in play (the encode's pipelines are the runtime's own);
  - the drive ran to its end, no crash or hang report; the menu saved HDR off and "Match Windows".

  py -3 tests/hdr_live_check.py --install <Cubic.Heroes> [--keep]
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import desktop_guard  # noqa: E402
import launcher_dof_setting as setting  # noqa: E402

HDR10_FORMATS = {58, 64}   # VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_UNORM_PACK32
SWAP = re.compile(r"window swapchain (\d+)x(\d+), \d+ images, format (\d+), present mode \w+, output (HDR10|scRGB|SDR)")
PAPER = re.compile(r"HDR output: paper white (\d+) nits")
DISPLAY = re.compile(r"the window's display: Windows HDR (on|off) \(.*SDR white (\d+) nits\)")
BUILT = re.compile(r"pipelines built in play (\d+)")


def set_settings(install, **kv):
    for k, v in kv.items():
        subprocess.run([setting.worker(install), "--worker", "settings", "--install", install, "--set", f"{k}={v}"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--install", required=True)
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()
    if os.name != "nt":
        sys.exit("Windows only (Windows' HDR state is read through DXGI)")
    if not desktop_guard.onscreen_allowed():
        sys.exit("on-screen runs are not approved (tests/desktop_guard.py allow MINUTES \"WHAT\")")
    install = os.path.abspath(a.install)
    fails = []

    def check(ok, what):
        print(("PASS: " if ok else "FAIL: ") + what, flush=True)
        if not ok:
            fails.append(what)

    crash = os.path.join(install, "logs", "crash")
    reports0 = set(os.listdir(crash)) if os.path.isdir(crash) else set()
    set_settings(install, DOTHEROES_HDR="off", DOTHEROES_HDR_BRIGHTNESS="auto")
    env = dict(os.environ, INSTALLED=install, PS3_SAVEDATA_PICKER="0", INSTALLED_KEEP="PS3_SAVEDATA_PICKER",
               DRIVE=os.path.join(ROOT, "tests", "scripts", "hdr_live.drive"), RUN_TAG="hdrlive",
               ALSOFT_DRIVERS="null", WINDOW="1", VISIBLE="1", TOPMOST="1", KEEP_RUNS="40")
    for k in ("DOTHEROES_HDR", "DOTHEROES_HDR_BRIGHTNESS", "PS3RECOMP_VK_HDR", "PS3RECOMP_VK_HDR_PAPER"):
        env.pop(k, None)
    subprocess.run([sys.executable, os.path.join(ROOT, "tests", "boot_smoke.py"), "300"], cwd=ROOT, env=env,
                   stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    runs = sorted(glob.glob(os.path.join(ROOT, "build", "test", "boot-*-hdrlive")))
    d = runs[-1] if runs else None
    rd = lambda n: open(os.path.join(d, n), encoding="utf-8", errors="replace").read() if d and \
        os.path.exists(os.path.join(d, n)) else ""
    log, err, rep = rd("drive.log"), rd("stderr.log"), rd("ppfx_report.txt")
    check("[drive] done" in log, "the drive ran to its end" + ("" if d else " (no run directory)"))

    disp = DISPLAY.findall(err)
    white = int(disp[0][1]) if disp else 0
    check(bool(disp) and all(s == "on" for s, _ in disp),
          f"the window's display: Windows HDR {', '.join(s for s, _ in disp) or 'never reported'}"
          f" (SDR white {white} nits)")

    # the swapchains and the paper whites, in the log's order
    events = []
    for ln in err.splitlines():
        m = SWAP.search(ln)
        if m:
            events.append(("swap", m.group(4), int(m.group(3))))
            continue
        m = PAPER.search(ln)
        if m:
            events.append(("paper", int(m.group(1)), 0))
    outs = [e[1] for e in events if e[0] == "swap"]
    seq = [o for i, o in enumerate(outs) if i == 0 or o != outs[i - 1]]
    check(seq == ["SDR", "HDR10", "SDR", "HDR10", "SDR"],
          f"the swapchains' output in order: {' -> '.join(seq) or 'none'} ({len(outs)} swapchains)")
    sdr_fmt = {e[2] for e in events if e[0] == "swap" and e[1] == "SDR"}
    hdr_fmt = {e[2] for e in events if e[0] == "swap" and e[1] == "HDR10"}
    check(len(sdr_fmt) == 1, f"every SDR swapchain in one format: {sorted(sdr_fmt)}")
    check(bool(hdr_fmt) and hdr_fmt <= HDR10_FORMATS, f"the HDR10 swapchains' formats {sorted(hdr_fmt)} (10-bit)")

    # the paper whites logged within each HDR stretch
    stretches, cur, on = [], None, False
    for kind, v, _ in events:
        if kind == "swap":
            if v == "HDR10" and not on:
                cur = []
                stretches.append(cur)
            on = v == "HDR10"
        elif kind == "paper" and on and cur is not None:
            cur.append(v)
    print("paper whites by HDR stretch:", stretches, flush=True)
    first = stretches[0] if stretches else []
    check(len(stretches) == 2, f"two HDR stretches ({len(stretches)})")
    check(bool(first) and first[0] == white and 400 in first and first[-1] == white and
          first.index(400) < len(first) - 1,
          f"the first: Match Windows ({white}), up to 400 nits, back to {white}: {first}")
    check(len(stretches) > 1 and stretches[1][:1] == [white],
          f"the second starts at Match Windows ({white}): {stretches[1] if len(stretches) > 1 else []}")

    m = BUILT.search(rep) or BUILT.search(err)
    check(m is not None and int(m.group(1)) == 0,
          f"game pipelines built in play: {m.group(1) if m else 'not reported'}")
    new = sorted((set(os.listdir(crash)) if os.path.isdir(crash) else set()) - reports0)
    check(not new, "no crash or hang report" + (": " + ", ".join(new) if new else ""))
    h, b = setting.saved(install, "DOTHEROES_HDR"), setting.saved(install, "DOTHEROES_HDR_BRIGHTNESS")
    check(h == "off" and b == "auto", f"the menu saved HDR {h or '(default)'}, brightness {b or '(default)'}")
    set_settings(install, DOTHEROES_HDR="off", DOTHEROES_HDR_BRIGHTNESS="auto")
    if d and not a.keep and not fails:
        shutil.rmtree(d, ignore_errors=True)
    elif d:
        print("run kept:", d, flush=True)
    print("hdr live:", "PASS" if not fails else f"FAIL ({len(fails)})", flush=True)
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
