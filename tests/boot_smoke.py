#!/usr/bin/env python3
"""Boot smoke test: run the port isolated from the desktop and the player's
settings, in strict mode, and summarize how far it got. Linux and Windows.

  python tests/boot_smoke.py [seconds]        (default 90)

Environment
  SHOT_EVERY=<sec>   save a screenshot of the last presented frame every <sec>
                     seconds to <run>/shots/NNNN.png (the backend's
                     PS3RECOMP_VK_DUMP frame). Default 10; 0 = off.
  RUN_TAG=<name>     suffix for the run directory.
  INSTALLED=<dir>    test a player's install as a player starts it: <dir>/dotheroes.exe with no
                     arguments, so its own data folder, dotheroes.cfg and defaults (the shader
                     cache, audio, no strict mode) apply; only the test's input (PAD_FILE), the
                     state probe and the stop trigger are added, and its log comes here
                     (DOTHEROES_LOG_TO_CONSOLE=1). SAVES= are copied into <dir>/data/gamedata.
  PS3RECOMP_SPIRV_CACHE=<dir>  keep translated shaders and built pipelines there (the
                     default here is off: each run builds them as a first session would)
  KEEP_RUNS=<n>      run directories kept under build/test (default 5; the
                     oldest are deleted when a run starts). The live frame
                     dump (frame.ppm) is deleted when a run ends. Each run
                     records what it ran in run.json (executable hash, source
                     revisions, switches); tests/keep_baseline.py keeps a
                     run's summary in build/baselines/, which no run deletes.
  PS3RECOMP_VK_DUMP_EVERY=<n>  refresh frame.ppm every n-th present (default
                     15; dumping every frame costs several fps).
  VISIBLE=1          (Windows, with WINDOW=1) a run valid only while the game is
                     on screen: not started on a locked desktop, and stopped,
                     with guard.json saying why, if the desktop locks, the
                     game's window is minimised, hidden or gone, or another
                     window covers more than a tenth of it for 3 s. A covered
                     window is no longer guaranteed the 1 ms timer (Windows
                     11): the game ran at ~35 fps behind the Claude app's
                     window, at ~59 in front of it.
  TOPMOST=1          with VISIBLE=1: the game's window kept above other windows
                     (without taking the focus), so another window coming to
                     the front does not cover it.
  GRAB_EVERY=<s>     with VISIBLE=1: the window's screen area to grabs/ every
                     <s> seconds -- what was actually on screen.
  DUMP=0             no frame.ppm at all, for timing runs: the dump is written
                     on the present path and skews it. No screenshots then,
                     and a drive script may not use `change` or `shot`.
  DRIVE=<script>     run tests/drive.py with this script against the game
                     (closed-loop input; see tests/scripts/). When the drive
                     ends -- done, or stopped by a failure it could not
                     recover from -- the run ends too (stop.trigger: the game
                     writes its frame log and trace first), so a failed route
                     does not leave the game idling to <seconds>;
                     HOLD_AFTER_DRIVE=1 keeps it running. <run>/result.json
                     says how the run ended, with the drive's segments and
                     failures (tests/batch_report.py).
  SCENARIO=<name>    DRIVE=tests/scenarios/<name>.drive. A drive's header lines
                     set what it needs, unless the environment already does:
                     `#! saves <dir>` (SAVES, relative to the repo: a kept
                     checkpoint under build/checkpoints/), `#! env NAME=value
                     ...`, `#! secs <n>` (the run's length when none is given).
  SAVES=<dir>        seed the run's save data with a copy of this game's save
                     folders (BLUS30490*, and its edit data BLJM60180*)
                     found in <dir>, e.g. an emulator's
                     dev_hdd0/home/00000001/savedata. <dir> is only read.
                     With the save list dialog off (the default here), only
                     one game save is copied, so every system loads the same
                     one (tests/save_select.py): SAVE=<dir> (or a drive's
                     `#! save <dir>`), else checkpoint.json's "save", else the
                     first by name. PS3_SAVEDATA_PICKER=1: all of them.
  GAMEDATA=<dir>     use <dir> as the game's data root (dev_hdd0, saves,
                     trophies) in place, read and written, instead of a fresh
                     per-run root: for play sessions whose saves must last, e.g.
                     %LOCALAPPDATA%/dotheroes/gamedata. Not with SAVES.
  WINDOW=1           show the game's window (PS3RECOMP_VK_WINDOW=1) -- only while the
                     owner has approved an on-screen run (tests/desktop_guard.py);
                     otherwise WINDOW, VISIBLE, TOPMOST and GRAB_EVERY are overridden
                     and the game renders offscreen, and a window the game shows
                     anyway ends the run (result.json: "desktop guard: ...").
  AUDIO=1            play through the real audio device instead of SDL's dummy
                     driver.
  BIN=<exe>          the game (default build/port/dotheroes, or
                     build/port-win/dotheroes.exe on Windows).
  TIMER_RES=1        (Windows) the game's 1 ms timer resolution honoured although
                     the run shows no window: Windows 11 ignores a process's
                     timeBeginPeriod while it is invisible and inaudible, so its
                     short sleeps last the default ~15.6 ms -- the developer logs'
                     "every 4 ms" (DOTHEROES_DEV_PLAYER_LOG, _ACTOR_LOG) then
                     sample every 15.5 ms. A player's visible game is not
                     affected. For the frame-rate drives (tests/fps_*.py); the
                     harness sets it on the game's process (SetProcessInformation,
                     ProcessPowerThrottling), the game itself is unchanged.
  WRAP=<json list>   launch the game through this command prefix, e.g. a
                     profiler (tests/nsys_capture.py); the wrapper ends the
                     run itself, so give a generous <seconds>.
  PASS_DUMP=1        capture a frame pass by pass into <run>/passes/ when
                     <run>/passes.trigger appears (a drive script's
                     `touch passes.trigger`), with every pipeline's shaders
                     (pipe<N>.ps.hlsl); see RSX_ENGINE_PASS_DUMP and
                     RSX_ENGINE_SHADER_DUMP in the runtime's rsx_draw_engine.c.

Input: <run>/pad.txt is the game's PAD_FILE. Writing a button mask there
presses it (e.g. `echo 0x0008 > pad.txt` = START), so a driver outside the
process can look at the screenshots and decide the next button.

Isolation: its own cwd and save root under build/test/, SDL dummy audio
(nothing reaches the speakers), no window unless WINDOW=1, no crash dialogs
or core dumps, and only the process it started is ever stopped.
"""
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WIN = os.name == "nt"
SECS_ARG = float(sys.argv[1]) if len(sys.argv) > 1 else None
if os.environ.get("SCENARIO") and not os.environ.get("DRIVE"):
    os.environ["DRIVE"] = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tests",
                                       "scenarios", os.environ["SCENARIO"] + ".drive")


