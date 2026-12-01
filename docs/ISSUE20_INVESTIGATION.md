# Issue #20: the temples' missing flowing water and lava, and the Flame Temple's blinding light

The investigation and technical review the owner asked for (2026-12-01); the corrections, approved after it, are in
section 11. [M] measured on this project's Windows PC (RTX 3070), [C] read in the code. The pictures (game output) were
sent to the owner privately and are never in the repository; the diagnostic builds and scripts named below are local and
never committed.

## 1. Summary

**Two independent renderer defects**, not one, and neither specific to a GPU or a driver (the native renderer computes
both wrongly before any driver sees the work). They meet in the Flame Temple.

| | What the player sees | Cause | Where |
|---|---|---|---|
| A | The temples' water and lava surfaces missing: no flowing pattern (Aqua and Flame temples) | The blend colour is never recorded: the native renderer draws every blend that uses the constant colour with a constant of 0 | port/native/render/ppfx_render.cpp (the blend constants, "not described yet") |
| B | A blinding white light where the Flame Temple's fire pillars should be | The flame's texture (a DXT5 image with the linear-layout flag and 10 mip levels) is read with the wrong layout below its first level | the runtime's libs/video/rsx_texture_layout.c (the compressed formats ignore the row pitch) |

Both reproduce on the released beta.6, on v1.00 and on v1.01, at every frame rate tried; both were proven by a
diagnostic build that corrects each one alone (sections 4 and 5).

## 2. The report

