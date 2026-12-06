#!/usr/bin/env python3
"""Issue #22: the launcher survives a refused GLX request (Linux). On X11 the launcher's accelerated renderer is SDL's
OpenGL one, through GLX; where the X server refuses SDL's first GLX context (BadValue on X_GLXCreateContext), the
launcher used to end at once with code 1 (Xlib's default error handler), before its software renderer was tried.

Each case starts the launcher with an empty installation (the "isn't installed yet" page, as on a first start from
RecompLauncher) through the desktop guard on the runner's own Xvfb server, never the desktop
(desktop_guard.PrivateX11 and private_x11_env: launcher_env's hidden environment with no desktop display, then only
DISPLAY pointed at the private server and SDL's x11 driver asked for; its Watch allows that server's socket alone),
with a scripted test (--nav-test) that waits for the page (its focus on "Install the game"), takes a picture and
quits. The launcher runs in a process group of its own, ended as a whole on a timeout; the Xvfb is stopped after
each case.

  plain          GLX as Xvfb offers it (Mesa's): the accelerated renderer, as before
  glx-refused    LIBGL_ALWAYS_INDIRECT=1 -- indirect GLX, which Xvfb (like XWayland) refuses: the case of the issue
  software-only  glx-refused, and no EGL either (__EGL_VENDOR_LIBRARY_FILENAMES pointing at nothing): the software
                 renderer, drawing into the window's own framebuffer -- any GLX context it made would end the run

A case passes when the script ran to its quit (exit 0, no failed step), the picture shows the launcher's page (not a
blank frame), and the launcher's log names its renderer (and, where GLX is refused, the refusal it took).

  python3 tests/launcher_glx_fallback.py [--launcher <CubicHeroes>] [--only glx-refused] [--work <dir>]

The launcher tested is this checkout's build (build/launcher/CubicHeroes) unless --launcher names another (a
package's). Skipped (exit 0) where it cannot run: not Linux, or no Xvfb.
"""
import argparse
import os
import shutil
import signal
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import desktop_guard  # noqa: E402

SCRIPT = """# issue #22: the launcher's page drawn, its picture taken
until 3000 Install the game
shot page
quit
"""

CASES = {
    "plain": {},
    "glx-refused": {"LIBGL_ALWAYS_INDIRECT": "1"},
    "software-only": {"LIBGL_ALWAYS_INDIRECT": "1", "__EGL_VENDOR_LIBRARY_FILENAMES": "/nonexistent/egl_vendor.json"},
}


def bmp_varied(path):
    """the picture is not one flat colour: a page was drawn (the launcher's own BMP, 24 or 32 bits)"""
    with open(path, "rb") as f:
        data = f.read()
    off = int.from_bytes(data[10:14], "little")
    px = data[off:]
    if len(px) < 4096:
        return False
    step = max(1, len(px) // 4096)
    return len({px[i:i + 3] for i in range(0, len(px) - 3, step)}) > 16


def run_case(name, launcher, work, timeout):
    d = os.path.join(work, name)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(os.path.join(d, "install"))
    os.makedirs(os.path.join(d, "home"))
    script = os.path.join(d, "page.nav")
    with open(script, "w", encoding="utf-8") as f:
        f.write(SCRIPT)
    env = {k: v for k, v in os.environ.items()
           if k not in ("SDL_VIDEODRIVER", "LIBGL_ALWAYS_INDIRECT", "__EGL_VENDOR_LIBRARY_FILENAMES",
                        "SDL_VIDEO_X11_FORCE_EGL", "SDL_RENDER_DRIVER", "SDL_FRAMEBUFFER_ACCELERATION",
                        "CUBIC_INSTALL_DIR", "RECOMPLAUNCHER", "CUBIC_LAUNCHER", "CUBIC_DIRECT_PLAY")}
    home = os.path.join(d, "home")
    env.update(HOME=home, XDG_CONFIG_HOME=os.path.join(home, ".config"), XDG_DATA_HOME=os.path.join(home, ".local", "share"),
               XDG_CACHE_HOME=os.path.join(home, ".cache"),
               HTTP_PROXY="http://127.0.0.1:9", HTTPS_PROXY="http://127.0.0.1:9")
    env.pop("NO_PROXY", None)
    cmd = [launcher, "--install-dir", os.path.join(d, "install"), "--nav-test", script, "--nav-size", "1280x800"]
    violation = None
    with desktop_guard.PrivateX11("1280x800") as server, open(os.path.join(d, "stderr.log"), "wb") as err:
        desktop_guard.private_x11_env(env, server)
        env.update(CASES[name])
        p = subprocess.Popen(cmd, cwd=d, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=err,
                             start_new_session=True)
        watch = desktop_guard.Watch(p, "the launcher (GLX fallback test)", private=[server.socket]).start()
        try:
            rc = p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            rc = "timeout"
        finally:
            try:
                os.killpg(p.pid, signal.SIGKILL)   # the launcher and anything it started: no orphans
            except OSError:
                pass
            p.wait()
            watch.stop()
            violation = watch.violation
    with open(os.path.join(d, "stderr.log"), encoding="utf-8", errors="replace") as f:
        log = f.read()
    nav = ""
    if os.path.exists(script + ".log"):
        with open(script + ".log", encoding="utf-8", errors="replace") as f:
            nav = f.read()
    problems = []
    if violation:
        problems.append(violation)
    if rc != 0:
        problems.append(f"exit {rc}" + (" (an X error ended it)" if "X Error of failed request" in log else ""))
    problems += [ln for ln in nav.splitlines() if ln.strip() and " page=" not in ln]   # a failed step, a picture not taken
    shots = [os.path.join(d, n) for n in os.listdir(d) if n.endswith(".bmp")]
    if not shots:
        problems.append("no picture")
    elif not bmp_varied(shots[0]):
        problems.append("the picture is blank")
    renderer = next((ln.split("renderer ", 1)[1].strip() for ln in log.splitlines() if ln.startswith("launcher: renderer ")), None)
    if not renderer:
        problems.append("the log names no renderer")
    refused = "the X server refused a GLX request" in log
    if name == "software-only" and renderer and not renderer.startswith("software"):
        problems.append(f"renderer {renderer}, not the software one")
    if name == "plain" and refused:
        problems.append("a GLX request was refused with GLX as Xvfb offers it")
    print(f"{name}: {'PASS' if not problems else 'FAIL'} -- renderer {renderer or '?'}"
          + (", the GLX refusal taken" if refused else "") + ("" if not problems else " -- " + "; ".join(problems)))
    return not problems


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--launcher", default=os.path.join(ROOT, "build", "launcher", "CubicHeroes"))
    ap.add_argument("--only", choices=sorted(CASES))
    ap.add_argument("--work")
    ap.add_argument("--timeout", type=int, default=120)
    a = ap.parse_args()
    if not sys.platform.startswith("linux") or not shutil.which("Xvfb"):
        print("launcher_glx_fallback: skipped (Linux with Xvfb only)")
        return 0
    if not os.access(a.launcher, os.X_OK):
        print(f"launcher_glx_fallback: no launcher at {a.launcher}")
        return 1
    work = a.work or tempfile.mkdtemp(prefix="launcher_glx_", dir=os.environ.get("TMPDIR"))
    names = [a.only] if a.only else list(CASES)
    ok = all([run_case(n, os.path.abspath(a.launcher), work, a.timeout) for n in names])
    print(f"launcher_glx_fallback: {'PASS' if ok else 'FAIL'} ({work})")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
