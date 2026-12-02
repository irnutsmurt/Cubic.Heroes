#!/usr/bin/env python3
"""The hero's sword at the frame rate of each run (beta.7's timing audit; tests/scripts/fps_swing.drive).

  tests/fps_swing.py <run dir> [<run dir> ...]           (the first run is the reference, normally 30 fps)

The swing is the hero's state +0x590: 1 for one frame, 2 the swing (~0.30 s), 3 its recovery (~0.10 s), back to 0.
States 2 and 3 end on the first frame after their time, and the hit lands on the swing's second frame, so a swing
is quicker at a higher frame rate: about 0.40 s plus two frames (466 ms at 30 fps, 433 at 60, 418 at ~110), the hit
~65 / 33 / 12 ms after the swing's first frame (docs/BETA7_TIMING.md). That is the game's pacing, accepted; this
checks that the sword still works at every rate:

  presses       the drive's groups of presses -- the drive's `press` (10 pad reads) and presses held 50, 150, 350
                and 1000 ms, then 50 ms taps: each press makes a swing (at least 7 of a group's 10), states 1-2-3-0 in
                order, state 1 a single frame, the cycle 0.40 s plus two frames (+-25 ms), the same for every press
                length (+-20 ms: the press's length does not change the swing)
  hits          an enemy created in front of the hero (field 14) and swung at 12 times: at most one hit a swing on it,
                the damage of a hit the reference run's (where both runs hit it three times or more)

Reported for the record: each state's length, the cycle, the hit's time into the swing. FAIL lines and exit status 1
on a failed check."""
import bisect
import collections
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fps_logs as fl  # noqa: E402

GROUPS = ["press (10 pad reads)", "hold 50 ms", "hold 150 ms", "hold 350 ms", "hold 1000 ms", "taps"]
CYCLE_TOL, GROUP_SPREAD = 0.025, 0.020


def measure(d):
    p, fr, mk = fl.Player(d), fl.frames(d), fl.marks(d)
    out = dict(dir=d, groups=[], hits={})
    t_lo, t_hi = (mk[0], mk[-1]) if len(mk) >= 2 else (p.t[0], p.t[-1])
    out["frame"] = fl.frame_period(fr, t_lo, t_hi)
    for g in range(0, min(len(mk), 2 * len(GROUPS)) - 1, 2):
        a, b = mk[g], mk[g + 1]
        st = p.swing_states(a, b + 0.8)
        starts = [i for i, s in enumerate(st) if s[0] == 1 and s[1] <= b]
        swings, ordered = [], 0
        for i in starts:
            seq = [s[0] for s in st[i:i + 4]]
            if seq == [1, 2, 3, 0]:
                ordered += 1
                swings.append(dict(s1=st[i][2], s2=st[i + 1][2], s3=st[i + 2][2],
                                   cycle=st[i + 3][1] - st[i][1]))
        out["groups"].append(dict(name=GROUPS[g // 2], swings=len(starts), ordered=ordered,
                                  s1=fl.median([s["s1"] for s in swings]), s2=fl.median([s["s2"] for s in swings]),
                                  s3=fl.median([s["s3"] for s in swings]),
                                  cycle=fl.median([s["cycle"] for s in swings])))
    try:
        hp = fl.fields(d)
    except OSError:
        hp = {}
    for s in fl.segments(d):
        if not s["name"].startswith("hit-"):
            continue
        st = p.swing_states(s["t0"], s["t1"] + 0.6)
        sw = [x[1] for x in st if x[0] == 1]
        ev = [(tb, a - b, ea) for ea, rs in hp.items() for (_ta, a), (tb, b) in zip(rs, rs[1:])
              if s["t0"] <= tb <= s["t1"] + 0.6 and 0 < a - b < 1000]
        dmg = collections.Counter()
        for _t, x, ea in ev:
            dmg[ea] += x
        if not dmg:
            out["hits"][s["name"]] = dict(swings=len(sw), hits=0)
            continue
        target = dmg.most_common(1)[0][0]
        hits = sorted((t, x) for t, x, ea in ev if ea == target)
        per, into = collections.Counter(), []
        for t, _x in hits:
            k = bisect.bisect_right(sw, t) - 1
            if k >= 0:
                per[k] += 1
                into.append(t - sw[k])
        out["hits"][s["name"]] = dict(swings=len(sw), hits=len(hits), most=max(per.values(), default=0),
                                      damage=fl.median([x for _t, x in hits]), into=fl.median(into))
    return out


def ms(v):
    return "-" if v is None else f"{v * 1000:.0f}"


def main():
    dirs = [a for a in sys.argv[1:] if not a.startswith("-")]
    if not dirs:
        print(__doc__)
        return 2
    runs = [measure(d) for d in dirs]
    ref = runs[0]
    fails = []
    for r in runs:
        tag = os.path.basename(r["dir"])
        frame = r["frame"]
        print(f"== {tag}: frame {ms(frame)} ms ({1 / frame:.1f} fps)" if frame else f"== {tag}")

        def check(ok, what):
            if not ok:
                fails.append(f"{tag}: {what}")
                print(f"   FAIL {what}")
        check(len(r["groups"]) == len(GROUPS), f"{len(r['groups'])} press groups found (marks), {len(GROUPS)} expected")
        for g in r["groups"]:
            print(f"   {g['name']:21s} swings {g['swings']:2d}  states 1/2/3 {ms(g['s1'])}/{ms(g['s2'])}/{ms(g['s3'])} ms"
                  f"  cycle {ms(g['cycle'])} ms")
            check(g["swings"] >= 7 or g["name"] == "taps", f"{g['name']}: {g['swings']} swings for 10 presses")
            check(g["ordered"] >= max(1, g["swings"] - 1), f"{g['name']}: states out of order")
            if frame and g["s1"] is not None:
                check(g["s1"] <= max(1.6 * frame, 0.012), f"{g['name']}: state 1 lasted {ms(g['s1'])} ms")
            if frame and g["cycle"] is not None:
                want = 0.400 + 2 * frame
                check(abs(g["cycle"] - want) <= CYCLE_TOL, f"{g['name']}: cycle {ms(g['cycle'])} ms, {ms(want)} expected")
        cyc = [g["cycle"] for g in r["groups"] if g["cycle"] is not None and g["name"] != "taps"]
        if len(cyc) >= 2:
            check(max(cyc) - min(cyc) <= GROUP_SPREAD, f"the press's length changed the swing ({ms(min(cyc))}-{ms(max(cyc))} ms)")
        for name, h in r["hits"].items():
            print(f"   {name:21s} swings {h['swings']:2d}  hits {h['hits']:2d}"
                  + (f"  at most {h['most']} a swing, {h['damage']:.0f} a hit, landing {ms(h['into'])} ms into it" if h["hits"] else ""))
            if h["hits"]:
                check(h["most"] <= 1, f"{name}: {h['most']} hits in one swing")
                rh = ref["hits"].get(name)
                # damage compared where both runs hit the enemy three times or more: an enemy that blocks (the black
                # knight) is hit once or twice a run, and where that lands (his shield, his body) sets the damage
                if r is not ref and rh and rh.get("hits", 0) >= 3 and h["hits"] >= 3:
                    check(h["damage"] == rh["damage"], f"{name}: {h['damage']:.0f} a hit against the reference's {rh['damage']:.0f}")
    print(f"\n{len(fails)} failure(s)")
    for f in fails:
        print("   " + f)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