def scenario_header():
    """A drive's `#!` lines: saves, env, secs, fights -- applied where the environment
    does not already say. Returns the run's length from `#! secs`, or None. `#! fights`: the run is
    meant to fight (DRIVE_FIGHTS=1): its native gate then requires the physics to have run, natively
    (tests/native_gate.py)."""
    secs = None
    if not os.environ.get("DRIVE"):
        return None
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    for line in open(os.environ["DRIVE"], encoding="utf-8"):
        if not line.startswith("#!"):
            continue
        what, *rest = line[2:].split("#", 1)[0].split()
        if what == "saves" and not os.environ.get("SAVES") and not os.environ.get("GAMEDATA"):
            os.environ["SAVES"] = os.path.join(root, rest[0])
        elif what == "save":   # the game save the run loads (tests/save_select.py)
            os.environ.setdefault("SAVE", rest[0])
        elif what == "env":
            for kv in rest:
                k, _, v = kv.partition("=")
                os.environ.setdefault(k, v)
        elif what == "secs":
            secs = float(rest[0])
        elif what == "fights":
            os.environ.setdefault("DRIVE_FIGHTS", "1")
    return secs


SECS = SECS_ARG or scenario_header() or 90
if SECS_ARG:
    scenario_header()
# A relative BIN (a drive script's '#! env BIN=build/...') is the project's:
# the game runs with its run directory as the working directory.
BIN = os.path.join(ROOT, os.environ.get("BIN") or os.path.join("build", *(("port-win", "dotheroes.exe") if WIN
                                                                          else ("port", "dotheroes"))))
# BOOT_ELF: another program of the game (the official v1.01 update's decrypted program, beside its update's files:
# PS3_GAME_UPDATE_DIR) -- the disc stays the game's /dev_bdvd (PS3_VFS_ROOT set to it when not given)
ELF = os.environ.get("BOOT_ELF") or os.path.join(ROOT, "build", "disc", "PS3_GAME", "USRDIR", "EBOOT.elf")
if os.environ.get("BOOT_ELF"):
    os.environ.setdefault("PS3_VFS_ROOT", os.path.join(ROOT, "build", "disc"))
INSTALLED = os.path.abspath(os.environ["INSTALLED"]) if os.environ.get("INSTALLED") else ""
# Settings a test of an install asked for itself (the scenario's or the caller's), kept.
INSTALLED_KEEP = set(os.environ.get("INSTALLED_KEEP", "").split(","))
TAG = os.environ.get("RUN_TAG")
# RUNS_IN=<dir>: where the run's directory goes (default build/test, which the
# retention below cleans); a play session's go to build/sessions, kept.
RUNS_IN = os.path.join(ROOT, os.environ.get("RUNS_IN") or os.path.join("build", "test"))
RUN = os.path.join(RUNS_IN, "boot-" + time.strftime("%Y%m%d-%H%M%S") + (f"-{TAG}" if TAG else ""))
SHOT_EVERY = int(os.environ.get("SHOT_EVERY", "10"))
# The desktop guard (tests/desktop_guard.py): a window only while the owner has approved an on-screen run; any
# request for one otherwise (WINDOW, VISIBLE, TOPMOST, GRAB_EVERY: the caller's, a scenario's `#! env` line) is
# overridden here, and the run is watched for a window all the same.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import desktop_guard  # noqa: E402
_WANTS_WINDOW = any(os.environ.get(k) == "1" for k in ("WINDOW", "VISIBLE", "TOPMOST")) or \
    float(os.environ.get("GRAB_EVERY") or 0) > 0
SHOW_WINDOW = os.environ.get("WINDOW") == "1" and desktop_guard.onscreen_allowed()
if _WANTS_WINDOW and not SHOW_WINDOW:
    print("desktop guard: a window was asked for, but no on-screen run is approved: the game renders offscreen")
    for _k in ("WINDOW", "VISIBLE", "TOPMOST", "GRAB_EVERY"):
        os.environ.pop(_k, None)
VISIBLE = os.environ.get("VISIBLE") == "1"
TOPMOST = os.environ.get("TOPMOST") == "1"
GRAB_EVERY = float(os.environ.get("GRAB_EVERY", "0"))


def game_window(pid):
    """Windows: the game's own titled top-level window, or None. Found by its
    process, never by its title: the title differs between builds (a
    development build's "ps3recomp", an install's "Cubic.Heroes - 3D Dot Game
    Heroes Recomp", and "3D Dot Game Heroes" in installs and preserved builds
    from before the rename), and every one of them must be found."""
    import ctypes, ctypes.wintypes as wt
    u, found = ctypes.WinDLL("user32"), []

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def cb(h, _):
        p = wt.DWORD()
        u.GetWindowThreadProcessId(h, ctypes.byref(p))
        if p.value == pid and u.GetWindowTextLengthW(h) > 0:
            # not the hidden helper windows other code makes in the process,
            # titled top-level windows too that can come first in the
            # enumeration: the input method's ("Default IME", classes IME and
            # MSCTFIME UI) and the NVIDIA driver's (__wglDummyWindowFodder,
            # class NVOpenGLPbuffer: made with a mailbox swapchain). SDL's own
            # window first when there is one.
            cls = ctypes.create_unicode_buffer(64)
            u.GetClassNameW(h, cls, 64)
            if cls.value not in ("IME", "MSCTFIME UI", "NVOpenGLPbuffer"):
                found.append((cls.value != "SDL_app", h))
        return True
    u.EnumWindows(cb, 0)
    return min(found)[1] if found else None


