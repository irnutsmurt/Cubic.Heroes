# beta.7 HDR

The owner's order (2026-12-03): HDR development on its own branch (`beta7-hdr`, from the beta7 integration), H0
measurements first, then H1 native HDR10/scRGB output; SDR stays the default with no visual change when HDR is off;
proper HDR output, not an SDR image put into an HDR swapchain; H2 (highlights above paper white) kept separate for the
owner's review after H1; automatic Windows HDR switching a later follow-up. The design is docs/M13_PLAN.md section 2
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

## 2. H1: HDR output, SDR-matched (implemented; the owner's on-screen check to come)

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
- **Still to do for H1:** **the owner's on-screen check with Windows' HDR switched on** for the main display: the game
  against the SDR second display, the shadows not washed out, the brightness setting. A cosmetic log wording: the
  display capability report (patch 0180, before H1) still says "HDR output not used" just before HDR output starts.

**Acceptance** (docs/M13_PLAN.md section 7, M13.2, with the measure refined): the offscreen decode of the HDR output
equals SDR-match (delta E ITP under 1, every HDR10 code within one); HDR10 and scRGB agree; switching HDR on or off
never builds a game pipeline (the encode's are our own two); at most 0.2 ms on the RTX 3070 at 4K; with HDR off the
frame is unchanged; the owner's on-screen check on the HDR display.
