#!/usr/bin/env python3
"""tests/fps_shots.py, fps_swing.py and fps_walk.py on made-up runs: what follows time passes at any rate, a change
of it fails; what follows frames (the thunderbolt's speed, the swing's length) is reported, not failed."""
import io
import json
import os
import shutil
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stdout

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fps_logs  # noqa: E402
import fps_shots  # noqa: E402
import fps_swing  # noqa: E402
import fps_walk  # noqa: E402

ACTOR = struct.Struct("<QIIfff")
SIZE = 0x600
ENEMY = 0x00FE4500


def ns(t):
    return int(round(t * 1e9))


class Run:
    """a run directory being made up: segments, frames, actors.bin, player.bin, fields.bin, marks"""

    def __init__(self, root, name, fps, switches=None):
        self.d = os.path.join(root, name)
        os.makedirs(self.d)
        self.fps, self.segs, self.actors, self.player, self.fields, self.marks = fps, [], [], [], [], []
        with open(os.path.join(self.d, "run.json"), "w") as f:
            json.dump({"switches": dict({"DOTHEROES_FPS": str(fps)}, **(switches or {}))}, f)

    def segment(self, name, t0, t1):
        self.segs.append({"name": name, "t0": t0, "t1": t1})

    def hero(self, t, x=0.0, z=0.0, life=10, invincible=0, swing=0):
        b = bytearray(SIZE)
        struct.pack_into(">f", b, fps_logs.P_X, x)
        struct.pack_into(">f", b, fps_logs.P_Z, z)
        struct.pack_into(">i", b, fps_logs.P_LIFE, life)
        b[fps_logs.P_INVINCIBLE] = invincible
        struct.pack_into(">I", b, fps_logs.P_SWING, swing)
        self.player.append((t, bytes(b)))

    def write(self, t_end):
        with open(os.path.join(self.d, "segments.jsonl"), "w") as f:
            f.write("".join(json.dumps(s) + "\n" for s in self.segs))
        with open(os.path.join(self.d, "frames.log"), "w") as f:
            n = int(t_end * self.fps)
            f.write("# test\n" + "".join(f"f {int(i / self.fps * 1e6)}\n" for i in range(n)))
        with open(os.path.join(self.d, "actors.bin"), "wb") as f:
            f.write(b"".join(ACTOR.pack(ns(t), ea, vt, x, y, z) for t, ea, vt, x, y, z in sorted(self.actors)))
        with open(os.path.join(self.d, "player.bin"), "wb") as f:
            for t, b in sorted(self.player):
                f.write(struct.pack("<QII", ns(t), 0x10000000, len(b)) + b)
        with open(os.path.join(self.d, "fields.txt"), "w") as f:
            f.write("FE4500:5B8\n")
        with open(os.path.join(self.d, "fields.bin"), "wb") as f:
            f.write(b"".join(struct.pack("<QIII", ns(t), ea, ENEMY, v) for t, ea, v in sorted(self.fields)))
        with open(os.path.join(self.d, "stderr.log"), "w") as f:
            f.write("".join(f"[mark] {i + 1} at {t:.3f} s (mark.trigger)\n" for i, t in enumerate(self.marks)))
        return self.d


def shots_run(root, fps, dragon_speed=25.0, invincible=2.0):
    """bolts falling 0.4 an update (frames of the rate) from 2.4 to the floor, dragon shots at `dragon_speed`, and hits
    on the hero with `invincible` s of invincibility and a 4-unit knockback"""
    r = Run(root, f"shots{fps}-{dragon_speed}-{invincible}", fps)
    dt = 1.0 / fps
    for name, a in (("shots-Jyugemu", 10.0), ("hits-Jyugemu", 50.0),
                    ("shots-BlueDragon", 90.0), ("hits-BlueDragon", 130.0)):
        r.segment(name, a, a + 30)
    for i in range(12):   # bolts, each at an address of its own, cleared at the floor
        t, y, ea = 11.0 + 2 * i, 2.4, 0x11000000 + 0x1000 * i
        while y > -0.3:
            r.actors.append((t, ea, ENEMY, 5.0, y, 5.0))
            y -= 0.4
            t += max(dt, 0.008)
        r.actors.append((t, ea, ENEMY, 0.0, 0.0, 0.0))
    for i in range(15):   # dragon shots
        t, x, y, ea = 91.0 + 1.5 * i, 0.0, 1.4, 0x12000000 + 0x1000 * i
        for _ in range(12):
            r.actors.append((t, ea, ENEMY, x, y, 0.0))
            x += dragon_speed * 0.008
            y -= 5.0 * 0.008
            t += 0.008
        r.actors.append((t, ea, ENEMY, 0.0, 0.0, 0.0))
    t, life, x, hits = 49.0, 10, 0.0, set(51.0 + 2.5 * i for i in range(8)) | set(131.0 + 2.5 * i for i in range(8))
    inv_until, kb_until = -1.0, -1.0
    while t < 165.0:
        if any(abs(t - h) < 0.002 for h in hits):
            life -= 1
            inv_until, kb_until = t + invincible, t + 0.11
        if t < kb_until:
            x += 4.0 / 0.11 * 0.004
        r.hero(t, x=x, life=life, invincible=1 if t < inv_until else 0)
        t = round(t + 0.004, 3)
    return r.write(170.0)