def census(text):
    """the exit's census of the SPU machinery (beta.6, the owner's v1.01 acceptance: no legacy path at work): the last
    "[census]" line's counts (ps3emu/census.h, port/native/phys_direct.cpp's report -- spurs_task, native_decline, ...),
    the SPU programs started lifted ("[spu-census] first lifted start of image ..."), the physics tasks native and
    lifted ("[phys-direct] N native tasks ..., M lifted through SPURS"). A gameplay run on the native architecture
    has spurs_task 0, native_decline 0 and no lifted SPU start; {} when the game wrote no census (it did not end in
    order)"""
    out = {}
    lines = re.findall(r"^\[census\] (.*)$", text, re.M)
    if lines:
        toks = lines[-1].split()
        for k, v in zip(toks[0::2], toks[1::2]):
            if v.isdigit():
                out[k] = int(v)
    lifted = re.findall(r"^\[spu-census\] first lifted start of image (\d+) \(([^)]*)\)", text, re.M)
    if lines or lifted:
        out["lifted_spu_start"] = len(lifted)
        out["lifted_spu_images"] = sorted({name for _n, name in lifted})
    phys = re.findall(r"^\[phys-direct\] (\d+) native tasks issued directly .*?(\d+) lifted through SPURS", text, re.M)
    if phys:
        out["phys_native"], out["phys_lifted"] = int(phys[-1][0]), int(phys[-1][1])
    return out


def rd(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def desktop_locked():
    """Windows: is this session's desktop locked? A locked desktop shows no
    window, so window grabs see the lock screen and a windowed run's
    presents reach no display (their pacing may differ from a visible run)."""
    if not WIN:
        return None
    try:
        import ctypes, ctypes.wintypes as wt, struct
        wts, k = ctypes.WinDLL("wtsapi32"), ctypes.WinDLL("kernel32")
        sid, buf, n = wt.DWORD(), ctypes.c_void_p(), wt.DWORD()
        k.ProcessIdToSessionId(k.GetCurrentProcessId(), ctypes.byref(sid))
        if not wts.WTSQuerySessionInformationW(None, sid.value, 25, ctypes.byref(buf), ctypes.byref(n)):
            return None
        # WTSINFOEXW: DWORD Level, then the union at offset 8 (it holds 8-byte
        # members): SessionId, SessionState, SessionFlags (0 locked, 1 not).
        # Offset 12 is SessionState, "active" whether locked or not -- read
        # as the flag, every run until 2026-10-31 18:45 said locked.
        sess, flags = struct.unpack_from("<I4xi", ctypes.string_at(buf, n.value), 8)
        if sess != sid.value:
            return None
        wts.WTSFreeMemory(buf)
        return {0: True, 1: False}.get(flags)
    except (OSError, struct.error):
        return None


def honour_timer_resolution(pid):
    """TIMER_RES=1 (Windows): the process's timer-resolution requests honoured whatever its visibility
    (PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION in the control mask, not in the state: never throttled)."""
    import ctypes

    class State(ctypes.Structure):
        _fields_ = [("Version", ctypes.c_ulong), ("ControlMask", ctypes.c_ulong), ("StateMask", ctypes.c_ulong)]

    k32 = ctypes.windll.kernel32
    h = k32.OpenProcess(0x0200, False, pid)   # PROCESS_SET_INFORMATION
    ok = False
    if h:
        st = State(1, 0x4, 0)                 # PROCESS_POWER_THROTTLING_CURRENT_VERSION; IGNORE_TIMER_RESOLUTION
        ok = bool(k32.SetProcessInformation(h, 4, ctypes.byref(st), ctypes.sizeof(st)))   # ProcessPowerThrottling
        k32.CloseHandle(h)
    print(f"[boot_smoke] TIMER_RES: the game's timer resolution {'honoured' if ok else 'NOT set (an error)'}",
          flush=True)
    return ok


def installed_path(what):
    """an install's game as its shortcuts start it, and its settings file: game/ and config/ in an install with
    build slots (M9.1, tools/install_layout.py), beside the data in the setup app's"""
    slots = os.path.exists(os.path.join(INSTALLED, "active.json"))
    exe = "dotheroes.exe" if os.name == "nt" else "dotheroes"
    if what == "exe":
        return os.path.join(INSTALLED, "game", exe) if slots else os.path.join(INSTALLED, exe)
    return os.path.join(INSTALLED, "config", "dotheroes.cfg") if slots else os.path.join(INSTALLED, "dotheroes.cfg")


def installed_settings():
    """An install's dotheroes.cfg (NAME=value): the defaults its game starts with."""
    cfg = {}
    try:
        for ln in open(installed_path("cfg"), encoding="utf-8", errors="replace"):
            ln = ln.strip()
            if ln and not ln.startswith("#") and "=" in ln:
                k, v = ln.split("=", 1)
                cfg[k.strip()] = v.strip()
    except OSError:
        pass
    return cfg


def build_identity(env):
    """What this run ran: the executable's hash and the two source trees'
    revisions (dirty = files changed since), and the switches it was given
    (env: what the game was started with; an install's dotheroes.cfg fills in
    what that leaves unset, as the game does).
    Written to <run>/run.json; tests/keep_baseline.py keeps it with a summary."""
    import hashlib, json, subprocess
    exe = installed_path("exe") if INSTALLED else BIN
    h = hashlib.sha256()
    with open(exe, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 22), b""):
            h.update(chunk)

    def git(tree):
        try:
            rev = subprocess.run(["git", "-C", tree, "rev-parse", "--short=12", "HEAD"], capture_output=True,
                                 text=True).stdout.strip()
            dirty = subprocess.run(["git", "-C", tree, "status", "--porcelain", "-uno"], capture_output=True,
                                   text=True).stdout.count("\n")
            return {"rev": rev, "dirty_files": dirty}
        except OSError:
            return None
    ps3 = os.environ.get("PS3RECOMP_DIR", os.path.join(ROOT, "build", "ref", "ps3recomp"))
    prefixes = ("DOTHEROES_", "PS3_", "PS3RECOMP_", "SPU_", "VK_", "RSX_", "SPURS_", "DIAG_", "GCM_")
    harness = ("DUMP", "WINDOW", "AUDIO", "SHOT_EVERY", "SCENARIO", "FIGHTS", "ROUNDS", "TIMER_RES")
    sw = {k: v for k, v in env.items() if k.startswith(prefixes) or k in harness}
    for k in harness:   # the harness's own (not passed on to the game, which never sees them)
        if k in os.environ:
            sw[k] = os.environ[k]
    if INSTALLED:
        cfg = installed_settings()
        sw = {**cfg, **sw}
    return {
        "started": time.strftime("%Y-%m-%d %H:%M:%S"),
        "exe": {"name": os.path.basename(exe), "sha256": h.hexdigest(), "bytes": os.path.getsize(exe),
                "mtime": time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(os.path.getmtime(exe)))},
        # an install on another drive (F:) has no path relative to the repository: its absolute one
        "installed": {"dir": os.path.relpath(INSTALLED, ROOT) if os.path.splitdrive(os.path.abspath(INSTALLED))[0].lower()
                      == os.path.splitdrive(ROOT)[0].lower() else os.path.abspath(INSTALLED), "cfg": installed_settings()}
                     if INSTALLED else None,
        "repo": git(ROOT), "ps3recomp": git(ps3),
        "patches": len(glob.glob(os.path.join(ROOT, "patches", "ps3recomp", "*.patch"))),
        "desktop_locked": desktop_locked(),
        "secs": SECS, "drive": (os.path.relpath(os.environ["DRIVE"], ROOT) if os.path.splitdrive(
            os.path.abspath(os.environ["DRIVE"]))[0].lower() == os.path.splitdrive(ROOT)[0].lower()
            else os.path.abspath(os.environ["DRIVE"])) if os.environ.get("DRIVE") else None,   # a generated drive elsewhere
        "switches": dict(sorted(sw.items())),
    }


