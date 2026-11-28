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

## Planned, not yet available

- **0.2.0-beta.7: graphics enhancements and gameplay correctness.** These are the planned work areas, not a promise
  that every enhancement ships in one release: research and measurements decide which improvements are practical.
  - **Graphics enhancements** that modernize the game's graphics while preserving its original visual style:
    improved anti-aliasing, anisotropic texture filtering, ambient occlusion and shadow improvements, sharpening and
    appropriate scaling options, and further graphics settings where useful.
  - **Depth of field:** a strength slider, down to turning the effect off completely
    ([#18](https://github.com/irnutsmurt/Cubic.Heroes/issues/18)), and the visible artifacts at higher rendering
    resolutions investigated and corrected ([#19](https://github.com/irnutsmurt/Cubic.Heroes/issues/19)). The default
    setting keeps the original appearance; image quality and performance are tested at several resolutions.
  - **Gameplay timing and correctness:** an audit of the game systems designed around the PS3's 30 fps -- movement,
    collisions, combat, animations and scripted events -- for differences at 60, 120 or 144 fps, like the ledge drops
    fixed in beta.6. Confirmed problems are fixed with regression tests, keeping the gameplay correct at every
    supported frame rate.
- **0.2.0-beta.8: HDR**, its own major graphics milestone, with HDR10 and scRGB output. Research and architectural
  preparation may happen during beta.7.
- **Later:**
  - **Optional ray tracing** (GPUs with hardware ray tracing), not part of beta.7.
  - **The Japanese and European versions** of the game.
  - **Encrypted PS3 character saves** ([#8](https://github.com/irnutsmurt/Cubic.Heroes/issues/8)): a separate
    compatibility task, not yet resolved.
  - **Debris performance** ([#2](https://github.com/irnutsmurt/Cubic.Heroes/issues/2)): further work decided after
    feedback and more measurements on beta.6.
  - **Completing the gameplay validation** -- the rows still open in the matrix, and what testers report.
  - **Steam Deck** testing and compatibility.
  - **Further Linux compatibility** -- NVIDIA and Intel GPUs, more distributions and desktops, and the AMD rendering
    differences in the known issues.
