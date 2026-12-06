# Playing Cubic.Heroes

Controls, settings, other launchers and the command line. The [README](../README.md#playing) has the short version.

## Controls

| Keyboard | PS3 |
|---|---|
| Arrows | D-pad |
| Z / X / A / S | Cross / Circle / Square / Triangle |
| Q / W | L1 / R1 |
| 1 / 2 | L2 / R2 |
| 3 / 4 | L3 / R3 |
| Enter | Start |
| Tab | Select |

Any controller SDL2 recognises works, connected or disconnected while you play; buttons and keys can be changed in the
in-game menu. **The in-game menu**: hold **L3 + R3**, or press **F1** or **Esc** -- the game pauses while it is open.
The game's own START menu is unchanged; its title menu ends with **QUIT GAME**.

## Settings

Settings are shared by the launcher and the in-game menu:

| Setting | Values |
|---|---|
| Display mode | windowed (resizable; its size and place remembered), borderless, exclusive fullscreen (your display's own mode) |
| Rendering resolution | native (default: your display's in fullscreen, the window's in a window), 1280x720 (the original), 1920x1080, 2560x1440, 3840x2160, custom -- changed while you play; independent of the display mode and the window's size; your display's own resolution is never changed |
| VSync | on / off, independent of the frame limit |
| Frame limit | 30 (the original), 60 (default), 75, 100, 120, 144, 165, 240, your display's rate, custom, unlimited |
| Volumes | master, music and effects, 0-100, and mute -- applied at once |
| Controls | your own controller buttons and keyboard keys; the button prompts (automatic, Xbox, PlayStation, Nintendo Switch, Steam, generic, keyboard and mouse); the in-game menu's shortcut |
| Performance overlay | off, the frame rate, or the frame rate and frame times |

### Graphics

In the launcher's **Settings > Graphics** and in the in-game menu, all applied while you play. The defaults keep the
original look.

| Setting | Values |
|---|---|
| Depth of field | 0-100% (default 100%, the game's own look): lower values blur the distance less, 0% not at all |
| Scaling | **Smooth** (default) or **Sharp** (whole pixels), when the game is drawn smaller than the window. A rendering resolution above the window's size is always scaled down with an area filter (real supersampling) |
| Texture filtering | **Game default** (default, as the original), or 2x, 4x, 8x or 16x anisotropic: sharper ground and walls seen at an angle |
| Shadow detail | **Standard** (default, as the original) or **High**: shadows drawn at twice the detail, for sharper outlines. No effect at 1440p and above. About 0.5 ms a frame on integrated graphics, nothing measurable on a desktop graphics card |
| Ambient occlusion | **Off** (default, as the original) or **On**: soft shading where surfaces meet -- wall bases, under furniture, around characters' feet. Meant for desktop graphics cards: about 0.2 ms a frame there, but about 1.5 ms at 1280x720 and 3 ms at 1920x1080 on integrated graphics. Prepared the first time it's turned on, so a short pause is possible then |
| HDR | **Off** (default) or **On** -- on Windows the choice reads *On (turns Windows HDR on)*, elsewhere *On (on an HDR display)*. See [HDR](#hdr) |
| HDR brightness | **Match Windows** (default: Windows' own "SDR content brightness" for the display; 203 nits on Linux), or 100, 150, 203, 250, 300 or 400 nits: how bright ordinary scenes are in HDR |
| HDR highlights | **Off (as SDR)**, **Low**, **Medium** (default) or **High**: how far the brightest parts of a scene go above that brightness |

## HDR

HDR is **off by default**; with it off nothing changes and nothing extra runs. On an HDR display, turn **HDR** on in
the launcher's Settings > Graphics or in the in-game menu; it applies at once.

- **The signal:** Cubic.Heroes encodes a real HDR signal itself -- **HDR10** where the display and the graphics driver
  offer it, otherwise **scRGB**, which the system converts for the display. Ordinary scenes look as they do in SDR, at
  the brightness set by **HDR brightness**.
- **HDR highlights:** the game's own brightest light -- the sun on the water, fire pillars, fireballs (the Flame
  Wand's included) -- can go above that brightness: Low, Medium (the default) or High set how far; Off shows exactly
  the SDR picture. The highlights are taken from the game's own high-range rendering, never by brightening the finished
  picture, so colours, contrast and atmosphere stay as the game draws them. They cost about 0.5-1 ms a frame on
  integrated graphics; Off costs nothing.
- The game's album photos and the in-game menu's background stay SDR; text or a menu over a highlight shows it at
  normal brightness.

### Windows: HDR switches itself on

With HDR on in Cubic.Heroes, the game turns Windows' HDR on for the display it's on, if that display can show HDR --
no trip to Windows' settings, and no administrator rights needed. It puts the display back:

- when the game ends, or when you turn HDR off in the game;
- when you move the window to another display (once it has stayed there a moment); the new display is turned on if it
  can show HDR;
- after a crash or a forced close: a small helper -- the game's own program, started with it -- puts the display back
  within about a second, without starting the game again. If even the helper was stopped (a power cut, for example),
  the next start of the game puts it back.

A display that was already in HDR is left as it is, and if you change Windows' HDR yourself while the game runs, your
choice is kept. If you prefer to manage HDR yourself, turn it on in Windows first. If Windows' HDR can't be turned on,
or the display can't show HDR, the game simply runs in SDR.

### Linux

Nothing switches the desktop's HDR on Linux: for an HDR picture, turn HDR on in your desktop's display settings as
well. Cubic.Heroes uses HDR:

- inside **gamescope**, when gamescope's own output is HDR;
- otherwise when the **display declares HDR** in its EDID (the information a display gives about itself); a display
  that can't be read (a sandbox, for example) gets SDR.

**HDR brightness**'s *Match Windows* means 203 nits on Linux. **A limitation:** HDR follows what the display declares,
not the desktop's own HDR switch, so a display whose HDR the desktop has turned off still gets an HDR signal, which the
desktop converts to SDR; leave the game's HDR off on such a display. HDR on Linux has been checked by its output and
logs only: there was no HDR display on the Linux test machine, and reports are welcome.

## Other launchers

- **Steam** (Windows and Linux): the launcher's **Add to Steam** (Install / Manage) adds the launcher as a non-Steam
  game: Steam opens the launcher, and its Play starts the game. Close Steam first. It also downloads the library
  artwork onto your computer -- the poster by Fami-Kon and the hero image by Jib, hosted on SteamGridDB -- without
  replacing artwork you put there yourself; if that fails, the same page lets you choose the image files yourself. The
  library logo is Cubic.Heroes's own ([assets/steam-logo.png](../assets/steam-logo.png)), placed from the launcher's
  files -- use it in other launchers too.
- **Heroic or Lutris** (Linux): add the tarball's `Cubic.Heroes/CubicHeroes` as a **native** game (not Wine or
  Proton) with the argument `--play`. Heroic's Flatpak can read only some folders (your Documents, the desktop, and
  others it already allows); for an installation elsewhere, allow it once with
  `flatpak override --user --filesystem=<the installation folder> com.heroicgameslauncher.hgl`.
- **Playnite, LaunchBox and others** (Windows): point them at `CubicHeroes.exe --play`.
- **RecompLauncher** (Windows and Linux): every package carries its manifest, so it can start the game and offer the
  display and prompt settings. The setup from your disc and keys stays in Cubic.Heroes's own launcher, which it opens
  at the first start; in that installation RecompLauncher then installs the updates, and Cubic.Heroes's own updater is
  off ([RECOMPLAUNCHER.md](RECOMPLAUNCHER.md)).

## The command line

The launcher is also a command-line program, for these launchers and for scripts:

```bash
CubicHeroes --play                                   # the game directly, no launcher window; exits with the game
CubicHeroes --play --fps 144 --borderless            # this session only (add --persist to keep it)
CubicHeroes --status --json                          # installed? which build? shaders prepared? (machine-readable)
```

Every option, the JSON output, exit codes and integration examples: [CLI.md](CLI.md).

## Where your saves and settings are

In the installation's own folder: [The portable folder](INSTALLING.md#the-portable-folder).