def main():
    if not INSTALLED and not os.path.isfile(BIN):   # an installed game runs its own program: no development build needed
        print(f"no {BIN} (build port/ first)")
        return 2
    if VISIBLE and desktop_locked():
        print("VISIBLE=1: the desktop is locked; not starting a run that would not be on screen")
        return 3
    # One game at a time: a second one (a test, or someone playing) would share
    # the CPU and GPU with this run and skew both. ALLOW_CONCURRENT=1 skips it.
    def game_running():
        return os.path.basename(BIN).lower() in subprocess.run(
            ["tasklist", "/FI", f"IMAGENAME eq {os.path.basename(BIN)}", "/NH", "/FO", "CSV"],
            capture_output=True, text=True).stdout.lower()
    # build/test/HOLD (tests/stop_tests.py): no test run starts while it exists --
    # someone is using the PC. A play session (PREEMPT_TESTS=1) sets it itself,
    # so a batch of tests waiting for the game to close does not start its next
    # run when the session ends; tests/stop_tests.py --resume removes it.
    hold = os.path.join(ROOT, "build", "test", "HOLD")
    if os.environ.get("PREEMPT_TESTS") == "1":
        os.makedirs(os.path.dirname(hold), exist_ok=True)
        with open(hold, "w") as f:
            f.write(f"set by a play session at {time.strftime('%Y-%m-%d %H:%M:%S')}\n")
    elif os.path.exists(hold):
        print(f"held: {os.path.relpath(hold, ROOT)} exists (someone is using the PC); not starting. "
              "tests/stop_tests.py --resume removes it")
        return 5
    # PREEMPT_TESTS=1 (a play session): a test run still going is asked to stop
    # (its stop.trigger: it writes its logs and exits, its drive records it) so
    # the player need not wait for it.
    if WIN and os.environ.get("PREEMPT_TESTS") == "1" and game_running():
        live = [d for d in glob.glob(os.path.join(ROOT, "build", "test", "boot-*"))
                if not os.path.exists(os.path.join(d, ".done"))]
        for d in live:
            open(os.path.join(d, "stop.trigger"), "w").close()
            print(f"asked the test run {os.path.basename(d)} to stop")
        for _ in range(60):
            if not game_running():
                break
            time.sleep(0.5)
    if WIN and os.environ.get("ALLOW_CONCURRENT") != "1":
        if game_running():
            print(f"another {os.path.basename(BIN)} is running (a test or a play session): not starting; "
                  "close it or wait for it (ALLOW_CONCURRENT=1 overrides)")
            return 4
    # Retention: test runs (logs, screenshots) must not pile up on disk.
    keep = int(os.environ.get("KEEP_RUNS", "5"))
    old = sorted(glob.glob(os.path.join(RUNS_IN, "boot-*")))
    for d in old[:max(0, len(old) - max(keep - 1, 0))]:
        shutil.rmtree(d, ignore_errors=True)
    # GAMEDATA=<dir>: play on a persistent save root in place; nothing is copied
    # into the run, and retention never touches it.
    gamedata = os.path.abspath(os.environ["GAMEDATA"]) if os.environ.get("GAMEDATA") else os.path.join(RUN, "gamedata")
    if INSTALLED:   # the install's own save root (a fresh install's is empty)
        gamedata = os.path.join(INSTALLED, "data", "gamedata")
    if os.environ.get("GAMEDATA") and os.environ.get("SAVES"):
        print("GAMEDATA and SAVES exclude each other: GAMEDATA is played in place")
        return 2
    for d in ("dev_flash", "shots", gamedata):
        os.makedirs(os.path.join(RUN, d), exist_ok=True)
    roll = os.environ.get("PS3_FTRACE_ROLL")
    if roll and not os.path.isabs(roll):   # hitch captures: the game writes there, relative to the run
        os.makedirs(os.path.join(RUN, roll), exist_ok=True)
    open(os.path.join(RUN, "pad.txt"), "w").close()
    import json
    # the game's saves, and its edit data (characters made in the editor): the
    # game names those with the Japanese release's ID, BLJM60180, in every
    # region, so edits are shared between them
    # 0.2.0-beta.5: with the save list dialog off, one game save only -- the one the run names, the same on every
    # system (the runtime lists the folder in the file system's own order: tests/save_select.py)
    if os.environ.get("SAVES"):
        import save_select
        dst = os.path.join(gamedata, "dev_hdd0", "home", "00000001", "savedata")
        names, loaded = save_select.choose(os.environ["SAVES"], os.environ.get("SAVE"),
                                           os.environ.get("PS3_SAVEDATA_PICKER", "0") == "1")
        print(f"saves: {', '.join(names)}" + (f" (the game save loaded: {loaded})" if loaded else ""), flush=True)
        for name in names:
            src = os.path.join(os.environ["SAVES"], name)
            if INSTALLED:   # the test install's own save root: the checkpoint replaces what a run left
                shutil.rmtree(os.path.join(dst, name), ignore_errors=True)
            shutil.copytree(src, os.path.join(dst, name))
    drive = os.path.abspath(os.environ["DRIVE"]) if os.environ.get("DRIVE") else None

    env = dict(os.environ)
    window = SHOW_WINDOW
    for k in ("PS3RECOMP_VK_WINDOW", "PS3RECOMP_VK_WINDOW_HIDDEN") + (() if window else ("DISPLAY", "WAYLAND_DISPLAY")):
        env.pop(k, None)
    if not window:
        desktop_guard.no_display(env)   # Linux: unset, libwayland would still reach wayland-0
    env.update({
        "DOTHEROES_DEV_STOP": env.get("DOTHEROES_DEV_STOP", "1"),   # stop.trigger: logs written, then exit
        "PS3_STRICT": env.get("PS3_STRICT", "1"),
        "PS3_GAMEDATA_ROOT": gamedata,
        "PS3_HDD0_ROOT": os.path.join(gamedata, "dev_hdd0"),
        "PS3_HDD1_ROOT": os.path.join(gamedata, "dev_hdd1"),
        "PS3_DEV_FLASH": os.path.join(RUN, "dev_flash"),
        "PS3RECOMP_VK_GUEST_PROGRAMS": env.get("PS3RECOMP_VK_GUEST_PROGRAMS", "1"),
        # the save-data list dialog (cellSaveData.c): off unless a test or a play session asks for it, so the
        # scripted routes, written for the title's first entry, stay as they are
        "PS3_SAVEDATA_PICKER": env.get("PS3_SAVEDATA_PICKER", "0"),
        "PS3RECOMP_VK_DUMP": os.path.join(RUN, "frame.ppm"),
        "PS3RECOMP_VK_DUMP_EVERY": env.get("PS3RECOMP_VK_DUMP_EVERY", "15"),
        "PAD_FILE": os.path.join(RUN, "pad.txt"),
        "DIAG_CRASH_DIR": os.path.join(RUN, "diag"),
        "DIAG_HANG_EXIT": env.get("DIAG_HANG_EXIT", "1"),
        "DIAG_BOOT_SECS": env.get("DIAG_BOOT_SECS", "60"),
        # The shader and pipeline cache (the port keeps one between sessions): off
        # unless asked for, so every run starts from the same place; a directory
        # here is kept by the runs that name it (cold, then warm).
        "PS3RECOMP_SPIRV_CACHE": env.get("PS3RECOMP_SPIRV_CACHE", "off"),
    })
    if env["PS3RECOMP_SPIRV_CACHE"] not in ("off", "0", "") and not os.path.isabs(env["PS3RECOMP_SPIRV_CACHE"]):
        env["PS3RECOMP_SPIRV_CACHE"] = os.path.join(ROOT, env["PS3RECOMP_SPIRV_CACHE"])   # the game runs in the run dir
    # explicit either way (an install opens its window by default; the guard decides, never a default)
    env["PS3RECOMP_VK_WINDOW"] = "1" if window else "0"
    if INSTALLED:   # as a player starts it: none of the dev harness's own settings
        for k in ("PS3_STRICT", "PS3_GAMEDATA_ROOT", "PS3_HDD0_ROOT", "PS3_HDD1_ROOT", "PS3_DEV_FLASH",
                  "PS3RECOMP_VK_GUEST_PROGRAMS", "PS3RECOMP_VK_DUMP", "PS3RECOMP_VK_DUMP_EVERY",
                  "PS3_SAVEDATA_PICKER",
                  "PS3RECOMP_SPIRV_CACHE", "DOTHEROES_NATIVE_CD", "DOTHEROES_NATIVE_SOLVER", "GCM_WRAP_LAP",
                  "DOTHEROES_PRESENT_ONCE"):   # the performance switches: dotheroes.cfg decides
            if k not in INSTALLED_KEEP:
                env.pop(k, None)
        env["DOTHEROES_LOG_TO_CONSOLE"] = "1"
        # the installed game opens its window by default (a player's): set above, from the guard's decision
        env["PS3RECOMP_VK_WINDOW"] = "1" if window else "0"
    if os.environ.get("AUDIO") != "1" and not INSTALLED:
        env["SDL_AUDIODRIVER"] = "dummy"
    if os.environ.get("DUMP") == "0":
        env.pop("PS3RECOMP_VK_DUMP", None)
    if os.environ.get("PASS_DUMP") == "1":
        os.makedirs(os.path.join(RUN, "passes"))
        env["RSX_ENGINE_PASS_DUMP"] = os.path.join(RUN, "passes")
        env["RSX_ENGINE_PASS_DUMP_TRIGGER"] = os.path.join(RUN, "passes.trigger")
        env.setdefault("RSX_ENGINE_PASS_DUMP_DRAWS", "1")
        env.setdefault("RSX_ENGINE_SHADER_DUMP", os.path.join(RUN, "passes"))  # pipe<N>.ps.hlsl
    with open(os.path.join(RUN, "run.json"), "w") as f:
        json.dump(build_identity(env), f, indent=1)

    kw = {}
    if WIN:
        # No Windows Error Reporting dialog on a crash (the error mode is
        # inherited) and no console window: our crash reports carry the context.
        import ctypes
        ctypes.windll.kernel32.SetErrorMode(0x0001 | 0x0002)  # FAILCRITICALERRORS | NOGPFAULTERRORBOX
        kw["creationflags"] = 0x08000000  # CREATE_NO_WINDOW
    elif os.environ.get("DIAG_CORE") != "1":
        # A kernel core of a 4 GB guest address space takes systemd-coredump
        # tens of seconds. DIAG_CORE=1 keeps it.
        import resource
        kw["preexec_fn"] = lambda: resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with open(os.path.join(RUN, "stdout.log"), "wb") as out, open(os.path.join(RUN, "stderr.log"), "wb") as err:
        wrap = json.loads(os.environ["WRAP"]) if os.environ.get("WRAP") else []
        args = [installed_path("exe")] if INSTALLED else [BIN, ELF]
        proc = subprocess.Popen(wrap + args, cwd=RUN, env=env, stdout=out, stderr=err, **kw)
    if WIN and os.environ.get("TIMER_RES") == "1":   # the game's timer requests honoured while it shows no window
        honour_timer_resolution(proc.pid)
    # a window the guard did not approve ends the run at once (whatever opened it)
    watch = desktop_guard.Watch(proc).start() if not window else None

    stop = threading.Event()

    def whole_ppm(path):
        """A binary PPM holding all its pixels: the backend writes the dump in place
        (rsx_vulkan_backend.c vk_dump_ppm), so a copy taken while it writes is short --
        loaded as truncated, its missing rows came out black (2026-11-09)."""
        with open(path, "rb") as f:
            head = f.read(64)
        parts = head.split(b"\n", 3)
        if len(parts) < 4 or parts[0] != b"P6":
            return False
        w, h = (int(v) for v in parts[1].split())
        return os.path.getsize(path) == len(b"\n".join(parts[:3])) + 1 + w * h * 3

    def shooter():
        from PIL import Image
        n, frame, tmp = 0, os.path.join(RUN, "frame.ppm"), os.path.join(RUN, "shots", ".tmp.ppm")
        while not stop.wait(SHOT_EVERY):
            n += SHOT_EVERY
            for _ in range(5):   # a copy caught mid-write: again shortly
                try:
                    # Copy first: the backend overwrites the dump on every present.
                    if os.path.getsize(frame):
                        shutil.copyfile(frame, tmp)
                        if whole_ppm(tmp):
                            Image.open(tmp).save(os.path.join(RUN, "shots", f"{n:04d}.png"))
                            break
                except (OSError, ValueError, SyntaxError):
                    pass
                time.sleep(0.05)
    shots = threading.Thread(target=shooter, daemon=True) if SHOT_EVERY else None
    if shots:
        shots.start()

    guard_state = {"aborted": None}
    ending = threading.Event()   # the run's own stop at SECS: not a guard failure

    def guard():
        """VISIBLE=1 (Windows, with WINDOW=1): the run is only valid while the game is
        on screen. Every 0.5 s: the desktop unlocked, the game's window present, shown
        and not minimised -- else the game is stopped and the run marked aborted
        (guard.json). GRAB_EVERY=<s>: the window's screen area saved to grabs/, what
        was actually on screen."""
        import ctypes
        from PIL import ImageGrab
        import ctypes.wintypes as wt
        u = ctypes.WinDLL("user32")
        try:
            ctypes.windll.shcore.SetProcessDpiAwareness(2)
        except OSError:
            pass
        t0, seen, samples, front, grabs = time.monotonic(), False, 0, 0, 0
        covered_n, covered_since, placed = 0, None, False
        next_grab = GRAB_EVERY
        dwm = ctypes.WinDLL("dwmapi")

        def covered(h):
            # another shown window above the game's covering more than a tenth of it
            r = wt.RECT()
            u.GetWindowRect(h, ctypes.byref(r))
            area = max(1, (r.right - r.left) * (r.bottom - r.top))
            w = u.GetTopWindow(None)
            while w and w != h:
                cloaked = ctypes.c_int(0)
                dwm.DwmGetWindowAttribute(w, 14, ctypes.byref(cloaked), 4)   # DWMWA_CLOAKED
                if u.IsWindowVisible(w) and not u.IsIconic(w) and not cloaked.value:
                    o = wt.RECT()
                    u.GetWindowRect(w, ctypes.byref(o))
                    ix = max(0, min(r.right, o.right) - max(r.left, o.left))
                    iy = max(0, min(r.bottom, o.bottom) - max(r.top, o.top))
                    if ix * iy > area // 10:
                        return True
                w = u.GetWindow(w, 2)   # GW_HWNDNEXT
            return False
        os.makedirs(os.path.join(RUN, "grabs"), exist_ok=True)
        while not stop.wait(0.5):
            if ending.is_set():
                break
            now = time.monotonic() - t0
            h = game_window(proc.pid)
            why = None
            if desktop_locked():
                why = "desktop locked"
            elif h:
                seen = True
                if TOPMOST and not placed:   # HWND_TOPMOST, no move, no resize, no activation
                    u.SetWindowPos(h, wt.HWND(-1), 0, 0, 0, 0, 0x2 | 0x1 | 0x10)
                    placed = True
                if u.IsIconic(h):
                    why = "game window minimised"
                elif not u.IsWindowVisible(h):
                    why = "game window hidden"
                elif covered(h):
                    covered_n += 1
                    covered_since = covered_since if covered_since is not None else now
                    if now - covered_since >= 3:
                        why = "game window covered by another window"
                else:
                    covered_since = None
            elif seen and proc.poll() is None:
                if os.path.exists(os.path.join(RUN, "stop.requested")):
                    break   # the drive's own `stop` (tests/drive.py; the game removes stop.trigger as it takes it):
                    #         the game closing its window on the way out, not a guard failure (2026-11-13: the
                    #         attract runs' window gone 0.1-0.4 s after the drive's stop)
                why = "game window gone"
            if why and ending.is_set():
                break   # the window went with the run's own stop, after the check began
            if why:
                guard_state.update(aborted=why, at_s=round(now, 1))
                # the game's own stop first, so the frame log and trace up to here are
                # written (the run is invalid as a whole, its segments before this are not)
                open(os.path.join(RUN, "stop.trigger"), "w").close()
                for _ in range(40):
                    if proc.poll() is not None:
                        break
                    time.sleep(0.25)
                if proc.poll() is None:
                    proc.terminate()
                break
            if h:
                samples += 1
                front += u.GetForegroundWindow() == h
                if GRAB_EVERY >= 0.5 and now >= next_grab:   # shorter: fast_grabs, below
                    next_grab += GRAB_EVERY
                    r, pt = wt.RECT(), wt.POINT(0, 0)
                    u.GetClientRect(h, ctypes.byref(r))
                    u.ClientToScreen(h, ctypes.byref(pt))
                    try:
                        ImageGrab.grab(bbox=(pt.x, pt.y, pt.x + r.right, pt.y + r.bottom), all_screens=True).save(
                            os.path.join(RUN, "grabs", f"{int(now):04d}.png"))
                        grabs += 1
                    except OSError:
                        pass
        guard_state.update(samples=samples, foreground_share=round(front / samples, 3) if samples else None,
                           covered_share=round(covered_n / samples, 3) if samples else None, topmost=TOPMOST,
                           grabs=grabs)
    guarded = threading.Thread(target=guard, daemon=True) if VISIBLE and WIN else None

    def fast_grabs():
        """GRAB_EVERY under 0.5 s (VISIBLE=1): the window's client area grabbed on
        a thread of its own at that pace, named by the run's time in
        milliseconds (grabs/<ms>.png) -- a short effect's frames, e.g. the
        brightness over an area transition (tools/grab_luma.py)."""
        import ctypes, ctypes.wintypes as wt
        from PIL import ImageGrab
        u = ctypes.windll.user32
        os.makedirs(os.path.join(RUN, "grabs"), exist_ok=True)
        t0 = time.monotonic()
        while not stop.wait(GRAB_EVERY):
            if ending.is_set():
                break
            h = game_window(proc.pid)
            if not h:
                continue
            r, pt = wt.RECT(), wt.POINT(0, 0)
            u.GetClientRect(h, ctypes.byref(r))
            u.ClientToScreen(h, ctypes.byref(pt))
            try:
                ImageGrab.grab(bbox=(pt.x, pt.y, pt.x + r.right, pt.y + r.bottom), all_screens=True).save(
                    os.path.join(RUN, "grabs", "%08d.png" % int((time.monotonic() - t0) * 1000)), compress_level=1)
            except OSError:
                pass
    fast = threading.Thread(target=fast_grabs, daemon=True) if VISIBLE and WIN and 0 < GRAB_EVERY < 0.5 else None

    def mem_sampler():
        """Windows: the game's working set and private bytes every MEM_EVERY seconds
        (default 30) into memory.csv: "<s>,<working set MB>,<private MB>,<threads>,<handles>,<CPU s>"
        (threads and handles: what an area reload leaves behind besides memory; CPU: the process's user and
        kernel time so far)."""
        import ctypes, ctypes.wintypes as wt

        class PMC(ctypes.Structure):
            _fields_ = [("cb", wt.DWORD), ("PageFaultCount", wt.DWORD)] + [
                (n, ctypes.c_size_t) for n in ("PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage",
                                               "QuotaPagedPoolUsage", "QuotaPeakNonPagedPoolUsage",
                                               "QuotaNonPagedPoolUsage", "PagefileUsage", "PeakPagefileUsage",
                                               "PrivateUsage")]
        class TE32(ctypes.Structure):
            _fields_ = [("dwSize", wt.DWORD), ("cntUsage", wt.DWORD), ("th32ThreadID", wt.DWORD),
                        ("th32OwnerProcessID", wt.DWORD), ("tpBasePri", wt.LONG), ("tpDeltaPri", wt.LONG),
                        ("dwFlags", wt.DWORD)]
        k = ctypes.WinDLL("kernel32")
        k.CreateToolhelp32Snapshot.restype = wt.HANDLE
        h = k.OpenProcess(0x1000 | 0x0010, False, proc.pid)   # QUERY_LIMITED_INFORMATION | VM_READ

        def threads():
            snap, n = k.CreateToolhelp32Snapshot(0x4, 0), 0   # TH32CS_SNAPTHREAD
            te = TE32(); te.dwSize = ctypes.sizeof(TE32)
            ok = k.Thread32First(snap, ctypes.byref(te))
            while ok:
                n += te.th32OwnerProcessID == proc.pid
                ok = k.Thread32Next(snap, ctypes.byref(te))
            k.CloseHandle(snap)
            return n
        every, t0 = float(os.environ.get("MEM_EVERY", "30")), time.monotonic()
        with open(os.path.join(RUN, "memory.csv"), "w") as f:
            while True:
                c = PMC(); c.cb = ctypes.sizeof(PMC)
                if h and ctypes.WinDLL("psapi").GetProcessMemoryInfo(h, ctypes.byref(c), c.cb):
                    hc = wt.DWORD(0)
                    k.GetProcessHandleCount(h, ctypes.byref(hc))
                    ft = [wt.FILETIME() for _ in range(4)]   # creation, exit, kernel, user
                    cpu = 0.0
                    if k.GetProcessTimes(h, *[ctypes.byref(x) for x in ft]):
                        cpu = sum((x.dwHighDateTime << 32 | x.dwLowDateTime) for x in ft[2:]) / 1e7
                    f.write(f"{time.monotonic() - t0:.0f},{c.WorkingSetSize / 2**20:.1f},{c.PrivateUsage / 2**20:.1f},"
                            f"{threads()},{hc.value},{cpu:.1f}\n")
                    f.flush()
                if stop.wait(every):
                    break
        if h:
            k.CloseHandle(h)
    if WIN:
        threading.Thread(target=mem_sampler, daemon=True).start()
    if guarded:
        guarded.start()
    if fast:
        fast.start()
    dr = None
    if drive:
        with open(os.path.join(RUN, "drive.log"), "wb") as log:
            dr = subprocess.Popen([sys.executable, os.path.join(ROOT, "tests", "drive.py"), RUN, drive],
                                  stdout=log, stderr=subprocess.STDOUT, **({"creationflags": 0x08000000} if WIN else {}))

    def stop_game():
        """stop.trigger: the game writes its frame log and trace, then exits; if it
        does not within 20 s, it is terminated (those logs lost)."""
        ending.set()
        open(os.path.join(RUN, "stop.trigger"), "w").close()
        try:
            return proc.wait(timeout=20), "stop.trigger"
        except subprocess.TimeoutExpired:
            proc.terminate()   # SIGTERM (the port exits at once) / TerminateProcess
            try:
                return proc.wait(timeout=5), "terminated"
            except subprocess.TimeoutExpired:
                proc.kill()
                return proc.wait(), "killed"

    timed_out, ended_by, t_start, rc = False, "game exited", time.monotonic(), None
    hold = os.environ.get("HOLD_AFTER_DRIVE") == "1"
    while rc is None:
        try:
            rc = proc.wait(timeout=0.5)
            if guard_state["aborted"]:
                ended_by = "guard: " + guard_state["aborted"]
        except subprocess.TimeoutExpired:
            if time.monotonic() - t_start >= SECS:
                timed_out = True
                rc, how = stop_game()
                ended_by = f"time ({how})"
            elif dr and not hold and dr.poll() is not None:
                time.sleep(2)   # the drive's last records
                rc, how = stop_game()
                ended_by = f"drive {'done' if dr.returncode == 0 else 'failed'} ({how})"
    open(os.path.join(RUN, ".done"), "w").close()
    stop.set()
    if watch:
        watch.stop()
        if watch.violation:
            ended_by = "desktop guard: " + watch.violation
    if shots:
        shots.join(15)
    if guarded:
        guarded.join(5)
        with open(os.path.join(RUN, "guard.json"), "w") as f:
            json.dump(guard_state, f)
        if guard_state["aborted"]:
            print(f"ABORTED : {guard_state['aborted']} at {guard_state.get('at_s')} s -- not a valid on-screen run")
    for f in ("frame.ppm", os.path.join("shots", ".tmp.ppm")):
        try:
            os.remove(os.path.join(RUN, f))
        except OSError:
            pass
    if dr:
        time.sleep(1)
        if dr.poll() is None:
            dr.kill()
    result = {"ended_by": ended_by, "exit": rc, "secs": round(time.monotonic() - t_start, 1),
              "drive_status": dr.returncode if dr else None,
              "guard": guard_state if guarded else None}
    # A crash report wins over whatever ended the run after it (a crash leaves the
    # window frozen or gone, which the guard then reports as covered or gone).
    crashes = sorted(glob.glob(os.path.join(RUN, "diag", "crash-*.txt")))
    if crashes:
        first = re.search(r"=== CRASH: .*", rd(crashes[0]))
        result["crash"] = first.group(0) if first else os.path.basename(crashes[0])
        result["ended_by"] = f"CRASH ({result['crash']}); then {ended_by}"
    for name in ("segments", "failures"):
        try:
            result[name] = [json.loads(l) for l in open(os.path.join(RUN, f"{name}.jsonl"))]
        except (OSError, ValueError):
            result[name] = []
    result["census"] = census(rd(os.path.join(RUN, "stderr.log")))
    # beta.6 (the owner's acceptance #7): whether the run stayed on the native architecture -- nothing through
    # SPURS, no native replacement declining, no SPU program lifted, and for a fighting run the physics run natively
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from native_gate import native_gate
    result["fights"] = os.environ.get("DRIVE_FIGHTS") == "1"
    result["native_gate"] = native_gate(result["census"], result["fights"])
    with open(os.path.join(RUN, "result.json"), "w") as f:
        json.dump(result, f, indent=1)

    stderr = rd(os.path.join(RUN, "stderr.log"))
    diag = os.path.join(RUN, "diag")
    reports = sorted(os.listdir(diag)) if os.path.isdir(diag) else []
    flips = re.findall(r"frames presented \(guest flips\): [0-9]+",
                       stderr + "".join(rd(os.path.join(diag, r)) for r in reports))
    strict = re.search(r"^\[strict\] FATAL.*$", stderr, re.M)
    how = f" (signal {-rc})" if rc < 0 else ""
    how += f" ({ended_by})"
    if glob.glob(os.path.join(RUN, "diag", "crash-*.txt")):
        how += " -- CRASHED (diag/)"
    print(f"run dir : {os.path.relpath(RUN, ROOT)}")
    print(f"exit    : {rc}{how}")
    print(f"strict  : {strict.group(0) if strict else 'none'}")
    print(f"hle     : {stderr.count('UNRESOLVED NID')} unresolved NID(s) reported")
    print(f"flips   : {flips[-1] if flips else ''}")
    print(f"reports : {' '.join(reports)}")
    print(f"shots   : {len(os.listdir(os.path.join(RUN, 'shots')))}")
    if dr:
        lines = rd(os.path.join(RUN, "drive.log")).splitlines()
        print(f"drive   : {lines[-1] if lines else ''}")
    print("--- last stderr lines")
    print("\n".join(stderr.splitlines()[-25:]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