- **The screenshots** (the reporter's game against PS3 video stills): the Flame Temple's entrance with a white glare and
  rays instead of the fire pillar; a Flame Temple room whose lava channels show the bare floor; an Aqua Temple room
  whose water shows the floor instead of the white flowing pattern.
- **The diagnostics** (two systems: RTX 3060 Ti, driver 617.14; RX 7900 XTX, Adrenalin 26.11.2; both Windows 11,
  beta.6, v1.01, the same lift and shader cache): no renderer warning, no draw left out, no shader failure; the
  native water task running (24 steps a second in the Flame Temple); 3 frames over 100 ms (loads). Nothing in them
  distinguishes the two GPUs, consistent with a cause before the driver.

## 3. Reproduction [M]

- **Build:** the released beta.6 package (Windows), installed fresh with v1.01 and v1.00; offscreen, 720p.
- **Steps:** developer mode, the castle-front save, then the developer warp:
  - `D_5_1_1 -gDebug` (the Flame Temple's entrance): the white glare at the top of the room, every time;
  - `D_4_1_1 -gDebug` (the Aqua Temple's entrance): the pool shows its floor through a flat, faint surface, never the
    pattern;
  - `D_5_1_2`, `D_5_1_3`, `D_4_1_2`: the other first floors (their water draws are present; the visible channels are
    in other rooms).
- **The same without developer tools:** a save made in the Flame Temple and CONTINUE: the hero starts at its entrance,
  with the glare (the save also loads in RPCS3, which is how section 5's reference was taken).
- **Both versions:** v1.00 and v1.01 the same, picture for picture.
- **Frame rate:** the same glare at 30 fps as at the default (the fire's particle count 330 against 363).

## 4. Defect A: the water and lava [M, C]

**The game's water.** The temples' water and lava are one effect: a surface drawn with a lighting shader whose
"flowing" look is the specular highlight of a moving normal map (the 128x128 water task's, live and correct in our
frames). The game's per-area parameters (its script's shaderParamList) give the specular colour and power (the
dungeon's: specular 4, power 12.3; the lava's: an orange specular, 4.00/3.01/1.04) and an **opacity**.

**How it is drawn.** The surface is blended with the constant colour: CONSTANT_COLOR / ONE_MINUS_CONSTANT_COLOR, the
constant carrying the opacity (the frame descriptions: 6 such draws in the Aqua entrance, 4 on its second floor, 1 on
each Flame floor).

**The cause.** The native renderer sets the blend constants to 0 for these draws:
`const float bc[4] = { 0, 0, 0, 0 };   // the blend colour: not described yet (asp's constant-colour blends)`.
With a constant of 0 the surface's colour is multiplied by 0 and the pixels beneath kept whole: the water draws (and
write depth) but adds nothing to the picture.

**The proof.** A development build of beta.6's code with one diagnostic switch setting that constant:
- 0 (as released): the pool empty, as reported;
- 0.5 and 1: the flowing water appears (white caustics on dark water, as the PS3 stills show);
- the Flame Temple's glare unchanged by it (defect B is separate).

**Against RPCS3** (the same save in the scratch RPCS3; its scene target read back; the pool's open water, HDR):

| the pool | mean | maximum |
|---|---|---|
| RPCS3 | 0.109 | 0.43 |
| beta.6 (constant 0) | 0.074 | 0.20 |
| constant 0.5 | 0.114 | 0.45 |
| constant 1 | 0.134 | 0.78 |

The constant 0.5 matches RPCS3 within the water's animation -- the dungeon's water opacity in the game's own
parameters (0.5): the constant the game sets is the opacity, and recording it is the whole correction.

**Ruled out on the way:** the shadow lookup the specular is multiplied by (forced to 1: shadows gone, still no
water); untranslated shader instructions (all 622 fragment programs on the disc decoded: none uses an instruction the
translator lacks).

## 5. Defect B: the blinding light [M, C]

**The fire.** The pillar is about 350 additive sprites (a white glow and a smoke texture, each tinted per draw) and
strips of crossed planes textured with a flame image (two DXT5 images, 512x832 and 448x768, 10 mip levels each,
with the linear-layout flag LN set, their row pitch 2048 and 1792 bytes).

**RPCS3's reference** (the scratch RPCS3, the same save, the same room and camera; its render targets read back):
outside the fire our scene is identical to RPCS3's (four regions, mean and maximum equal); the fire differs:

| (the fire's region, HDR scene) | RPCS3 | beta.6 | the fix (below) |
|---|---|---|---|
| mean | 0.77 | 2.47 | 0.85 |
| share above 4 | 19% | 41% | 23% |
| the bright pass, maximum | 0.92 | 2.50 | 0.34 |
| the bloom, maximum | 1.03 | 32.8 | 0.85 |
| the glare (bloom + stars), maximum | 1.15 | 36.6 | 0.90 |

The game's last pass clamps the glare to 1 and screens it over the picture: where it reaches 1 the picture is white.
In RPCS3 the fire is a textured flame; in ours, bright white horizontal bands.

**The cause.** The flame strips are small on screen, so the GPU reads the flame image's lower mip levels. The game's
data keeps the image's row pitch on every level (level 1 decodes into a clean half-size flame only at 2048 bytes a
block row); the runtime's layout gives a compressed image's levels their own width (1024 bytes for level 1), so every
level below the first is read from the wrong bytes: rows of flame interleaved with other data, mostly white. The
runtime already keeps the pitch for an uncompressed linear image's levels (rsx_texture_mip_chain's comment); its
compressed branch (rsx_texture_layout_pitched) ignores it.

**The proof.** The same diagnostic build with the compressed branch keeping the pitch on a linear image's levels (and
the upload copying each block row's own width from that stride): the fire pillar as RPCS3 and the PS3 show it, and the
table's last column -- RPCS3's figures within the fire's own animation.

**Ruled out on the way:** frame rate; the particles' blend and alpha (their fades are the game's own, 0 to 1); the
texture formats' mapping (DXT23 to BC2, DXT45 to BC3); an fp16 clamp (RPCS3's fire peaks higher than ours); the bloom's
weights (the game's, 1.5 times the castle's in this area, by design); the post-processing itself (identical input
outside the fire gives identical output).

## 6. Scope

- **Defect A, every surface the game blends with the constant colour:** in the frames described, the temples' water
  and lava surfaces (Aqua D_4_1_1, D_4_1_2; Flame D_5_1_1-3) and two such draws in the first temple's lamp-lit room
  (no water visible there). The fields' water draws otherwise (the castle front matches the released picture and
  RPCS3's references); a census over every map is proposed below before the correction (section 8).
- **Defect B, every compressed image with the linear-layout flag and more than one level:** in the frames described,
  only the two flame images, on the Flame Temple's first two floors. Other fire may use them (torches, the volcano):
  the same census counts them.
- **Both versions, every GPU, every rendering resolution** (the layout and the constant do not depend on any of them).

## 7. beta7-graphics (8c8c1e6)

[M] The branch's test installation (8c8c1e6, v1.01), the same two entrances: **both defects unchanged** at the
defaults and with every enhancement on (texture filtering 16x, shadow detail High, ambient occlusion On). Neither
touches the blend constants or the runtime's texture layout, and none hides either defect: the corrections belong in
beta.7 on their own, beside the enhancements.

## 8. Proposed corrections (as reviewed; implemented in section 11)

1. **A: record the blend colour.** The constant colour the game and asp set (asp's state call and the game's own
   cellGcmSetBlendColor) kept in each record's render state, and the blend constants set from it in both places the
   renderer sets them. On a 16-bit float surface (the scene's) the colour is two words of half floats (red/green,
   blue/alpha), on an 8-bit one an ARGB word: decoded by the surface's format. The asp entry point is to be identified
   by observation (as R5 identified its blend and stencil calls).
   *Risk:* every constant-colour blend changes, toward the original; the census and RPCS3 references tell which.
   *Cost:* none (a dynamic state value per draw).
2. **B: the runtime's layout keeps the pitch on a linear compressed image's levels**, as it does for an uncompressed
   one, and the upload copies each block row's width from that stride. A runtime patch in the series (beta.6's
   runtime is not touched; beta.7's working copy gets it).
   *Risk:* any linear compressed image with a pitch above its level's width changes below level 0 (only the flame
   images seen so far); the texture's byte range grows, so its cache key and change hash cover the right bytes.
   *Cost:* none measurable (the same uploads, from different offsets).

