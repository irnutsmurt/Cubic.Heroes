# beta.7: gameplay timing above the game's 30 fps

The game was written for the PS3's locked 30 fps; the port runs it at 60 fps by default and at any rate up to the
display's (DOTHEROES_FPS). This record is beta.7's audit of what that changes in play, measured on US v1.00 and v1.01
at 30, 60, 120 and 144 fps, with frame times alternating between 30 and 144 fps every 6 s, and with a 250 ms frame
every ~2 s. Markers as in the earlier records: [M] measured, [C] checked in code.

**The rule** (decided for beta.7): faster gameplay at a higher frame rate is acceptable unless it breaks a mechanic
-- an action that cannot be done, an attack that cannot be avoided or that misses its collision, broken progression.
A difference from 30 fps is documented and tested; it is changed only when it breaks something (the ledge drop of
issue #15 did: it stopped an intended action). No global frame-time clamp, and the game is never run at 30 Hz as a
whole.

## 1. How the game keeps time [C, M]

- **One measured frame time a frame.** The main loop turns sys_time_get_system_time into a frame time in seconds
  and hands it to every object's update, unclamped: a long frame is one long step. On the PS3 the loop waits two
  vblanks a frame.
- **Most of the game follows time:**
  - the hero's and the enemies' movement;
  - physics (fixed 1/60 s substeps);
  - the scripts' timers and waits (seconds);
  - the hero's invincibility after a hit (2.0 s at every rate);
  - his knockback (~4 units in 100-120 ms);
  - the shots' flight.
- **What counts frames is a short list.** Each item is below with what it does above 30 fps and what the port does
  about it.

## 2. What differs above 30 fps, and what is done about it

| What | At 30 fps | Above 30 fps | Breaks a mechanic? | Port |
|---|---|---|---|---|
| The first temple's guardian (head, segments) | -- | 4-6x faster with no correction [M] | yes | 30 Hz gate (R8, NATIVE_R8.md 9.6) |
| The dark knight's body (temple 6, tower 6) | -- | fast moves x1.4-1.9, travel x1.5-1.8 [M] | yes | 30 Hz gate (B-012) |
| A ledge's drop (issue #15) | drops | the drop check never fires southward [M] | yes | the check sees the step at its 30 fps size |
| The hero's walk | 8.86-8.91 u/s (the step's 0.01 truncation) | 8.72 at 60 [M] | slower | step carry: 9.0 at every rate |
| The cloud-rider's thunderbolt | falls 12.7 u/s | 0.40 an update, so 24.6 at 60, 49 at 120 [M] | no (section 3) | none |
| The sword's swing | 466 ms, hit 65 ms in | 433 / 418 ms, hit 33 / 12 ms in at 60 / ~110 [M] | no (section 4) | none |
| A long frame inside a short push at a ledge | -- | the frame's whole time counts toward the drop [M] | no (as the PS3 in its own long frames) | none |

Measured to follow time at every rate, both programs [M]:
- the blue dragon's shot (25 u/s across, sinking 5 u/s);
- the enemies' speeds (41 types; their gaits are chosen by chance);
- the bosses' speeds and attack timing, apart from the gated ones;
- invincibility, knockback.

## 3. The thunderbolt

- **What it does:** its script lowers its position 0.4 an update until it meets the floor, a wall or the hero
  [C, M]. Above 30 fps it falls faster: release to floor 230 ms at 30, 115 at 60, ~57 at 120 [M].
- **Collision:** unchanged, since each update's step is the same 0.4. The floor clears it at the same depth at every
  rate, and it hits the hero at head height [M].
- **Avoidability:** a hero walking up and down at the castle front under two cloud-riders (20 runs of a scratch
  drive, not a committed check: the hits depend on where the cloud-riders fly, so one run says little) is hit by
  fewer of the bolts released within 2 units of him above 30 fps:
  - 50 % at 30;
  - 28 % at 60;
  - 9-17 % at 120-144.
  At 30 fps he has time to walk into a falling bolt [M].
- **Verdict:** no change.
- **A 30 Hz gate for its update was built and measured:** it restores the 30 fps fall exactly. It is not proposed,
  since nothing breaks.

**The blue dragon's shot** follows time: 25 u/s across the ground and sinking 5 u/s at every rate, on both programs,
with alternating and long frames [M]. It doesn't fall faster above 30 fps. Does it still reach the hero? A scratch
drive put two dragons 6 units from a vulnerable hero at the castle front. He stood 30 s, then walked up and down
15 s. Twice a program at each rate: 4 runs a rate [M].

