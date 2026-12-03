#!/usr/bin/env python3
"""HDR across displays (beta.7 H1/H2): an installed game windowed with HDR "On" on the primary display (Windows' HDR on
there), its window dragged (Win32) onto another display whose Windows HDR is off and back. On screen -- run only with
the owner's approval in force (tests/desktop_guard.py allow MINUTES "WHAT"); Windows only; needs two displays.

From the game's log (ps3recomp 0182-0187): the window's display reported on, off, on; the swapchains HDR10, SDR,
HDR10 as the window moved; the highlights (H2) on, off, on with them; no crash or hang report; the game ends as a
player ends it (the window's close, twice).

    tests/hdr_display_move_check.py --install DIR

The installation's config/window.json and settings are kept aside and put back afterwards."""
import argparse
import ctypes
import ctypes.wintypes as wt
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import desktop_guard  # noqa: E402
import window_place_check as wp  # noqa: E402

u = ctypes.windll.user32 if os.name == "nt" else None
SWAP = re.compile(r"window swapchain (\d+)x(\d+), \d+ images, format (\d+), present mode \w+, output (HDR10|scRGB|SDR)")
DISPLAY = re.compile(r"the window's display: Windows HDR (on|off)")
HL = re.compile(r"render: HDR highlights (on|off)")


class MONITORINFO(ctypes.Structure):
    _fields_ = [("cbSize", wt.DWORD), ("rcMonitor", wt.RECT), ("rcWork", wt.RECT), ("dwFlags", wt.DWORD)]


def monitors():
    out = []

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HMONITOR, wt.HDC, ctypes.POINTER(wt.RECT), wt.LPARAM)
    def each(h, _dc, _r, _l):
        mi = MONITORINFO()
        mi.cbSize = ctypes.sizeof(mi)
        u.GetMonitorInfoW(h, ctypes.byref(mi))
        w = mi.rcWork
        out.append((bool(mi.dwFlags & 1), w.left, w.top, w.right - w.left, w.bottom - w.top))
        return True
    u.EnumDisplayMonitors(0, 0, each, 0)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--install", required=True)
    a = ap.parse_args()
    if os.name != "nt":
        sys.exit("Windows only")
    if not desktop_guard.onscreen_allowed():
        sys.exit("on-screen runs are not approved (tests/desktop_guard.py allow MINUTES \"WHAT\")")
    mons = monitors()
    prim = [m for m in mons if m[0]]
    other = [m for m in mons if not m[0]]
    if not prim or not other:
        sys.exit("needs a second display")
    root = os.path.abspath(a.install)
    act = json.load(open(os.path.join(root, "active.json"), encoding="utf-8"))["active"]
    exe = os.path.join(root, "builds", act, "dotheroes.exe")
    wj = os.path.join(root, "config", "window.json")
    kept = wj + ".kept-by-test"
    if os.path.exists(wj):
        shutil.copy2(wj, kept)
    logs = os.path.join(root, "logs")
    crash = os.path.join(logs, "crash")
    reports0 = set(os.listdir(crash)) if os.path.isdir(crash) else set()
    fails = []

    def check(ok, what):
        print(("PASS: " if ok else "FAIL: ") + what, flush=True)
        if not ok:
            fails.append(what)

    try:
        p = wp.start(exe, root, ["DOTHEROES_HDR=on", "DOTHEROES_HDR_HIGHLIGHTS=medium"])
        h = wp.wait_window(p)
        if not h:
            sys.exit("the game's window never appeared")
        time.sleep(20)   # the logos, the title movie: the swapchain HDR10 by now
        u.ShowWindow(h, 9)
        _, px, py, pw, ph = prim[0]
        _, ox, oy, ow, oh = other[0]
        u.SetWindowPos(h, 0, px + 60, py + 60, 0, 0, 0x0004 | 0x0001)
        time.sleep(6)
        print("on the primary display:", wp.rect(h), flush=True)
        u.SetWindowPos(h, 0, ox + 40, oy + 40, 0, 0, 0x0004 | 0x0001)
        time.sleep(8)
        print("on the other display:", wp.rect(h), flush=True)
        u.SetWindowPos(h, 0, px + 60, py + 60, 0, 0, 0x0004 | 0x0001)
        time.sleep(8)
        print("back on the primary display:", wp.rect(h), flush=True)
        try:
            code = wp.close_game(p, h)
        except subprocess.TimeoutExpired:
            p.kill()
            code = None
            fails.append("the game did not end within 60 s of the second close")
        check(code == 0, f"the game's exit status {code}")
    finally:
        if os.path.exists(kept):
            shutil.move(kept, wj)
    log = max(glob.glob(os.path.join(logs, "game*.log")), key=os.path.getmtime, default=None)
    err = open(log, encoding="utf-8", errors="replace").read() if log else ""
    disp = DISPLAY.findall(err)
    outs = [m.group(4) for m in SWAP.finditer(err)]
    seq = [o for i, o in enumerate(outs) if i == 0 or o != outs[i - 1]]
    hl = HL.findall(err)
    hls = [o for i, o in enumerate(hl) if i == 0 or o != hl[i - 1]]
    check(disp[:3] == ["on", "off", "on"], f"the window's display: {', '.join(disp) or 'never reported'}")
    check(seq[-3:] == ["HDR10", "SDR", "HDR10"], f"the swapchains: {' -> '.join(seq) or 'none'}")
    check(hls[-3:] == ["on", "off", "on"], f"the highlights: {', '.join(hls) or 'never said'}")
    new = sorted((set(os.listdir(crash)) if os.path.isdir(crash) else set()) - reports0)
    check(not new, "no crash or hang report" + (": " + ", ".join(new) if new else ""))
    print("hdr display move:", "PASS" if not fails else f"FAIL ({len(fails)})", flush=True)
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
