"""The developer tools' logs, read for the frame-rate checks (tests/fps_shots.py, fps_swing.py, fps_walk.py).

A run directory of tests/boot_smoke.py holds, as the drive's `#! env` lines ask (port/native/dev_state.cpp):
  actors.bin      DOTHEROES_DEV_ACTOR_LOG=8: the characters near the hero, every 8 ms when one moved -- records of
                  <QIIfff (ns on the trace's clock, address, vtable, x, y, z). An object cleared by the game logs a
                  last record at x = z = 0; the game reuses addresses, so an address can hold many characters in turn.
                  (=4 re-reads the list every 4 ms and resets the positions it compares, so it logs next to nothing.)
  player.bin      DOTHEROES_DEV_PLAYER_LOG=1: the hero's object every 4 ms -- <QII (ns, address, size) then the
                  object's bytes as the guest holds them (big-endian)
  fields.bin      DOTHEROES_DEV_FIELD_LOG=<vtable>:<offset>[,...]: chosen words of every object of a class, on change
                  -- <QII then one <I a word (the guest's value); fields.txt names the offsets
  segments.jsonl  DOTHEROES_DEV_KEYS=1: the drive's segments with their marks' times (t0, t1)
  frames.log      DIAG_FRAMES=frames.log: "f <us>", a line a guest flip
  stderr.log      "[mark] <n> at <s> s" a line a mark
Times are seconds on the trace's clock throughout."""
import bisect
import collections
import json
import math
import os
import re
import statistics
import struct

ACTOR = struct.Struct("<QIIfff")
PLAYER_HEAD = struct.Struct("<QII")

# the hero's object (the player's layout; port/devtools/devtools.cpp and dev_state.cpp)
P_X, P_Z, P_LIFE, P_INVINCIBLE, P_SWING = 0x428, 0x430, 0x5B8, 0x54D, 0x590


def segments(d):
    """the drive's segments (none if it has no segments.jsonl)"""
    out = []
    try:
        with open(os.path.join(d, "segments.jsonl"), encoding="utf-8") as f:
            for line in f:
                s = json.loads(line)
                if s.get("t0") is not None and s.get("t1") is not None:
                    out.append(s)
    except OSError:
        pass
    return out


def segment(d, name):
    return next((s for s in segments(d) if s["name"] == name), None)


def frames(d):
    ts = []
    try:
        with open(os.path.join(d, "frames.log"), encoding="utf-8", errors="replace") as f:
            for line in f:
                if line.startswith("f "):
                    ts.append(int(line.split()[1]) / 1e6)
    except OSError:
        pass
    ts.sort()
    return ts


def frame_period(fr, t0, t1):
    """the median time between frames in [t0, t1] (None without frames)"""
    a, b = bisect.bisect_left(fr, t0), bisect.bisect_right(fr, t1)
    gaps = [y - x for x, y in zip(fr[a:b], fr[a + 1:b])]
    return statistics.median(gaps) if gaps else None


def frames_per_second(fr, t0, t1):
    return (bisect.bisect_right(fr, t1) - bisect.bisect_left(fr, t0)) / (t1 - t0) if t1 > t0 else 0.0


def marks(d):
    try:
        with open(os.path.join(d, "stderr.log"), encoding="utf-8", errors="replace") as f:
            return [float(m.group(1)) for m in re.finditer(r"\[mark\] \d+ at ([0-9.]+) s", f.read())]
    except OSError:
        return []


def actors(d):
    """address -> [(t, vtable, x, y, z)], in time order"""
    out = collections.defaultdict(list)
    with open(os.path.join(d, "actors.bin"), "rb") as f:
        data = f.read()
    for i in range(0, len(data) - ACTOR.size + 1, ACTOR.size):
        t, ea, vt, x, y, z = ACTOR.unpack_from(data, i)
        if vt & 0x80000000:   # DOTHEROES_DEV_ACTOR_BIRTHS's first-sight records: not a position
            continue
        out[ea].append((t / 1e9, vt, x, y, z))
    for rs in out.values():
        rs.sort()
    return out


def cleared(r):
    return r[2] == 0.0 and r[4] == 0.0


