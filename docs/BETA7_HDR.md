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
- **Still to measure: the same with Windows HDR on** (the colour space G2084/P2020, the real SDR white level, the
  surface's list), which needs Windows' HDR switched on for the main display -- the owner's system setting, in the
  on-screen session that checks H1.
- **Linux:** the Linux instance's capability matrix (KDE Plasma on Wayland, Mesa, the Vega 8's SDR panel) is its part
  (docs/M13_PLAN.md 2.3).

## 2. H1: HDR output, SDR-matched (in progress)

**What H1 is:** a real HDR10 (PQ, BT.2020) or scRGB signal, encoded by us. The game's finished picture is decoded from
its gamma 2.2 to linear light, placed at a calibrated paper white, converted from BT.709 to BT.2020 and PQ-encoded
(HDR10) or divided by 80 nits (scRGB), with HDR metadata; HDR is offered only when Windows says HDR is on for the
window's display. No naive copy of 8-bit values into an HDR swapchain (that shows the picture dim or washed out).
Brightness above paper white is H2's.

**Where:** the runtime's window present (ps3recomp's Vulkan backend, a new patch). Today it blits the 8-bit frame and
composes our overlays into an sRGB swapchain. In HDR mode the frame and the overlays are composed into an 8-bit image
first, exactly as today, and one encode pass of our own writes the HDR swapchain from it. With HDR off the present
path is unchanged.

**Acceptance** (docs/M13_PLAN.md section 7, M13.2): the offscreen decode of the HDR output equals the SDR frame within
one 8-bit step; HDR10 and scRGB agree; switching HDR on or off never builds a game pipeline; at most 0.2 ms on the RTX
3070 at 4K; with HDR off the frame is unchanged; the owner's on-screen check on the HDR display (matching SDR, no
washed-out shadows).
