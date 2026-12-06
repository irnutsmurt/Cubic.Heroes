# beta.7 graphics: investigation and proposed plan (M13, for the owner's review)

Status: **planning only.** Nothing here is implemented; nothing is merged. Branch `beta7-graphics` (from main
9583c13, beta.6 = tag v0.2.0-beta.6 untouched). The gameplay timing audit is the Linux instance's (`beta7-timing`).

Labels: **[M]** measured here, **[C]** read in the code (file:line), **[D]** from the project's documents, **[S]**
external source, **[E]** estimate, **[H]** hypothesis still to be confirmed. Earlier research this builds on:
docs/M13_PLAN.md on the local branch `m13-graphics-research` (HDR, ambient occlusion, ray tracing; not pushed).

The owner's priorities: depth of field (#18), high-resolution correctness (#19), anti-aliasing and anisotropic
filtering first; ambient occlusion, shadows, sharpening and scaling after, depending on what the investigation
finds; HDR preparation only (HDR itself is beta.8). Not every item needs to ship in beta.7.

## 1. The renderer today (what matters for beta.7)

- **The frame** [D, C] (docs/M13_PLAN.md 1.1; docs/NATIVE_R2.md): a shadow map (1024x1024), planar reflections, the
  scene (forward shading into an FP16 target with D24S8 depth; no G-buffer, no normals, no motion vectors), then PPFX,
  the game's own post-processing: 47 one-draw passes a frame (bright pass, bloom, glare, star, depth of field), then
  a final composite into the 8-bit display buffer, then the HUD and 2D drawn into that buffer, then the present.
- **Depth of field** [D, C]: the scene's shaders write a per-pixel depth-of-field factor into the scene's alpha
  (docs/M92_SHADER_PLAN.md:416, key bit K61). PPFX reduces the scene to 640x360 and 320x180 copies, blurs them
  (the blur width a constant the CPU patches each frame, the "blur strength" of docs/NATIVE_R2.md:105), and a
  **feedback composite** draws the blurred copy back into the scene target at full size while sampling a snapshot of
  it (docs/NATIVE_R2.md:32; the snapshot `s_snap`, ppfx_render.cpp:1085, 3874-3882). Which passes feed only the
  depth of field, and which also feed bloom, is not yet mapped [H].
- **The rendering resolution** (M11.2f) [C] (ppfx_render.cpp:1090-1120): every local render target is made at the
  player's scale of 1280x720, **except the post-effects' reduced copies** (smaller than the frame and of its shape,
  640x360 down to 20x12), which stay at the game's size because "their taps sit at the game's texel offsets"; the
  game's own numbers (viewport transform, texel offsets) stay in 720p units. `DOTHEROES_RES_SCALE_CHAIN=1` scales
  the reduced copies too (a comparison switch).
- **The present** [C] (ppfx_render.cpp:6158-6165; ps3recomp rsx_vulkan_backend.c:2980-3083, 2435): the display
  buffer is blitted into the frame image, then into a B8G8R8A8 swapchain image with a *linear blit*, letterboxed.
  The swapchain is TRANSFER_DST only. Our overlays are CPU-composed 8-bit copies on top.
- **Samplers** [C] (ppfx_render.cpp:855-912): the game's filters and wrap modes map to Vulkan; a developer switch
  (`DOTHEROES_PPFX_ANISO=1`) applies the game's own anisotropy ratios to linear-minified units; the device feature
  `samplerAnisotropy` is enabled when present (ps3recomp patch 0129). No MSAA anywhere (sample count 1).
- **Vulkan baseline** [D]: core 1.0, device extension `VK_KHR_swapchain` only; the game's programs translated to
  SPIR-V on the player's machine; our own built-in shaders compiled offline (`.spv.h`). Pipelines are keyed by
  target and depth format, not size, so the rendering resolution needs no new pipelines.
- **Settings** [D]: config/dotheroes.cfg (schema config/settings_schema.json), written by the launcher through the
  worker; the in-game menu applies display settings live. A new setting touches six places (the schema, the
  launcher's tab and maps, apply_pc_settings, the in-game menu, the settings and nav tests).

## 2. Issue #19: depth-of-field artifacts above 720p -- reproduced offscreen

**Method (no 4K display needed)** [M]: the installed beta.6 game (v1.01 active), offscreen, rendering at 1280x720,
1920x1080, 2560x1440 and 3840x2160 with full-size frame dumps (`DOTHEROES_RENDER_RES`, `SHOT_FULL=1`,
`PS3RECOMP_VK_DUMP_EVERY=1`): the castle front from a fixed save, 12 consecutive frames standing (the game's own
animation moving), 6 after short walks. Frames inspected as 1:1 crops at their native size; nothing judged on a
downscaled picture. Tools (local, to become tests): build/b7g/dof_repro.drive, dof_analyze.py, stripe_metric.py.

**Findings:**
- **The reporter's own 4K screenshots** [M] (issue #19's two attachments, inspected at 1:1): the blurred grass carries
  faint diagonal stripes -- a moire pattern, not blur.
