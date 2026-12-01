"""The Settings page's rows stepped faster than the launcher's worker answers (beta.7 integration). Every settings
request goes to the worker one at a time, in order; a press steps from the value last asked for, shown at once; presses
made while a write runs go in the next write; the launcher finishes its writes before it exits. On an installed game
(--install), hidden (--nav-test), at each of --sizes, from the defaults:
  - tests/scripts/stepping_rapid.nav: the Depth of field row (100%) left five times in quick succession: 50% shown at
    once and still after the answers (none shows an older value); then right three times, left once: 70% likewise.
    Saved: 70. The writes sent fewer than the presses (presses made while a write ran gathered into the next), the last
    one 70, none failed;
  - tests/scripts/stepping_restart_dof.nav: a new launcher shows 70% (kept after a restart);
  - tests/scripts/stepping_keys.nav: the keyboard's arrows on the Texture filtering row: right three times, left once:
    4x anisotropic shown and kept; saved 4;
  - tests/scripts/stepping_hold.nav: a key held on the Depth of field row (from 100%, 600 ms; ImGui repeats it -- the
    keyboard's arrow: this harness cannot hold its simulated D-pad): the value shown on release moved at least three
    steps, is still shown after the answers, and is the one saved;
  - tests/scripts/stepping_rows.nav: Shadow detail to High, then Ambient occlusion (the row below) to On, and the
    launcher closed at once: both saved (its last write finished before it exited);
  - tests/scripts/stepping_restart_rows.nav: a new launcher shows High and On;
  - tests/scripts/stepping_reset.nav: the Depth of field row left three times in quick succession, then at once
    Restore the defaults, confirmed, and the launcher closed: the reset sent after those writes (the last request),
    every setting back at its default (DOF 100).
The tested settings start at the defaults (100, game, standard, off); the installation's settings file is put back as
it was at the end.

  py -3 tests/launcher_settings_stepping.py --install <Cubic.Heroes> [--launcher <the launcher to test>] [--sizes ...]
"""
import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import launcher_dof_setting as setting  # noqa: E402
import launcher_nav_pages as nav  # noqa: E402

DEFAULTS = {"DOTHEROES_DOF_STRENGTH": "100", "DOTHEROES_TEXTURE_FILTERING": "game",
            "DOTHEROES_SHADOW_DETAIL": "standard", "DOTHEROES_SHADOW_OCCLUSION": "off"}


