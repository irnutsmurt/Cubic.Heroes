# beta.7 graphics: the integration review of beta7-graphics

The owner's review of the branch before any integration (2026-12-01). Every stage's detail, method and figures are in
docs/BETA7_GRAPHICS_PLAN.md (sections 13-24); this is the summary the owner asked for. [M] measured, on this project's
Windows PC (RTX 3070) unless said, and on the Linux laptop (Vega 8, the Steam Deck class's stand-in) by the Linux
instance. Nothing is merged or published.

**The branch:** beta7-graphics at 84efd60 (the code reviewed; this document is added on top), on main 9583c13 (beta.6 + docs). It combines without conflict with the
newer main (19d116c, a README edit) and with beta7-timing (aec7c68): no file in common (a `git merge-tree` dry run;
nothing merged). beta.6 is untouched.

## 1. The enhancements and their defaults

| Stage | What it is | Where | Default | The original look |
|---|---|---|---|---|
| G1 (#19) | The depth of field above 720p: its reduced copies read an area-filtered copy of the frame -- no wide stripes in the blur at 1080p-4K | always (a correctness fix) | on | unchanged at 720p (no copy made); above it, the blur as the game draws it at 720p |
| G2 (#18) | Depth of field strength, 0-100% | Settings > Graphics and the in-game menu, live | 100% | 100% is the original (bit-identical) |
| G3 | The present stage: the frame scaled to the window by our own pass -- an area filter when the rendering resolution is above the window (real supersampling), Smooth (bilinear, as before) or Sharp (whole pixels) below it; the same size copied 1:1 | Scaling in Settings > Graphics and the in-game menu, live | Smooth | at the window's own size a 1:1 copy, as before; Smooth below it as before |
| G4 | SMAA and CMAA2 compared | -- | **not kept** (the owner's decision: too little visible gain; supersampling is the image-quality path) | -- |
| G5 | Texture filtering: anisotropic 2x-16x for the 3D scene's mipmapped textures | Settings > Graphics and the in-game menu, live | Game default | the game's own filtering |
| G6a | Shadow detail: the shadow maps at twice the game's size | Settings > Graphics and the in-game menu, live | Standard | Standard is the original |
| G6b | Ambient occlusion: soft contact shading where surfaces meet (half resolution, 100%) | Settings > Graphics and the in-game menu, live | Off | Off is the original |
| HDR prep | The display's HDR capability reported in the game's log (beta.8 adds HDR output) | a log line, with a window | -- | nothing presented changes |

Every setting is saved in the installation's settings, reachable by controller in the launcher and the in-game menu,
and applied live (no restart). The rendering resolution (M11.2f, unchanged here) with G3's area filter is how
supersampling is reached.

## 2. Performance

**RTX 3070** [M] (gameplay at the castle front, uncapped, held placement; the frame's GPU time):

| | 720p | 1080p | 1440p | 4K |
|---|---|---|---|---|
| defaults | 1.15 ms | 1.22 ms | 1.40 ms | 2.49 ms |
| G1's copy (included in the defaults above 720p) | none | +0.10 | +0.13 | +0.40 |
| G2 at 50% / 0% | +0.02 / 0 | -- | -- | +0.40 / -0.43 |
| G5 at 16x | +0.02 | +0.04 | +0.11 | +0.19 |
| G6a High | +0 | +0 | +0 (2048 already) | none (3072 already: the same image) |
| G6b On (its own time) | 0.15 | 0.22 | 0.35 | 0.80 |
| **all three on (16x, High, On)** | **1.23 (+0.07)** | **1.35 (+0.13)** | **1.87 (+0.47)** | **3.53 (+1.04)** |

- The defaults and "all three on" rows are one batch (the review's, 84efd60, v1.01, ~7,000 frames each); the stages'
  own rows are from their sections in the plan (the same method, earlier commits).
- **G3** (the present stage): the area filter, 4K into a 1080p window, +0.05 ms over the old bilinear blit; Sharp,
  720p up to 1440p, +0.02 ms over Smooth. The 1:1 copy at the window's own size costs what the old blit did.
- **Combined:** at 1440p and 4K the rise with all three on is the parts' sum (+0.47 against 0.46 ms, +1.04 against
  0.99); at 720p and 1080p it is less than the sum (+0.07 against 0.17, +0.13 against 0.26), as the RTX 3070 is mostly
  waiting at those sizes and the new passes partly fill the gaps. Combining them costs nothing extra.

**Vega 8** [M] (the Linux instance; RADV; 720p / 1080p / 1440p; the 60 fps budget is 16.7 ms):

| | 720p | 1080p | 1440p |
|---|---|---|---|
| defaults (8dfd564, v1.00) | 8.82 ms | 12.88 ms | 18.19 ms (over the budget whatever the settings) |
| G1's copy | none | +0.96 | +1.17 |
| G5 at 4x / 16x | within variation | +0.27 / +0.58 | +0.72 / +1.08 |
| G6a High | +0.36 | +0.50 | -0.06 (2048 already) |
| G6b On (its own time) | 1.54 | 2.88 | 5.06 |

- With G6a and G6b together (sum of the parts above): 720p about 10.7 ms; 1080p about 16.3 ms, at the edge of the
  budget; 1440p over it.
- **Pending from the Linux instance** (requested 2026-12-01 10:06Z, W-REQ-46): the Vega 8 run of all three on together
  on 84efd60 (the measured cumulative cost), G2 at 50% and 0%, G3 (the area filter and Sharp/Smooth), and the
  graphics tests on a Linux package of both versions.

## 3. Visual comparisons and regression tests, v1.00 and v1.01

**Visual comparisons** (game-derived pictures, sent to the owner privately; never in the repository): the castle front
with each enhancement (texture filtering, shadow detail, ambient occlusion, all three, the depth of field at 50% and
0%, Sharp and Smooth at 2x, 1440p into 720p, 4K with G1's fix on and off), eight indoor and outdoor scenes with all
three on against the defaults, and 2x crops -- on both versions.

**v1.00 against v1.01** [M] (the same drives; mean difference in levels of 255; the reference is the variation between
two frames of one run a second apart, since the game animates its water, foam and characters):
- the castle front, 11 of the 12 variants: 2.8-3.5 levels against 3.0-3.5 within one run; the twelfth, the depth of
  field at 0% (nothing blurred, so the water's motion shows more): 4.6 against 4.5-4.8 within one run;
- all three on, indoors (the temple, the house, the pillared hall, the castle hall): 0.00-0.09 levels;
- all three on, outdoors (Field_1, Field_5, Field_2): 0.45-2.4 levels, within the same scenes' variation.
The enhancements render alike on both versions.

**Regression tests** [M] (the test installation built from 84efd60, 2026-12-01; offscreen):

| Test | v1.01 | v1.00 |
|---|---|---|
| shadow_ao_check: Shadow detail and Ambient occlusion switched live, Vulkan resources made and released, the validation layer | 16/16 PASS | 16/16 PASS |
| texture_filtering_check (G5) | 7/7 PASS | 7/7 PASS |
| dof_strength_check (G2) | 5/5 PASS | 5/5 PASS |
| dof_highres_check (G1 at 1080p, 1440p and 4K, the reworked check with its self-check) | 43/43 PASS | 43/43 PASS |

- The launcher by controller, the five Graphics rows (choices shown and saved): 41/41 PASS; the settings tabs: PASS.
- The settings unit tests: PASS (1 skipped, as before).
- **The map sweep** (v1.00, the test installation's build of 84efd60, the defaults): 166 of 166 maps arrived; no
  pipeline met unprepared; no translation compiled in play; music on every map; B-007's known draw only -- as at
  9facbfd and 6c5e003.
- **The five RPCS3 reference scenes** (a development build of 84efd60 with the branch's runtime, over the v1.00 lift,
  the defaults): the dungeon door, the entry hall, the corridor, the king and the editor all within the accepted
  figures; each on its reference's camera exactly (the entry hall at 14.40, -47.20); 0 Vulkan validation errors.

## 4. The original graphics with the enhancements off

- **Against the released beta.6** [M] (the released package installed beside the branch's, both versions, the same
  drives at 720p; presented frames):
  - the temple, the house, the pillared hall, the castle hall and Field_1: identical or within 0.06 levels;
  - the castle front, Field_5 and Field_2 (animated water and foam): the same difference as two frames of one run a
    second apart (2.5-3.0 against 2.4-3.1 levels); on the pixels still in both runs, 0.01-0.11 levels, the few
    pixels over 2 levels on the water and foam;
  - on v1.00 and v1.01 alike.
- **The RPCS3 reference scenes and the map sweep at the defaults** (section 3): the five scenes within the accepted
  figures against RPCS3's own frames, and every map arriving with nothing new found.
- **No cost:** with every option off the GPU totals are the baseline, no ao section, the shadow maps at their sizes.
- By design, two changes stay above 720p: G1's fix (the depth of field's blur as at 720p, without stripes) and G3's
  area filter when the rendering resolution is above the window (instead of the old bilinear blit).

## 5. Limitations and known issues

- **Ambient occlusion:**
  - its field of view (30 degrees) was measured indoors; outdoors it is an approximation (the fields may use another
    camera);
  - as reviewed, at 100% it also darkened flat ground slightly (about 0.5-1 level of 255) -- corrected in the
    integration: that was a defect on NVIDIA (the half-resolution occlusion read the depth exactly on texel boundaries, and the GPU's
    rounding there flipped across the image, rebuilding flat ground with steps); its reads are now a quarter texel in,
    and shadow_ao_check checks the open ground (at most 0.2 levels) and the trees' contact shadows (at least 1.0);
  - its passes are compiled the first time it is turned on (a one-off pause possible then);
  - on the Vega 8 it costs 1.5 ms at 720p and 2.9 ms at 1080p: at 1080p with it the frame is 15.6 ms, close to the
    60 fps budget; a desktop option in practice.
- **Shadow detail High** does nothing at a rendering resolution of 1440p and above (the maps are already 2048 or more).
- **G1** halves the stripes at 1440p and 4K but does not remove them all (the foreground's difference from 720p 1.61
  against 2.01 at 4K; 0.49 against 1.06 at 1080p).
- **The HDR report:** Vulkan lists the HDR colour spaces while Windows' own HDR is off (seen on this PC: both displays
  HDR-capable, HDR off): beta.8's HDR output must check Windows' state as well. Verified on Windows only: Linux's
  line needs a windowed start there (asked as optional in W-REQ-46).
- **Linux:** the graphics tests have not yet been run on a Linux package of this branch (W-REQ-46, pending); the
  stages' Vega 8 costs above come from earlier commits.
- **Coverage:** the RPCS3 reference scenes and the map sweep are v1.00 only (the captures and the development disc are
  v1.00); v1.01 is covered by the installed-game tests above.
- **Known before beta.7:** B-007 (one draw not rendered on D_8_2's arrival).
- **Process:** the ps3recomp patch 0180 re-applies the runtime's patch series in a build; beta7-graphics uses its own
  runtime working copy so beta.6's stays as it is.

## 6. beta7-timing and the combined test

- **The two branches** (beta7-graphics, this one; beta7-timing, the Linux instance's: the 30 Hz gate's change for the
  last enemy, origin aec7c68) are both on 9583c13 and share no file. A dry run (`git merge-tree`) combines them, and each
  with the newer main (19d116c), without a conflict. Nothing is merged.
- **Proposed for the combined beta.7 qualification** (for the owner to authorize; sent to the Linux instance, no reply
  yet): one throwaway local merge of both, never pushed; on it, beta7-timing's frame-rate tests and the
  game's timing checks; this branch's graphics tests and the launcher's settings on v1.00 and v1.01; the map sweep and
  the five reference scenes at the defaults; and the same on a Linux package.