Both are small, separate changes, each with its own commit and its own tests; neither needs an enhancement or
conceals anything.

## 9. Regression tests

- **The layout:** a unit test of the runtime's mip chain for linear DXT1/3/5 images with mips: each level's offset the
  pitch times the block rows before it; the decode's output each level's natural rows.
- **Two new RPCS3 reference scenes** (tests/rpcs3_reference.py): the Flame Temple's entrance (the fire's region, the
  bright pass, the bloom and the glare against RPCS3's, read today) and the Aqua Temple's pool (the water's region).
  The saves are made by the game (developer warp, then its own SAVE; local, never committed).
- **A census in the map sweep:** per map, the draws blending with the constant colour and the linear compressed
  images with mips -- the scope before the change, and a guard after it (a new kind appearing is flagged).
- The existing checks: the five reference scenes, the map sweep, the graphics tests, on v1.00 and v1.01.

## 10. Performance

None expected for either correction: A sets a value the renderer already sets per draw; B reads the same texture
sizes from the right offsets.

## 11. The corrections (beta.7, branch beta7-issue20) [M, C]

The owner approved both corrections for beta.7 (2026-12-01). On the branch beta7-issue20 (on main, like the other beta.7
branches; local, nothing merged or pushed), each its own commit:

| Commit | What |
|---|---|
| e292c58 | Tests: the map sweep's census of constant-colour blends and pitched compressed mipmaps |
| 214f7e2 | Correction A: the blend colour recorded (asp's blend setter, libgcm's cellGcmSetBlendColor) as the RSX's two words, read by the target's format (half floats on the 16-bit float scene target, ARGB8 otherwise) at both blend-constant sites |
| 96f65e4 | Correction B: ps3recomp patch 0181 -- a linear compressed image's levels keep the pitch; each block row copied at its own width; the runtime's unit test extended (DXT1, DXT3, DXT5) |
| 5ca5595 | Tests: two RPCS3 reference scenes, the Flame Temple's entrance and the Aqua Temple's pool (statistics where they animate) |

**The census** (the 166-map sweep, v1.00, the corrected installation):
- constant-colour blends on **15 maps**: the water and lava of every temple that has them (D_1_1_1; D_4_1_1, D_4_1_2,
  D_4_2; D_5_1_1-3), two caves (D_60_13, D_60_14) and six tower floors (D_7_1_1, 2, 4, 5, 7; D_7_2_4). Every one with
  the colour the game sets for dungeon water, 0.5 in each component (half floats 0x3800) -- recorded, not assumed;
- pitched compressed mipmaps on **10 maps**: the two flame images (448x768, 512x832) in the castle (D_20_1, D_20_9,
  Field_50), the Flame Temple's first two floors, the tower (D_7_1_5, D_7_2_5) and the ending (Field_91); a 192x192
  image (D_7_2_5) and two on Field_3 (256x800, 288x768); and the loading screen's picture (UserInterface/Load),
  1280x720 DXT3 with 11 levels, whose pitch is its first level's row: that level, the one a frame of 720p or more
  draws, is read as before.

**The proofs:**
- **The runtime's unit test:** the new DXT1/3/5 cases fail 10 checks on the old layout and pass on the new; the same
  images without the flag pack as before; the existing uncompressed cases unchanged.
- **The byte ranges:** the flame images' source range (the texture cache's key and change hash take it from the same
  layout) is now their pitched extent, 856,064 and 689,920 bytes (packed, before: 568,064 and 458,848).
