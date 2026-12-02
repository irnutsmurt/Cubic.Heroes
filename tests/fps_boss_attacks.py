#!/usr/bin/env python3
"""How often the bosses make their attacks and helpers at each frame rate (beta.7's timing audit, docs/BETA7_TIMING.md
section 10): the objects each class creates in a boss's fight, counted at their creation.

  tests/fps_boss_attacks.py <run dir> [<run dir> ...]

The runs come from a drive with boss segments (tests/scripts/fps_bosses.drive: "boss-<id>"; or any segment whose name
starts with "boss-") played with DOTHEROES_DEV_ACTOR_LOG and DOTHEROES_DEV_ACTOR_BIRTHS=1: actors.bin then holds a
record (the vtable's top bit set) when an object first enters the list of characters near the hero. The actor log's
ordinary records (a position that changed) can't count creations: an object that never moves -- a boss's attack
helper at the world's origin -- is almost never written (section 9).

Per boss and class: creations a minute of the fight, and waves (creations more than 2 s apart start a new one). Runs
are grouped by the frame rate (run.json's DOTHEROES_FPS; "var" with a vblank schedule) and the program (v1.00 /
v1.01, from BOOT_ELF). Each rate's mean is set beside the 30 fps runs' range of the same program. FLAG: a class
whose mean lies outside the 30 fps runs' range by more than a quarter of it (or 25 % of the 30 fps mean when the
range is narrow), or a class at only one of the rates. Chance moves these counts (a boss chooses its attacks at
random), so more runs a rate make the ranges meaningful; a FLAG is a lead to repeat, not a verdict. Exit status 0."""
import collections
import json
import os
import statistics
import struct
import sys

REC = struct.Struct("<QIIfff")
BIRTH = 0x80000000


def segments(d):
    out = []
    try:
        with open(os.path.join(d, "segments.jsonl"), encoding="utf-8") as f:
            for line in f:
                s = json.loads(line)
                if not s.get("name", "").startswith("boss-"):
                    continue
                t0 = s["t0"] if s.get("t0") is not None else (s.get("s0") or {}).get("t")
                t1 = s["t1"] if s.get("t1") is not None else (s.get("s1") or {}).get("t")
                if t0 is not None and t1 is not None and t1 > t0:
                    out.append((s["name"], t0, t1))
    except OSError:
        pass
    return out


def run_key(d):
    try:
        with open(os.path.join(d, "run.json"), encoding="utf-8") as f:
            r = json.load(f)
    except (OSError, ValueError):
        r = {}
    sw = r.get("switches", {})
    rate = "var" if sw.get("DIAG_VBLANK_SCHEDULE") else str(sw.get("DOTHEROES_FPS", "60"))
    elf = " ".join(str(v) for v in (r.get("env", {}) or {}).values()) + " " + json.dumps(r)
    ver = "v1.01" if "01.01" in elf else "v1.00"
    return rate, ver


def births(d):
    out = []
    with open(os.path.join(d, "actors.bin"), "rb") as f:
        data = f.read()
    for i in range(0, len(data) - REC.size + 1, REC.size):
        t, _ea, vt, _x, _y, _z = REC.unpack_from(data, i)
        if vt & BIRTH:
            out.append((t / 1e9, vt & ~BIRTH))
    return out


def measure(d):
    """{boss: {class: (creations a minute, waves a minute)}}, rate, program"""
    rate, ver = run_key(d)
    b = births(d)
    res = {}
    for name, t0, t1 in segments(d):
        mins = (t1 - t0) / 60
        per = collections.defaultdict(list)
        for t, vt in b:
            if t0 <= t <= t1:
                per[vt].append(t)
        res[name] = {}
        for vt, ts in per.items():
            ts.sort()
            waves = 1 + sum(1 for a, c in zip(ts, ts[1:]) if c - a > 2.0)
            res[name][vt] = (len(ts) / mins, waves / mins)
    return res, rate, ver


def main():
    dirs = [a for a in sys.argv[1:] if not a.startswith("-")]
    if not dirs:
        print(__doc__)
        return 2
    data = collections.defaultdict(lambda: collections.defaultdict(list))   # (ver, boss, vt) -> rate -> [per-minute]
    nruns = collections.Counter()
    for d in dirs:
        try:
            res, rate, ver = measure(d)
        except OSError:
            print(f"{os.path.basename(d)}: no actors.bin")
            continue
        if not res:
            print(f"{os.path.basename(d)}: no boss segment")
            continue
        nruns[(ver, rate)] += 1
        for boss, classes in res.items():
            for vt in set(classes) | {k[2] for k in data if k[0] == ver and k[1] == boss}:
                data[(ver, boss, vt)][rate].append(classes.get(vt, (0.0, 0.0))[0])
    print("runs: " + ", ".join(f"{v} {r} fps: {n}" for (v, r), n in sorted(nruns.items())))
    flags = []
    order = lambda r: (0, int(r)) if r.isdigit() else (1, r)
    for (ver, boss, vt), by in sorted(data.items()):
        if max((max(v) for v in by.values()), default=0) < 3.0:
            continue   # under 3 a minute at every rate: too rare to compare
        ref = by.get("30")
        parts = []
        for rate in sorted(by, key=order):
            v = by[rate]
            parts.append(f"{rate}: {statistics.mean(v):6.1f}" + (f" ({min(v):.1f}-{max(v):.1f})" if len(v) > 1 else ""))
            if ref and rate != "30":
                lo, hi, m = min(ref), max(ref), statistics.mean(ref)
                slack = max((hi - lo) / 4, 0.25 * m)
                mv = statistics.mean(v)
                if mv < lo - slack or mv > hi + slack:
                    flags.append(f"{ver} {boss} {vt:08X} at {rate} fps: {mv:.1f} a minute against 30 fps {lo:.1f}-{hi:.1f}")
        print(f"{ver} {boss:14s} {vt:08X} creations a minute | " + " | ".join(parts))
    print(f"\n{len(flags)} flag(s) (leads to repeat, not verdicts)")
    for f in flags:
        print("   FLAG " + f)
    return 0


if __name__ == "__main__":
    sys.exit(main())