class Player:
    """the hero's object over time: t, x, z, life, invincible, swing (lists, in time order)"""

    def __init__(self, d):
        self.t, self.x, self.z, self.life, self.invincible, self.swing = [], [], [], [], [], []
        with open(os.path.join(d, "player.bin"), "rb") as f:
            while True:
                h = f.read(PLAYER_HEAD.size)
                if len(h) < PLAYER_HEAD.size:
                    break
                t, _ea, n = PLAYER_HEAD.unpack(h)
                b = f.read(n)
                if len(b) < n or n < P_SWING + 4:
                    break
                self.t.append(t / 1e9)
                self.x.append(struct.unpack_from(">f", b, P_X)[0])
                self.z.append(struct.unpack_from(">f", b, P_Z)[0])
                self.life.append(struct.unpack_from(">i", b, P_LIFE)[0])
                self.invincible.append(b[P_INVINCIBLE])
                self.swing.append(struct.unpack_from(">I", b, P_SWING)[0])

    def span(self, t0, t1):
        return bisect.bisect_left(self.t, t0), bisect.bisect_right(self.t, t1)

    def hits(self, t0, t1):
        """the indices at which the hero's life dropped in [t0, t1]"""
        a, b = self.span(t0, t1)
        return [j for j in range(max(a, 1), b) if self.life[j] < self.life[j - 1]]

    def invincibility(self, j):
        """after the hit at index j: how long the invincibility byte stays set (s), None if it never is"""
        k, start = j, None
        while k < len(self.t) and self.t[k] - self.t[j] < 6.0:
            if self.invincible[k] and start is None:
                start = k
            if start is not None and not self.invincible[k]:
                return self.t[k] - self.t[start]
            k += 1
        return None

    def knockback(self, j, window=0.8):
        """after the hit at index j: the hero's displacement over `window` s and the time he moved (s)"""
        x0, z0 = self.x[j - 1], self.z[j - 1]
        k1 = bisect.bisect_right(self.t, self.t[j] + window)
        moved = [k for k in range(j, k1) if (self.x[k], self.z[k]) != (self.x[k - 1], self.z[k - 1])]
        if not moved:
            return 0.0, 0.0
        last = moved[-1]
        return math.hypot(self.x[last] - x0, self.z[last] - z0), self.t[last] - self.t[j]

    def swing_states(self, t0, t1):
        """[(state, start, length)] of +0x590's values in [t0, t1]"""
        a, b = self.span(t0, t1)
        out = []
        for k in range(a + 1, b):
            if self.swing[k] != self.swing[k - 1]:
                out.append([self.swing[k], self.t[k], None])
        for cur, nxt in zip(out, out[1:]):
            cur[2] = nxt[1] - cur[1]
        return [tuple(s) for s in out if s[2] is not None]


def fields(d):
    """address -> [(t, first word)] for DOTHEROES_DEV_FIELD_LOG (one record a change)"""
    n = 1
    try:
        with open(os.path.join(d, "fields.txt"), encoding="utf-8") as f:
            n = max(1, len(re.findall(r"[0-9A-Fa-f]+", f.read().split(":")[-1])))
    except OSError:
        pass
    rec = struct.Struct("<QII" + "I" * n)
    out = collections.defaultdict(list)
    with open(os.path.join(d, "fields.bin"), "rb") as f:
        data = f.read()
    for i in range(0, len(data) - rec.size + 1, rec.size):
        t, ea, _vt, *w = rec.unpack_from(data, i)
        out[ea].append((t / 1e9, w[0]))
    return out


def falling_objects(act, t0, t1, step=(0.3, 0.5), gap=0.15):
    """objects falling a fixed step an update (the cloud-rider's thunderbolt): for each address, runs of records each
    no higher than the one before, under `gap` s apart, holding at least one drop within `step`, ended by the record
    that clears the object. Each: dict(t0 release, y0, y_last (its last height before clearing), drops (the
    per-record drops within `step`), intervals (the times between those records), fall (s, release to clearing))"""
    out = []
    lo, hi = step
    for rs in act.values():
        run = []
        for r in rs:
            if run and (r[0] - run[-1][0] >= gap or (not cleared(r) and r[3] > run[-1][3] + 0.01)):
                run = []
            if cleared(r):
                steps = [(a, b) for a, b in zip(run, run[1:]) if lo <= a[3] - b[3] <= hi]
                if len(run) >= 2 and steps and t0 <= run[0][0] <= t1:
                    out.append(dict(t0=run[0][0], y0=run[0][3], y_last=run[-1][3],
                                    drops=[a[3] - b[3] for a, b in steps], intervals=[b[0] - a[0] for a, b in steps],
                                    fall=r[0] - run[0][0]))
                run = []
            else:
                run.append(r)
    return out


def fast_movers(act, t0, t1, lo=15.0, hi=80.0, min_steps=3):
    """objects moving faster than `lo` u/s across the ground (the blue dragon's shot): runs of records under 60 ms
    apart; each: dict(t0, speed (u/s, ground), sink (u/s, down), life (s), travel (u))"""
    out = []
    for rs in act.values():
        run = []
        for p, q in list(zip(rs, rs[1:])) + [(None, None)]:
            ok = p is not None and t0 <= q[0] <= t1 and 0 < q[0] - p[0] < 0.06 and not cleared(p) and not cleared(q) \
                and lo < math.hypot(q[2] - p[2], q[4] - p[4]) / (q[0] - p[0]) < hi
            if ok:
                if not run:
                    run = [p]
                run.append(q)
                continue
            if len(run) >= min_steps:
                life = run[-1][0] - run[0][0]
                travel = sum(math.hypot(b[2] - a[2], b[4] - a[4]) for a, b in zip(run, run[1:]))
                out.append(dict(t0=run[0][0], speed=travel / life, sink=(run[0][3] - run[-1][3]) / life, life=life,
                                travel=travel))
            run = []
    return out


def median(xs, default=None):
    xs = [x for x in xs if x is not None]
    return statistics.median(xs) if xs else default