- **Each correction alone:** a development build with A only (beta.6's runtime): the Aqua pool passes its reference,
  the Flame entrance fails it as beta.6 does -- the two are independent.
- **The RPCS3 reference scenes** (a v1.00 development build of 96f65e4, the qualification's settings): all seven pass
  -- the five existing ones (the dungeon door in 2 of 3 runs: the third's glare an enemy standing under its lamp, as
  its moving enemies can; its checks unchanged) and the two new: the Flame entrance's fire 0.86 against RPCS3's 0.77
  (beta.6: 2.47), its bloom over 1 on 0.2% of pixels (with A alone, B's defect still there: 9.0%); the Aqua pool's
  mean 0.109 against RPCS3's 0.109 (beta.6: 0.074), its maximum 0.42 against 0.43.
- **The map sweep:** 166 of 166 maps arrived; 0 pipelines met unprepared; 0 translations compiled in play; B-007's
  known draw only.
- **The gallery** (the corrected installation against the released beta.6, both versions, 720p; the stills compared
  with the variation of each run's own two stills a second apart): the fields' water (the castle front, Field_1, 5, 2),
  the castle hall and grounds, the tower and the first temple unchanged; the Flame entrance's glare gone and the Aqua
  pool's water there; Field_3 differs by its camera (its enemies push the hero; beta.6's own two stills differ as
  much). At 4K, both versions against beta.6's 4K: the same -- every other map within its own stills' variation (the
  tower's floor 1.08 levels against 0.49-0.55 on v1.01: the torches' flicker over the whole room, no surface changed),
  the Flame entrance 14-16 levels apart (its glare gone), the Aqua pool 3 (its water). At 1440p the fire and the water
  as at 720p.
- **The Flame entrance's debris:** the gallery's stills there, reached by a developer warp, show dark cubes and smoke
  over the floor's burn mark -- in beta.6 and the corrected build alike, so not from the corrections. They come with
  the warp's arrival (the temple's entry events run after a warp), not with the room: from the reference save, RPCS3
  shows neither in 35 s and the corrected build neither in 45 s, its fire as RPCS3's throughout. RPCS3 has no warp,
  so the arrival itself is not compared.

**Performance** [M, RTX 3070, v1.01, uncapped, held placement, 20 s a scene; A/B alternating, two rounds at 720p and
three at 4K]: the held scenes' mean frame time (ms), and in the castle row each run's native GPU time a frame over
the whole run (ms) --

| | beta.6 | the corrections |
|---|---|---|
| 720p, castle front | 4.01, 3.96; GPU 0.58 | 3.96, 3.92; GPU 0.58 |
| 720p, Flame entrance | 10.16, 10.11 | 10.23, 10.03 |
| 720p, Aqua entrance | 3.37, 3.36 | 3.34, 3.34 |
| 4K, castle front | 3.94, 3.97, 4.05; GPU 1.45, 1.39, 1.38 | 3.95, 3.92, 3.91; GPU 1.41, 1.47, 1.34 |
| 4K, Flame entrance | 10.14, 10.30, 10.13 | 10.39, 10.30, 10.03 |
| 4K, Aqua entrance | 3.34, 3.39, 3.37 | 3.33, 3.34, 3.33 |

No change beyond the runs' own spread. Frames over 16.7 ms: at 720p one in each run's Flame entrance, both builds;
at 4K in the Flame entrance beta.6 2, 2, 1 and the corrections 31, 3, 2 -- the 31 one burst of 1.4 s, 7 s into one
run's held scene, not repeated in the two runs after it; the castle front and the Aqua entrance none.