| Rate | Standing: hits a run (30 s) | Walking: hits a minute |
|---|---|---|
| 30 | 2, 11, 11, 10 | 23 |
| 60 | 11, 11, 11, 11 | 25 |
| 120 cap (93-104 fps) | 11, 1, 11, 1 | 28 |
| 144 cap (88-101 fps) | 11, 11, 1, 10 | 24 |
| alternating | 11, 11, 11, 11 | 27 |

- **Ten or eleven hits in 30 s is the most there can be:** the hero is healed every 5 s and invincible 2 s after
  each hit.
- **The runs with one or two hits** came at 30 fps as well as above. In each, the nearer dragon stayed 6-7 units
  away for most of the time (where the dragons fly is chance).
- **Verdict:** the shot reaches its target at every rate. No change.

## 4. The sword

- **The states** (the hero's +0x590): the swing's first state lasts one frame; the swing (~0.30 s) and its
  recovery (~0.10 s) end on the first frame after their time; the hit lands on the swing's second frame. So a swing
  is about 0.40 s plus two frames [M].
- **What doesn't change:** the press's length, one hit a swing, and the damage, all the same at every rate [M].
- **Swings that don't run 1-2-3-0** [M], two kinds, at 30 fps as at 60-144, on both programs:
  - **Cut short by a block:** the black knight's shield ends the swing (state 2) after 10-140 ms and pushes the
    hero back about 4 units. This is the game's reaction.
  - **State 2 skipped (1 then 3):** every case follows a long frame (285-1468 ms) just before or during the press.
    The game steps by the measured frame time, so one long step uses up the swing's 0.30 s at once. The PS3 does
    the same in a long frame. These cases are:
    - 30 fps: one at the golem;
    - 60 fps: one at the castle front;
    - 144 fps: one at the golem and one at the castle front, the latter in the first v1.01 run.
    No character was within 4 units in the cases logged with the characters near the hero.
  - **The long frames themselves** (100 ms and more, 1-6 a 2.5-minute run, at every rate) were seen on this laptop
    while other programs used it. In these runs the shader builds account for frames of up to 90 ms. Their source is
    a performance question, not a timing one (section 7).
- **Verdict:** faster attacks at a higher frame rate are accepted.

## 5. The gates, reviewed one by one

- **The first guardian's gate:** needed (section 2).
- **The dark knight's gate:** its hook is on an update (func_002C8300) that nine classes share. With the gates off
  at 144 fps:
  - only the knight's body moves more per frame than per second;
  - the second temple's guardian, the priest, and the last enemy's body and its falling pieces keep their speeds;
  - gated, those four are drawn in 30 Hz steps [M]. (An earlier "about four times the original's count of one
    effect object" for the gated last enemy was a logging artifact, corrected in section 9: gated, the last enemy
    attacks as often as the original.)
  - **Beta.6's gating stays until a removal is shown safe.** Sampled speeds don't decide it: for the second
    temple's bees, two ways of measuring the same runs disagreed (a window's speed x1.18 at 144 without the gate,
    each record's speed 10.0 against 12.0 u/s). The decision rests on combat outcomes instead (section 7).
  - **The change for beta.7:** two classes run every frame, the last enemy's body (0x00FE5AE0) and its falling
    pieces (0x00FE5940). The knight's gate keeps the other seven:
    - the knight;
    - the second temple's guardian (its bees: they zigzag when updated every frame, section 8);
    - the priest;
    - the four classes no fight measured (0x00FE4F80, 0x00FE45C0, 0x00FE5600, 0x00FE5C80).
    DOTHEROES_TICK30_SHARED=1 gates all nine, as beta.6 does.
  - **The priest stays gated.** The boss suite's fight with him failed once at 144 when he was ungated (4 enemies
    left after 2700 s). But that fight never casts the Point Light, and he can only be hurt under it (M11_PLAN.md
    section 30). So that failure says nothing either way, and his fight isn't in the comparison.
- **The ledge check:** needed (issue #15); under long frames the intended drop still happens [M].

## 6. The checks

Run with tests/boot_smoke.py at the rates to compare, the first run the reference:
- **tests/fps_shots.py (tests/scripts/fps_shots.drive):**
  - the thunderbolt's drop an update and its floor;
  - the dragon shot;
  - invincibility and knockback.
- **tests/fps_swing.py (tests/scripts/fps_swing.drive):**
  - the sword's states for six kinds of press;
  - its hits on three enemies.
- **tests/fps_walk.py (tests/scripts/fps_walk.drive):** 9.0 u/s +-1 % with the step carry.
- **tests/fps_actors.py (tests/scripts/fps_actors.drive, fps_bosses.drive):** every enemy type and boss.
- tests/test_fps_timing.py and tests/test_fps_actors.py check the checks on made-up runs.

## 7. The gates' combat outcomes [M]

**What was run:** the three fights the candidate changes, fought to their defeat with the hero vulnerable:
- the second temple and the second tower (the bees), and the last enemy;
- the developer tools' fight (devfight), the hero armed as the story arms him; no death (a lethal hit leaves one
  unit);
