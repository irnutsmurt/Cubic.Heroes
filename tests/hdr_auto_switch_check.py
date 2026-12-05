#!/usr/bin/env python3
"""Automatic Windows HDR (beta.7, ps3recomp 0189): an installed game (--install) switches Windows' HDR on for its
display while its HDR is on, and puts it back. On screen -- run only with the owner's approval in force
(tests/desktop_guard.py allow MINUTES "WHAT"); Windows only; needs an HDR-capable primary display, and for the move a
second display that cannot show HDR. Every display's Windows HDR state is noted first and put back at the end, whatever
happens; the installation's config/window.json too.

Each scenario is a session of the installed game, started as a player starts it (no arguments), HDR on, windowed on
the primary display unless said; checked from outside (DisplayConfig, the test's own reading) and in the game's log:

  start-stop       Windows' HDR off: switched on (HDR10 output), the record kept and the watchdog running while the
                   game runs; the game closed as a player closes it: back off, the record gone, the watchdog ended
  borderless       the same in borderless fullscreen
  exclusive        the same in exclusive fullscreen
  already-on       Windows' HDR already on: left alone (never switched, no record), still on after the game
  crash            the game's process ended from outside (TerminateProcess): the watchdog puts it back
  tree-kill        its process tree ended (taskkill /F /T): the watchdog is not in it, and puts it back
  play-kill        started by `CubicHeroes --play` (RecompLauncher's, Heroic's, Steam's way: the game in the launcher's
                   job), then CubicHeroes ended from outside -- the game ends with its job; the watchdog, which left
                   the job, puts it back
  player-off       Windows' HDR switched off by the player while the game runs: left off, not switched on again
  player-on-again  off and on again by the player: theirs -- still on after the game
  move             the window moved to the SDR display: the primary back off; moved back: on again; off at the end
  sdr-display      the game started on the SDR display: nothing switched
  earlier-session  a record an ended session left, its display on: put back when the next session starts (HDR off)
  menu             HDR turned off and on in the in-game menu (tests/scripts/hdr_live.drive, boot_smoke): Windows' HDR
                   follows -- on, off, on, off

    py -3 tests/hdr_auto_switch_check.py --install DIR [--only NAME,NAME]
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import glob
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import desktop_guard  # noqa: E402

if os.name == "nt":
    import window_place_check as wp  # noqa: E402
    u = ctypes.WinDLL("user32")
    k32 = ctypes.WinDLL("kernel32")

SWAP = re.compile(r"window swapchain \d+x\d+, \d+ images, format \d+, present mode \w+, output (HDR10|scRGB|SDR)")
SCENARIOS = ["start-stop", "borderless", "exclusive", "already-on", "crash", "tree-kill", "play-kill",
             "player-off", "player-on-again", "move", "sdr-display", "earlier-session", "menu"]


# ---- the displays, read and switched by the test itself (DisplayConfig) -------------------------------------------

class LUID(ctypes.Structure):
    _fields_ = [("Low", wt.DWORD), ("High", wt.LONG)]


class HEAD(ctypes.Structure):
    _fields_ = [("type", ctypes.c_int), ("size", ctypes.c_uint32), ("adapter", LUID), ("id", ctypes.c_uint32)]


class SRCNAME(ctypes.Structure):
    _fields_ = [("h", HEAD), ("gdi", ctypes.c_wchar * 32)]


class TGTNAME(ctypes.Structure):
    _fields_ = [("h", HEAD), ("flags", ctypes.c_uint32), ("tech", ctypes.c_int), ("man", ctypes.c_uint16),
                ("prod", ctypes.c_uint16), ("conn", ctypes.c_uint32), ("friendly", ctypes.c_wchar * 64),
                ("path", ctypes.c_wchar * 128)]


class INFO1(ctypes.Structure):
    _fields_ = [("h", HEAD), ("value", ctypes.c_uint32), ("enc", ctypes.c_int), ("bpc", ctypes.c_uint32)]


class INFO2(ctypes.Structure):
    _fields_ = [("h", HEAD), ("value", ctypes.c_uint32), ("enc", ctypes.c_int), ("bpc", ctypes.c_uint32),
                ("mode", ctypes.c_int)]


class SETV(ctypes.Structure):
    _fields_ = [("h", HEAD), ("value", ctypes.c_uint32)]


def _head(obj, typ, luid, tid):
    obj.h.type, obj.h.size = typ, ctypes.sizeof(obj)
    obj.h.adapter, obj.h.id = luid, tid


def displays():
    """[{gdi, key, name, luid, id, capable, on}] for every active display"""
    n, m = ctypes.c_uint32(), ctypes.c_uint32()
    if u.GetDisplayConfigBufferSizes(2, ctypes.byref(n), ctypes.byref(m)):
        return []
    paths, modes = (ctypes.c_byte * (72 * n.value))(), (ctypes.c_byte * (64 * max(m.value, 1)))()
    if u.QueryDisplayConfig(2, ctypes.byref(n), paths, ctypes.byref(m), modes, None):
        return []
    out = []
    raw = bytes(paths)
    for k in range(n.value):
        slo, shi, sid = struct.unpack_from("<IiI", raw, k * 72)
        tlo, thi, tid = struct.unpack_from("<IiI", raw, k * 72 + 20)
        sn, tn = SRCNAME(), TGTNAME()
        _head(sn, 1, LUID(slo, shi), sid)
        _head(tn, 2, LUID(tlo, thi), tid)
        u.DisplayConfigGetDeviceInfo(ctypes.byref(sn))
        u.DisplayConfigGetDeviceInfo(ctypes.byref(tn))
        d = {"gdi": sn.gdi, "key": tn.path, "name": tn.friendly, "luid": (tlo, thi), "id": tid}
        d["on"], d["capable"] = hdr_state(d)
        out.append(d)
    return out


def hdr_state(d):
    """(Windows' HDR on, the display can show HDR) -- as the game reads them (ps3recomp 0189)"""
    i2 = INFO2()
    _head(i2, 15, LUID(*d["luid"]), d["id"])
    if u.DisplayConfigGetDeviceInfo(ctypes.byref(i2)) == 0:
        v = i2.value
        return bool((v >> 5) & 1 or i2.mode == 2), bool((v >> 4) & 1 and not (v >> 3) & 1)
    i1 = INFO1()
    _head(i1, 9, LUID(*d["luid"]), d["id"])
    if u.DisplayConfigGetDeviceInfo(ctypes.byref(i1)):
        return None, False
    v = i1.value
    return bool(v & 2 and not v & 4), bool(v & 1 and not v & 4 and not v & 8)


def by_key(key):
    return next((d for d in displays() if d["key"] == key), None)


def set_hdr(key, on):
    d = by_key(key)
    s = SETV()
    _head(s, 16, LUID(*d["luid"]), d["id"])
    s.value = 1 if on else 0
    if u.DisplayConfigSetDeviceInfo(ctypes.byref(s)):
        s.h.type = 10
        u.DisplayConfigSetDeviceInfo(ctypes.byref(s))
    return wait_hdr(key, on, 10)


def is_on(key):
    d = by_key(key)
    return d["on"] if d else None


def wait_hdr(key, on, secs):
    t0 = time.time()
    while time.time() - t0 < secs:
        if is_on(key) == on:
            return True
        time.sleep(0.25)
    return is_on(key) == on


def stays_hdr(key, on, secs):
    """Windows' HDR stays as it is for secs"""
    t0 = time.time()
    while time.time() - t0 < secs:
        if is_on(key) != on:
            return False
        time.sleep(0.25)
    return True


class MONITORINFOEX(ctypes.Structure):
    _fields_ = [("cbSize", wt.DWORD), ("rcMonitor", wt.RECT), ("rcWork", wt.RECT), ("dwFlags", wt.DWORD),
                ("szDevice", ctypes.c_wchar * 32)]


def monitors():
    """{gdi: (primary, x, y, w, h)} -- the work areas"""
    out = {}

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HMONITOR, wt.HDC, ctypes.POINTER(wt.RECT), wt.LPARAM)
    def each(h, _dc, _r, _l):
        mi = MONITORINFOEX()
        mi.cbSize = ctypes.sizeof(mi)
        u.GetMonitorInfoW(h, ctypes.byref(mi))
        w = mi.rcWork
        out[mi.szDevice] = (bool(mi.dwFlags & 1), w.left, w.top, w.right - w.left, w.bottom - w.top)
        return True
    u.EnumDisplayMonitors(0, 0, each, 0)
    return out


