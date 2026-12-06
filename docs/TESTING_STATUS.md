# Testing status

What has been tested, and on what. The known issues: [KNOWN_ISSUES.md](KNOWN_ISSUES.md).

## Automated testing and actual play

Almost all of the testing below is **automated**: scripted drives that send controller or keyboard input to the
game, the developer tools (placing the hero, reaching a boss, keeping him alive in a long fight), captures checked
against reference pictures and RPCS3, and the launcher's own test modes. Most runs are offscreen; the Windows HDR
switching and the live HDR checks ran on screen on a real HDR display. "Played" in these records means played by such
a drive.

**Actual play by a person** has been limited: the owner's own checks of particular features in earlier betas (the
launcher by hand among them), and what players report in the issues. **beta.7 was not played through by hand** on
either game version, and **v1.01 has not had a complete playthrough** by any means (see below).

## 0.2.0-beta.7

The published packages were built from commit 61af29b and qualified on Windows and on Linux before publishing.
Part of the game's checks ran on the release candidate before it (cd31143); the changes made after it -- the automatic
Windows HDR switching and a launcher fix -- were then qualified on 61af29b, with the checks they could affect run
again.

**Windows** (Windows 11, an NVIDIA GeForce RTX 3070; an HDR display at 144 Hz and an SDR display at 75 Hz):

- **Both US game versions:** installation from the disc with v1.00, with v1.01 and with both, and the upgrade from
  v1.00 to v1.01 in the launcher (by the D-pad alone); the release checks
  ([RELEASE_QUALIFICATION.md](RELEASE_QUALIFICATION.md)) 16 of 16 -- a fresh installation, the game started and ended,
  the developer tools, a rebuild, rollback, a moved installation, the keys, removal -- the command line and
  RecompLauncher 21 of 21, the launcher's navigation and start-up, and the unit tests 46 of 46.
- **Updates:** the launcher updating itself from the published beta.6, and from beta.7 to a newer test version, 16 of
  16 each.
- **The map sweep:** all 166 reachable maps of v1.00 visited, every one arrived at with its sound, no shader met
  unprepared in play.
- **The bosses**, on v1.00: every boss fought to its defeat -- twelve by the common fight drive, the two krakens and the
  priest's second fight by drives that use the mechanics they need; the movies with their sound; rendering
  resolutions 1280x720 and 3840x2160 and changes while playing.
- **Graphics**, on both versions: depth of field strength, depth of field at 4K, texture filtering, shadow detail and
  ambient occlusion, each changed live; the launcher's settings at 1280x800 and 1280x720.
- **HDR:** the HDR output measured against the SDR picture offscreen on both versions (highlights at Medium); on the
  HDR display, HDR10 and scRGB switched live with every highlights level; the automatic Windows HDR switching in 13
  scenarios on v1.01 (116 checks: the game's start and end, a crash and a forced close, a display already in HDR, the
  player's own change in Windows, the window moved between the HDR and the SDR display, an SDR display) and its start,
  crash and menu on v1.00.

**Linux** (a Ryzen 5 5500U laptop with Radeon Vega 8 graphics, Mesa 26.2 RADV, KDE Plasma 6 on Wayland and X11):

- both packages built from clean, the unit tests 46 of 46, the boundary and licence audits;
- installation from the disc with v1.00 and with v1.01;
- the launcher's tests, among them the fallback when OpenGL's GLX is refused
  ([#22](https://github.com/irnutsmurt/Cubic.Heroes/issues/22)) with the tarball and the AppImage;
- the graphics checks on both versions (depth of field at 4K measured on Windows only);
- the frame-rate drives (walking, shots, sword swings) at 30, 60 and 144 fps, and the bosses at 144 fps with no
  difference flagged;
- HDR: off, nothing of it runs; on, on the laptop's SDR panel, the game stays SDR on X11 and on Wayland and says why.
  **No HDR display was available**: HDR output on Linux was checked by its encoding and logs, not on an HDR screen;
- the map sweep, 166 of 166 maps of v1.00;
- the update from beta.6 through the launcher.

**Boss timing** ([BETA7_TIMING.md](BETA7_TIMING.md)), the audit behind beta.7's boss changes, run on development builds
during beta.7's work, on both test machines: the 15 boss encounters at 30, 60, 120 and 144 fps on v1.00 and
v1.01 -- 40 seconds a fight with the hero invulnerable, the bosses' movement and attacks measured.

**After publishing:** the published files downloaded and checked against their checksums and the signed manifest;
the launchers of beta.2 to beta.6 offered beta.7; on Windows, the published beta.6's launcher downloading beta.7
from GitHub and checking its signature; on Linux, beta.6 and beta.5 updated to beta.7 with the tarball and with the
AppImage.

**v1.01** has been played less than v1.00: every map visited, the first three temples' bosses fought, a river fight
and the update's own changes checked, and the timing audit's 40-second runs of each boss; the rest of the game has not
been played through on v1.01.

## Earlier betas

**Windows**: the beta has been validated area by area on Windows 11 with an NVIDIA GPU: every reachable map visited
(166 of 167), every boss fought to its defeat (and won by the game's own mechanics where they need one), the ending
and credits, saving and loading, frame-rate independence of movement at 30, 60, 144 and 240 fps for every enemy type
and the bosses, the movies, every event the game places, the installation, updating by hand from the previous beta,
and rollback -- with automated scenarios, the developer tools and comparisons against RPCS3.

**Linux**: played and qualified on one machine, a Ryzen 5 5500U laptop with Radeon graphics (Manjaro Linux, kernel
6.18, Mesa 26.2 RADV), under KDE Plasma on Wayland and on X11 -- the installation from the disc, the shaders, play,
saves, both packages (the AppImage and the tarball), and the game started through Steam (as a non-Steam game, with the
Steam overlay and a controller) and through Heroic's Flatpak; Lutris on an earlier package of the same day. On Debian
11, Ubuntu 20.04, Ubuntu 24.04 and Fedora 41 the packages have only been started in clean containers (the launcher,
its command line, the worker and the game's own start-up checks): the game hasn't been played there.

## Not yet tested

The full matrix, with what is still `partial` or `todo`, is [M11_VALIDATION.md](M11_VALIDATION.md); the release
checks are [RELEASE_QUALIFICATION.md](RELEASE_QUALIFICATION.md). **Not every part of the game has been tested**, and
Windows 10, AMD and Intel GPUs on Windows, NVIDIA and Intel GPUs on Linux, other distributions and handhelds (the
Steam Deck among them: its controller navigation was tested at its resolutions with a scripted controller, not on the
device) have not been tested at all. HDR has been tested on one Windows PC with one HDR display, and not on an HDR
display on Linux. Reports are very welcome.
