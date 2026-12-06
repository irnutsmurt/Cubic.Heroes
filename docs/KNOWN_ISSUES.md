# Known issues

Every known issue of the current beta, 0.2.0-beta.7. The [README](../README.md#known-issues) lists the main ones; what
has been tested, and on what: [TESTING_STATUS.md](TESTING_STATUS.md).

## Performance and graphics

- **Debris-heavy scenes can still slow down on lower-power CPUs** (defeating many enemies at once, cutting bushes and
  grass): [#2](https://github.com/irnutsmurt/Cubic.Heroes/issues/2) stays open.
- **Depth of field at high rendering resolutions**: above 720p the blurred background showed wide stripes; beta.7
  draws it from a properly filtered copy of the frame, and the stripes are more than halved at 1080p and fainter at
  1440p and 4K, but not all gone: [#19](https://github.com/irnutsmurt/Cubic.Heroes/issues/19) stays open.
- **Depth of field at 0%** shows the distant water's sparkles sharp (and HDR highlights make them brighter): that's the
  blur removed, not a change to the water. 100% is the original look.
- **Ambient occlusion is costly on integrated graphics** (about 3 ms a frame at 1080p on a Ryzen laptop's Vega 8,
  close to the 60 fps budget); it's compiled the first time it's turned on, so a short pause is possible then.

## HDR

- **On Linux, HDR follows what the display declares**, not the desktop's own HDR switch: a display whose HDR the
  desktop has turned off still gets an HDR signal (the desktop converts it). HDR on Linux was checked by its output and
  logs; there was no HDR display on the Linux test machine.
- **The game's album photos and the in-game menu's background stay SDR**; text or a menu over a highlight shows it at
  normal brightness.
- **HDR highlights cost about 0.5-1 ms a frame on integrated graphics** (Off costs nothing).

## The game

- **v1.01 has been played less than v1.00:** every map visited, the first three temples' bosses, a river fight and the
  update's own changes checked; the rest of the game not yet played through on v1.01. Reports are welcome.
- **B-011**: a hang was seen once in the priest's arena, 13 minutes into a long fight; not reproduced in more than two
  hours of the same fight since. If the game freezes, Diagnostics > Export Logs collects the hang report.
- **B-007**: one effect frame is missing when arriving at the castle battle's arena (cosmetic).
- The **minigames** run, but none has yet been played to its end in testing.
- The **extra Block Defense stage** is drawn pink in play; not yet compared with the original.
- The **purple spell** works only at its puzzle places, as on the original; two of its three places are still to be
  tested.
- The keyboard has no right stick: the camera's prompts keep a stick's picture there.
- The editor's own world, New Game+'s carry-over, the side quests and the consumables are not yet fully tested.

## Installing and updating

- **A copied installation folder** can stop updates, repairs and going back to an earlier build ("game is in the
  way"). It happens when the folder is copied in a way that turns its `game` link into a plain folder. See
  [The installation was copied](TROUBLESHOOTING.md#the-installation-was-copied-game-is-in-the-way) for how to
  check and recover safely.
- **Coming from beta.2 or beta.3 takes one manual step**: their launchers can't install updates (and beta.3's can't
  reach the update server on Linux), so the current version is installed by hand once
  ([UPDATING.md](UPDATING.md#from-beta2-or-beta3-once-by-hand)); updates install themselves after that.
- **An update waits for the game to close**: the launcher doesn't install one while the game is running.
- **Windows: a console window flashes for about two seconds** after the launcher installs an update or removes itself:
  its helper waiting a moment, then deleting its own temporary copy. Nothing to do; a fix is planned.
- **An AppImage in a folder you can't write to** (`/opt`, for example) can't update itself: the launcher says so
  before downloading anything; download the new AppImage from the releases page instead.
- **RecompLauncher's "Start With" list** (the ⋯ beside Play) shows every program in the Cubic.Heroes folder; use Play,
  or `CubicHeroes` in that list.

## Linux

- Without FUSE, use the tarball: an AppImage started with `--appimage-extract-and-run` leaves its extracted copy in
  `$TMPDIR` (normally `/tmp`) until it is deleted or the machine restarts.
- On Wayland, exclusive fullscreen behaves as borderless fullscreen (the compositor owns the display mode).
- On AMD graphics a few shadows and floor reflections differ slightly from the reference captures (faint; nothing
  missing or misplaced); being investigated.

## Steam Deck

The launcher's controller navigation was tested at 1280x800 and 1280x720 on Windows and Linux with a scripted
controller, not on Steam Deck hardware. On SteamOS the Linux packages are the ones to use; reports are very welcome.

## Reporting a bug

Use the [issue forms](https://github.com/irnutsmurt/Cubic.Heroes/issues/new/choose) -- gameplay, rendering, crashes and
hangs, performance, installation and the launcher, hardware -- and attach the launcher's **Diagnostics > Export Logs**
zip (review it first; it removes your name and paths). **Never attach game files, keys, save files or personal
information.**