- each on the candidate build, with beta.6's gating (DOTHEROES_TICK30_SHARED=1) and with the candidate's.

**Schedule:**
- v1.00: 30 fps, and 60 / 120 / 144 / alternating (30 and 144 fps every 6 s) in both modes; three rounds;
- v1.01: 30 fps, and 144 / alternating in both modes; two rounds.
- In all, 111 fights.

**What was logged:**
- the hero every 4 ms (life, invincibility);
- the characters near him every 8 ms (what is made, and how often);
- the bees' words.

| Fight | Mode | Fights | Won | Length, s (mean / median) | Swings (mean) | Hero's hits a minute | Bee shots a minute |
|---|---|---|---|---|---|---|---|
| Second temple | 30 fps | 5 | 5 | 51 / 45 | 28 | 6.7 | 51 |
| | beta.6 gating | 16 | 16 | 46 / 46 | 27 | 8.2 | 58 |
| | candidate | 16 | 16 | 44 / 45 | 29 | 8.1 | 61 |
| Second tower | 30 fps | 5 | 5 | 220 / 223 | 137 | 1.8 | 26 |
| | beta.6 gating | 16 | 16 | 198 / 197 | 114 | 2.0 | 25 |
| | candidate | 16 | 16 | 216 / 204 | 127 | 2.0 | 26 |
| Last enemy | 30 fps | 5 | 5 | 74 / 66 | 52 | 2.1 | - |
| | beta.6 gating | 16 | 16 | 70 / 66 | 52 | 1.9 | - |
| | candidate | 16 | 16 | 71 / 69 | 52 | 1.8 | - |

