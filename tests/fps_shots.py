#!/usr/bin/env python3
"""The enemies' shots and the hero's reactions to hits, at the frame rate of each run (beta.7's timing audit;
tests/scripts/fps_shots.drive).

  tests/fps_shots.py <run dir> [<run dir> ...]           (the first run is the reference, normally 30 fps)

The drive creates two cloud-riders (Jyugemu) and then two blue dragons near the hero on field 14: first with the hero
invulnerable (the shots' paths), then vulnerable with no death and healed every 5 s (the hits). Per run:

  thunderbolt   the cloud-rider's bolt falls a fixed distance an update (its script lowers its position 0.4 each
                update): the drop an update, the time between updates, its fall speed, release to clearing for the
                bolts that fall the whole way, and where the floor clears it. The drop an update and the floor's
                clearing are checked (the floor takes it within one step below 0); its speed follows the frame rate
                and is reported only -- faster at a higher rate, as the game's own pacing makes it (docs/BETA7_TIMING.md)
  dragon shot   the blue dragon's shot moves by time: its speed across the ground and its sinking are checked
                against the reference run
  hits          the hero's invincibility after a hit and his knockback (those taken in full: one stopped short by an
                obstacle is left out) move by time: checked against the reference

A check that fails prints FAIL and the exit status is 1. Tolerances: the measurements' own spread over repeated runs
on one rate (2026-11-29: about 140 runs of v1.00 and v1.01 at 30/60/120/144 and varying frame times)."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fps_logs as fl  # noqa: E402

BOLT_DROP = (0.37, 0.45)        # the bolt's drop an update
FLOOR_CLEAR = (-0.45, 0.05)     # its last height before the floor clears it
DRAGON_SPEED_TOL = 1.5          # u/s, against the reference
DRAGON_SINK_TOL = 0.5           # u/s
INVINCIBLE_TOL = 0.06           # s
KNOCKBACK_TOL = 0.6             # units, over the knockbacks taken in full (longer than 2.5 units)
MIN_SHOTS, MIN_HITS = 10, 5


def measure(d):
    act, p, fr = fl.actors(d), fl.Player(d), fl.frames(d)
    out = dict(dir=d)
    bolts = []
    for name in ("shots-Jyugemu", "hits-Jyugemu"):
        s = fl.segment(d, name)
        if s:
            bolts += fl.falling_objects(act, s["t0"], s["t1"])
    out["bolts"] = len(bolts)
    out["bolt_drop"] = fl.median([x for b in bolts for x in b["drops"]])
    out["bolt_interval"] = fl.median([x for b in bolts for x in b["intervals"]])
    out["bolt_speed"] = (out["bolt_drop"] / out["bolt_interval"]) if out["bolt_drop"] and out["bolt_interval"] else None
    whole = [b for b in bolts if b["y0"] >= 2.2 and b["y_last"] <= 0.3]
    out["bolt_fall"] = fl.median([b["fall"] for b in whole])
    floor = [b for b in bolts if b["y_last"] <= 0.3]
    out["floor_ok"] = (sum(1 for b in floor if FLOOR_CLEAR[0] <= b["y_last"] <= FLOOR_CLEAR[1]) / len(floor)) if floor else None
    shots = []
    for name in ("shots-BlueDragon", "hits-BlueDragon"):
        s = fl.segment(d, name)
        if s:
            shots += fl.fast_movers(act, s["t0"], s["t1"])
    out["shots"] = len(shots)
    out["dragon_speed"] = fl.median([x["speed"] for x in shots])
    out["dragon_sink"] = fl.median([x["sink"] for x in shots])
    inv, kb, kbt, n = [], [], [], 0
    for name in ("hits-Jyugemu", "hits-BlueDragon"):
        s = fl.segment(d, name)
        if not s:
            continue
        for j in p.hits(s["t0"], s["t1"]):
            n += 1
            inv.append(p.invincibility(j))
            dist, secs = p.knockback(j)
            if dist > 2.5:     # a knockback taken in full: a hero pushed against an obstacle (as he drifts after
                               # a few hits) is stopped short, by where he stands, not by the frame rate
                kb.append(dist)
                kbt.append(secs)
    out["hits"] = n
    out["invincible"] = fl.median(inv)
    out["knockback"] = fl.median(kb)
    out["knockback_time"] = fl.median(kbt)
    s = fl.segment(d, "shots-Jyugemu")
    out["fps"] = fl.frames_per_second(fr, s["t0"], s["t1"]) if s and fr else None
    return out


def fmt(v, p=2, unit=""):
    return "-" if v is None else f"{v:.{p}f}{unit}"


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
        print(f"== {tag}: {fmt(r['fps'], 1)} fps")
        print(f"   thunderbolt: {r['bolts']} bolts, drop {fmt(r['bolt_drop'], 3)} an update, every "
              f"{fmt(r['bolt_interval'] and r['bolt_interval'] * 1000, 1, ' ms')}, {fmt(r['bolt_speed'], 1, ' u/s')}; "
              f"release to floor {fmt(r['bolt_fall'] and r['bolt_fall'] * 1000, 0, ' ms')}; "
              f"floor clears at the usual depth: {fmt(r['floor_ok'] and r['floor_ok'] * 100, 0, ' %')}")
        print(f"   dragon shot: {r['shots']} shots, {fmt(r['dragon_speed'], 2, ' u/s')} across, "
              f"sinking {fmt(r['dragon_sink'], 2, ' u/s')}")
        print(f"   hits: {r['hits']}, invincible {fmt(r['invincible'], 3, ' s')} after each, knockback "
              f"{fmt(r['knockback'], 2, ' u')} in {fmt(r['knockback_time'] and r['knockback_time'] * 1000, 0, ' ms')}")

        def check(ok, what):
            if not ok:
                fails.append(f"{tag}: {what}")
                print(f"   FAIL {what}")
        check(r["bolts"] >= MIN_SHOTS, f"too few thunderbolts ({r['bolts']})")
        if r["bolt_drop"] is not None:
            check(BOLT_DROP[0] <= r["bolt_drop"] <= BOLT_DROP[1], f"the thunderbolt's drop an update {r['bolt_drop']:.3f}")
        if r["floor_ok"] is not None:
            check(r["floor_ok"] >= 0.9, f"the floor cleared {100 * (1 - r['floor_ok']):.0f} % of the bolts elsewhere")
        check(r["shots"] >= MIN_SHOTS, f"too few dragon shots ({r['shots']})")
        check(r["hits"] >= MIN_HITS, f"too few hits on the hero ({r['hits']})")
        if r is not ref:
            for key, tol, what in (("dragon_speed", DRAGON_SPEED_TOL, "the dragon shot's speed"),
                                   ("dragon_sink", DRAGON_SINK_TOL, "the dragon shot's sinking"),
                                   ("invincible", INVINCIBLE_TOL, "the invincibility after a hit"),
                                   ("knockback", KNOCKBACK_TOL, "the knockback")):
                a, b = ref[key], r[key]
                if a is not None and b is not None:
                    check(abs(b - a) <= tol, f"{what} {b:.2f} against the reference's {a:.2f} (tolerance {tol})")
    print(f"\n{len(fails)} failure(s)")
    for f in fails:
        print("   " + f)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