def swing_run(root, fps, extra_hit=False):
    """six groups of ten swings: state 1 one frame, 2 for 0.30 s (ending on the frame that reaches it), 3 for 0.10 s
    (ending on the frame after it, as the game's does: the second frame of the 0.40 s + two frames); an enemy hit once
    a swing (twice with `extra_hit`)"""
    r = Run(root, f"swing{fps}-{extra_hit}", fps)
    dt = 1.0 / fps

    def on_frame(t):   # the first frame at or after t
        return (int(t / dt - 1e-9) + 1) * dt

    def after_frame(t):   # the first frame after t
        return (int(t / dt + 1e-9) + 1) * dt
    states = []        # (t, state)
    t = 10.0
    for _g in range(6):
        r.marks.append(t - 0.5)
        for _ in range(10):
            s1 = on_frame(t)
            s2 = s1 + dt
            s3 = on_frame(s2 + 0.30)
            s0 = after_frame(s3 + 0.10)
            states += [(s1, 1), (s2, 2), (s3, 3), (s0, 0)]
            t = s0 + 0.2
        r.marks.append(t + 0.2)
        t += 1.0
    r.segment("hit-Zombie", t, t + 9.0)
    hp, ea = 1000, 0x13000000
    r.fields.append((t, ea, hp))
    for _ in range(12):
        s1 = on_frame(t)
        s2 = s1 + dt
        s3 = on_frame(s2 + 0.30)
        s0 = after_frame(s3 + 0.10)
        states += [(s1, 1), (s2, 2), (s3, 3), (s0, 0)]
        hp -= 16
        r.fields.append((s2 + 0.001, ea, hp))
        if extra_hit:
            hp -= 16
            r.fields.append((s2 + 0.1, ea, hp))
        t = s0 + 0.2
    end = t + 1.0
    k, cur, tt = 0, 0, 9.0
    while tt < end:
        while k < len(states) and states[k][0] <= tt:
            cur = states[k][1]
            k += 1
        r.hero(tt, swing=cur)
        tt = round(tt + 0.004, 3)
    return r.write(end)


def walk_run(root, fps, speed, carry=True):
    """eight 1 s walks at `speed`, a step a frame"""
    r = Run(root, f"walk{fps}-{speed}", fps, {} if carry else {"DOTHEROES_STEP_CARRY": "0"})
    dt, t, z = 1.0 / fps, 5.0, 0.0
    frames_t = [i * dt for i in range(int(60 * fps))]
    for w in range(8):
        start, sign = 5.0 + 3.0 * w, -1 if w % 2 == 0 else 1
        for ft in frames_t:
            if start <= ft < start + 1.0:
                z += sign * speed * dt
                r.hero(ft, z=z)
            elif start + 1.0 <= ft < start + 3.0 and int(ft * 250) % 2 == 0:
                r.hero(ft, z=z)
    return r.write(60.0)


class Timing(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.root, ignore_errors=True)

    def call(self, mod, dirs):
        out = io.StringIO()
        with redirect_stdout(out):
            sys.argv = [mod.__name__ + ".py"] + dirs
            rc = mod.main()
        return rc, out.getvalue()

    def test_shots_pass_at_two_rates(self):
        rc, text = self.call(fps_shots, [shots_run(self.root, 30), shots_run(self.root, 144)])
        self.assertEqual(rc, 0, text)
        self.assertIn("drop 0.400 an update", text)

    def test_shots_bolt_speed_follows_frames(self):
        a = fps_shots.measure(shots_run(self.root, 30))
        b = fps_shots.measure(shots_run(self.root, 60))
        self.assertAlmostEqual(a["bolt_speed"], 12.0, delta=0.5)
        self.assertAlmostEqual(b["bolt_speed"], 24.0, delta=1.0)

    def test_shots_fail_on_a_changed_dragon_shot(self):
        rc, text = self.call(fps_shots, [shots_run(self.root, 30), shots_run(self.root, 144, dragon_speed=30.0)])
        self.assertEqual(rc, 1)
        self.assertIn("the dragon shot's speed", text)

    def test_shots_fail_on_a_changed_invincibility(self):
        rc, text = self.call(fps_shots, [shots_run(self.root, 30), shots_run(self.root, 144, invincible=1.0)])
        self.assertEqual(rc, 1)
        self.assertIn("the invincibility after a hit", text)

    def test_swing_cycle_is_400_ms_and_two_frames(self):
        for fps in (30, 60, 120):
            r = fps_swing.measure(swing_run(self.root, fps))
            self.assertEqual(len(r["groups"]), 6)
            self.assertAlmostEqual(r["groups"][0]["cycle"], 0.40 + 2 / fps, delta=0.012)
        rc, text = self.call(fps_swing, [os.path.join(self.root, "swing30-False"), os.path.join(self.root, "swing120-False")])
        self.assertEqual(rc, 0, text)

    def test_swing_fails_on_two_hits_a_swing(self):
        rc, text = self.call(fps_swing, [swing_run(self.root, 30), swing_run(self.root, 60, extra_hit=True)])
        self.assertEqual(rc, 1)
        self.assertIn("2 hits in one swing", text)

    def test_walk(self):
        rc, text = self.call(fps_walk, [walk_run(self.root, 60, 9.0), walk_run(self.root, 30, 8.87, carry=False)])
        self.assertEqual(rc, 0, text)
        rc, text = self.call(fps_walk, [walk_run(self.root, 144, 8.7)])
        self.assertEqual(rc, 1)


if __name__ == "__main__":
    unittest.main()
