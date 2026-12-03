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

**The bosses' rule** (decided during the audit): the bosses keep the original's 30 Hz gameplay updates. The gates of
beta.6 stay, and a boss class whose gameplay follows the frame rate is gated. Ordinary enemies and effects are not
gated unless they break a mechanic. The audit of every boss is in section 10.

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
| B-012's eight other classes (the bees, the priest, the last enemy's body and falling pieces, four more) | -- | the last enemy drops its pieces a third less often; the bees zigzag [M] (sections 8-9) | yes (the last enemy's attacks) | B-012's gate, as in beta.6 |
| The third temple's guardian (four classes) | -- | no difference measured, gated or not, once the test's own presses are taken out (section 10) | no | 30 Hz gate (the bosses' rule) |
| The last enemy's three other classes | -- | 0x00FE56D0 sometimes 3.4-7.0 u/s at 144 against 1.5-2.7 at 30 [M] (section 10) | the boss's behaviour | 30 Hz gate (the bosses' rule) |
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
  - **All nine stay gated in beta.7, as in beta.6.** The audit's candidate ran two of them every frame, the last
    enemy's body (0x00FE5AE0) and its falling pieces (0x00FE5940). It drew them smoothly (section 8), but the last
    enemy then dropped its falling pieces about a third less often than the original, and in 2 fights of 10 only
    once in a whole fight (section 9). That changes how the fight plays, so the candidate was withdrawn. Gated again,
    the last enemy attacks as often as the original at every rate (section 9).
  - **Why the speeds didn't show it:** the last enemy and its pieces move at the same speed gated or not. What the
    gate keeps is how often its attack logic runs, and the attacks follow it. Speeds sampled per object can't see
    that (section 9).
  - The bees stay gated as well: updated every frame they zigzag (section 8).
  - **The priest stays gated.** The boss suite's fight with him failed once at 144 when he was ungated (4 enemies
    left after 2700 s). But that fight never casts the Point Light, and he can only be hurt under it (M11_PLAN.md
    section 30). So that failure says nothing either way, and his fight isn't in the comparison.
- **The third temple's guardian:** gated in beta.7 by the bosses' rule. Its four classes' updates (0x00216404,
  0x0021BA04, 0x0020A5E8, 0x002D7594; v1.01 +8) go through the same 30 Hz gate. No collision handling is changed
  (section 10).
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
- each on the candidate build, with beta.6's gating (a switch of the candidate build, since removed) and with the
  candidate's.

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
combat outcome measured. These measures didn't count the last enemy's attacks; section 9 did, and the candidate was
withdrawn: in beta.7 every class stays gated.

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

**Not kept:** freeing the last enemy's body and falling pieces drew them smoothly but changed how often it attacks
(section 9). Beta.7 keeps them gated, so they are drawn in 30 Hz steps as in beta.6.

**Checked in the candidate's build** (v1.00 and v1.01 at 144, both drives, the 8 ms log):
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
  | 144 fps, beta.6's gating | 8 | 94.8 / 99.8 | 5.0 (3-7) | 23 s / 36 s |
  | 144 fps, the last enemy every frame (beta.7's candidate) | 10 | 65.9 / 76.1 | 3.5 (1-5) | 35 s / 71 s |

- **Gated** (beta.6), the last enemy drops its pieces as often as the original.
- **Every frame**, it drops them about a third less often. In 2 of 10 fights there was only one wave, after 51 s and
  71 s without one.
- **The 111 fights of section 7 measured hits on the hero and the fight's length, not this:** the hits on the hero
  were the same (1.9 and 1.8 a minute).
- **Decided: gated again**, as in beta.6. All bosses keep the original's 30 Hz gameplay updates.
- **Checked after the re-gate:** development builds of beta7-timing, the last enemy's 91 s fight, four fights a rate.

  | Program | 30 fps | 60 fps | 120 fps | 144 fps |
  |---|---|---|---|---|
  | v1.00, waves a fight | 4.0 | 6.8 | 4.5 | 5.5 |
  | v1.01, waves a fight | 4.0 | 4.8 | 5.0 | 5.5 |

  - A wave is always 28-30 pieces, each with one companion (0x00FE5A10).
  - The fights a cell (v1.00 / v1.01): 30 fps 5, 3, 3, 5 / 3, 4, 4, 5; 60 fps 8, 10, 6, 3 / 4, 5, 4, 6; 120 fps 5, 6,
    4, 3 / 7, 4, 5, 4; 144 fps 4, 7, 5, 6 / 6, 5, 5, 6.
  - Against the original's 5.4 a fight (4-6, ten fights), every cell's mean is 4.0-6.8. None shows the freed
    candidate's shortfall (3.5, with fights of 1 and 2 waves).
  - The spread is the boss's own: it chooses its attacks at random. v1.00 at 60 fps had the widest, 3-10 waves, and
    the longest stretch without one, 61 s, in its 3-wave fight.

## 10. The bosses, audited one by one [M, C]

**What was run:** every boss encounter the developer tools list (15), on development builds of beta7-timing with
every gate in place, v1.00 and v1.01:
- the six temples' guardians and the last enemy (tests/scripts/fps_bosses.drive): 30 and 144 fps three times a
  version, 60 and 120 once;
- the priest (the tower's seventh) and the battle at the castle, and the tower's six rematches: 30 and 144 fps twice
  a version;
- 40 s a fight, the hero invulnerable; the characters near him logged every 8 ms.

**What was counted:**
- **Creations:** with DOTHEROES_DEV_ACTOR_BIRTHS=1 the actor log also writes a record when an object first enters the
  list of characters near the hero. tests/fps_boss_attacks.py counts them a minute, per boss and class, two ways:
  - entries;
  - distinct objects.
  An object that leaves the list and comes back counts again as an entry, more often at a high frame rate, though no
  object more exists (the castle's single 0x00FE4070: 2-5 entries at 30 fps, 9-10 at 144). So a class is flagged
  only when both measures leave the 30 fps runs' range.
- **Movement:** tests/fps_actors.py's speed while moving, per class.
  - Its "travel" (the path a second) grows at 144 fps for every class: x2.1 for the ordinary enemies' 0x00FE4500 at
    the same speed, 4.99 against 5.04 u/s.
  - That is the 8 ms log against 6.9 ms frames, not movement. The speeds decide.

**Creations:** 48 boss-and-class rows, one flag. v1.01's last enemy, 0x00FE5A10 at 120 fps, came from a single 40 s
segment. The last enemy's 91 s fights contradict it (section 9).

**Movement:**
- Every boss class moves at its 30 fps speed at 60, 120 and 144, within the runs' spread. Tower 4's and tower 6's
  single flags lie within their 30 fps runs' own spread.
- The one exception was the third temple's guardian, below.

**The gates in beta.7:**

| Encounter | Gated classes (their update) | Not gated, measured time-correct |
|---|---|---|
| Temple 1, tower 1 | the head 0x00FE4690 (func_001E47C4), the segments 0x00FE4760 (func_001F2DC0) | -- |
| Temple 2, tower 2 | the bees 0x00FE4830 (B-012) | 0x00FE4900, 0x00FE49D0 |
| Temple 3, tower 3 | 0x00FE4AA0, 0x00FE4B70, 0x00FE4C40, 0x00FE5DA8 (their own four, below) | -- |
| Temple 4, tower 4 | 0x00FE4F80 (B-012) | 0x00FE5E00 |
| Temple 5, tower 5 | -- | the guardian 0x00FE5120 (x0.91-0.95 its 30 fps speed), 0x00FE5E00 (x1.07-1.09) |
| Temple 6, tower 6 | the dark knight 0x00FE52C0 (B-012) | its parts 0x00FE5390, 0x00FE5460 (they follow its body) |
| The priest (tower 7) | 0x00FE5530 (B-012) | -- |
| The castle | -- | -- (its fight's objects are ordinary enemies) |
| The last enemy | its body 0x00FE5AE0, its falling pieces 0x00FE5940 (B-012); 0x00FE56D0, 0x00FE5BB0 and the pieces' companions 0x00FE5A10 (their own three, below) | -- |

B-012 (func_002C8300) is also the update of 0x00FE45C0, 0x00FE5600 and 0x00FE5C80, gated with it; no fight showed
them.

**The third temple's guardian:**
- **The first lead:** its part 0x00FE4AA0 moved at 1.6 u/s at 30 and 60 fps and at 3.2 in most runs at 120 and 144,
  gated or not.
- **Its two phases** (the part's fields, read in the game: life +0x5BC, a float mode +0x5C4 and speed +0x5C8):
  - phase 1: life 300, mode 1.0, 1.6 u/s;
  - **phase 2**, the guardian's own reaction to a hit: its damage handler (func_00215020) takes 16 life and sets
    mode 2.0 and speed 3.2.
  Gated, each phase keeps its speed at every rate: 0.053 and 0.107 units a 30 Hz step.
- **The hit in the test came from the test.** The fight opens with a cutscene that has nothing to page (a SKIP
  prompt), but the drive's `devpage` went on pressing CROSS, the sword button, every 1.2 s until the tools' event
  state cleared. That happened after the fight had begun.
  - A press then swung the full-life sword, and its beam hit the guardian. The hit arrives through the guardian's
    collision callback (func_0021BFC4) in the frame after the guardian's first update.
  - The frames show the beam, and the hero is knocked back to the door (z about -24).
  - How often a press landed there depended on the frame rate. With presses at a fixed pace, the same happened at
    30 fps in every run.
- **Entered with no press:** the cutscene left to play, 20 s standing, then aimed swings (the drive's `devfight`),
  v1.00, two runs a rate.

  | Rate | Phase 1 while standing | Phase 2 after the aimed swings |
  |---|---|---|
  | 30 | 2 of 2 | 2 of 2 |
  | 60 | 2 of 2 | 2 of 2 |
  | 120 | 2 of 2 | 2 of 2 |
  | 144 | 2 of 2 | 2 of 2 |

  Standing 45 s with no press: phase 1 in 8 runs of 8 (30, 60, 120 and 144, twice each).
- **The original, in RPCS3** (v1.00 at 30 fps; the same save; the guardian's fields read from RPCS3's memory):
  - standing after the cutscene: phase 1 for the whole 77 s, two runs;
  - an aimed swing: phase 2 at once (life 300 -> 284, mode 2.0, speed 3.2), two runs;
  - the drive's pattern, CROSS every 1.2 s from the door: phase 2 0.7 s after the guardian appears, as in the port.

  The port and the original behave alike: the early phase 2 was the test's presses.
- **What beta.7 does:** the guardian's four classes, each with an update of its own (slot 8), are gated by the
  bosses' rule: func_00216404, func_0021BA04, func_0020A5E8, func_002D7594 (v1.01: +8). No collision handling is
  changed.
- **The save that reaches its door:**
  - the boss door opens on event flag 227, which the boss key's chest sets (the first temple's: 225);
  - CONTINUE in a temple returns to that floor's entrance, wherever the save was made.

**The last enemy's three other classes:**
- **The finding:** they were ungated through beta.6, and each has an update of its own (slot 8): 0x00FE56D0
  (func_0027CB90, fifteen objects), 0x00FE5BB0 (func_0029E738) and the falling pieces' companions 0x00FE5A10
  (func_002938E0).
  - 0x00FE56D0 moves at a few speeds (about 1.2, 1.5, 1.8, 2.3 u/s), and the mix varies from fight to fight.
  - Above 30 fps its median a fight sometimes left the 30 fps range: 3.43 and 3.44 u/s in 2 of 6 v1.00 fights at 144
    on Linux, 5.36 and 6.96 in 2 of 6 runs at 144 on Windows, against 1.5-2.7 at 30.
- **Gated** (91 s fights, 3 a rate a version), 0x00FE56D0's median a fight:

  | Program | 60 fps | 120 fps | 144 fps |
  |---|---|---|---|
  | v1.00 | 1.82-2.27 | 1.83-2.29 | 1.83-2.20 |
  | v1.01 | 1.82-2.28 | 1.53-2.29 | 2.28-2.29 |

  None above 2.29 at any rate.
- **The waves, gated:** 6.3 and 6.0 a fight at 120 (v1.00, v1.01) and 5.7 and 4.3 at 144, the longest stretch without
  one 24-44 s.
- **Long stretches at 30:** at 30 fps (ungated: the gate is off at the original pacing) the same drive also had
  stretches of 46 and 52 s, so long stretches happen at the original's own rate.
- **What beta.7 does:** the three are gated with the body and falling pieces, by the bosses' rule (v1.01: +8).