("Bee shots" is the count of the generic enemy objects made a minute, 0x00FE4500, mostly the bees' shots.)

- **Every fight was won, in both modes, at every rate.** The invincibility after a hit was 1.97-2.01 s in every
  fight.
- **The same within the fights' own spread:** fight length, swings, hits on the hero, and what the bosses make a
  minute.
  - A fight's length depends on when the bot meets the bosses' parts: its standard deviation is 15-70 s for the
    second tower.
  - The candidate's second-tower fights averaged 18 s longer (13 more swings). That is about 1.3 standard errors
    over 16 fights against 16: not a measured difference.
- **The second tower, rate by rate** (fight length in s, mean +- standard deviation; beta.6's gating / every frame):

  | Program | 30 | 60 | 120 | 144 | alternating |
  |---|---|---|---|---|---|
  | v1.00 (3 a cell) | 234 +-38 | 195 +-20 / 238 +-67 | 225 +-42 / 203 +-40 | 207 +-34 / 229 +-72 | 164 +-28 / 200 +-40 |
  | v1.01 (2 a cell) | 200 +-32 | - | - | 189 +-46 / 199 +-48 | 213 +-21 / 221 +-34 |

  Every frame was slower in five of the six pairs and faster in one (120), each time within the cells' spread. In
  this fight the bees respawn in waves of eight, and its length depends on when the bot's swings land.
  The bees stay gated (section 8), so this fight is unchanged in beta.7.
- **The hero is hit more often above 30 fps in the second temple** (6.7 a minute at 30, 8 above). It is the same
  with beta.6's gating and with the candidate, so it doesn't come from the gate change.
- **Not measured:** the last enemy's own life (its word isn't at +0x5B8/+0x5BC). Its damage opportunities are
  judged by the fight's length and swings.
- **Not run:** 120 fps on v1.01 (v1.00 covers it).

**What the fights show** (see also section 9, which these measures didn't cover): in 111 fights, running the bees' and the last enemy's classes every frame changed no
combat outcome measured. Only the last enemy's classes run every frame in beta.7 (section 8).

## 8. The visual check [M]

The bees (the second temple) and the last enemy, watched 20 s with the hero standing invulnerable. 60 / 120 / 144
fps, beta.6's gating against every frame, both programs.

- **The stills** (every 2 s, full size) show no visual regression: the bosses, their parts, attacks, shadows and
  the HUD are drawn as with beta.6's gating.
- **The motion, by the game's own positions:** a temporary development trace recorded each object's position right
  after its update, every game frame. It was used for this check and removed, not committed.
  - "Moves": the share of frames that move the object.
  - "Evenness": the median over 0.1 s of the largest step over the mean step (1 is perfectly even).
  - "Reversals": the share of consecutive moves that turn back by more than 120 degrees.

| Class | Rate | Gating | Moves | Evenness | Reversals | Turn between moves, 90th percentile |
|---|---|---|---|---|---|---|
| Last enemy's body | 60 | beta.6 | 50 % | 2.00 | 0 % | 3 deg |
| | 60 | every frame | 100 % | 1.00 | 0 % | 1.5 deg |
| | 144 | beta.6 | 28-32 % | 3.3-3.5 | 0 % | 3 deg |
| | 144 | every frame | 100 % | 2.1-2.3 | 0 % | 1 deg |
| Falling pieces | 60 | beta.6 | 47 % | 2.09 | 1.1-1.2 % | 0 deg |
| | 60 | every frame | 96-97 % | 1.06 | 0 % | 0 deg |
| | 144 | every frame | 98 % | 2.0-2.3 | 0-0.1 % | 0 deg |
| Bees | 60 | beta.6 | 50 % | 2.04 | 0.2 % | 7 deg |
| | 60 | every frame | 100 % | 1.14 | 6.8-6.9 % | 102-103 deg |
| | 144 | beta.6 | 23 % | 4.68 | 0.2-0.3 % | 7 deg |
| | 144 | every frame | 100 % | 2.6 | 5.0 % | 77-79 deg |

(Both programs measured alike. The 144 fps runs reached 92-144 fps on the shared laptop, so their evenness includes
the frames' own variation.)

- **The last enemy runs smoothly every frame:** a step each frame, evenly, without a turn.
- **The bees zigzag every frame:** updated every frame they turn back in 5-7 % of their moves. At 30 Hz (beta.6's
  gating, the game's own 30 fps updates) they turn back in 0.2 %. That is the jitter the check was for, so the bees
  stay gated.

**The change kept** (beta7-timing): the knight's gate frees only the last enemy's body and falling pieces. Its
effect on the last enemy's attacks is in section 9.

**Checked in the change's build** (v1.00 and v1.01 at 144, both drives, the 8 ms log):
- the bees move on 11-13 % of frames (30 Hz steps, as with beta.6's gating);
- the last enemy's body moves on 47-48 %, as when it ran every frame above. The log can't resolve frames shorter
  than its 8 ms.

## 9. The last enemy's falling pieces: how often it attacks [M]

**The measurement:** the last enemy alone, fought 91 s with the hero invulnerable, v1.00, on a development build of
beta7-timing (the candidate's gate). A temporary change to the actor log, not committed, wrote a record whenever an
object first entered the list of characters near the hero (rescanned every 8 ms). Every object created was counted
this way.

**Why the earlier counts were wrong:** the actor log writes a record only when a position changes, and the list stores
each object's position when it finds it. The falling pieces' companions (0x00FE5A10) sit at the world's origin and
never move, so the log almost never recorded them: one record in a whole 90 s fight. Section 5's earlier "about four
times the original's count" and fps_actors' rates for that class counted chance sightings, which follow frame timing.
They did not count objects.

**What the counts show:**
- **The companions:** one per falling piece (0x00FE5940) in every mode; 1.00-1.01 a piece.
- **A wave:** always 28-30 pieces.
- **The modes:**

  | 91 s fights | Fights | Pieces a minute (mean / median) | Waves a fight | Longest stretch without a wave (median / max) |
  |---|---|---|---|---|
  | 30 fps (the original's pace) | 10 | 103.2 / 106.0 | 5.4 (4-6) | 26 s / 34 s |
  | 144 fps, beta.6's gating (DOTHEROES_TICK30_SHARED=1) | 8 | 94.8 / 99.8 | 5.0 (3-7) | 23 s / 36 s |
  | 144 fps, the last enemy every frame (beta.7's candidate) | 10 | 65.9 / 76.1 | 3.5 (1-5) | 35 s / 71 s |

- **Gated** (beta.6), the last enemy drops its pieces as often as the original.
- **Every frame**, it drops them about a third less often. In 2 of 10 fights there was only one wave, after 51 s and
  71 s without one.
- **The 111 fights of section 7 measured hits on the hero and the fight's length, not this:** the hits on the hero
  were the same (1.9 and 1.8 a minute).
- **The decision is the owner's:** whether the last enemy's body and falling pieces go back under the gate for
  beta.7.

