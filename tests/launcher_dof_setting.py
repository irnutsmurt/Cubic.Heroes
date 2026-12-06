"""The Graphics tab's beta.7 settings set in the launcher by controller, and saved: the depth of field's strength
(issue #18), the scaling (G3) and the texture filtering (G5). On an installed game (--install), hidden (--nav-test),
at each of --sizes:
  - tests/scripts/dof_strength_down.nav: Settings > Graphics, the Depth of field row found by its value (100%), left
    five times -- 50% shown; the installation's settings then hold DOTHEROES_DOF_STRENGTH=50;
  - tests/scripts/dof_strength_up.nav: from 50%, right five times -- 100% shown and saved again;
  - tests/scripts/scaling_sharp.nav and scaling_smooth.nav: the Scaling row (Smooth) to Sharp (whole pixels) and back,
    DOTHEROES_SCALING saved as sharp, then smooth;
  - tests/scripts/texfilter_16.nav and texfilter_game.nav: the Texture filtering row (G5; Game default) right through
    2x, 4x, 8x to 16x anisotropic, then on round to Game default: DOTHEROES_TEXTURE_FILTERING saved as 16, then game;
  - tests/scripts/shadow_high.nav and shadow_standard.nav: the Shadow detail row (G6a; Standard) to High and back,
    DOTHEROES_SHADOW_DETAIL saved as high, then standard;
  - tests/scripts/ao_on.nav and ao_off.nav: the Ambient occlusion row (G6b; Off; the row below Shadow detail) to On
    and back, DOTHEROES_SHADOW_OCCLUSION saved as on, then off.
The installation starts and ends at the defaults (100, smooth, game, standard, off); nothing else of it changes.

  py -3 tests/launcher_dof_setting.py --install <Cubic.Heroes> [--launcher <the launcher to test>] [--sizes ...]
"""
import argparse
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import launcher_nav_pages as nav  # noqa: E402

KEY = "DOTHEROES_DOF_STRENGTH"


def saved(install, key=None):
    """the value in the installation's settings file ('' when not written: the default)"""
    key = key or KEY
    for name in (os.path.join(install, "config", "dotheroes.cfg"), os.path.join(install, "dotheroes.cfg")):
        if os.path.exists(name):
            for ln in open(name, encoding="utf-8", errors="replace"):
                k, _, v = ln.strip().partition("=")
                if k.strip() == key:
                    return v.strip()
            return ""
    return ""


def worker(install):
    exe = "DotHeroes-Setup.exe" if os.name == "nt" else "DotHeroes-Setup"
    return os.path.join(install, "worker", exe)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--install", required=True)
    ap.add_argument("--launcher")
    ap.add_argument("--sizes", default="1280x800,1280x720")
    ap.add_argument("--work", default=os.path.join(ROOT, "build", "qual", "launcher-dof"))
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

    subprocess.run([worker(install), "--worker", "settings", "--install", install, "--set", f"{KEY}=100", "--set",
                    "DOTHEROES_SCALING=smooth", "--set", "DOTHEROES_TEXTURE_FILTERING=game", "--set",
                    "DOTHEROES_SHADOW_DETAIL=standard", "--set", "DOTHEROES_SHADOW_OCCLUSION=off"],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    check(saved(install) in ("", "100"), f"the start: {KEY} at the default ({saved(install) or 'not written'})")
    for size in [s.strip() for s in a.sizes.split(",") if s.strip()]:
        down = nav.run(os.path.join(ROOT, "tests", "scripts", "dof_strength_down.nav"), launcher, install, work,
                       a.timeout, size)
        check(down and saved(install) == "50", f"{size}: left five times on Settings > Graphics: 50% shown, "
                                                f"{saved(install) or 'nothing'} saved")
        up = nav.run(os.path.join(ROOT, "tests", "scripts", "dof_strength_up.nav"), launcher, install, work,
                     a.timeout, size)
        check(up and saved(install) == "100", f"{size}: right five times: 100% shown, {saved(install) or 'nothing'} "
                                              f"saved")
        for name, key, want in (("scaling_sharp", "DOTHEROES_SCALING", "sharp"),
                                ("scaling_smooth", "DOTHEROES_SCALING", "smooth"),
                                ("texfilter_16", "DOTHEROES_TEXTURE_FILTERING", "16"),
                                ("texfilter_game", "DOTHEROES_TEXTURE_FILTERING", "game"),
                                ("shadow_high", "DOTHEROES_SHADOW_DETAIL", "high"),
                                ("shadow_standard", "DOTHEROES_SHADOW_DETAIL", "standard"),
                                ("ao_on", "DOTHEROES_SHADOW_OCCLUSION", "on"),
                                ("ao_off", "DOTHEROES_SHADOW_OCCLUSION", "off")):
            ok = nav.run(os.path.join(ROOT, "tests", "scripts", name + ".nav"), launcher, install, work, a.timeout, size)
            got = saved(install, key)
            check(ok and got == want, f"{size}: {key} by controller: {want} shown, {got or 'nothing'} saved")
    print("launcher dof setting:", "PASS" if not fails else f"FAIL ({len(fails)})", flush=True)
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
