#!/usr/bin/env python3
"""The hero's walk at the frame rate of each run (beta.7's timing audit; tests/scripts/fps_walk.drive).

  tests/fps_walk.py <run dir> [<run dir> ...]

The drive walks the hero down and back up at the castle front, four times. The game truncates each frame's step to
0.01, so without the port's correction the hero walks slower the more frames a second (8.7 units a second at 60);
the step carry (port/game_patches.cpp, DOTHEROES_STEP_CARRY) carries the truncated part and he walks 9.0 at every
rate. Per run: each walk's cruising speed (between its first and last full step, over whole frames) and the step
sizes. Checked, with the carry on (the default): 9.0 units a second +-1 %. With DOTHEROES_STEP_CARRY=0 (run.json's
switches) the speed is reported only: the original's truncation, 8.86-8.91 at 30 fps (60.000 and 59.94 Hz vblanks),
8.72 at 60. FAIL lines and exit status 1 on a failed check."""
import collections
import json
import math
import os
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fps_logs as fl  # noqa: E402

SPEED, TOL = 9.0, 0.01


def carry_on(d):
    try:
        with open(os.path.join(d, "run.json"), encoding="utf-8") as f:
            sw = json.load(f).get("switches", {})
    except (OSError, ValueError):
        sw = {}
    return str(sw.get("DOTHEROES_STEP_CARRY", "1")) != "0"


def walks(p):
    """[(speed, steps)] a walk: the hero's position changes (one a frame) grouped by pauses over 0.2 s"""
    raw = [(p.t[k], math.hypot(p.x[k] - p.x[k - 1], p.z[k] - p.z[k - 1])) for k in range(1, len(p.t))
           if (p.x[k], p.z[k]) != (p.x[k - 1], p.z[k - 1])]
    # one frame's step caught in two samples (the log reads every 4 ms, and a step can land in two parts: a collision's
    # push-back): changes under 5 ms apart are one step -- frames at 144 fps are 7 ms apart
    changes = []
    for t, s in raw:
        if changes and t - changes[-1][0] < 0.005:
            changes[-1] = (t, changes[-1][1] + s)
        else:
            changes.append((t, s))
    groups, cur = [], []
    for c in changes:
        if cur and c[0] - cur[-1][0] > 0.2:
            groups.append(cur)
            cur = []
        cur.append(c)
    if cur:
        groups.append(cur)
    out = []
    for g in groups:
        if g[-1][0] - g[0][0] < 0.6:
            continue
        cruise = [c for c in g if g[0][0] + 0.2 <= c[0] <= g[-1][0] - 0.1]
        if len(cruise) < 5:
            continue
        out.append((sum(c[1] for c in cruise[1:]) / (cruise[-1][0] - cruise[0][0]), [round(c[1], 3) for c in cruise]))
    return out


def main():
    dirs = [a for a in sys.argv[1:] if not a.startswith("-")]
    if not dirs:
        print(__doc__)
        return 2
    fails = []
    for d in dirs:
        tag = os.path.basename(d)
        p, fr = fl.Player(d), fl.frames(d)
        w = walks(p)
        steps = collections.Counter(s for _, ss in w for s in ss)
        tot = sum(steps.values()) or 1
        speed = statistics.mean(s for s, _ in w) if w else None
        on = carry_on(d)
        moving = [p.t[k] for k in range(1, len(p.t)) if (p.x[k], p.z[k]) != (p.x[k - 1], p.z[k - 1])]
        fps = fl.frames_per_second(fr, moving[0], moving[-1]) if fr and moving else None   # over the walks' span
        print(f"== {tag}: {fps or 0:.1f} fps, step carry {'on' if on else 'off'}: {len(w)} walks, "
              f"{'-' if speed is None else f'{speed:.3f}'} units a second; steps "
              + ", ".join(f"{k:.2f}: {100 * v / tot:.0f} %" for k, v in steps.most_common(3)))
        if len(w) < 4:
            fails.append(f"{tag}: {len(w)} walks found, 8 expected")
        elif on and abs(speed - SPEED) > SPEED * TOL:
            fails.append(f"{tag}: {speed:.3f} units a second, {SPEED} +-{100 * TOL:.0f} % expected")
    print(f"\n{len(fails)} failure(s)")
    for f in fails:
        print("   FAIL " + f)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