def set_defaults(install):
    args = [setting.worker(install), "--worker", "settings", "--install", install]
    for k, v in DEFAULTS.items():
        args += ["--set", f"{k}={v}"]
    subprocess.run(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def nav_log(work, size, name):
    path = os.path.join(work, size, name, name + ".nav.log")
    if not os.path.exists(path):
        return []
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read().splitlines()


def focus(line):
    m = re.search(r"focus=(.*?)(?:  \[|  work=|$)", line)
    return m.group(1).strip() if m else ""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--install", required=True)
    ap.add_argument("--launcher")
    ap.add_argument("--sizes", default="1280x720")
    ap.add_argument("--work", default=os.path.join(ROOT, "build", "qual", "launcher-stepping"))
    ap.add_argument("--timeout", type=int, default=600)
    a = ap.parse_args()
    install = os.path.abspath(a.install)
    launcher = os.path.abspath(a.launcher or os.path.join(install, nav.EXE))
    work = os.path.abspath(a.work)
    os.makedirs(work, exist_ok=True)
    fails = []

    def check(ok, what):
        print(("PASS: " if ok else "FAIL: ") + what, flush=True)
        if not ok:
            fails.append(what)

    def run(name, size):
        return nav.run(os.path.join(ROOT, "tests", "scripts", name + ".nav"), launcher, install, work, a.timeout, size)

    def saved(key):
        return setting.saved(install, key) or DEFAULTS[key]

    cfg = next((n for n in (os.path.join(install, "config", "dotheroes.cfg"), os.path.join(install, "dotheroes.cfg"))
                if os.path.exists(n)), os.path.join(install, "config", "dotheroes.cfg"))
    kept = open(cfg, "rb").read() if os.path.exists(cfg) else None
    set_defaults(install)
    check(all(saved(k) == v for k, v in DEFAULTS.items()), "the start: the defaults")
    for size in [s.strip() for s in a.sizes.split(",") if s.strip()]:
        # rapid presses and a reversal
        ok = run("stepping_rapid", size)
        log = "\n".join(nav_log(work, size, "stepping_rapid"))
        sent = re.findall(r"\[settings sent: ([^\]]*)\]", log)
        dof = [m for s in sent for m in re.findall(r"DOTHEROES_DOF_STRENGTH=(\d+)", s)]
        check(ok and saved("DOTHEROES_DOF_STRENGTH") == "70",
              f"{size}: rapid presses (left 5; right 3, left 1): 50% then 70% shown at once and after the answers; "
              f"{saved('DOTHEROES_DOF_STRENGTH')} saved")
        check(0 < len(dof) < 9 and dof[-1] == "70" and "[settings failed]" not in log,
              f"{size}: the writes in order, gathered: {len(dof)} for 9 presses ({', '.join(dof)}), the last 70, "
              f"none failed")
        check(run("stepping_restart_dof", size), f"{size}: after a restart: 70% shown")
        # the keyboard
        ok = run("stepping_keys", size)
        check(ok and saved("DOTHEROES_TEXTURE_FILTERING") == "4",
              f"{size}: the keyboard's arrows (right 3, left 1): 4x anisotropic shown and kept; "
              f"{saved('DOTHEROES_TEXTURE_FILTERING')} saved")
        # a held key
        set_defaults(install)
        ok = run("stepping_hold", size)
        lines = nav_log(work, size, "stepping_hold")
        exp = [re.search(r"(\d+)%", focus(ln)) for ln in lines if ln.split()[:2] == ["expect", "%"]]
        vals = [m.group(1) if m else "?" for m in exp] + ["?", "?"]
        got = saved("DOTHEROES_DOF_STRENGTH")
        moved = (100 - int(vals[0])) // 10 if vals[0].isdigit() else 0   # (held past 0%, it goes round from 100%)
        check(ok and len(exp) == 2 and vals[0] == vals[1] == got and moved >= 3,
              f"{size}: a key held 600 ms: {vals[0]}% on release ({moved} steps down), {vals[1]}% after the answers, "
              f"{got} saved")
        # two rows, then closed at once
        ok = run("stepping_rows", size)
        check(ok and saved("DOTHEROES_SHADOW_DETAIL") == "high" and saved("DOTHEROES_SHADOW_OCCLUSION") == "on",
              f"{size}: two rows, the launcher closed at once: Shadow detail {saved('DOTHEROES_SHADOW_DETAIL')}, "
              f"Ambient occlusion {saved('DOTHEROES_SHADOW_OCCLUSION')} saved (high, on expected)")
        check(run("stepping_restart_rows", size), f"{size}: after a restart: High and On shown")
        # rapid presses, then Restore the defaults at once
        set_defaults(install)
        ok = run("stepping_reset", size)
        log = "\n".join(nav_log(work, size, "stepping_reset"))
        sent = [x.strip() for x in re.findall(r"\[settings sent: ([^\]]*)\]", log)]
        check(ok and all(saved(k) == v for k, v in DEFAULTS.items()),
              f"{size}: three quick presses, then Restore the defaults at once: "
              + ", ".join(f"{k}={saved(k)}" for k in DEFAULTS) + " (the defaults expected)")
        # (the requests the log saw before the last step; the reset may be sent after it, while the launcher closes)
        writes = [x for x in sent if x.startswith("DOTHEROES_DOF_STRENGTH=")]
        check("[settings failed]" not in log and (not sent or sent[-1] == "all" or sent[-1] in writes)
              and all(x != "all" for x in sent[:-1]),
              f"{size}: the requests in order: {'; '.join(sent) or 'none logged'} (the reset, 'all', never before a "
              f"write asked for earlier)")
        set_defaults(install)
    check(all(saved(k) == v for k, v in DEFAULTS.items()), "the settings set back to the defaults")
    if kept is not None:
        with open(cfg, "wb") as f:
            f.write(kept)
        print("     (the installation's settings file put back as it was)", flush=True)
    print("launcher settings stepping:", "PASS" if not fails else f"FAIL ({len(fails)})", flush=True)
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