def game_processes():
    """the dotheroes.exe processes running (the game and its watchdog)"""
    r = subprocess.run(["tasklist", "/FI", "IMAGENAME eq dotheroes.exe", "/FO", "CSV", "/NH"], capture_output=True,
                       text=True)
    return [ln for ln in r.stdout.splitlines() if ln.lower().startswith('"dotheroes.exe"')]


def wait_no_game(secs):
    t0 = time.time()
    while time.time() - t0 < secs:
        if not game_processes():
            return True
        time.sleep(0.5)
    return not game_processes()


# ---- the game ------------------------------------------------------------------------------------------------------

class Game:
    def __init__(self, install):
        self.root = os.path.abspath(install)
        act = json.load(open(os.path.join(self.root, "active.json"), encoding="utf-8"))["active"]
        self.exe = os.path.join(self.root, "builds", act, "dotheroes.exe")
        self.record = os.path.join(self.root, "config", "hdr-switch.txt")
        self.wlog = os.path.join(self.root, "logs", "hdr-watch.log")
        self.wj = os.path.join(self.root, "config", "window.json")
        self.p = self.h = None
        self.t0 = 0

    def place(self, mon):
        """the next session's window on this work area (x, y, w, h), 1280 x 720 or what fits"""
        _, x, y, w, h = mon
        ww, wh = min(1280, w - 80), min(720, h - 80)
        if ww * 9 > wh * 16:
            ww = wh * 16 // 9
        else:
            wh = ww * 9 // 16
        with open(self.wj, "w", encoding="utf-8") as f:
            json.dump({"x": x + (w - ww) // 2, "y": y + (h - wh) // 2, "w": ww, "h": wh, "maximized": 0}, f)

    def start(self, hdr="on", mode="windowed"):
        self.t0 = time.time()
        self.p = wp.start(self.exe, self.root, [f"DOTHEROES_HDR={hdr}", f"DOTHEROES_DISPLAY_MODE={mode}",
                                                "ALSOFT_DRIVERS=null"])
        self.h = wp.wait_window(self.p, 120)
        return self.h is not None

    def close(self):
        try:
            return wp.close_game(self.p, self.h)
        except subprocess.TimeoutExpired:
            self.p.kill()
            return None

    def log(self):
        logs = [f for f in glob.glob(os.path.join(self.root, "logs", "game*.log")) if os.path.getmtime(f) >= self.t0 - 2]
        f = max(logs, key=os.path.getmtime, default=None)
        return open(f, encoding="utf-8", errors="replace").read() if f else ""

    def hdr_lines(self):
        return [ln.split("Windows HDR: ", 1)[1] for ln in self.log().splitlines() if "Windows HDR: " in ln]

    def watch_log(self):
        return open(self.wlog, encoding="utf-8", errors="replace").read() if os.path.exists(self.wlog) else ""

    def watch_said(self, text, secs=5):
        """the watchdog's log has text -- written once Windows' switch call has returned, after the display reads off"""
        t = time.time()
        while text not in self.watch_log() and time.time() - t < secs:
            time.sleep(0.1)
        return text in self.watch_log()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--install", required=True)
    ap.add_argument("--only", default="", help="comma-separated scenario names")
    a = ap.parse_args()
    if os.name != "nt":
        sys.exit("Windows only")
    if not desktop_guard.onscreen_allowed():
        sys.exit("on-screen runs are not approved (tests/desktop_guard.py allow MINUTES \"WHAT\")")
    if game_processes():
        sys.exit("the game is running: close it first")
    names = [s for s in a.only.split(",") if s] or SCENARIOS
    bad = [s for s in names if s not in SCENARIOS]
    if bad:
        sys.exit(f"no such scenario: {', '.join(bad)}")
    g = Game(a.install)
    mons = monitors()
    ds = displays()
    original = {d["key"]: d["on"] for d in ds}
    for d in ds:
        print(f"display {d['gdi']} ({d['name'] or '?'}): Windows HDR {'on' if d['on'] else 'off'}, "
              f"{'can show HDR' if d['capable'] else 'cannot show HDR'}", flush=True)
    prim = next((d for d in ds if mons.get(d["gdi"], (False,))[0]), None)
    if not prim or not prim["capable"]:
        sys.exit("the primary display cannot show HDR")
    sdr = next((d for d in ds if d is not prim and not d["capable"] and d["gdi"] in mons), None)
    P = prim["key"]
    kept_wj = g.wj + ".kept-by-test"
    if os.path.exists(g.wj):
        shutil.copy2(g.wj, kept_wj)
    if os.path.exists(g.record):
        sys.exit(f"a record is there already ({g.record}): look at it first")
    crash = os.path.join(g.root, "logs", "crash")
    reports0 = set(os.listdir(crash)) if os.path.isdir(crash) else set()
    fails, ran = [], []

    def check(ok, what):
        print(("PASS: " if ok else "FAIL: ") + what, flush=True)
        if not ok:
            fails.append(what)
        return ok

    def begin(name, hdr_before):
        print(f"== {name} ({time.strftime('%H:%M:%S')})", flush=True)
        ran.append(name)
        g.place(mons[prim["gdi"]])
        if is_on(P) != hdr_before:
            set_hdr(P, hdr_before)
        time.sleep(2)
        return check(is_on(P) == hdr_before, f"{name}: Windows HDR {'on' if hdr_before else 'off'} on the primary "
                     "display before the game")

    def switched_on(name):
        ok = wait_hdr(P, True, 20)
        check(ok, f"{name}: Windows HDR switched on by the game ({time.time() - g.t0:.1f} s after the start)")
        return ok

    def ended(name, how, restored=True):
        check(wait_hdr(P, not restored, 15) if restored else True, f"{name}: Windows HDR back off after the game "
              f"({how})")
        check(wait_no_game(20), f"{name}: no game process left (the watchdog ended)")
        check(not os.path.exists(g.record), f"{name}: no record left")

    try:
        for name in names:
            if name in ("start-stop", "borderless", "exclusive"):
                if not begin(name, False):
                    continue
                mode = {"start-stop": "windowed", "borderless": "borderless", "exclusive": "exclusive"}[name]
                if not check(g.start(mode=mode), f"{name}: the game's window"):
                    continue
                if switched_on(name):
                    time.sleep(4)
                    rec = open(g.record, encoding="utf-8").read() if os.path.exists(g.record) else ""
                    check(f"display {P}" in rec, f"{name}: the record names the display while the game runs")
                    check(len(game_processes()) == 2, f"{name}: the game and its watchdog running "
                          f"({len(game_processes())} processes)")
                    outs = SWAP.findall(g.log())
                    check(bool(outs) and outs[-1] == "HDR10", f"{name}: the output HDR10 ({' -> '.join(outs)})")
                code = g.close()
                check(code == 0, f"{name}: the game's exit status {code}")
                ended(name, "closed")
                lines = g.hdr_lines()
                check(any(ln.startswith("back off for") and "(the game ended)" in ln for ln in lines),
                      f"{name}: the game put it back itself: {lines}")
                check(g.watch_said("nothing to put back (the game put back"),
                      f"{name}: the watchdog found nothing left to do")
            elif name == "already-on":
                if not begin(name, True) or not check(g.start(), f"{name}: the game's window"):
                    continue
                check(stays_hdr(P, True, 8), f"{name}: Windows HDR left on")
                check(not os.path.exists(g.record), f"{name}: no record (nothing switched)")
                outs = SWAP.findall(g.log())
                check(bool(outs) and outs[-1] == "HDR10", f"{name}: the output HDR10 ({' -> '.join(outs)})")
                check(g.close() == 0, f"{name}: the game closed")
                check(stays_hdr(P, True, 6), f"{name}: Windows HDR still on after the game")
                check(not any("switching it on" in ln or "back off" in ln for ln in g.hdr_lines()),
                      f"{name}: never switched: {g.hdr_lines()}")
                check(wait_no_game(20), f"{name}: no game process left")
            elif name in ("crash", "tree-kill"):
                if not begin(name, False) or not check(g.start(), f"{name}: the game's window"):
                    continue
                if switched_on(name):
                    time.sleep(3)
                    if name == "crash":
                        g.p.kill()
                    else:
                        subprocess.run(["taskkill", "/F", "/T", "/PID", str(g.p.pid)], capture_output=True)
                    g.p.wait(30)
                    t = time.time()
                    ok = wait_hdr(P, False, 15)
                    check(ok, f"{name}: Windows HDR back off by the watchdog ({time.time() - t:.1f} s after the "
                          "game's end)")
                    check(g.watch_said("back off for"), f"{name}: the watchdog's log: "
                          f"{g.watch_log().strip().splitlines()[-1:] or 'none'}")
                    ended(name, "the watchdog")
                else:
                    g.p.kill()
            elif name == "play-kill":
                if not begin(name, False):
                    continue
                env = {k: v for k, v in os.environ.items() if not k.startswith(("DOTHEROES_", "PS3_", "PS3RECOMP_", "DIAG_"))}
                env.update(DOTHEROES_HDR="on", DOTHEROES_DISPLAY_MODE="windowed", ALSOFT_DRIVERS="null")
                g.t0 = time.time()
                lp = subprocess.Popen([os.path.join(g.root, "CubicHeroes.exe"), "--play"], cwd=g.root, env=env,
                                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                if switched_on(name):
                    time.sleep(3)
                    check(len(game_processes()) == 2, f"{name}: the game and its watchdog running "
                          f"({len(game_processes())} processes)")
                    subprocess.run(["taskkill", "/F", "/PID", str(lp.pid)], capture_output=True)   # not /T: the job
                    lp.wait(30)
                    t = time.time()
                    ok = wait_hdr(P, False, 15)
                    check(ok, f"{name}: Windows HDR back off by the watchdog ({time.time() - t:.1f} s after "
                          "CubicHeroes' end)")
                    check(g.watch_said("back off for"), f"{name}: the watchdog's log: "
                          f"{g.watch_log().strip().splitlines()[-1:] or 'none'}")
                    ended(name, "the watchdog")
                else:
                    subprocess.run(["taskkill", "/F", "/T", "/PID", str(lp.pid)], capture_output=True)
            elif name in ("player-off", "player-on-again"):
                if not begin(name, False) or not check(g.start(), f"{name}: the game's window"):
                    continue
                if switched_on(name):
                    time.sleep(3)
                    set_hdr(P, False)   # the player, in Windows' settings
                    if name == "player-off":
                        check(stays_hdr(P, False, 8), f"{name}: the player's off kept (not switched on again)")
                        check(any("while the game ran: left off" in ln for ln in g.hdr_lines()),
                              f"{name}: said in the log: {g.hdr_lines()}")
                        check(not os.path.exists(g.record), f"{name}: the display no longer in the record")
                        check(g.close() == 0, f"{name}: the game closed")
                        check(stays_hdr(P, False, 5), f"{name}: still off after the game")
                    else:
                        time.sleep(3)
                        set_hdr(P, True)   # and on again: the player's
                        time.sleep(4)
                        check(g.close() == 0, f"{name}: the game closed")
                        check(stays_hdr(P, True, 8), f"{name}: the player's on kept after the game")
                    check(wait_no_game(20), f"{name}: no game process left")
                else:
                    g.close()
            elif name == "move":
                if not sdr:
                    print("move: SKIPPED (no second display that cannot show HDR)", flush=True)
                    continue
                if not begin(name, False) or not check(g.start(), f"{name}: the game's window"):
                    continue
                S = sdr["key"]
                s_before = is_on(S)
                if switched_on(name):
                    time.sleep(3)
                    _, ox, oy, ow, oh = mons[sdr["gdi"]]
                    _, px, py, pw, ph = mons[prim["gdi"]]
                    u.ShowWindow(g.h, 9)
                    u.SetWindowPos(g.h, 0, ox + 40, oy + 40, 0, 0, 0x0004 | 0x0001)
                    t = time.time()
                    check(wait_hdr(P, False, 12), f"{name}: moved to the SDR display: the primary back off "
                          f"({time.time() - t:.1f} s)")
                    check(is_on(S) == s_before, f"{name}: the SDR display untouched")
                    time.sleep(2)
                    u.SetWindowPos(g.h, 0, px + 60, py + 60, 0, 0, 0x0004 | 0x0001)
                    t = time.time()
                    check(wait_hdr(P, True, 12), f"{name}: back on the primary: on again ({time.time() - t:.1f} s)")
                    time.sleep(3)
                    check(g.close() == 0, f"{name}: the game closed")
                    ended(name, "closed")
                    check(any("(the window moved to another display)" in ln for ln in g.hdr_lines()),
                          f"{name}: said why: {g.hdr_lines()}")
                else:
                    g.close()
            elif name == "sdr-display":
                if not sdr:
                    print("sdr-display: SKIPPED (no display that cannot show HDR)", flush=True)
                    continue
                if not begin(name, False):
                    continue
                g.place(mons[sdr["gdi"]])
                S = sdr["key"]
                s_before = is_on(S)
                if not check(g.start(), f"{name}: the game's window"):
                    continue
                check(stays_hdr(P, False, 8) and is_on(S) == s_before, f"{name}: nothing switched")
                check(any("cannot show HDR: SDR" in ln for ln in g.hdr_lines()), f"{name}: said: {g.hdr_lines()}")
                check(g.close() == 0, f"{name}: the game closed")
                check(wait_no_game(20) and not os.path.exists(g.record), f"{name}: nothing left")
            elif name == "earlier-session":
                if not begin(name, True):
                    continue
                with open(g.record, "w", encoding="utf-8", newline="\n") as f:   # an ended session's, its display on
                    f.write(f"Cubic.Heroes HDR switch record 1\npid 99999999 1\ndisplay {P}\n")
                if not check(g.start(hdr="off"), f"{name}: the game's window (HDR off)"):
                    continue
                t = time.time()
                check(wait_hdr(P, False, 15), f"{name}: put back at the next start ({time.time() - t:.1f} s after the "
                      "window)")
                t = time.time()   # removed once Windows' switch call has returned -- after the display already reads off
                while os.path.exists(g.record) and time.time() - t < 5:
                    time.sleep(0.1)
                check(not os.path.exists(g.record), f"{name}: the record removed ({time.time() - t:.1f} s later)")
                check(any("an earlier session ended without putting back" in ln for ln in g.hdr_lines()),
                      f"{name}: said: {g.hdr_lines()}")
                check(g.close() == 0, f"{name}: the game closed")
                check(wait_no_game(20), f"{name}: no game process left")
            elif name == "menu":
                if not begin(name, False):
                    continue
                env = dict(os.environ, INSTALLED=g.root, PS3_SAVEDATA_PICKER="0", INSTALLED_KEEP="PS3_SAVEDATA_PICKER",
                           DRIVE=os.path.join(ROOT, "tests", "scripts", "hdr_live.drive"), RUN_TAG="hdrauto",
                           ALSOFT_DRIVERS="null", WINDOW="1", VISIBLE="1", TOPMOST="1", KEEP_RUNS="40")
                for k in ("DOTHEROES_HDR", "PS3RECOMP_VK_HDR", "PS3RECOMP_VK_HDR_AUTO"):
                    env.pop(k, None)
                subprocess.run([sys.executable, os.path.join(ROOT, "tests", "boot_smoke.py"), "300"], cwd=ROOT,
                               env=env, stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
                runs = sorted(glob.glob(os.path.join(ROOT, "build", "test", "boot-*-hdrauto")))
                d = runs[-1] if runs else None
                rd = (lambda n: open(os.path.join(d, n), encoding="utf-8", errors="replace").read()
                      if d and os.path.exists(os.path.join(d, n)) else "")
                check("[drive] done" in rd("drive.log"), f"{name}: the drive ran to its end")
                lines = [ln.split("Windows HDR: ", 1)[1] for ln in rd("stderr.log").splitlines() if "Windows HDR: " in ln]
                steps = [("on" if ln.startswith("on for") else "off") for ln in lines
                         if ln.startswith("on for") or (ln.startswith("back off for") and "in the game" in ln)]
                check(steps[:4] == ["on", "off", "on", "off"], f"{name}: Windows HDR on, off, on, off with the "
                      f"menu: {steps}")
                outs = SWAP.findall(rd("stderr.log"))
                seq = [o for i, o in enumerate(outs) if i == 0 or o != outs[i - 1]]
                check("HDR10" in seq and seq[-1] == "SDR", f"{name}: the output followed: {' -> '.join(seq)}")
                check(wait_hdr(P, False, 15), f"{name}: off after the game")
                check(wait_no_game(20) and not os.path.exists(g.record), f"{name}: nothing left")
    finally:
        if g.p and g.p.poll() is None:
            g.p.kill()
        wait_no_game(20)
        if os.path.exists(kept_wj):
            shutil.move(kept_wj, g.wj)
        elif os.path.exists(g.wj):
            os.remove(g.wj)
        for key, on in original.items():   # every display as it was
            if on is not None and is_on(key) != on:
                set_hdr(key, on)
        now = {d["key"]: d["on"] for d in displays()}
        check(now == original, "every display's Windows HDR put back as it was before the test")
    new = sorted((set(os.listdir(crash)) if os.path.isdir(crash) else set()) - reports0)
    check(not new, "no crash or hang report" + (": " + ", ".join(new) if new else ""))
    print(f"hdr auto switch ({', '.join(ran)}):", "PASS" if not fails else f"FAIL ({len(fails)})", flush=True)
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