- **Our 4K frames show the same** [M]: in the blurred foreground (static, the ground's voxel grid), faint diagonal
  and vertical stripes at 3840x2160 that the 720p frame does not have.
- **A measure for it** [M] (stripe_metric.py: the native frame's fine structure in a static blurred region against
  the 720p frame of the same scene scaled up smoothly; 1.00 = no more structure than the original's blur):

  | Rendering resolution | Blurred foreground | In-focus centre (real detail, expected to rise) |
  |---|---|---|
  | 1920x1080 | 1.10 | 1.69 |
  | 2560x1440 | 1.10 | 2.26 |
  | 3840x2160 | **1.25** | 3.30 |

- **The cause** [C, H]: the reduced copies are made at 640x360 from a scene that is now 3x larger in each
  direction. The game's first downsample takes its taps at 720p texel offsets, designed to average 2x2 pixels of a
  1280x720 scene; on a 3840x2160 scene the same taps cover 2x2 of every 6x6 pixels -- the rest is skipped, so fine
  regular detail (the voxel grid, grass) folds into low-frequency stripes, which the blur then spreads and which move
  as the scene moves (more visible in motion, as reported). The final composite then magnifies the 640x360/320x180
  blur 6-12x, which is smooth and not the cause [H, to confirm in the A/B below].
- **Ruled out:** scaling the reduced copies with the scene (`DOTHEROES_RES_SCALE_CHAIN=1`) is not a fix: the game's
  blur taps stay at 720p offsets, so at 4K the blur is a third as wide and the voxel grid shows through (ratio 2.10
  at 4K) -- the original look lost [M].

**Proposed fix** [E]: whenever a PPFX pass that draws into a reduced (game-size) copy samples a scaled target, it
samples a **game-size, area-filtered copy** of that target instead -- made once a frame by a small shader of our own
(a box filter whose footprint follows the scale: 1.5x, 2x, 3x, any custom size; averaged in the scene's linear FP16).
The game's blur chain then sees exactly what it sees at 720p (better: an average of all the pixels, not 1 in 9), so
the blurred regions look as they do at 720p, and the in-focus regions keep the full resolution's sharpness. At
1280x720 nothing changes (scale 1: no copy, bit-identical frames). Cost [E]: one read of the scaled scene and a
1280x720 write, about 0.05-0.1 ms at 4K on an RTX 3070, 0.3-0.5 ms at 1080p on a Vega 8 / Steam Deck-class GPU. The
same fix also stabilises the bloom and glare, which start from the same downsample [H].

**Validation without a 4K display**: offscreen native-resolution captures as above (no DSR/VSR needed; they can be
an extra check on a player's or the owner's machine if wanted); the stripe measure and a temporal flicker measure on
animated blurred regions, at 1080p, 1440p, 4K and a custom 5120x2880; 1:1 crops and short frame sequences for the
owner; then a test build for issue #19's reporter on their 4K system (contact only with the owner's approval).

## 3. Issue #18: a depth-of-field strength setting

- **What the player gets**: Graphics > "Depth of field" 0-200%, 100% the default (the game's look exactly), steps of
  10%; 0% = off. Saved in dotheroes.cfg (`DOTHEROES_DOF_STRENGTH`), live in the in-game menu (Display & Graphics),
  left/right on a controller, the keyboard and the mouse in the launcher.
- **0-100%** [E]: after the feedback composite, a small pass of our own mixes the composite with the snapshot of the
  sharp scene it was drawn from: `out = sharp + s * (composite - sharp)`. 100% writes nothing extra (bit-identical
  to today); 0% skips the composite itself, and the passes that only feed it (once the chain's dependencies are
  mapped: the renderer's hazard tracking already knows each pass's reads and writes), saving their GPU time.
- **100-200%** [H]: stronger than the original needs the game's own control, not an extrapolated mix (which would
  overshoot and ring): the per-frame "blur strength" constant the CPU patches into the blur passes (the game raises it
  itself, e.g. 4.8 to 16.0 in the river fight, docs/NATIVE_R2.md:105-109). Scaling it widens the blur in the game's
  own way. Stage 1 reads the composite's and the blur's translated programs (locally) to confirm what each constant
  does before choosing; if it proves unsafe, the range becomes 0-100%.
- **Risk**: the feedback composite may carry more than the depth of field in some areas (the feedback chain events
  switch on) [H]. The pass is identified structurally (the PPFX draw into the scene target that samples its own
  snapshot), checked against every chain variant in the map sweep, and anything else in it is left untouched.

## 4. Anti-aliasing (ranked; the survey in section 11)

The game has no anti-aliasing; at the default ("native") rendering resolution the frame is presented 1:1.
1. **A shader present stage with a proper downsample** (do first): when the rendering resolution is above the window
   (supersampling), today's linear blit is not an anti-aliasing filter -- at 1.5:1 its weights alternate unevenly and
   at 3:1 it takes only the middle pixel of each 3x3 block [C, S]. An area/footprint filter (averaged in linear light)
   makes the existing rendering-resolution setting real supersampling, the most faithful AA there is (more samples,
   nothing reinterpreted). The same stage gives **integer / sharp scaling** when the rendering resolution is below the
   window (e.g. 720p on a 1440p or 4K display: exact pixels, the pixel art crisp). This is also the first step HDR
   needs (beta.8), so it is not wasted work. Vulkan: COLOR_ATTACHMENT usage on the swapchain is guaranteed [S].
2. **SMAA 1x, between the PPFX composite and the first HUD draw** (the HUD and text untouched; MIT licence): luma
   edges compared with depth-predicated edges, so the texels of the pixel art are left alone and block silhouettes
   are smoothed. Spatial only: no ghosting, no history. **CMAA2** (Apache-2.0) is the challenger in the same place.
   **Outcome (G4, section 18):** both measured, neither kept; supersampling through item 1 is the image-quality path.
3. **MSAA 4x**: the best fit for voxel silhouettes in theory, but a large change (sample counts in every scene
   pipeline key and the prepared pipeline lists, resolves before PPFX reads, occlusion counts, alpha-tested cutouts
   unaffected since the scene's alpha carries the depth-of-field factor). Deferred unless SMAA fails the image tests.
4. **Dropped**: FXAA (blurrier than SMAA/CMAA2), TAA / SMAA T2x / DLAA / FSR 2-3 (no motion vectors: ghosting and
   softened texels; DLSS's licence is incompatible with GPL-3.0), FSR 1 (needs anti-aliased input and runs before the
   UI; here the HUD is already in the image).

## 5. Anisotropic filtering

- **Today** [C]: off; the developer switch applies only the game's own ratios (mostly 1:1). Nearest-filtered units
  (the pixel art) are already excluded.
- **Proposed**: Graphics > "Texture filtering": Game default / 2x / 4x / 8x / 16x, applied as max(the game's ratio,
  the player's) to 3D draws whose minification and magnification are both linear and mipmapped; never to the HUD
  (display buffer) or nearest-filtered textures; clamped to the device's `maxSamplerAnisotropy`; hidden without
  `samplerAnisotropy`. Samplers are made on demand, so a change is live and needs no pipelines.
- **First**: a sampler census across the reference scenes and the map sweep (how many on-screen textures are
  linear-mipmapped at all). If almost none are, the setting has nothing to improve and is dropped.

## 6. Ambient occlusion and shadows (after the priorities)

- **Ambient occlusion** [D] (M13_PLAN.md 3.8, M13.5): none today. GTAO from the depth buffer alone (normals rebuilt
  from depth), half resolution, applied before PPFX. It changes the art style (contact shading between blocks), so
  optional, off by default; cost [E] about 0.3-0.6 ms at 1080p on an RTX 3070, 1.5-3 ms at 720p on a Vega 8 -- too
  much for the Steam Deck at 60 fps, so a desktop option.
- **Shadows** [D, C]: real 1024x1024 shadow maps, already scaled with the rendering resolution (sharper at 4K). A
  "Shadow quality" setting decoupling the map's size from the resolution (e.g. 2048 at 720p) is cheap [E] and
  low-risk; softer filtering (PCF) changes the look and is optional.
- Both after #18, #19, AA and AF, and only if the measurements leave room.

## 7. Sharpening and scaling

- **Scaling**: as in 4.1 (integer / sharp scaling below the window; area downsample above it).
- **Sharpening (CAS)**: not proposed by default -- the image is already crisp at native resolution, and sharpening
  would halo the HUD text. Considered only if SMAA or the downsample measurably soften the image.

## 8. HDR preparation (implementation is beta.8)

The architecture is in docs/M13_PLAN.md section 2 (HDR10 and scRGB, the SDR-match path, platform notes for Windows,
Wayland and gamescope). beta.7 contributes the **shader present stage** (4.1), the stage HDR output plugs into, and
capability reporting (which swapchain formats and colour spaces the device offers), with no visible change.

## 9. Baselines [M] (this PC: RTX 3070, the beta.6 installed game, offscreen, held CPU placement, no frame dumps)

The castle front, 27 s of the run's trace (standing, a walking loop, standing), tests/frame_times.py on the present:

| Rendering resolution | 60 fps limit: fps, median / p95 / p99 / max (ms) | Uncapped: fps, median / p99 (ms) | Native renderer GPU time, ms a frame (whole run, title included; uncapped) |
|---|---|---|---|
| 1280x720 | 60.0; 16.7 / 17.5 / 18.5 / 24.7 | 234.7; 4.1 / 7.1 | 0.30 |
| 1920x1080 | 60.0; 16.7 / 17.4 / 18.4 / 22.1 | 229.3; 4.2 / 7.6 | 0.33 |
| 2560x1440 | 60.0; 16.7 / 17.2 / 17.9 / 20.4 | 236.1; 4.1 / 6.6 | 0.41 |
| 3840x2160 | 60.0; 16.7 / 17.3 / 17.9 / 19.4 | 235.4; 4.1 / 6.9 | 0.75 |

- On this PC the frame rate is the same at every resolution: the game's own CPU work limits it, and the GPU has a
  large margin (0.75 ms at 4K). New GPU work here is cheap; the constraint is the Steam Deck-class GPU: the Linux
  laptop (Vega 8) at 60 fps is 52% busy at 720p, 65% at 900p and 77% at 1080p [D] (M11_4_PLAN.md section 24), which
  each stage re-measures.
- The GPU figures are whole-run averages; G0 adds per-pass timestamps for gameplay-only numbers and the depth of
  field's own share. Runs: build/b7g/run_perf.sh (DOTHEROES_CPU_PLACE=percore, frame dumps off).

## 10. Staged sequence, acceptance criteria and files

| Stage | What | Acceptance criteria | Size [E] |
|---|---|---|---|
| G0 | Local instrumentation only: per-pass GPU timestamps for PPFX; the chain's dependency map (which passes feed the depth of field); a sampler census; the composite's and blur's programs read; the #19 A/B with the area-filtered copy | numbers and maps in this document; no player-visible change | 2-3 days |
| G1 | #19 fix (area-filtered game-size copy) | blurred-region stripe ratio <= 1.05 at 1080p/1440p/4K/5K (today 1.10-1.25); in-focus ratio unchanged (+-3%); 720p frames bit-identical; flicker in animated blurred regions at 4K within 10% of 720p's; RPCS3 reference scenes pass; GPU cost within the estimate | 2-3 days |
| G2 | #18 depth-of-field strength 0-100% (then to 200% if G0 confirms the constant) | 100% bit-identical to beta.6; 0% no blur anywhere and the DoF-only passes skipped (GPU time measured); the setting saved, live, reachable by controller (nav tests) at 1280x800 and 1280x720 | 2-3 days |
| G3 | Shader present stage: area downsample + integer/sharp upscale | native resolution pixel-identical to beta.6; supersampled frames compared with a reference (FLIP/SSIM) better than today's blit; HUD pixels exact at integer scales; overlays unchanged | 3-4 days |
| G4 | SMAA 1x before the HUD (CMAA2 compared). **Evaluated and not kept** (section 18) | edge quality vs a 4x supersampled reference; texel interiors and HUD unchanged; temporal edge flicker measured in a pan; cost within budget on both platforms | 3-5 days |
| G5 | Anisotropic filtering setting (if the census justifies it) | oblique textures sharper, nearest textures bit-identical; no new pipelines | 1-2 days |
| G6 | Optional: shadow quality; GTAO (desktop) | owner's look approval; cost measured | each 3-5 days |

Each stage: off by default where it changes the look (G1 is a correctness fix, on), measured at 720p, 1080p, 1440p
and 4K on Windows and on the Linux laptop (Vega 8), the RPCS3 reference scenes and map sweep passing with every new
option off, its own tests, and the owner's review before the next.

**Files** (planned; graphics only): port/native/render/ppfx_render.cpp (the area copy, the DoF mix and skip, SMAA,
the anisotropy override, timestamps); new built-in shaders (port/native/render/shaders/*.glsl and their offline
`.spv.h`); the present stage as a new ps3recomp patch (patches/ps3recomp/, rsx_vulkan_backend.c); config/
settings_schema.json; launcher/main.cpp (the Graphics tab); port/overlay.cpp (the in-game menu); tools/worker.py only
if a setting needs it; tests (new: the DoF image checks and the stripe measure, settings and nav tests extended);
docs. **Not touched**: the game's timing hooks (port/game_patches.cpp, config/r8_hooks.json and program configs) --
the Linux audit's.

**Compatibility**: everything stays on core Vulkan 1.0 plus the swapchain; an optional feature (anisotropy) is hidden
when missing; new GPU work is measured on the Vega 8 laptop as the Steam Deck's stand-in; nothing is required that
Linux lacks.

## 11. Survey of the anti-aliasing, filtering and scaling options

Researched for this plan (code facts verified in ppfx_render.cpp and the ps3recomp backend; costs from published
numbers or labelled estimates).

- **Where a pass can run** [C]: PPFX draws and the scene's draws are separate record kinds carried out in order
  (ppfx_native.h:184, ppfx_render.cpp:6483); the final composite is the PPFX draw into the 8-bit display buffer
  (ppfx_render.cpp:6899-6900), and the HUD's draws follow it. So a pass can run after the composite and before the
  HUD. Render targets are single-sample, LOAD/STORE (ppfx_render.cpp:352-386, 987-1036); the alpha test is a
  `discard` in the translated program (ppfx_render.cpp:1265).
- **Published costs** [S] (Intel's CMAA2 article, added ms): GTX 1080 at 1080p FXAA 0.11, CMAA2 0.15, SMAA 0.30; at
  4K 0.37 / 0.38 / 0.98; Vega 64 at 1080p 0.09 / 0.10 / 0.23; Vega M GH at 1080p 0.24 / 0.22 / 0.64. The SMAA paper
  (GTX 470, 1080p): SMAA 1x 1.02 ms; MSAA 2x 1.57 ms, 4x 2.3 ms.
- **Estimates for this game** [E]: SMAA 1x about 0.15-0.2 ms at 1080p and 0.5-0.65 ms at 4K on an RTX 3070; about
  0.6-1.0 ms at 720p and 1.2-2.0 ms at 1080p on a Vega 8 / Steam Deck-class GPU (the Linux laptop is about 8.7 ms
  busy at 720p and 12.8 ms at 1080p of a 16.7 ms frame at 60 fps [D]). CMAA2 about half of SMAA. Supersampling via
  the rendering resolution: on the Vega 8 about 3.6 ms per extra million pixels (1080p for a 720p window fits; 1440p
  does not); on the RTX 3070 1.5 ms at 1440p, 3-4 ms at 4K.
- **The present's blit** [C, S]: one bilinear sample per output pixel: a true 2x2 average only at exactly 2:1; uneven
  at 1.5:1; the middle pixel only at 3:1; averaged in gamma 2.2 (the display buffer's encoding). Hence 4.1.
- **Licences** [S]: SMAA MIT; CMAA2 Apache-2.0 (GPL-3.0-compatible; its repository archived, compute only, no Vulkan
  port); FXAA 3.11 BSD-3; FSR 1 and CAS MIT; DLSS's licence forbids open-source distribution.
- **Anisotropy** [C, S]: eligible units are linear-minified (ppfx_render.cpp:885); the ratio is in the sampler key
  (:898); `maxSamplerAnisotropy` is not read today (to clamp); how a driver filters magnification with anisotropy on
  is up to it, so a min-linear/mag-nearest texture is excluded too.
- **Not suitable**: TAA, SMAA T2x (blends 50/50 without velocity: ghosting while the camera follows the hero), FSR 2/3
  (motion vectors for every object, reactive masks for 819 blended techniques that write no depth), FSR 1 (needs
  anti-aliased input, before the UI), FXAA (soft).
- Sources: the SMAA paper and SMAA.hlsl (iryoku.com/smaa; github.com/iryoku/smaa); Intel CMAA 2.0 article
  (intel.com, "conservative-morphological-anti-aliasing-20"); github.com/GameTechDev/CMAA2; gpuopen.com
  FidelityFX Super Resolution 1 and its SDK manual; github.com/GPUOpen-Effects/FidelityFX-FSR, -CAS, -FSR2; NVIDIA
  DLSS LICENSE.txt; GL_EXT_texture_filter_anisotropic; gnu.org license list (Apache-2.0 and GPLv3).

## 12. Decisions for the owner

1. Approve stages G0-G2 (#19 and #18) to start, and G3-G5 in order after their reviews.
2. The depth-of-field range: 0-100% now, 100-200% only if the game's blur-strength constant proves safe (G0)?
3. Contacting issue #19's reporter with a test build once G1 passes.
4. Ambient occlusion and shadow quality: optional extras for beta.7 only if time allows, or beta.8?

## 13. G0 results (2026-11-29; the owner approved G0-G2 at 00:26 UTC)

On a test installation of this branch (v1.01 active; v1.00 built beside it), offscreen, the castle front from a fixed
save. Development switches added (port/native/render/ppfx_render.cpp; off by default, nothing else changes):
`DOTHEROES_PPFX_PASSTIME=1` (GPU timestamps per PPFX pass, counted only while the drive's `passtime.on` exists --
gameplay only -- and one frame's pass map) and `DOTHEROES_DOF_AREA=1` (#19's A/B).

**The chain on the field (47 passes a frame)** [M] (pass map, 4K):
- pass 0: into the scene target, before the scene (no inputs);
- **passes 1-9: the depth of field, and nothing else.** Pass 1 reduces the scene to 640x360; passes 2-8 blur it into
  three levels (640x360, 320x180, 320x180); **pass 9 composites into the scene at full size**, reading a snapshot of
  the scene (full size) and the three levels. None of passes 1-8's outputs is read after pass 9.
- pass 10: the composited scene into a second full-size image; pass 11 reduces that to 640x360; passes 12-45: the
  bloom pyramid (to 80x45), glare and star (one reads a static 64x64 texture); pass 46: the final composite into the
  display buffer, from pass 10's image and pass 45's.
- So at 0% strength, passes 1-9 can be skipped and passes 10-46 (bloom, glare, star, the final composite) keep
  running, from the sharp scene. Other areas' chains (the dungeon's 49 passes, the feedback chain) are mapped in G1
  before anything is skipped there.

**Gameplay GPU time a frame, RTX 3070** [M] (uncapped, held CPU placement, ~7,000 gameplay frames each):

| | total | PPFX | of it: DoF (1-9) | DoF composite (9) | bloom etc. (10-45) | final (46) | scene + HUD | copies |
|---|---|---|---|---|---|---|---|---|
| 1280x720 | 1.17 ms | 0.61 | 0.17 | 0.05 | 0.38 | 0.03 | 0.44 | 0.05 |
| 1920x1080 | 1.17 | 0.56 | 0.16 | 0.07 | 0.31 | 0.04 | 0.44 | 0.08 |
| 2560x1440 | 1.38 | 0.65 | 0.22 | 0.12 | 0.32 | 0.06 | 0.50 | 0.13 |
| 3840x2160 | 2.14 | 0.96 | 0.33 | 0.24 | 0.40 | 0.12 | 0.72 | 0.27 |

(Section 9's whole-run averages, 0.30-0.75 ms, were diluted by the title's frames.)

**#19's A/B: the cause confirmed** [M]. Passes 1 and 11 -- the two reductions of a full-size image -- read the
area-filtered copy (`area copy` in the pass map), about 2.7 copies a frame (the scene for the DoF, pass 10's image for
the bloom):
- **The static blurred foreground, area-reduced to 1280x720 and compared with the 720p frame** (mean absolute
  difference, 8-bit levels; wide stripes survive the reduction, real fine detail averages out): 1080p 1.69 -> 1.19,
  1440p 1.46 -> 1.16, 4K 2.32 -> 1.99. The difference images, amplified: **without the copy, wide horizontal bands
  and streaks; with it, an even fine texture of one-level rounding steps** (build/b7g/g0keep).
- **The 1:1 crops**: the faint diagonal strokes of the 4K blur are gone; the blur looks like the 720p frame's.
- **Animated blurred region (water, grass), frame to frame at 4K**: 23.1 -> 18.8 (720p: 20.0); 1440p 24.3 -> 21.0;
  1080p 23.7 -> 21.9.
- **In-focus detail unchanged**: the in-focus ratio 1.70 / 2.29 / 3.31 off, 1.70 / 2.29 / 3.29 on.
- **The edges between in-focus and blurred objects**: unchanged in the measure (1.43 / 1.79 / 2.83 off, 1.42 / 1.79 /
  2.82 on) and in the 1:1 crops (the trees' silhouettes against the blurred water and stairs identical; only the water
  behind them calmer). The composite reads the depth-of-field factor's source -- the scene -- at full size (its own
  snapshot), so the transition stays at full resolution; the reduced levels' alpha is now an average of all the
  pixels it covers, as the 720p reduction's 2x2 average is, instead of 1 pixel in 9. Which channels each blur pass
  weights by the alpha is read from the translated programs in G2 (needed for the strength), not needed for G1.
- **720p untouched**: no copy is ever made at scale 1 (0 in both arms); the static region of the 720p frames is
  identical with the switch on and off.
- **Remaining structure** in the stripe measure (1.06 / 1.06 / 1.15 with the copy): no 6- or 12-pixel period (not the
  levels' bilinear magnification) and a measure floor of ~1.00 -- the composite mixes the sharp full-size scene back in
  by the factor, so partly blurred areas keep some real 4K detail, as expected.
- **Cost of the copy as tested (blits)**: +0.10 ms at 1080p, +0.13 at 1440p, +0.40 at 4K on the RTX 3070 (2.7 copies a
  frame). G1 makes it cheaper: one pass of our own instead of a blit chain if measurements justify it, and only for
  the reductions.

**Risks found**: none that change the approach. To handle in G1: the other chains (dungeon, feedback), v1.00 and
v1.01, the cost on the Vega 8 laptop, and a regression test with both arms.

## 14. G1 results: issue #19 fixed in the renderer (2026-11-29)

**The change** (port/native/render/ppfx_render.cpp, the rendering resolution's rule): a PPFX draw into a target kept at
the game's size that samples a target drawn at a larger scale reads an area-filtered copy of it at the game's size
(halving blits, each an exact 2x2 average, then one linear blit; made again only after its source's next write). On by
default; `DOTHEROES_PPFX_AREA_COPY=0` turns it off for comparisons. The report counts the copies (`native
area_copies`). Nothing changes at scale 1.

**Where it applies** [M]: the field's chain (47 passes: the DoF's reduction, pass 1, and the bloom's, pass 11) and the
first temple's (49 passes: the DoF is passes 1-4 there -- one blur level -- and the bloom's reduction is pass 6), both
found by the same rule, no list of passes.

**tests/dof_highres_check.py** (new; an installed game, offscreen, tests/scripts/dof_highres.drive at 720p and each
size, the copy on and off), on v1.01 and v1.00 [M]:

| | 1080p | 1440p | 4K |
|---|---|---|---|
| stripes (the foreground area-reduced to 720p, its mean difference from 720p) v1.01, off -> on | 1.06 -> 0.49 | 1.03 -> 0.70 | 2.01 -> 1.61 |
| same, v1.00 | 1.06 -> 0.49 | 1.03 -> 0.70 | 2.01 -> 1.61 |
| in-focus detail v1.01, off / on (within 3%) | 1.701 / 1.691 | 2.284 / 2.281 | 3.301 / 3.290 |
| focus edge v1.01, off / on (within 3%) | 1.423 / 1.395 | 1.793 / 1.780 | 2.807 / 2.792 |

- 720p: no copy made in either arm. Two runs' frames are never bit-identical (the game animates its final colour
  matrix over time): the static region differs by at most one level between any two runs; the renderer's work at
  scale 1 is unchanged by this stage, so 720p is as beta.6.
- **Looked at, not only measured** (build/b7g/g1-v101, g1-v100): the moving 4K frames without the copy show
  horizontal streak lines across the blurred ground, with it an even blur; the 1080p differences from 720p show
  horizontal bands without, an even fine texture with.
- **Cost, RTX 3070** (G0's gameplay timings, the same code): +0.10 ms at 1080p, +0.13 at 1440p, +0.40 at 4K (2.14 ->
  2.53 ms a frame; the game stays CPU-bound at about 230 fps). More than the plan's estimate: each copy reads the
  whole scaled image (bandwidth), twice a frame (the DoF's and the bloom's). A single-pass shader would save only the
  intermediate step (about a tenth). At the Steam Deck's native resolution the scale is 1: no copy, no cost.
  Linux's Vega 8 cost: requested from the Linux instance.
- **Linux, Vega 8** (the Linux instance, 2026-11-29 02:56-03:04 UTC; linux/reports/2026-11-29-beta7-g1-gpu-linux.md;
  c091a8d as a release-configuration v1.00 build, Ryzen 5 5500U integrated Radeon, RADV, Mesa 26.2.7, offscreen,
  uncapped, gameplay frames only) [M]:

  | | copy off | copy on | cost |
  |---|---|---|---|
  | 1280x720 | 8.35 ms | 8.45 ms | none (no copy made; run-to-run variation) |
  | 1920x1080 | 11.99 ms | 12.95 ms | +0.96 ms (+8 %): copies +1.53, PPFX -0.37 |
  | 2560x1440 | 17.53 ms | 18.70 ms | +1.17 ms (+6.7 %): copies +2.16, PPFX -1.13 |

  About 9-10 times the RTX 3070's cost: the copy reads every pixel of the scaled frame (memory bandwidth, shared with
  the CPU on this machine); at 1080p it is already a single step, so a shader of our own would not make it much
  cheaper. At 1080p the frame stays inside the 60 fps budget (12.9 of 16.7 ms); at 1440p this GPU is over it with
  or without the copy. At the game's own size (720p, the Steam Deck's native output) nothing is copied.

## 15. G2 results: the depth of field's strength (issue #18) (2026-11-29)

**The setting:** `DOTHEROES_DOF_STRENGTH`, 0-100 % (100, the game's own look, by default), on the launcher's Graphics
tab (10 % steps, controller, keyboard and mouse) and on the in-game menu's Display & Graphics page, live; saved in
config/dotheroes.cfg.

**How** (port/native/render/ppfx_render.cpp): the composite is the PPFX draw into the frame's own target that samples
it (the field's pass 9, the temple's pass 4).
- **100 %:** drawn as the game draws it. Nothing else changes.
- **0 %:** not drawn. Bloom, glare, star and the final composite run on from the sharp frame.
- **1-99 %:** drawn, then mixed with the sharp snapshot it was drawn from by a small pass of our own:
  out = sharp + s (composite - sharp). The blur is the same, less of it. **Integration (beta.7 review, item 4):** the
  mix is folded into the composite's own draw -- its target holds the sharp frame as the draw begins, so the
  composite blends over it (CONSTANT_ALPHA, ONE_MINUS_CONSTANT_ALPHA, the constant's alpha the strength): the same
  terms, no extra full-screen pass (RTX 3070 at 50 %, 4K: +0.14 ms over 100 % instead of +0.38). Its pipeline has
  its own key (blending enters a PPFX key only when set). `DOTHEROES_DOF_MIX=pass` (development) draws the separate
  pass, for comparisons.
- **Why a mix, not the game's weights scaled:** the composite (its translated program, read locally) blends toward
  three blur levels by ramps of the scene's alpha, and adds an edge term that uses the blur levels' own alpha.
  Scaling only the ramps would leave that edge term at full strength: halos at low settings.
- **At 0 % only the composite is skipped.** The passes before it rebuild their shape from the focus every few frames
  (measured: 71 changes in 635 frames, never the same shape for more than 17 in a row). Which of them feed nothing
  else therefore can't be known before they draw, and a wrong guess would show stale images. They cost about 0.1 ms
  on an RTX 3070 and keep running.
- **Above 100 %: not implemented.** Only the game's own weights could give more blur than the original. That changes
  where the blur starts (the transition bands), and was not shown to be free of artifacts. Left for a decision.

**Tests** [M]:
- **tests/dof_strength_check.py** (new; tests/scripts/dof_strength_live.drive): the in-game menu by its test input, as
  a controller drives it, takes the setting from 100 % to 50 % to 0 % live. The blurred foreground gets sharper at
  each step (its fine structure 1.28 -> 3.65 -> 6.92). The composites are mixed, then skipped, and the menu saved 0.
  PASS on v1.01 and on v1.00.
- **tests/launcher_dof_setting.py** (new; tests/scripts/dof_strength_down.nav, dof_strength_up.nav): Settings >
  Graphics by controller, left five times shows and saves 50, right five times shows and saves 100. PASS at 1280x800
  and 1280x720.
- **tests/dof_highres_check.py at 4K with G2 in, the default 100 %:** PASS.
- **Other checks:** the settings unit tests 17 of 17. The launcher's page tests: settings_tabs PASS at both sizes;
  five_pages PASS at 1280x800, and at 1280x720 once failed waiting for the offline update check's text, then
  passed twice running alone (that check's timing, not this change).
- **Gameplay GPU time a frame, RTX 3070** (uncapped, held placement):

  | | 100 % | 50 % | 0 % |
  |---|---|---|---|
  | 1280x720 | 1.16 ms | 1.18 ms | 1.16 ms |
  | 3840x2160 | 2.52 ms | 2.92 ms (the mix reads the full-size snapshot) | 2.09 ms (composite and its snapshot copy skipped) |

## 16. G3 results: the present stage (2026-11-29)

**The change** (port/native/render/ppfx_render.cpp, present_native): the frame reaches the window already scaled to
the exact rectangle the backend letterboxes it into (the backend's own rule, mirrored), so the backend's blit is 1:1.
- **Rendering resolution above the output (supersampling):** our area filter, a shader averaging every source pixel
  under each output pixel in linear light (the display buffer is gamma 2.2).
- **Below the output:** Settings > Graphics > Scaling: **Smooth** (the default: bilinear, as before) or **Sharp (whole
  pixels)** (each source pixel a block of whole output pixels, only the seams blended). Live in the in-game menu too.
- **The same size:** copied, as before.
- `DOTHEROES_PRESENT_FILTER=blit` gives back the old blit (comparisons). `DOTHEROES_PRESENT_TEST_OUTPUT=WxH` stands in
  for a window offscreen (tests), so frame dumps show what a window would.

**Measured offscreen** [M] (the castle front, static regions, against the 4K frame reduced in linear light):

| Output from 4K | HUD text: blit | HUD text: area filter |
|---|---|---|
| 1920x1080 (2:1) | 1.39 | 1.28 |
| 2560x1440 (1.5:1) | 1.31 | 1.30 |
| 1280x720 (3:1) | **5.45** | **1.00** |

(Mean absolute difference, 8-bit levels.)
- At 2:1 a blit is already a true 2x2 average (in gamma space). At 1.5:1 it reads every pixel, with uneven weights.
  At 3:1 it reads only the middle pixel of each 3x3, which the area filter fixes.
- The trade-off, seen at 1:1: from 4K to a 720p window the blit's strokes look harder but are point samples (they
  shimmer in motion); the area filter's are the true average, slightly softer.
- **Sharp, 720p to 1440p:** 100 % of 2x2 blocks identical (whole pixels), and 0.72 from the 720p frame scaled by whole
  pixels, against Smooth's 6.50. At 1.5x the seams are blended.
- **Cost, RTX 3070, gameplay:** 4K to 1080p, area filter +0.05 ms over the blit (2.61 against 2.56 ms a frame);
  720p to 1440p, Sharp +0.02 ms (1.17 against 1.15).
- **Settings:** DOTHEROES_SCALING in the schema; the launcher's Graphics tab and the in-game menu.
  tests/launcher_dof_setting.py now also takes Scaling to Sharp and back by controller and checks it is saved (PASS
  at 1280x800 and 1280x720). The settings unit tests and the launcher's settings_tabs test PASS.
**Verified on screen** [M] (2026-11-29, with the owner's permission; the installed game, real windows on the RTX 3070's
1920x1080 display, the castle front; screen grabs every 2 s beside the frame dumps):

| Scenario | Window | What was checked | Result |
|---|---|---|---|
| 4K into a window (3:1) | 1280x720, resized live to 1600x900 and back, then borderless and back | frame size each time; grabs against dumps | PASS |
| 1440p into 1080p (1.33:1) | 1920x1080 borderless | frame size; grab against dump | PASS |
| 720p into 1080p (1.5x) | 1920x1080 borderless | Smooth (the blit, unchanged) | PASS |
| 540p into 1080p (2x) | 1920x1080 borderless | Smooth, then Sharp | PASS |
| 360p into 720p (2x) | 1280x720 windowed, resized live to 1600x1000 and back | Smooth, Sharp, Smooth again, live; letterboxing | PASS |

- **The present copy is 1:1:** every frame dump has the window's size (or, for a window of another shape, its
  letterboxed rectangle). The screen grabs match the dumps: HUD mean difference 0.26-0.47 levels at the same size, 0.92-1.00
  in the letterboxed window. A second scaling would blur the HUD by several levels.
- **No clipping, alignment or aspect problems:** the 1600x1000 window shows the 1600x900 frame. The best alignment is
  50 rows down, with black bars of exactly 50 rows above and below. Only Windows 11's rounded window corners show in
  the bottom corner pixels. The swapchain is rebuilt at each resize, and the frame follows (1280x720 to 1600x900 to
  1280x720).
- **HUD text at 3:1** (4K in a 1280x720 window): crisp and readable. The strokes are the true average of the 3x3 they
  cover, with no dropped pixels.
- **Sharp keeps whole pixels:** at 2x, 100% of 2x2 blocks are identical (1.000), against 0.006-0.007 for Smooth in
  the same run. No filtering is seen inside a block.
- **Live switching:** Smooth to Sharp to Smooth in the in-game menu (Display & Graphics > Scaling), three changes
  logged. The frame changed at the next present each time, with no restart and no glitch frame.
- **Resizing:** the frames after resizing back are the same kind as before (HUD 1.03 levels from the frame before the
  resize, within the run's own frame-to-frame animation), with no stale frame or garbage edge.
- **Borderless to windowed at 1920x1080:** the window keeps 1920x1080, since a 1920x1080 client area can't fit the
  1920x1080 display with a title bar. This is expected, not a G3 change.
- **Performance:** the on-screen runs were capped at 60 fps with VSync, with screen grabs and frame dumps running.
  - Their GPU times per frame (8-13 ms) reflect the GPU's lowered clocks at that light load, not the work. They are
    not comparable with the uncapped offscreen timings, and G3 isn't what raises them: the 720p into 1080p Smooth run
    (G3 is the old blit there) reads as high as the others.
  - G3's own cost stays the uncapped offscreen A/B above (+0.05 ms for the area filter, +0.02 ms for Sharp).
  - No pipeline was built in play in any of the five on-screen runs (0 frames held building). Frame pacing on
    screen wasn't timed separately; an uncapped on-screen A/B (VSync off) is a three-minute run if wanted.
- **Seen in passing (not G3):** at 360p the grass shows concentric moire rings in the rendered frame itself (the dump,
  before the present stage). That is texture minification, which G5 (anisotropic filtering) addresses.
- Comparison images (game-derived, kept locally, never committed): s1-4k-in-720-hud-x2, s4-540-to-1080 smooth/sharp,
  t1-smooth-vs-sharp-hud-3x, t1-grab-1600x1000-letterboxed, t1-after-resize-back.

**G3 is validated** (the owner: "If everything passes, consider G3 validated and continue with G4 ... and G5").

## 17. G5 results: texture filtering (2026-11-29)

**The census first** [M] (`DOTHEROES_PPFX_SAMPLER_CENSUS=1`, development: every scene and HUD draw's sampled units
classed while `passtime.on` is present; 720p, gameplay only). The question was whether the setting has anything to
improve.

| Scene | 3D texture units a frame | eligible (linear min and mag, mipmapped) | distinct eligible textures | the game's anisotropy |
|---|---|---|---|---|
| The castle front (field, ~1,580 frames) | 491 | 455 (92.6%) | 27 | 1x everywhere |
| The first temple (~1,530 frames) | 140 | 116 (83.0%) | 24 | 1x everywhere |

- No 3D texture is nearest-filtered: the pixel-art look is the geometry (the blocks), not the texture filter.
- The rest of the 3D units: linear but not mipmapped (left alone), and render targets (the PPFX inputs, never
  touched).
- The HUD's draws (2D: no depth test) use one texture, min nearest and mag linear (excluded).

**The change** (port/native/render/ppfx_render.cpp):
- Settings > Graphics > **Texture filtering**: Game default (the default: unchanged from beta.6) / 2x / 4x / 8x / 16x
  anisotropic. Live in the in-game menu too (Display & Graphics, the sixth row).
- Applied as max(the game's ratio, the player's), only to a 3D draw (depth-tested) sampling a texture (not a render
  target) whose min and mag filters are both linear and which has mipmaps.
- Clamped to the device's `maxSamplerAnisotropy`. Without `samplerAnisotropy` it has no effect (a line in the log).
- Samplers are made on demand and bound through the descriptor sets, so a change makes no pipeline.

**Measured** [M] (RTX 3070; the castle front at 720p; still frames; the reference is 4K at 16x, area-reduced to 720p by
the present stage):

| Grass band | reference detail | Game default | 4x | 8x | 16x |
|---|---|---|---|---|---|
| far (rows 325-400): detail / low-frequency error | 17.6 | 5.0 / 1.88 | 11.1 / 2.11 | 10.9 / 2.09 | 10.9 / 2.07 |
| mid (400-500) | 7.3 | 2.9 / 1.97 | 4.5 / 2.05 | 4.3 / 2.11 | 4.3 / 2.11 |
| near (500-590) | 1.9 | 1.7 / 2.00 | 1.7 / 1.56 | 1.7 / 1.59 | 1.7 / 1.59 |

(Detail: the Laplacian's mean magnitude. Low-frequency error: the mean difference from the reference after a radius-3
blur, where moire or a wrong average shows, in 8-bit levels.)
- At Game default the far grass is much softer than the supersampled reference (5.0 against 17.6). Anisotropic
  filtering doubles its detail, toward the reference. The blocks' grid lines stay visible further out.
- The low-frequency error rises by about 0.2 levels in the far band (a faint moire near the horizon, visible on close
  inspection). It falls in the near band.
- 4x already gives the whole gain at this camera; 8x and 16x add nothing measurable here (other camera angles may
  differ).
- Not yet measured: shimmer in motion. A faster-changing far pattern is the known trade-off of sharper filtering; it
  is the player's choice (off by default).

**Cost, RTX 3070, gameplay** [M] (uncapped, held CPU placement, ~7,000 frames each; Game default against 16x):

| | total per frame | of it: scene and HUD draws |
|---|---|---|
| 1280x720 | 1.17 -> 1.19 ms (+0.02) | 0.44 -> 0.47 (+0.03) |
| 1920x1080 | 1.23 -> 1.26 ms (+0.04) | 0.43 -> 0.50 (+0.06) |
| 2560x1440 | 1.41 -> 1.52 ms (+0.11) | 0.49 -> 0.58 (+0.10) |
| 3840x2160 | 2.51 -> 2.70 ms (+0.19) | 0.73 -> 0.90 (+0.17) |

**Cost on the Linux laptop** [M] (the Linux instance, W-REQ-42: d44ae28, v1.00 release configuration, Ryzen 5 5500U's
Vega 8, RADV RENOIR, Mesa 26.2.7, offscreen, uncapped, one 75 s run each; RADV allows up to 16x):

| | Game default | 4x | 16x |
|---|---|---|---|
| 1280x720 | 8.39 ms | 8.62 (+0.23) | 8.41 (+0.01) |
| 1920x1080 | 12.97 ms | 13.25 (+0.27) | 13.55 (+0.58, +4.4%) |
| 2560x1440 | 18.21 ms | 18.94 (+0.72) | 19.30 (+1.08, +5.9%) |

- At 720p both are within run-to-run variation (G1's identical runs differed by 0.10 ms).
- The cost is all in the scene's draws. It is about 10-14 times the RTX 3070's.
- 1080p at 16x stays within the 60 fps budget (13.5 of 16.7 ms). 1440p is over it on this GPU at any setting
  (G1's finding).
- Game default (the default) costs nothing. On a low-power GPU, 4x takes the whole visual gain (above) for half the
  cost of 16x at 1080p.

**Tests:**
- `tests/texture_filtering_check.py` (+ `tests/scripts/texture_filtering_live.drive`), on an installed game,
  offscreen. The menu takes the setting from Game default to 16x live, as a controller drives it. PASS:
  - 93,030 units bound with the player's ratio;
  - the oblique grass's fine structure x1.79;
  - the HUD's 620 opaque text pixels identical;
  - 0 pipelines built in play;
  - 16 saved.
- `tests/launcher_dof_setting.py` now also takes Texture filtering through 2x/4x/8x to 16x and round to Game default
  by controller (`tests/scripts/texfilter_16.nav`, `texfilter_game.nav`): PASS at 1280x800 and 1280x720. The launcher's
  settings_tabs nav test, tests.test_settings_diagnostics (17, 1 skipped) and tests.test_recomplauncher (8) PASS.
- `tests/scripts/dof_strength_live.drive`: its menu path corrected. G3's Scaling row moved Depth of field to the fifth
  row, so the drive had been changing Scaling. `tests/dof_strength_check.py` PASS again (100% 1.28, 50% 3.65, 0% 6.92).
- Images (game-derived, local only): look/g5-tf-game-vs-16x, g5-far-game-above-16x.

## 18. G4 results: anti-aliasing compared -- SMAA and CMAA2 (2026-11-29; not kept, removed 2026-11-30)

**Decision** (the owner, 2026-11-30): neither SMAA nor CMAA2 goes into beta.7. The visible improvement is too small to
justify either, and the game's voxel-art detail is not to be compromised for it. **Supersampling** (the rendering
resolution above the window, reduced by G3's area filter) is the image-quality improvement instead of post-process
anti-aliasing. The experiment's code was not kept and is not in the published history (nor are the SMAA and CMAA2
sources it vendored); this section keeps its measurements and findings (243273f).

**What was built** (experimental: `DOTHEROES_AA=off|smaa|smaa-depth|cmaa2`, read at start; off by default, nothing
made or recorded then):
- The published code, unmodified, in `port/native/render/third_party/`, with its licence:
  - SMAA (MIT; github.com/iryoku/smaa at 71c806a): `SMAA.hlsl`, `AreaTex.h`, `SearchTex.h`;
  - CMAA2 (Apache-2.0; github.com/GameTechDev/CMAA2 at 071c6b0): `CMAA2.hlsl`.
  - Neither has a dependency. Neither touches DirectX: both are compiled to SPIR-V by glslang, already in our build.
- Licences: listed in docs/THIRD_PARTY.md and the licence audit, and both texts added to the download's `licenses/`.
  Apache-2.0 requires that for CMAA2, since its text is embedded in the native library.
- Placement: once a frame, on the display buffer at the rendering resolution, straight after the final composite and
  before the HUD's draws. The HUD and its text are never filtered. In gamma space, as the buffer holds it.
- **SMAA 1x** (the HIGH preset): three fragment passes of ours around its functions (the porting macros on our
  descriptor layout), and a copy of the frame.
  - `smaa`: SMAA's luma edges.
  - `smaa-depth`: geometric edges only, from the scene's depth buffer. SMAA's own depth test compares raw depth
    against 0.01, which this game's perspective depth never reaches between neighbouring blocks (measured: no edge
    at all). Ours makes the depth proportional to distance; an edge is a relative step above 2%
    (`DOTHEROES_AA_DEPTH_THRESHOLD`).
- **CMAA2** (quality preset 2, luma edges): its four compute kernels, in place.
  - A compute-shader compile of ours (`cs_spirv.cpp`): ps3recomp's translator takes vertex and fragment programs only.
  - The display buffers get storage use, but only when CMAA2 is chosen.
  - Its text is adjusted in memory for glslang (its `#error` lines dropped; three atomic literals made unsigned).
    The file itself is untouched.
- Their GPU time is a section of its own (passtime's "aa").
- Development: `DOTHEROES_AA_PAIRS=<n>` writes the display buffer before and after the AA for the same frame.

**Image quality** [M] (RTX 3070; the castle front and the first temple's first room; same-frame pairs before and after;
presented frames against a 4K reference area-reduced to the output; mean error in 8-bit luma levels):

| 720p | pixels changed (field / temple) | edge error vs 4K, field | edge error vs 4K, temple | texture interiors |
|---|---|---|---|---|
| AA off | -- | 7.77 | 5.18 | -- |
| SMAA (luma) | 0.27% / 0.12% | 7.73 (-0.5%) | 4.99 (-3.7%) | unchanged |
| SMAA (depth edges) | 0.22% / 0.05% | 7.73 (-0.5%) | 5.17 (-0.2%) | unchanged |
| CMAA2 | 0.22% / 0.24% | 7.68 (-1.2%) | 5.06 (-2.3%) | unchanged |
| for comparison: 1080p rendered into 720p (G3's area filter) | -- | 5.69 | 5.52 | -- |
| for comparison: 1440p rendered into 720p | -- | 3.56 (-54%) | 2.72 (-47%) | -- |

- **Little to correct.** At 720p the game's own post-processing (its depth of field, its bloom and the final
  composite's resolve) leaves few hard edges. The voxels' edges mostly run along the screen's axes at this camera.
  Both methods change a quarter of a percent of the pixels or less.
  - Side by side at 2-3x, the 720p variants can't be told apart.
  - The temple wall's diagonal silhouette (the clearest staircase) is barely smoothed: it is dark against black,
    below the luma thresholds.
- **Texture detail:**
  - Flat areas and the grass's fine structure: unchanged in every mode (x0.99-1.00).
  - Luma edges (SMAA, CMAA2) also touch the pixel art's own texel edges: the temple door's studs get softened
    outlines. Faint (a few levels), but it is the voxel-art detail to keep.
  - Depth edges change object silhouettes only: tree outlines, the castle's edges, the hero. Nothing on the ground's
    block grid or a texture.
- **HUD text:** identical in every mode (620 opaque pixels at 720p, 786 at 1080p; largest difference 0).
- **Movement** (60 consecutive walking frames each; the second temporal difference on edges, after/before):
  - field: SMAA x0.989, depth x0.998, CMAA2 x0.993;
  - temple: x1.019, x1.000, x1.005.
  - No ghosting (all three are spatial, with no history) and no flashing (the largest single change 42-63 levels, on
    edges). No measurable gain in stability either.
- **G3's scaling:** with every mode, Sharp at 2x keeps 100% of 2x2 blocks whole (1.000). Smooth: 0.050.
- **Supersampling** through the rendering resolution (G3's area filter) is the one that changes the picture: 1440p
  into 720p halves the edge error. It also brings out more texture detail (the grass's and the walls' patterns).
  - Its cost: G0's 1.38 ms a frame at 1440p against 1.17 at 720p on the RTX 3070. It is over budget on the Vega 8
    (G1's numbers).

**Cost, RTX 3070, gameplay** [M] (the AA's own GPU time, uncapped, ~7,000-9,500 frames each):

| | SMAA (luma) | SMAA (depth edges) | CMAA2 |
|---|---|---|---|
| 1280x720 | 0.15 ms | 0.13 ms | 0.06 ms |
| 1920x1080 | 0.17 ms | 0.18 ms | 0.06 ms |
| 2560x1440 | 0.25 ms | 0.26 ms | 0.07 ms |
| 3840x2160 | 0.49 ms | 0.53 ms | 0.11 ms |

- **AA off costs nothing:** the totals with it off are G5's baseline (1.17 / 1.21 / 1.40 / 2.50 ms), and no section
  is recorded.
- Vega 8: not measured. The request to the Linux instance was withdrawn with the decision.

**Assessment** (as reported to the owner, before the decision):
- Neither method improves this game's image enough to see at 720p and above.
- CMAA2 is the cheaper, at a quarter of SMAA's cost, and slightly the better on the field's edges.
- SMAA with depth edges is the only one that never touches the pixel art's own detail. It does almost nothing in
  the temple.
- The rendering resolution with G3's area filter is the real anti-aliasing where the GPU allows it.
- **Recommendation:** keep neither in the settings. Remove the experiment from the branch, or keep it unbuilt as
  evidence. If one is wanted anyway: CMAA2, as an off-by-default "Edge smoothing" (cheapest, measured safe in motion
  and with Sharp scaling).
- Images (game-derived, kept privately outside the repository): g4/look/cmp-field-hero, cmp-field-tree,
  cmp-temple-left, cmp-temple-character, cmp-temple-door, temple-densest-720, temple-diagonal-6x, diffmap-720-*.

**The removal, verified** [M] (the source after the experiment, 2026-11-30 -- 243273f's tree; RTX 3070, offscreen, the test
installation rebuilt from it):
- The source is identical to 16365d7's outside docs/. The native library holds no SMAA or CMAA2 code or text, and the
  download no SMAA or CMAA2 licence; the licence audit regenerates unchanged.
- Gameplay GPU totals, uncapped: 1.16 / 1.21 / 1.40 / 2.46 ms at 720p / 1080p / 1440p / 4K, against 1.17 / 1.21 / 1.40
  / 2.50 before G4. No "aa" section exists. A leftover `DOTHEROES_AA=cmaa2` in the environment does nothing (no line
  in the game's log; 1.18 ms at 720p and 2.59 ms at 4K, the difference in the scene's draws, which vary by 0.12 ms
  between 4K runs).
- G2: the launcher's Depth of field, Scaling and Texture filtering by controller, the settings tabs, and the in-game
  strength (100% 1.28, 50% 3.65, 0% 6.92) PASS. G5: the in-game texture filtering (no pipeline built in play) PASS.
  G3 offscreen: the 1:1 copy at native resolution (no scaled presents), the area filter from 4K into 1080p, Sharp and
  Smooth at 2x: as before. The settings unit tests (25, 1 skipped) PASS.
- G1 (tests/dof_highres_check.py, v1.01): the stripes exactly as G1 measured them (1080p 0.49 / 1.06, 1440p 0.70 /
  1.03, 4K 1.61 / 2.01), the in-focus detail within 1.3%, every 1440p and 4K item PASS.
  - **The 1080p focus-edge item is unreliable** (not a regression): across five runs the copy changes it by -3.6,
    -1.5, -4.4, -2.5 and -2.7% against a 3% limit (G1's own runs: -2.0 and -1.8%), so it fails about one run in three.
    The same runs repeated agree within 0.6%; the change is real and steady. Inside the region it is the blurred
    background's: the water behind the trees -7.2% and the blurred stairs -3.2% (the stripes #19 removed), the trees'
    interiors -1.6%. The test is unchanged pending the owner's decision.

## 19. G6a results: the shadow maps' detail (2026-11-30; kept as Standard/High, section 23)

**What was built** (first as the experimental `DOTHEROES_SHADOW_SCALE=1|2|4`; x4 left out by the owner, section 23):
- The game draws its shadow map into a 1024x1024 depth target with no colour (a depth-only pass). Today it follows the
  rendering resolution like every full-size target: 1024 at 720p, 1536 at 1080p, 2048 at 1440p, 3072 at 4K.
- The switch draws the depth-only square targets at max(the rendering resolution's scale, the factor) of the game's
  size: 2048 or 4096 at 720p. Nothing else changes. The game's own shadow programs sample it in normalised
  coordinates. The viewport, scissor and depth bias's slope already follow a target's own scale (M11.2f).
- The report lists the shadow maps made (`native shadow_maps x2: 2048x2048 (game 1024x1024)`).
- The shadow map's clear (a surface with no colour) takes the same rule as its draws, so it is made once: no image
  replaced at x1, x2 or x4. Its memory: +12 MB at x2, +60 MB at x4.

**Image** [M] (RTX 3070, 720p, the castle front, presented stills; 4K reduced to 720p by G3's area filter as the
reference):
- At x1 the hero's and the trees' shadows have stair-steps along their outlines, two to three screen pixels each: the
  shadow map's texels. At x2 they are mostly gone; at x4 the outlines follow the voxels' shapes, as in the 4K
  reference. The shadows stay hard-edged, as the game draws them: only their outline's accuracy changes.
- The tree shadows' error against the reference (mean, 5 strips x 3 stills; two stills of one run differ by 0.8-1.0):
  x1 4.80, x2 4.08 (-15%), x4 3.97 (-17%). Most of what remains is the grass's detail, which only the 4K reference
  resolves.
- The first temple's first room: no difference (no shadow in view).

**Cost, RTX 3070, gameplay** [M] (uncapped, ~7,000 frames each; the GPU's total a frame):

| | x1 (as today) | x2 | x4 |
|---|---|---|---|
| 1280x720 | 1.17 ms (1024) | 1.17 ms (2048) | 1.21 ms (4096) |
| 1920x1080 | 1.25 ms (1536) | 1.25 ms (2048) | 1.31 ms (4096) |
| 2560x1440 | 1.41 ms (2048) | 1.40 ms (2048) | 1.52 ms (4096) |

- x4's cost is in the scene's draws (the depth-only pass at 16 times the pixels).
- **Vega 8** [M] (the Linux instance, 8dfd564, v1.00 release configuration, RADV; the frame's GPU time against x1):

  | | x1 | x2 | x4 |
  |---|---|---|---|
  | 1280x720 | 8.82 ms | +0.36 ms | +2.78 ms |
  | 1920x1080 | 12.88 ms | +0.50 ms | +3.27 ms (16.2 ms: the edge of 60 fps) |
  | 2560x1440 | 18.19 ms | -0.06 ms (2048 already) | +2.92 ms |

  No image replaced in any run. x4 costs 25-70 times the RTX 3070's here.
- **Assessment:** x2 removes most of the shadow-map steps for nothing measurable on the RTX 3070 and 0.4-0.5 ms on the
  Vega 8; x4 adds little more to the picture (the trees' error 4.08 -> 3.97) for about 3 ms on the Vega 8.
- Images (game-derived, kept privately outside the repository): g6/look/cmp-field-hero-720, cmp-field-trees-720,
  f720-diff-s1-s4-x8.

## 20. The branch's acceptance with every new option at its default (2026-11-30, 634cee2)

Run offscreen on this PC (RTX 3070), as the release qualification runs them:
- **The map sweep** (tests/map_sweep.py; the test installation's v1.00 build and its shader preparation, against the
  accepted baseline): 166 of 166 maps arrived; no pipeline met unprepared; no translation compiled in play; music on
  every map. The one draw not rendered is the known B-007 (D_8_2's arrival), as before.
- **The RPCS3 reference scenes** (tests/rpcs3_reference.py; a development build of 634cee2 over the v1.00 lift, D24):
  the dungeon door, the entry hall, the corridor, the king's close-up and the editor -- all five within the accepted
  figures.
- So the branch's defaults (G1's area copy above scale 1, the depth of field at 100%, G3's present stage, the game's
  own texture filtering, the shadow maps as the rendering resolution makes them) leave the accepted rendering as it was.

## 21. G1's focus-edge test reworked (2026-11-30; the owner approved the rework)

The 1080p focus-edge item of tests/dof_highres_check.py was unreliable (section 18): its region mixed the trees in focus
with the animated water behind them, whose blur is what the copy corrects. Reworked, with the G1 correction and the
rendering unchanged; at each size (1080p, 1440p and 4K by default):
- **The trees in focus:** their interiors only, within 3% of without the copy.
- **The ground from the hero's feet down the screen**, static (two 720p runs agree within 0.04 levels), in focus at
  the top and blurred at the bottom: the transition as the game draws it, judged against its own 720p frame.
  - Its in-focus rows (380-440): within 3% of without the copy.
  - Its transition rows (440-560), area-reduced to 720p: at most 0.90 as far from the 720p frame as without the copy
    (G1's own ratio for the stripes).
  - Each 30-row band of the transition: no further from 720p than without the copy (0.2 levels' allowance). A halo or
    a shifted blur in one band shows here.
  - The stripes along the transition and the blur (rows 440-710; the row-to-row variation of that difference): at most
    0.90 of without. Without the copy, rows alternate between matching 720p and stripes 2.6-3.7 levels off at 4K.
- **The water and the stairs behind the trees:** reported, not judged (the water animates differently in each run:
  -0.5 to -7.5% between two runs of the same build).
- **A self-check** on each run: the same items on the frames with injected faults, each of which must be caught -- the
  in-focus area softened by a 0.6-pixel blur (caught by the trees and the in-focus ground: -9 to -49%), a 4-level halo
  band in the transition (at 1080p and 1440p by the transition and its bands, at 4K by the bands), the stripes put
  back (the frames without the copy: by the transition and the stripes).
- The in-focus detail (the hero and the ground around) and the foreground's stripes are unchanged.

Two runs of the reworked check on 634cee2 [M]: 43 PASS, 0 FAIL each, the ground's figures identical between them:

| with / without the copy | 1080p | 1440p | 4K |
|---|---|---|---|
| the trees in focus (within 3%) | 3.825 / 3.846 | 4.713 / 4.754 | 7.460 / 7.436 |
| the ground in focus (within 3%) | 1.837 / 1.832 | 2.743 / 2.743 | 3.551 / 3.542 |
| the transition's distance from 720p (at most 0.90) | 0.72 / 1.30 | 0.81 / 1.27 | 1.21 / 1.87 |
| its four bands, with the copy (without) | 1.15 (1.56), 0.65 (1.36), 0.62 (1.44), 0.45 (0.84) | 1.41 (1.70), 0.71 (1.40), 0.59 (1.20), 0.51 (0.79) | 1.61 (2.42), 1.17 (1.58), 0.98 (1.97), 1.06 (1.53) |
| the stripes along it (at most 0.90) | 0.20 / 0.39 | 0.25 / 0.35 | 0.24 / 0.59 |

## 22. G6b results: ambient occlusion, a prototype (2026-11-30; kept as an Off/On setting, section 23)

**What was built** (`DOTHEROES_AO=<strength %>`, read at start; 0, the default, makes, tracks and draws nothing; no
launcher setting):
- Once a frame, on the scene's colour target (the frame-size target most of the frame's depth-tested draws went to),
  right before the first post-effects draw that samples it. The scene is complete then; the depth of field, bloom and
  the final composite come after, and the HUD after them (never touched).
- Three passes of ours (HLSL through the existing translator, like G2's and G3's):
  1. the occlusion from the scene's depth, at half resolution (`DOTHEROES_AO_HALF=0`: full): positions rebuilt from
     the depth (1/(1-z), proportional to the distance for this game's perspective depth) and a field of view; the
     normal from the flatter neighbour on each axis (no halo at silhouettes); 12 samples on a spiral within 0.10 of the
     screen's height, each occluding by its angle above the surface, fading with its distance and its depth
     difference;
  2. a depth-aware blur, both directions;
  3. the scene's RGB multiplied by it, upscaled by depth (the four nearest half-size values weighted by their depth's
     likeness): the alpha, the game's depth-of-field factor, untouched.
- **The field of view, measured:** in a voxel world, walls stand at 90 degrees to floors. Rebuilt from the AO pass's
  own depth at 10-65 degrees, the first temple's walls do at 30 (87% of wall pixels within 5 degrees of 90; 15-42% at
  every other value); the house agrees (30-35). Outdoors (the castle front, Field_5) no value fits cleanly (trees,
  water and terrain defeat the floor/wall clustering, and the fields may use another camera): 30 is the default, an
  approximation outdoors. The radius and bias were chosen from 0.04-0.12 and 0.10-0.25 on four scenes.
- Development switches: `DOTHEROES_AO_FOV`, `_RADIUS`, `_BIAS`, `_SAMPLES`, `_VIEW=1` (the occlusion alone),
  `_PAIRS=<n>` (each `touch aopair.on`: the next n frames' scene before and after the occlusion, and its term). Its
  GPU time is passtime's "ao" section.

**Image** [M] (RTX 3070, 720p; eight scenes -- outdoors the castle front, Field_1's ledges, Field_5's walls and stairs,
Field_2's trees; indoors the first temple's room, a house with furniture and a villager, a pillared hall, the castle
hall; the same frame before and after the occlusion, the scene before the post-effects; half resolution):

| | conservative (50%) | strong (150%) |
|---|---|---|
| the darkest 1% / 5% of pixels (after/before) | 0.87-0.91 / 0.89-0.94 | 0.62-0.74 / 0.69-0.83 |
| pixels darkened over 10% | 0.5-6.8% | 12.5-37.3% |
| pixels darkened over 25% | none | 1.3-10.5% |
| the textures' detail beyond the darkening | x0.993-1.006 | x0.977-1.017 (Field_1 -2.3%) |
| residual grain on flat surfaces (of 1) | 0.0013-0.0034 | 0.0039-0.0101 |

- **What it does:** soft contact shading where surfaces meet -- the floor along the walls' and the counter's bases,
  under the beds, around the pillars' bases and the hero's feet, the walls' feet in the fields; the voxel blocks'
  seams a little darker at 150%. At the full frame's size the conservative strength is subtle; the strong one is
  visible in corners and interiors.
- **Darkening:** at 50% no pixel loses a quarter of its brightness; at 150% up to a tenth of the pixels do (the
  castle hall, the temple).
- **Halos:** none seen at 2x. The measure flagged the pillared hall (the background side of silhouettes 1.8x the mean
  darkening): the crops show the pillars' own lower shafts and the floor at their bases, real contact shading. At
  150% the castle front's object rims darken (0.095 against a 0.051 mean): the outline tendency of screen-space
  occlusion, faint at 1x.
- **Movement** (60 consecutive walking frames each, 150%; the second temporal difference after/before): the castle
  front x0.971, the temple x0.991 -- no flicker added; the largest change it made to a pixel 55-68 levels.
- **Half against full resolution** (150%): the same darkening (the darkest 1% within 0.03) and detail; about twice
  the residual grain (still under 1% of brightness).
- The 1080p run looks as 720p (the radius is a fraction of the screen's height).

**Cost, RTX 3070, gameplay** [M] (the AO's own GPU time, uncapped, ~7,000-12,000 frames each):

| | 720p | 1080p | 1440p | 4K |
|---|---|---|---|---|
| half resolution (the default) | 0.15 ms | 0.22 ms | 0.35 ms | 0.80 ms |
| full resolution | 0.31 ms | 0.50 ms | 0.95 ms | 2.33 ms |

- With it off, the totals are the baseline (1.17 / 1.22 / 1.41 / 2.47 ms) and no section is recorded.
- **Vega 8** [M] (the Linux instance, 8dfd564, RADV; AO's own time, and the frame's total with it; off: 8.82 / 12.88 /
  18.19 ms):

  | | 720p | 1080p | 1440p |
  |---|---|---|---|
  | half resolution | 1.54 ms (9.75) | 2.88 ms (15.62) | 5.06 ms (23.10) |
  | full resolution | 3.03 ms (10.82) | 6.52 ms (19.16) | 12.53 ms (30.79) |

  All three passes build on RADV; no run failed. At half resolution 720p and 1080p stay within 60 fps (1080p close to
  the limit); full resolution at 1080p does not. About 10-15 times the RTX 3070's figures.
- **After the AO commit, with it off:** the settings tests, the launcher's settings, the depth of field's strength,
  texture filtering and G1's reworked check (43/43) PASS.
- Images (game-derived, kept privately outside the repository): g6/look/ao-<scene>-sheet-aoh (off, 50%, 150%, the
  occlusion alone), ao-crop-pillars, ao-crop-castle, ao-crop-hall, aotune-*-grid, aocal-darkening.

## 23. G6: Shadow detail and Ambient occlusion as settings (2026-12-01; the owner's decision)

**The owner's decision** (2026-12-01, after sections 19 and 22): both in beta.7, optional, the originals the defaults.
Shadow detail Standard / High (x2; x4 left out: the small further gain doesn't justify its cost); ambient occlusion
Off / On at half resolution, its strength confirmed by a 100% comparison; no strength choices exposed.

**The settings** (Settings > Graphics in the launcher, and the in-game menu's Display & Graphics, both live; saved in
the installation's settings; reachable by controller):

| Setting (key) | Choices | Default | What it does |
|---|---|---|---|
| Shadow detail (`DOTHEROES_SHADOW_DETAIL`) | Standard, High | Standard: as the original | High: the shadow maps at max(the rendering resolution's scale, 2) of the game's size (2048 at 720p and 1080p) |
| Ambient occlusion (`DOTHEROES_SHADOW_OCCLUSION`) | Off, On | Off: as the original | On: section 22's occlusion at half resolution, 100% |

- The ambient occlusion's key sorts after Shadow detail's on purpose: the launcher lists a tab's settings in their
  keys' order (its JSON objects are maps), and `DOTHEROES_AO` came first on the Graphics tab, above Display mode. A
  percentage in the key (development) still sets the strength; `DOTHEROES_AO_HALF`, `_RADIUS`, `_FOV`, `_BIAS`,
  `_SAMPLES`, `_VIEW` and `_PAIRS` stay development switches. The development `DOTHEROES_SHADOW_SCALE` is gone.
- **Live switching:** the in-game menu calls the renderer (dotheroes_set_shadow_detail, dotheroes_set_ambient_occlusion).
  A shadow map of the other scale is retired at its next use (destroyed once no batch in flight uses it) and made
  again, its clear included. The occlusion's two images are made at its first use and retired at the first
  post-effects draw after it is turned off; its pipelines are made once, at the first use (none when it is never on).
- **The help text states the cost**, from the Vega 8: High shadows about 0.5 ms a frame on integrated graphics
  (Steam Deck class), nothing measurable on a desktop card; ambient occlusion about 1.5 ms at 1280 x 720 and 3 ms at
  1920 x 1080 there, about 0.2 ms on a desktop card.

**The 100% comparison** [M] (the eight scenes of section 22 at 720p, half resolution; the same frame before and after,
the scene before the post-effects):

| | 50% | **100% (On)** | 150% |
|---|---|---|---|
| the darkest 1% of pixels (after/before) | 0.87-0.91 | **0.74-0.82** | 0.62-0.74 |
| pixels darkened over 10% | 0.5-6.8% | **6.7-27.9%** | 12.5-37.3% |
| pixels darkened over 25% | none | **0-1.1%** | 1.3-10.5% |
| the textures' detail beyond the darkening | x0.993-1.006 | **x0.985-1.011** | x0.977-1.017 |

At 100% the contact shading reaches nearly as much of the picture as at 150% but almost never darkens heavily: the
middle ground. Images (game-derived, kept privately): g6/look/ao100-<scene>-sheet (off / 50% / 100% / 150%),
ao100-crop-house, -temple, -pillars, -field5.

**The cost** [M] (gameplay; the frame's GPU time unless stated):

| | RTX 3070, 720p / 1080p / 1440p / 4K | Vega 8 (the Linux instance), 720p / 1080p / 1440p |
|---|---|---|
| defaults (Standard, Off) | 1.18 / 1.22 / 1.40 / 2.49 ms (the baseline; no ao section) | 8.82 / 12.88 / 18.19 ms |
| Shadow detail High | +0 / +0 / +0 ms (section 19); 4K: none (its map is 3072 already, the same image) | +0.36 / +0.50 / -0.06 ms (1440p is 2048 already) |
| Ambient occlusion On (its own time) | 0.15 / 0.22 / 0.35 / 0.80 ms | 1.54 / 2.88 / 5.06 ms |

- On the Vega 8 at 60 fps (16.7 ms): 720p takes both (8.82 + 0.36 + 1.54 = 10.7 ms); at 1080p ambient occlusion is
  close to the limit (15.6 ms with it, about 16.3 ms with both); 1440p is over the budget on that GPU whatever the settings.

**Verified** [M] (RTX 3070, the test installation, offscreen):
- **The launcher by controller** (tests/launcher_dof_setting.py, at 1280x800 and 1280x720): Shadow detail Standard ->
  High -> Standard and Ambient occlusion Off -> On -> Off (tests/scripts/shadow_high, shadow_standard, ao_on, ao_off
  .nav; the Ambient occlusion row found from Shadow detail's, as VSync's "On" comes first), each saved; the depth of
  field, scaling and texture filtering rows as before; the settings tabs test: PASS.
- **Live, persistent, released, with the Vulkan validation layer** (tests/shadow_ao_check.py, new; PS3RECOMP_VK_VALIDATION=1),
  on v1.01 and on v1.00 [M]: PASS on both --
  - run A from the defaults, the menu to High and On: both saved; the shadow maps made at 1024 and 2048, the 2048
    alive at the end; the occlusion drawn (145-148 frames, none failed), its two images alive; the static ground
    changed by 0.90-0.95 levels; the HUD's text identical;
  - run B from the saved High and On (the game's log shows both at its start): the menu to Standard and Off, both
    saved; the 2048 shadow map released, the 1024 alone alive; the occlusion drawn before the switch (267-269 frames),
    its two images released, none alive; the static ground back to run A's start within 0.06-0.10 levels; the HUD's
    text identical;
  - both runs: no validation error (the layer active: its known warning for the depth-only shadow pass).
- **The earlier stages** (v1.01, and v1.00 for the first two): the depth of field's strength, texture filtering, and
  G1's reworked check (43/43): PASS. The settings unit tests (25, 1 skipped): PASS.
- **The defaults cost nothing:** the gameplay totals above at the baseline, the shadow maps as before (1024, 1536,
  2048, 3072), no ao section.
- **The map sweep at the defaults** (6c5e003, the installation's v1.00 build): 166 of 166 maps arrived; no pipeline
  met unprepared; no translation compiled in play; music on every map; B-007's known draw only -- as at 9facbfd.
- **The RPCS3 reference scenes at the defaults** (a development build of 6c5e003 over the v1.00 lift, D24): the
  dungeon door, the corridor, the king's close-up and the editor within the accepted figures at the first run. The
  entry hall was within them on its third: its first two stopped the hero 0.22 and 0.33 units short of the reference's
  camera (-47.42 and -47.53 against -47.2; the drive's walk has a 0.25-unit tolerance), and the floor's reflection
  and the frame then differ wholesale (74% of the combined buffer). At the reference's camera (-47.20, as at 9facbfd)
  it is within. The scene's drive, not the rendering.
- **The entry hall's placement made exact** (the owner, 2026-12-01; tests only, no gameplay or rendering change):
  - tests/scenarios/rpcs3ref_entry_hall.drive keeps its walk (it sets the hero's facing: up and to the right, as in
    RPCS3's capture) and then places him at (16.4, -47.2) with the developer state's `place`, as the corridor's drive
    does; the camera follows his z (its x is held at the hall's edge, 14.4);
  - tests/rpcs3_reference.py compares no scene whose camera is more than 0.02 off its reference's: it reports "camera
    off the reference by (dx, dz): the scene's placement, not the rendering -- not compared" instead of an image
    difference (checked with a run faked 0.30 short);
  - a development build of 2690fae: the entry hall 5 of 5 at the reference's camera (14.40, -47.20) and within the
    accepted figures; the dungeon door, the corridor, the king's close-up and the editor at their cameras exactly and
    within.

## 24. HDR preparation: the display's capability reported (2026-12-01; section 8's beta.7 part)

beta.8 adds HDR output (docs/M13_PLAN.md section 2); beta.7 contributes the present stage it plugs into (G3, section 16)
and the report of what the display offers, with no visible change:
- **ps3recomp patch 0180** (libs/video/rsx_vulkan_backend.c): with a window, VK_EXT_swapchain_colorspace is enabled when
  the Vulkan loader has it, so the surface lists the colour spaces it offers beyond sRGB. When the swapchain is made,
  one line in the game's log, the display's availability apart from the game's output: `[RSX vulkan] the display's HDR
  capability: HDR10 (ST 2084) available|not available, scRGB (extended linear sRGB) available|not available -- the
  game's output: SDR in sRGB, HDR output not used (N surface format(s), format/colour space: ...)`.
- **Nothing presented changes:** the swapchain's format is chosen as before -- an 8-bit UNORM format in the sRGB colour
  space first; an HDR or extended colour space is only reported. Offscreen there is no surface: no line.
- The patch series: 180 patches, applied cleanly to the pinned revision in a fresh clone (the backend identical to the
  working copy). beta7-graphics has its own runtime working copy (build/ps3recomp-b7g, branch beta7-graphics of the
  runtime's repository), so beta.6's builds keep theirs.
- **Verified offscreen** [M]: the test installation rebuilt with it (the package's runtime holds the patch); the
  castle front's still drive ran, no Vulkan error, and no report line (no surface offscreen, as intended).
- **Verified on the display** [M] (the owner's approval, 2026-12-01: the desktop guard for 5 minutes, revoked at once;
  a 1280x720 window on this PC's main display (RTX 3070); the Khronos validation layer on):
  - the line: `HDR10 (ST 2084) available, scRGB (extended linear sRGB) available -- the game's output: SDR in sRGB,
    HDR output not used (7 surface format(s), format/colour space: 44/0 50/0 37/0 43/0 97/1000104002 64/1000104008
    64/0)`; the swapchain format 44 (B8G8R8A8_UNORM) in colour space 0 (sRGB nonlinear), as before;
  - **the same seven surface formats as the Vulkan SDK's vulkaninfo** lists for the RTX 3070's Win32 surface, in the
    same order: B8G8R8A8_UNORM, B8G8R8A8_SRGB, R8G8B8A8_UNORM, R8G8B8A8_SRGB in sRGB; R16G16B16A16_SFLOAT in extended
    linear sRGB (scRGB); A2B10G10R10_UNORM_PACK32 in HDR10 (ST 2084) and in sRGB;
  - **Windows' own state** (DisplayConfigGetDeviceInfo's advanced colour, before and after): both displays (one
    1920x1080 at 143.98 Hz, the other 1920x1080 at 74.97 Hz) support HDR, with HDR **off**, 8 bits per channel, colour
    encoding RGB -- unchanged by the run. So the driver offers the HDR colour spaces while Windows' HDR is off: beta.8's
    HDR output will need Windows' own state as well (its advanced colour enabled), not the surface's list alone;
  - the castle front rendered normally (frames captured), 0 validation errors (10 warnings: the layer's known one for
    the depth-only shadow pass), the drive done in 52 s; no display setting changed (the window mode, 1280x720).
  - The first attempt was ended by the desktop guard at 3.5 s (the game's window covered by another window: it was not
    kept on top); the report line was already written. The retry kept the window on top.
