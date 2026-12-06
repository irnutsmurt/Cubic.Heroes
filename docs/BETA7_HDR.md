# beta.7 HDR

The owner's order (2026-12-03): HDR development on its own branch (`beta7-hdr`, from the beta7 integration), H0
measurements first, then H1 native HDR10/scRGB output; SDR stays the default with no visual change when HDR is off;
proper HDR output, not an SDR image put into an HDR swapchain; H2 (highlights above paper white) kept separate for the
owner's review after H1; automatic Windows HDR switching a later follow-up (in beta.7 since: section 4, the owner's
decision of 2026-12-05). The design is docs/M13_PLAN.md section 2
(the M13 research plan), brought up to date for beta.7. [M] measured, [C] read in the code, [D] from earlier documents.

## 1. H0: measurements (no visible change)

Taken 2026-12-03 on the Windows PC (RTX 3070) with a development build of `beta7-hdr` at its start (the beta7
integration, 7ee7d5b), v1.00, offscreen. The frames were described with `DOTHEROES_ASP_DESCRIBE_FRAME` (every draw:
target, format, programs, blending, textures) at the title movie, the title screen, the overworld with its HUD, the
game's own menu, an area change and a dungeon (temple 1's boss room). The game's translated programs and their
constants were read on this machine only; nothing of them is in the repository.

### 1.1 The display buffer and what draws into it [M]

- **Two display buffers**, 8-bit ARGB (local memory 0x00000000 and 0x00398000), flipped in turn.
- **In play, the post-effects end in one draw:** the final composite, one opaque full-screen draw from the FP16
  post-effects targets into the display buffer.
- **After it, only the HUD and the game's menus:** 35-36 draws a frame in play, 238 with the game's menu open; all
  with ordinary alpha blending (source alpha / one minus source alpha, add), two fragment programs (textured and
  plain).
- **Area changes and the menu's dim** have no full-screen quad after the composite: the composite itself darkens and
  desaturates (its colour matrix, constants the game patches each frame) [M, D: docs/NATIVE_R2.md].
- **The title screen and the title movie** have no composite at all: the game draws the video frame (an opaque quad)
  and the title's art (alpha blended) straight into the 8-bit display buffer.
- **The depth pre-pass** that runs before the scene targets the other display buffer's address with colour writes
  off: no colour reaches the display buffer from it.

### 1.2 The composite's arithmetic [M]

Three variants of the composite's program were seen: in the overworld (also during the area change), with the game's
menu open, and in a dungeon. Each does, per pixel:

1. the scene's FP16 value times an exposure;
2. a tone curve, exactly `1 - e^(-x)` per channel;
3. the glare and bloom terms combined in "screen" fashion (`t + (1 - t) * g`, clamped);
4. a 3x3 colour matrix with offsets, clamped to 0..1 (in the overworld: darker by about a fifth, slightly more
   saturated; with the menu open: strongly darkened and desaturated);
5. an encode by a pure power, no piecewise sRGB curve.

**The encode's exponent is 1/2.2 in the overworld and the menu, but not everywhere:** the dungeon's variant uses a
lighter exponent (about 1/1.44), a higher exposure, a slight black offset in its matrix and a small noise texture --
the game's own look for that area, baked into the 8-bit picture.

**For H1** this settles the decode: the 8-bit display buffer is meant for a display with a pure gamma 2.2 response in
every area (a TV showed it that way whatever the composite did), so H1 decodes it with `pow(v, 2.2)`, never the
piecewise sRGB curve. **For H2** (later): an HDR composite of our own has to reproduce each variant from that frame's
own constants, the dungeon's exponent included.

### 1.3 The pipelines that draw into the display buffer [M]

The shipped pass profiles (config/pipeline_profiles.txt) hold 80 entries with an 8-bit RGBA target, standing for 72
recorded pipelines; they include the depth pre-pass's (colour writes off). That is the upper bound of the FP16
display-buffer variants H2's design (c) would add, to prepare beside the 8-bit ones. H1 adds none: it works on the
finished 8-bit picture at present.

### 1.4 The display, as Windows reports it [M]

From DXGI (`IDXGIOutput6::GetDesc1`) and DisplayConfig (advanced colour, SDR white level), Windows HDR off:

