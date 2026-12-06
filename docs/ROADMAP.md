# Roadmap

## Released

- **The first native Linux release** -- an **AppImage** and a **tarball** for x86-64, in 0.2.0-beta.3
  ([LINUX_PACKAGING.md](LINUX_PACKAGING.md)).
- **Updates installed by the launcher itself** on Windows and Linux, with rollback of the launcher and recovery of an
  interrupted update, and Linux's update check fixed -- in 0.2.0-beta.4.
- **0.2.0-beta.5**: more disc formats (an ISO rebuilt from the disc's folder), every game file checked against the
  verified game's manifest, and a hardened extraction; the launcher's five pages and Settings tabs; Steam library
  artwork; optional RecompLauncher support (launching and settings), alongside the standalone launcher; the slowdown
  in debris-heavy scenes ([#2](https://github.com/irnutsmurt/Cubic.Heroes/issues/2)) measured on Windows and Linux.
- **0.2.0-beta.6** (released 2026-11-28,
  [release page](https://github.com/irnutsmurt/Cubic.Heroes/releases/tag/v0.2.0-beta.6)):
  - **The official v1.01 update -- complete:** optional, downloaded from Sony or taken from the player's own copy and
    checked byte for byte, installed and played alongside v1.00, which stays fully supported; switching between the
    two at any time ([OFFICIAL_UPDATE.md](OFFICIAL_UPDATE.md)).
  - **One install, one run:** the game version and the shaders chosen before installing; v1.01 installed in one run
    with one build.
  - **A simpler installation:** the game program's keys found by themselves -- beside the ISO, in any common form, or
    where they were found before -- or downloaded automatically and checked; the player's own keys or RPCS3 under
    Advanced; the disc's folder chosen in the launcher ([#6](https://github.com/irnutsmurt/Cubic.Heroes/issues/6)).
    Cubic.Heroes still includes no keys.
  - **The character library and the Character Store:** the editor's heroes, character files and PS3 characters (with
    the player's own key) imported, exported and installed in the game; community characters from the official
    characters repository, among them 352 recovered from the 2010 Hall of Heroes
    ([CHARACTERS.md](CHARACTERS.md), [CHARACTER_STORE.md](CHARACTER_STORE.md)).
  - **Native physics optimizations** for debris-heavy scenes ([#2](https://github.com/irnutsmurt/Cubic.Heroes/issues/2),
    kept open for feedback and measurements); **ledge drops above 30 fps**
    ([#15](https://github.com/irnutsmurt/Cubic.Heroes/issues/15)); the album's snapshots can be left again
    ([#10](https://github.com/irnutsmurt/Cubic.Heroes/issues/10)); a disabled Install explains itself
    ([#13](https://github.com/irnutsmurt/Cubic.Heroes/issues/13)).
- **0.2.0-beta.7** (released 2026-12-06,
  [release page](https://github.com/irnutsmurt/Cubic.Heroes/releases/tag/v0.2.0-beta.7)):
  - **HDR, optional and off by default** ([BETA7_HDR.md](BETA7_HDR.md)): a real HDR signal encoded by Cubic.Heroes --
    HDR10 where the display and driver offer it, otherwise scRGB -- with ordinary scenes as they look in SDR at the
    brightness you choose (H1), and **HDR highlights** (H2; Medium by default) that let the game's own brightest light,
    such as the sun on the water, fire pillars and fireballs, go above that brightness, taken from the game's own
    high-range rendering.
  - **Windows' HDR switched automatically:** turned on for the game's display when HDR is on in the game and the
    display can show it, and put back when the game ends, when HDR is turned off, when the window moves to another
    display, and after a crash or a forced close; a display already in HDR, and a change made in Windows' settings,
    are left alone.
  - **Graphics settings**, the defaults keeping the original look ([BETA7_GRAPHICS_REVIEW.md](BETA7_GRAPHICS_REVIEW.md)):
    depth of field strength from 100% down to off ([#18](https://github.com/irnutsmurt/Cubic.Heroes/issues/18));
    smooth or sharp scaling, and real supersampling when the rendering resolution is above the window's; anisotropic
    texture filtering; shadow detail; ambient occlusion. The depth of field's stripes at high rendering resolutions
    ([#19](https://github.com/irnutsmurt/Cubic.Heroes/issues/19)) are more than halved at 1080p and fainter at 1440p
    and 4K, but not all gone: the issue stays open.
  - **Bosses at high frame rates:** every boss runs its gameplay at the original's 30 updates a second at any frame
    rate -- the third temple's guardian and the last parts of the final boss joined beta.6's gates -- after an audit
    of gameplay timing at 30, 60, 120 and 144 fps on v1.00 and v1.01 ([BETA7_TIMING.md](BETA7_TIMING.md)).
  - **Fixes:** the Flame and Aqua Temples' light, water and lava drawn right again
    ([#20](https://github.com/irnutsmurt/Cubic.Heroes/issues/20), [ISSUE20_INVESTIGATION.md](ISSUE20_INVESTIGATION.md));
    the Linux launcher no longer closes at start-up where the graphics driver or the X server refuses its first OpenGL
    request ([#22](https://github.com/irnutsmurt/Cubic.Heroes/issues/22)).

## Planned, not yet available

- **0.2.0-beta.8:** its scope has not been decided yet. Candidates from this roadmap and the open issues -- none of
  them promised for beta.8 until it is planned and approved:
  - **Depth of field at high resolutions** ([#19](https://github.com/irnutsmurt/Cubic.Heroes/issues/19)): the stripes
    that remain.
  - **Debris performance** ([#2](https://github.com/irnutsmurt/Cubic.Heroes/issues/2)): further work decided from
    feedback and more measurements.
  - **The console window that flashes on Windows** after an update or the launcher's removal (a fix is planned).
  - **Completing the gameplay validation** -- the rows still open in the matrix, v1.01's play among them, and what
    testers report.
- **Later:**
  - **Optional ray tracing** (GPUs with hardware ray tracing).
  - **The Japanese and European versions** of the game.
  - **Encrypted PS3 character saves** ([#8](https://github.com/irnutsmurt/Cubic.Heroes/issues/8)): a separate
    compatibility task, not yet resolved.
  - **Steam Deck** testing and compatibility.
  - **Further Linux compatibility** -- NVIDIA and Intel GPUs, more distributions and desktops, HDR on Linux displays
    (so far checked without an HDR display), and the AMD rendering differences in the known issues.