| Display | Colour space | Advanced colour | Bits a channel | Min / peak / full-frame (EDID) | SDR white level |
|---|---|---|---|---|---|
| main, 1920x1080 at 144 Hz | G22/P709 (SDR) | supported, off | 8 | 0.01 / 1499 / 799 nits | 80 nits (Windows' value while HDR is off) |
| second, 1080x1920 at 75 Hz | G22/P709 (SDR) | supported, off | 8 | 0.5 / 270 / 270 nits | 80 nits |

- With Windows HDR off the Vulkan surface still lists HDR10 and scRGB on this PC [M, patch 0180's report], so whether
  HDR is on is taken from Windows (DXGI's colour space), never from the surface's list.
- **With Windows HDR on** for the main display (switched on 2026-12-03 at the owner's word, through DisplayConfig's
  advanced-colour switch -- Settings > Display > Use HDR) [M]: colour space **G2084/P2020**, advanced colour enabled,
  **10 bits a channel**, **SDR white level 240 nits** (the owner's "SDR content brightness": the paper white "Match
  Windows" gives); the range as before (0.01 / 1499 / 799 nits). The second display stays SDR (G22/P709, 80 nits).
- **Linux:** the Linux instance's capability matrix (KDE Plasma on Wayland, Mesa, the Vega 8's SDR panel) is its part
  (docs/M13_PLAN.md 2.3).

## 2. H1: HDR output, SDR-matched (accepted by the owner, 2026-12-03)

**What H1 is:** a real HDR10 (PQ, BT.2020) or scRGB signal, encoded by us. The game's finished picture is decoded from
its gamma 2.2 to linear light, placed at a calibrated paper white, converted from BT.709 to BT.2020 and PQ-encoded
(HDR10) or divided by 80 nits (scRGB), with HDR metadata; HDR is used only when Windows says HDR is on for the
window's display. No naive copy of 8-bit values into an HDR swapchain (that shows the picture dim or washed out).
Brightness above the paper white is H2's.

### 2.1 How [C]

- **The runtime's window present** (ps3recomp patch 0182). Asked for HDR, the next swapchain takes an HDR10 pair the
  surface offers as a colour attachment (A2B10G10R10 in ST 2084), else scRGB (RGBA16F, extended linear sRGB), else stays
  SDR. The game's frame and our overlays (the menu, the frame-rate readout, the save screens, messages) are composed
  into an 8-bit image exactly as an SDR swapchain image gets them; one encode pass of ours (a full-screen triangle,
  `rsx_vk_hdr_encode.frag`, embedded SPIR-V) writes the swapchain from it. `VK_EXT_hdr_metadata` where the device has
  it: BT.709 primaries (the picture's), the display's range, content light levels at the paper white. **With HDR off
  none of it is made**: the swapchain, its usage and the present are as before.
- **Where HDR is on** (patch 0183). Windows: DXGI (`IDXGIOutput6::GetDesc1`, dxgi.dll loaded when asked) for the
  display the window is mostly on -- its colour space G2084/P2020 means Windows' HDR is on -- and DisplayConfig's SDR
  white level. HDR "On" with Windows' HDR off for that display gives SDR (said once in the log). While "On", the
  system is asked again every 2 s and after the window moves or changes display: Windows' HDR switched, or the window
  dragged to another display, is followed. Elsewhere the surface's list decides (Linux's paths are the Linux
  instance's part).
- **The paper white:** "Match Windows" (the default) takes Windows' "SDR content brightness" for that display, so the
  game matches the desktop; or a chosen value, 100-400 nits. Live.
- **The settings** (Display): **HDR** Off (default) / On (when Windows HDR is on), and **HDR brightness** Match
  Windows / 100 / 150 / 203 / 250 / 300 / 400 nits -- in the launcher and the in-game menu, both live in play.
- **Development:** `PS3RECOMP_VK_HDR=on|hdr10|scrgb|off` and `PS3RECOMP_VK_HDR_PAPER` override; `PS3RECOMP_VK_HDR_TEST`
  encodes every nth frame offscreen with the same pass and writes it beside its 8-bit picture (the check below).

### 2.2 Checks so far [M] (2026-12-03, Windows, RTX 3070, a development build of beta7-hdr, v1.00)

- **The encode, offscreen** (tests/hdr_encode_check.py on 109 frames -- the title movie, the title screen, the
  overworld with its HUD, the game's menu -- 54 in HDR10 and 55 in scRGB, paper white 203 nits). For each pixel the
  light an SDR display at the paper white shows for the 8-bit value is compared with the light the encoded value
  stands for, by ITU-R BT.2124's colour difference (delta E ITP; 1 = just noticeable):
  - **scRGB: largest delta E ITP 0.068** -- equal to SDR-match;
  - **HDR10: largest 0.936, every code value within one of the published formulas'** (BT.2087, ST 2084) -- the
    format's own 10-bit steps, which PQ puts just under one just-noticeable difference;
  - **nothing above the paper white** (brightest 203 nits);
  - the 8-bit round trip is reported as information only: gamma 2.2's slope is infinite at zero, so a channel meant
    to be 0 beside a saturated one (pure red's green, a fraction of a nit after HDR10's 10-bit step and the BT.2020
    matrix) reads as several 8-bit steps though no one can see it -- the ideal code values do the same.
- **The window's path, on screen** (three short windowed runs with the Khronos validation layer, logs only, the owner
  away): forced HDR10 gives an A2B10G10R10 / ST 2084 swapchain, forced scRGB an RGBA16F / extended-linear one, and
  HDR "On" with Windows' HDR off stays SDR with its log line. The validation layer reports nothing from the HDR path
  (the same warnings in all three runs, SDR included, from the game's translated programs). **With Windows' HDR on**
  for the main display, HDR "On" (no override): "the window's display: Windows HDR on (0-1499 nits, SDR white 240
  nits)", then an HDR10 swapchain (A2B10G10R10, ST 2084) -- the detection, the paper white "Match Windows" (240 nits)
  and the output as designed; the validation layer as before.
- **The encode's cost** (ps3recomp 0184: two GPU timestamps around the pass, the first once every earlier command is
  done; PS3RECOMP_VK_HDR_TEST_SIZE so the game renders at 720p and the GPU is otherwise idle -- at higher rendering
  resolutions the native renderer's own queue overlaps the pass and the timestamps measure elapsed time, not its cost).
  Means of 30 encodes, about 100 readings each; the low cluster (full clocks) and the median (a lightly loaded offscreen
  run lets the GPU lower its clocks now and then):

  | Output | HDR10 | scRGB |
  |---|---|---|
  | 1920x1080 | 0.040 ms (median 0.07) | 0.034 ms (median 0.06) |
  | 2560x1440 | 0.067 ms (median 0.10) | 0.053 ms (median 0.10) |
  | 3840x2160 | 0.144 ms (median 0.21) | 0.109 ms (median 0.15) |

  HDR10 at 4K is at the RTX 3070's memory bandwidth for the pass (66 MB read and written: 0.147 ms at 448 GB/s). The
  encode is the whole of HDR's extra cost: the frame's blit and the overlays go into the compose image instead of the
  swapchain's image, as many bytes as before.
- **The HDR-off path, read against the code before 0182** [C]: the swapchain's format and usage, the present, its
  barriers and wait stage, and the overlays' target are as before; the HDR helpers return at once. One regression was
  found and fixed: 0183 placed its window-move check (the HDR display recheck) in the window-event chain ahead of the
  windowed-mode branch, so a move no longer recorded the window's place kept for the next session, with HDR on or off;
  **patch 0185** makes it a statement of its own, the chain as before 0182 (the series applies in full, 185 patches).
  **Patch 0186** logs the HDR output's paper white at each change, so a live brightness change can be checked from
  the log.
- **The automated checks** (2026-12-03 19:20-20:26Z, Windows, a test installation of beta7-hdr with the series through
  0186, both game versions installed) [M]:
  - *SDR unchanged, the main display as for the baselines* (Windows' HDR off: G22/P709, 8 bits, 144 Hz): the unit
    tests (655, 32 skipped); the in-game Display page's live settings on v1.01 and v1.00 (shadows and ambient
    occlusion, texture filtering, depth of field's strength, depth of field at 1080p/1440p/4K) -- 8 of 8; the launcher's
    depth-of-field setting (41 of 41) and page navigation (5 of 5); **the seven RPCS3 reference scenes, windowed**
    (an SDR swapchain in format 44, as before HDR) -- all within the accepted figures; the window's place across a
    restart, moved and resized, and **moved only** (the case 0185 fixes) -- both pass.
  - *HDR, Windows' HDR back on* (G2084/P2020, 10 bits, SDR white 240 nits, as the owner had it): the window's place,
    moved only, with HDR "On" (an HDR10 swapchain, paper white 240 from Windows) -- pass; **switching live**
    (tests/hdr_live_check.py): the swapchains SDR, HDR10, SDR, HDR10, SDR as the menu switched, SDR in format 44 and
    HDR10 in format 64 (10-bit); the paper white 240 (Match Windows), each brightness step taken at once up to 400 and
    back to 240, 240 again when HDR came back on; no game pipeline built in play; no crash or hang; the menu saved its
    last values -- pass.
  - *The launcher's stepping test* failed its "presses gathered into fewer writes" condition once (9 writes for 9
    presses, all in order, none failed), at 19:46-19:50Z while the screens were asleep (below): the launcher's presses
    came slower than the worker's answers, so there was nothing to gather. Run again with the screens on, alternately on
    this installation and on beta7's (7ee7d5b's launcher, without HDR's two rows), twice each: **all four pass**, each
    6 writes for 9 presses -- as in beta7's own qualification.
  - *Not run, and why:* the map sweep, the frame-rate and boss timing checks (no game code, timing or offscreen
    rendering changed by 0182-0186: the HDR code runs only in the window's present).
  - *A lesson for on-screen batches:* with the owner away the screens had gone to sleep (Windows' display timeout);
    a windowed game with VSync then presented at about 4 fps with the GPU idle -- the same with a build without the HDR
    code -- and one reference scene (the corridor's reflection) failed on it. With the screens on, all passed. Windowed
    runs now hold a display request (and check the frame times) for their duration.
- **The owner's on-screen check** (2026-12-03, Windows' HDR on for the main display, the test installation in HDR):
  accepted -- the picture as expected on their HDR display. Still open, cosmetic: the display capability report (patch
  0180, before H1) says "HDR output not used" just before HDR output starts.

**Acceptance** (docs/M13_PLAN.md section 7, M13.2, with the measure refined): the offscreen decode of the HDR output
equals SDR-match (delta E ITP under 1, every HDR10 code within one); HDR10 and scRGB agree; switching HDR on or off
never builds a game pipeline (the encode's are our own two); at most 0.2 ms on the RTX 3070 at 4K; with HDR off the
frame is unchanged; the owner's on-screen check on the HDR display.

## 3. H2: HDR highlights (accepted by the owner, 2026-12-05; Medium the default)

The owner's order (2026-12-03, after accepting H1): highlights above the paper white from the game's own 16-bit float
data -- sunlight, fire, magic, reflections and bloom where the rendering supports them -- never by brightening the
finished 8-bit picture; the game's art direction, tone mapping and every composite variant kept, no colour, contrast,
saturation or atmosphere changed; H1's output kept as the baseline with an adjustable strength including Off; SDR
exactly as it is and at no cost with HDR off; the Flame Temple, the Flame Wand and the fireballs watched (issue #20's
glare must not come back); comparison pictures viewable on SDR screens with luminance figures; HDR10 and scRGB, live
switching, brightness, menus, HUD, movies and display changes tested; GPU cost at 1080p, 1440p and 4K.

### 3.1 Where the game's highlights are [M]

A survey (2026-12-03, offscreen, v1.00; the composite's inputs dumped at 19 places -- the castle front, two fields, the
castle's interior, the first temple's rooms, temple 6, the tower, the Flame Temple's entrance and two of its rooms, the
Aqua Temple's pool and second room, the Flame Temple's guardian and the last enemy -- and a census of the composite's
programs; the game's programs and figures read on this machine only):

- **Two composite structures** (by their programs' structure, constants aside): the overworld's, and one shared by every
  dungeon and temple surveyed. Both apply the per-channel tone curve 1 - 2^(-k x) to the scene's 16-bit value times an
  exposure; the dungeons' also applies a light falloff from the screen's centre before it, a slight black offset and a
  4x4 noise after its encode. The exposures seen: 1.3 (overworld), 1.15 and 3.37 (dungeons).
- **The 8-bit picture is almost never clipped**: 0.07-0.75 % of the pixels at 250 or above in any channel, the HUD's
  white text included. The composite's colour matrix leaves white at about 0.8-0.87, so the game *compresses* its
  highlights (the tone curve) rather than clipping them: the 16-bit data holds the detail the 8-bit picture lost.
- **The tone curve's input, x** (in the curve's natural units: t = 1 - e^(-x)), its largest channel, per area: the
  castle front and fields -- 99 % of the pixels under 1.0-1.4, the brightest 4.4-5.7 (glints on water, the sun on the
  moat), 0.3 % over 2; the castle's interior -- 0.1 % over 2; the dark dungeons (temple 1, temple 6, the tower) --
  nothing over 2 (their lamps are small and the falloff darkens the edges); **the Flame Temple** -- 3-10 % over 2, up
  to 9-12 (lava, the fire pillar); the Aqua Temple's second room -- 4 % over 2, up to 6.6; the Flame Temple's guardian
  -- 0.4 % over 2, its fireballs up to 12.4.

### 3.2 How [C]

**Not the M13 plan's (c)** (an FP16 display buffer, the HUD's pipelines made again in FP16): that is 72 or more game
pipelines more to prepare, a change of the preparation's profiles and manifest, and a second path for every HUD draw.
H2 leaves the game's frame, its composite and its 8-bit picture exactly as they are and adds three steps of its own
(port/native/render/ppfx_render.cpp, ps3recomp patch 0187):

1. **The capture, right after the final composite** (the post-effects draw into the frame's 8-bit target that samples a
   16-bit float one). The composite is drawn once more -- the same vertices, constants and textures -- by a variant of
   its own program, made on the player's machine from the translated program and stopped at its tone curve
   (hl_transform: the line saturating 1 - e into a register whose red, green and blue each came from an exp2, the
   constant there 1.0; exactly one such line, or no highlights for that composite). The variant returns the scene's
   luminance in the curve's own units -- Rec. 709's weights of -ln(2^(-x)) of the three channels -- into a 16-bit
   float image: **each variant's own exposure, falloff and slopes**, whatever they are, and nothing of the game's
   program in our source. The composite's 8-bit picture is copied beside it (the snapshot).
   - *Luminance, not the largest channel:* with the largest channel, a lava-lit red room (its red channel compressed,
     its light moderate) was brightened by 10-20 % over 9-12 % of the frame, its atmosphere changed; with luminance it
     is untouched (0.2 % of its pixels, its mean light unchanged) while fire, glints and the sun keep theirs.
2. **The gain, at the present** (the HUD drawn by then), one pass of ours at the frame's size: below **the knee, x =
   1.5**, the gain is exactly 1 (t(1.5) = 0.78: the castle front's brightest diffuse surfaces lie under it); above, the
   game's own curve given headroom P -- P(1 - e^(-x/P)), blended in smoothly (smoothstep) between x 1.5 and 4 -- over
   the game's 1 - e^(-x): **one factor for the pixel's three channels**, so the game's colours, its colour matrix, its
   per-variant encode and its noise stay as they are; P = 1 is exactly H1. Only where the finished picture is still the
   composite's (nothing drawn over it since), or that picture uniformly darkened (a fade, a dark translucent panel:
   the highlights dimmed with it); elsewhere -- the HUD, text, icons, menus, the dialogue boxes -- 1.
3. **The encode** (ps3recomp 0187): the runtime multiplies the frame's picture, decoded to linear light, by the gain
   (the map at the frame's source size, sampled as the frame was scaled), inside the frame's place only and never under
   the host's own overlays (the in-game menu, the frame-rate readout, the save screens, messages); then BT.2020 and PQ
   (HDR10) or scRGB as in H1. The metadata's content light level is the paper white times the highest gain.

**The setting:** Display > **HDR highlights** -- Off (as SDR: exactly H1's output), Low, Medium (the default), High;
the highest gain P 1.6, 2.2, 3.0 (never above the display's reported peak over the paper white); live in the launcher
and the in-game menu. **HDR off, or Off:** none of the above is made or run -- the frame, the composite, the present and
the SDR swapchain as before 0187; the encode as H1's. Our pipelines: the gain pass (one), and one variant a composite
program, made on a thread of their own at first need -- until one is ready its frames show no highlights (never a
stall; no game pipeline is built).

**Development:** DOTHEROES_HDR_CENSUS=<file> (each composite program's units and constants), DOTHEROES_HDR_HIGHLIGHTS
(off, low, medium, high: the setting), DOTHEROES_HDR_HIGHLIGHTS_TEST=flat (the highest gain wherever it may apply: the
mask test), DOTHEROES_HDR_HIGHLIGHTS_REPEAT=<n> (timing); the HDR test's captures on a trigger
(PS3RECOMP_VK_HDR_TEST=<mode>:<path>:0, `touch hdrtest.trigger`).

### 3.3 Checks [M] (2026-12-03, Windows, RTX 3070, development builds of beta7-hdr, v1.00 unless said)

- **Colour and gain, offscreen** (tests/hdr_encode_check.py on the 20 captures of tests/scripts/hdr_scenes.drive,
  scRGB, paper white 240 nits): **PASS at Medium and at High** -- every pixel the SDR light times one factor (largest
  delta E ITP 0.37 against the SDR light so scaled: the game's colours kept), the factors 1.00-2.17 at Medium (its
  highest 2.2) and 1.00-2.76 at High (3.0), nothing above the paper white times the highest; the captures without
  highlights equal H1 (delta E ITP 0.07).
- **Where the gain may apply** (tests/hdr_mask_check.py, DOTHEROES_HDR_HIGHLIGHTS_TEST=flat; the castle front, the
  game's menu open, its map open, an area change): **PASS** -- all or nothing (0.00 % between); the HUD's text, icons,
  outlines and minimap excluded (4.7 % of the plain scene), the menu's text, icons and outlines too; dark translucent
  panels (the HUD's boxes, the menu's panels) keep the gain, the highlights dimmed with what is under them.
- **The scenes** (tests/hdr_compare.py; paper white 240 nits; H1's brightest is the paper white -- its white text):

  | Scene | H2 brightest, Medium / High | brightened (Medium) | above the paper white | mean light, H1 -> H2 |
  |---|---|---|---|---|
  | castle front | 371 / 452 nits | 0.38 % | 0.07 % | 58.5 -> 58.6 |
  | the Flame Wand's fireball, castle front | 386 / 464 nits | 0.97 % | 0.28 % | 60.7 -> 61.1 |
  | Field 5 (water) | 393 / 480 nits | 0.39 % | 0.21 % | 44.7 -> 45.0 |
  | castle interior | 341 / 380 nits | 0.08 % | 0.01 % | 60.5 -> 60.5 |
  | temple 1, a lamp-lit room; temple 1's second map | -- | 0 % | 0 % | unchanged |
  | **Flame Temple entrance (issue #20's fire pillar)** | 409 / 529 nits | 2.5 % | 1.1 % | 10.3 -> 12.3 |
  | Flame Temple, two lava rooms | 240 / 240 nits | 0.3-0.5 % | 0 % | unchanged |
  | Aqua Temple pool / second room | 240 / 240 nits | 0 / 0.18 % | 0 % | unchanged |
  | the Flame Temple's guardian (fireballs) | 376-397 / 459 nits | 0.07-0.36 % | 0.04-0.24 % | +1-3 % |
  | the last enemy | 240-249 / 241 nits | 0.5-1.0 % | 0.01 % or less | +0.5 % or less |

  **Issue #20:** the fire pillar itself is the brightest thing in the game (1.7x the paper white at Medium, 2.2x at
  High, 2.5 % of the frame); its glare and the halo around it are not brightened (they are the composite's glare
  term, outside the tone input), and the lava rooms -- 9-12 % of their frames brightened when the largest channel
  decided -- are untouched with luminance. The Flame Wand's cast in the dark dungeon did not happen in the drive (the
  hero still in the room's arrival event): the wand is covered by the castle front's two casts.
- **On screen, Windows' HDR on** (the H2 test installation, v1.01; 2026-12-03 23:03-23:10Z): **HDR10 switched live**
  (tests/hdr_live_check.py): the swapchains SDR, HDR10, SDR, HDR10, SDR as in H1; **the highlights stepped in the
  in-game menu -- Low, Off, Low, Medium, High, Medium -- each drawn at once**, off and on with HDR; 1,765 frames
  presented with the gain; no game pipeline built in play -- PASS. **scRGB** (--scrgb): every swapchain scRGB
  (RGBA16F), the same steps, 3,221 frames with the gain -- PASS. **The window across displays**
  (tests/hdr_display_move_check.py): dragged from the HDR display to the SDR one and back -- the display reported on,
  off, on, the swapchains HDR10, SDR, HDR10, the highlights on, off, on; a clean exit -- PASS. (A first run stepped all
  six levels in one visit of the menu: each was applied, but the game is paused while the menu is open, so only the
  last was ever drawn -- the drive now makes each step a visit of its own.)
- **The 166-map sweep with the highlights on** (v1.00's development build, the offscreen HDR path, Medium; the composite
  census over every map): **166 of 166 maps arrived**, each where the baseline has it; every composite met was one of
  the two structures and **the transform found its tone curve in all of them** (no composite left without highlights);
  the highlights' gain on every frame with a composite. v1.01: its composite program is byte for byte v1.00's (the
  same program in beta.6's and beta.7's v1.01 installations); the development build of v1.01 does not boot in the
  development harness (v1.00's disc files), so v1.01 is covered by the on-screen checks and the installed runs.
- **v1.01, on the installed game** (the H2 test installation of 57663dc, v1.01 active; tests/scripts/hdr_scenes.drive
  in installed mode, the composite census; Medium and High): v1.01's composite programs are v1.00's four, byte for byte
  (the overworld's and the dungeons' three constant sets); **both structures transformed, none left without
  highlights**, the gain on every frame with a composite; tests/hdr_encode_check.py **PASS at Medium and High** (largest
  delta E ITP 0.37; gains 1.00-2.17 and 1.00-2.95); the Flame Temple's entrance 412 nits at Medium, its guardian's
  fireballs 395, the dark dungeons and the Aqua Temple as in H1.
- **On screen, the final installation** (57663dc, Windows' HDR on, 2026-12-04 01:46-01:52Z): HDR10 switched live with
  the highlights stepped, scRGB, the window across the HDR and SDR displays -- PASS. The first HDR10 run after the
  installation lost the menu's first press (its first opening, cold); the same check run again passed whole, and the
  drive now gives that first visit more time.
- **SDR unchanged** (the H2 development build, HDR off; offscreen, the display untouched): **the seven RPCS3 reference
  scenes all within the accepted figures**; the unit tests 655 OK (32 skipped). With HDR off the H2 code does nothing:
  the capture and the gain return at once, the runtime's present is H1's (itself SDR's when HDR is out).
- **On Linux** (the Linux instance, W-REQ-60, 2026-12-04: v1.00, RADV on the Ryzen 5 5500U's Vega 8, Mesa 26.2.7, KDE
  Plasma 6.8.2 on Wayland; its panel is SDR-only, so HDR output cannot be judged there by eye -- a hardware limit, not
  a failed test): **SDR unchanged** -- the 20 scenes of hdr_scenes.drive, HDR off, against beta7's own build (static
  scenes 0.00-0.02 of 255 apart; animated ones no further apart than two runs of one build; nothing of H2 run) --
  PASS; **the highlights path on Mesa/RADV** (the offscreen HDR test, scRGB, Medium): tests/hdr_encode_check.py PASS on
  20 of 20 captures in two runs (largest delta E ITP 0.36), every composite transformed, gains up to 2.16 in the Flame
  Temple; **the Vega 8's cost**, below. Two defects found there, fixed by ps3recomp 0188 (section 3.5): the Linux build
  (0183's SDL_syswm.h) and HDR on a native Wayland surface of an SDR-only panel. **0188 confirmed on Linux** (W-REQ-61,
  2026-12-04 01:59Z, from the 57663dc bundle): it builds without the Linux instance's local fix; the runtime's ctest
  rsx_hdr_edid passes; HDR "On" on the SDR-only panel gives SDR under native Wayland (where the surface still offers
  HDR10 and scRGB) and under XWayland; SDR unchanged again (static scenes 0.00-0.04 of 255, nothing of H2 run). It
  found the display's reason missing from the log when the first answer is "off" -- fixed in 0188 since (section 3.5).
  One difference left open, not H2's: the castle front, the fields and the castle's interior had no pixel past the knee
  on RADV where Windows and RPCS3 have 0.4-0.5 % (RPCS3's scene target over GDB: brightest x 4.26; Windows 4.28); the
  same composite is transformed a few seconds later (the Flame Wand's fireball), so the capture works there -- the
  scene's own 16-bit values or the two test installs' settings differ (not compared: the owner ended Linux's H2 work
  with W-REQ-61). A "[spu_workload] ... async task dispatch ... DROPPED" line in every Linux run, the baseline's too,
  predates H2 and is kept apart.
- **GPU cost** (RTX 3070; offscreen, so the GPU idles at low clocks and each pass's own timestamps include latency):
  the capture and gain passes recorded 21 times a frame against once (DOTHEROES_HDR_HIGHLIGHTS_REPEAT), the difference
  over 20 -- by their own timestamps / by the busy frame's total:

  | Rendering | castle front | Flame Temple entrance |
  |---|---|---|
  | 1920x1080 | 0.16 ms / no change measurable | 0.13 / 0.09 ms |
  | 2560x1440 | 0.16 ms / no change measurable | 0.14 ms / no change measurable |
  | 3840x2160 | 0.30 / 0.16 ms | 0.29 / 0.19 ms |

  The encode with a gain map costs what H1's does (its full-clock readings 0.040, 0.068, 0.146 ms at 1080p, 1440p, 4K
  output, with and without a map). With HDR off, or the highlights Off, nothing runs.

  **The Vega 8** (Linux; the same method, the busy frame's total within 0.01-0.13 ms of it): the castle front 0.505 ms
  at 1280x720 and 1.07 ms at 1920x1080, the Flame Temple's entrance 0.508 and 1.06 ms -- about 6 % of the castle
  front's GPU frame at 720p (7.9 ms) and 8 % at 1080p (13.6 ms). On such a machine the Flame entrance at 1080p is
  already 18.9 ms without it: the highlights Off (or HDR off) cost nothing there. The passes are memory-bound (about
  22 bytes a pixel: the scene read, the snapshot copy, the gain); Low and High cost what Medium does.

### 3.4 The water's glints (the owner's question, 2026-12-03) [M]

The owner found the castle front's water glints excessively bright, with HDR on and off. The same moat compared at
the same spawn and camera (the castle-front save; the moat's band of the frame, 1280 x 95 pixels; the water animates,
so six frames a run, two for RPCS3):

| | mean light | 99th percentile | 99.9th | pixels with every channel 200 or more |
|---|---|---|---|---|
| **RPCS3** (v1.00; its display buffers read over GDB) | 0.271 | 0.703 | 0.772 | **3.6 %** |
| beta.6 (released, v1.01) | 0.274 | 0.711 | 0.775 | 4.2 % |
| **beta.7, HDR off, default settings** (v1.00; two runs) | 0.266 | 0.688 | 0.768 | **3.0 %** |
| beta.7, 16x anisotropic filtering | 0.270 | 0.710 | 0.781 | 4.1 % |
| beta.7, **depth of field 0** | 0.248 | 0.781 | 0.797 | 6.4 % |
| beta.7, both (the owner's settings; the installation's own run: 7.9 %) | 0.253 | 0.788 | 0.797 | 7.2 % |

(linear light of the 8-bit picture decoded with gamma 2.2; 0.8 is the composite's white.) **At default settings the
glints are the original's**, in beta.6 and in beta.7 with HDR off -- no renderer difference, nothing from the HDR work.
The original blurs the distant moat with its depth of field; with the depth of field off (beta.7's setting, #18) the
water's sparkle texture is drawn sharp -- twice the bright pixels, and the game's own glare makes larger blooms from
them; 16x filtering adds a little. HDR at Medium then lifts the glints that cross its knee: on the moat at default
settings the 99th percentile goes from 166 to 175 nits (1.8 % of the band brightened, the brightest 361); with the
owner's settings from 188 to 336 nits (5.0 % brightened, the brightest 396). RPCS3's own window showed the scene far
brighter than its display buffer (48 % of the band at 200 or more): a picture of RPCS3's window is not a reference.

Confirmed on the build the owner played (2026-12-04; the H2 test installation, package 57663dc, v1.01, HDR off, the
same moat; the settings given to the run, the installation's own file unchanged): default settings 0.266 / 0.709 /
0.780, **3.8 %** -- between RPCS3 and beta.6; the owner's settings (depth of field 0, 16x filtering) 0.243 / 0.781 /
0.797, **6.5 %**. The finding stands: with HDR off the glints are the original's at default settings, and the depth
of field at 0 is what sharpens them.

### 3.5 Off Windows: ps3recomp 0188 [C, M]

- **The Linux build:** 0183 included SDL_syswm.h at the top of rsx_vulkan_backend.c; off Windows that header pulls in
  the X11 and Wayland headers, which the Linux toolchain does not carry, and the build stopped ("X11/Xlib.h not found",
  the Linux instance). Its only use -- the window's HWND -- is Windows'; 0188 includes it in the Windows block. The
  backend compiled for x86_64-linux-gnu against build/deps/linux's SDL2 headers fails before 0188 exactly as on Linux
  and compiles after it; the Linux instance confirmed its own build (W-REQ-61).
- **HDR "On" off Windows:** Windows says whether HDR is on for the window's display (DXGI). Elsewhere H1 let the
  surface's format list decide -- but KDE's native Wayland surfaces list HDR10 and scRGB on an SDR-only laptop panel
  (the Linux instance: an HDR10 swapchain on its SDR panel, KWin mapping it back to SDR). The reliable answer is the
  compositor's own (Wayland's colour-management protocol: the output's preferred image description); reading it needs
  a Wayland protocol client of our own, a new build dependency not taken here. 0188 decides conservatively:
  - inside **gamescope** (GAMESCOPE_WAYLAND_DISPLAY, or XDG_CURRENT_DESKTOP gamescope): HDR on -- its WSI layer offers
    HDR formats only while its own output is HDR, so the surface's list decides, as before;
  - else the **display's EDID** (/sys/class/drm, the connected connectors): HDR on only where the display declares
    SMPTE ST 2084 in its CTA-861 HDR static metadata block (rsx_hdr_edid.h; the runtime's unit test
    tests/test_rsx_hdr_edid.c on synthetic EDIDs) -- the window's display when SDL's display name names its connector
    or its EDID's monitor name, every connected display otherwise; that display's desired peak luminance its peak (the
    highlights' headroom); the paper white 203 nits (no system SDR white level);
  - **no EDID readable** (another system, a sandbox): SDR.
  The log says which, at the first query and at each change: "the window's display: HDR on|off (<why>)" (W-REQ-61
  found it unsaid when the first answer was "off" -- the state starts at off -- fixed since; that change is in the
  non-Windows branch only, compiled here for Linux, not run on Linux again). **The limitation:** a display that can show HDR but
  whose HDR the compositor has switched off still gets HDR10 (the compositor maps it to SDR); a sandbox without
  /sys/class/drm gets SDR. Windows is unchanged.
- **The setting's wording:** "On (when Windows HDR is on)" on Windows, "On (on an HDR display)" elsewhere (on Windows
  since section 4: "On (turns Windows HDR on)").
- **The capability report** (0180) says what the surface offers ("the display's surface offers HDR10 ...: yes"), no
  longer "HDR output not used" just before HDR output starts.

### 3.6 For the owner's review

**Default:** HDR highlights **Medium** (the owner's decision; High is not the default).

**Known limitations:**
- The highlights' strength sets the headroom of the brightest highlights only; the knee is fixed (x 1.5): scenes with
  little above it (the dark dungeons, the Aqua Temple) look as in H1 at any strength.
- A HUD element, menu text or a dialogue box over a highlight shows it at SDR brightness there; a dark translucent
  panel dims the highlight with the rest (by design: the game's own blending decides).
- The depth of field set to 0 (beta.7's setting) shows the distant water's glints sharp, and the highlights lift them
  (3.4): the original look is the depth of field at 100.
- Off Windows, HDR follows the display's EDID, not the compositor's switch (3.5); no HDR display on the Linux test
  machine, so HDR output on Linux is checked by its encode and logs, not by eye.
- The cost on an integrated GPU (Vega 8: 0.5 ms at 720p, 1.1 ms at 1080p) -- Off costs nothing.
- The game's own album photos and the in-game menu's background stay SDR (they read the 8-bit picture).
- Automatic Windows HDR switching: a separate follow-up (the owner's order) -- done for beta.7 since, section 4.

### 3.7 Status

Implemented and checked on beta7-hdr; merged into beta7 on the owner's approval (2026-12-05) for the beta.7
candidate; nothing merged into main, nothing published. The owner played the test build; Medium stays the
default. The owner's remaining question, the water glints
with HDR off, is answered in 3.4 (faithful at default settings, confirmed on the played build). The Linux instance's
part (SDR unchanged, Mesa/RADV, the Vega 8's cost, 0188's build and detection) is complete; HDR display validation on
Linux is unavailable on its SDR-only hardware, not a failed test.

## 4. Automatic Windows HDR (the owner's decision, 2026-12-05; ps3recomp 0189)

The owner's requirements: with HDR on in Cubic.Heroes, Windows' HDR switched on for the HDR-capable display the game
is on, a display already in HDR left alone, everything the game switched put back when it ends -- after a crash or a
forced end too, without another launch -- the window's move between displays followed, a change the player makes in
Windows' settings while the game runs never overwritten, a graceful fallback to SDR, Windows only, no administrator
rights, external utilities or services; the setting's descriptions updated; H1/H2 output and Medium unchanged. The
narrow exception to docs/PC_EXPERIENCE.md's "the monitor's mode is never changed" is the owner's approval.

### 4.1 How [C]

- **The rules** (libs/video/rsx_hdr_switch.h, platform-free; the runtime's unit test tests/test_rsx_hdr_switch.c runs
  them on a fake display layer: 16 scenarios):
  - the game's HDR on and the window on a display: its Windows HDR read; off and the display able to show HDR --
    switched on, and the display noted as the game's; already on -- left alone (never the game's);
  - a display of the game's is switched back off when the game's HDR is turned off, when the window has moved to
    another display (after it stayed there 1.5 s: a window dragged across is not switched at every step), and when
    the game ends; a switch back that fails is tried again (3 times);
  - a display of the game's seen off while the game runs -- the player switched it off in Windows' settings -- is no
    longer the game's and is not switched on again in this session until the game's HDR is turned off and on; seen
    off again after it was switched on and confirmed, the same. A display switched on but not seen on within 6 s, or
    a display Windows refuses to switch: SDR, said once in the log;
  - a display that cannot show HDR (its monitor's Windows HDR support, DisplayConfig's
    GET_ADVANCED_COLOR_INFO_2 where Windows has it, else GET_ADVANCED_COLOR_INFO without wide-colour-only displays):
    nothing switched, SDR.
- **Windows' side** (libs/video/rsx_hdr_switch_win.c): every DisplayConfig query and switch runs on a thread of its
  own, never on the window's thread (a display change takes Windows a second or two); the window's message pump only
  says where the window is and whether the game's HDR is on. The display is found from the window (MonitorFromWindow),
  its DisplayConfig path from the GDI name, and it is known by its monitor's device path. The switch is
  DisplayConfigSetDeviceInfo: SET_HDR_STATE on Windows 11 24H2 and later, else SET_ADVANCED_COLOR_STATE -- the same
  switch as Settings > Display > Use HDR; no administrator rights. When Windows' HDR changes, the output looks again
  at once (H1's swapchain rebuild).
- **The record** (`<install>/config/hdr-switch.txt`): the displays the game has switched on, written before each
  switch and removed when nothing is the game's; the game's process id and start time.
- **The watchdog** for a crash or a forced end: the game's own program, `dotheroes.exe --hdr-watch`, started by a
  short-lived `--hdr-watch-start` so that it is outside the game's process tree (a `taskkill /T` of the game does not
  end it) and out of the game's job where Windows allows it. It waits on the game's process; when the game is gone it
  reads the record and puts back what is still the game's -- within a second of the end -- then removes the record
  and ends (`<install>/logs/hdr-watch.log`). It holds a named mutex while it runs; the game starts another if it ends
  early. With no watchdog running, the game does not switch. The one case it cannot cover: another program that
  starts the game inside a job object no process may leave, and ends the whole job -- the game and its watchdog
  together; the next start of the game puts it back then (below). Cubic.Heroes' launcher's Play starts the game
  outside any job; `CubicHeroes --play` (RecompLauncher's, Heroic's, Steam's way) puts it in a job of its own, so that
  the game ends with CubicHeroes, and that job lets a process that asks leave it (JOB_OBJECT_LIMIT_BREAKAWAY_OK, since
  the candidate after 50cc643): the watchdog leaves it.
- **The game's own end:** a normal exit (the in-game Quit, the window closed) puts back what it switched before the
  process ends -- the window hidden first, a few seconds at most; whatever is left the watchdog finishes. An earlier
  session's record found at a start (a power loss, the watchdog stopped too) is put back then.
- **Off:** DOTHEROES_HDR off, a hidden or absent window (the offscreen tests), PS3RECOMP_VK_HDR_AUTO=0 (opt out), or a
  game started outside an installation (no record path): nothing switched. Off Windows the code builds to nothing.
- **The settings' descriptions:** the launcher's and the in-game menu's HDR "On" says "On (turns Windows HDR on)" on
  Windows; the setting's help (config/settings_schema.json) says what is switched and put back. Linux unchanged.

### 4.2 Checks [M]

- **The rules:** the runtime's unit test (ctest `rsx_hdr_switch`, 16 scenarios: switched on and back at the end,
  already on, the player's off, off then on, the game's HDR off and on, moved to an SDR display and back, dragged
  across, moved to another HDR display, a refused switch, no watchdog, a switch not taking, a display unplugged, a
  refused switch back, an unknown display, HDR off from the start, the ms clock wrapping) -- PASS; three deliberate
  mistakes (no settling, no record before a switch, the player's off kept after the game's HDR off and on) each made
  it fail.
- **The Linux build:** the switch file and the backend compiled for x86_64-linux-gnu (build/deps/linux's SDL2
  headers): clean, the Windows code absent.
- **On screen** (2026-12-05 18:28-18:34Z, the owner's approval; Windows 11 24H2, RTX 3070; the main display a 1080p
  144 Hz HDR monitor, the second a portrait 75 Hz SDR monitor; a development build of this change, v1.00;
  `tests/hdr_auto_switch_check.py`, every display's Windows HDR noted first and put back after each run -- checked):
  - **start-stop, borderless, exclusive:** Windows' HDR switched on 0.9-1.1 s after the game's start, HDR10 output,
    the record and the watchdog there while the game runs; the game closed as a player closes it: back off, put back
    by the game itself (the watchdog found nothing to do), no record, no process left;
  - **already-on:** never switched, no record, still on after the game;
  - **crash** (the game's process terminated) and **tree-kill** (`taskkill /F /T`): put back by the watchdog 0.3 s
    after the game's end, no record, no process left;
  - **play-kill** (19:38-19:40Z): the game started by `CubicHeroes --play`, then CubicHeroes ended from outside (the
    game ends with its job): with 50cc643's launcher the watchdog was in that job and ended with it -- Windows' HDR
    left on, the record left (the defect, found by the requalification's CLI stage: `--play`'s job had no
    BREAKAWAY_OK); with the fixed launcher put back by the watchdog 0.4 s after CubicHeroes' end, no record, no
    process left;
  - **player-off:** switched off in Windows while the game runs: kept off, said in the log, not in the record, off
    after the game; **player-on-again** (off, then on, by the player): on after the game;
  - **move:** the window moved to the SDR display: the HDR display back off 1.8 s later, the SDR display untouched
    ("cannot show HDR: SDR"); moved back: on again 1.8 s later; off at the end;
  - **sdr-display:** started on the SDR display: nothing switched;
  - **earlier-session:** a record left by an ended session, its display on: put back 0.3 s after the next start's
    window (HDR off in that session), the record removed;
  - **menu:** HDR turned on, off, on, off in the in-game menu (tests/scripts/hdr_live.drive): Windows' HDR on, off,
    on, off with it, the output SDR -> HDR10 -> SDR -> HDR10 -> SDR;
  - no crash or hang report.
  The first full run's one failure was the test's: it looked for the record's removal the moment the display read
  off, 0.1 s before the game's switch call returned and removed it; the test waits for it now (and for the watchdog's
  log line, written likewise just after), and passes.
