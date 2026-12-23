<p align="center"><img src="docs/images/PS_Banner.jpeg" alt="PukeFreeSpectator: VR view stabilizer for streaming"></p>

# PukeFreeSpectator

A stabilized spectator view of a VR game in a desktop window: smooth like a camera instead of shaking with the player's
head, without SteamVR's overlays. For streaming and recording with OBS. Automatic: no per-game setup.

**Status:** works on a Quest 3 through Virtual Desktop and SteamVR. On a **Valve Index**, OpenXR games work; Blade &
Sorcery (OpenVR) is captured too, but how steady it looks is still to be checked.

<p>
  <img src="docs/images/panel.png" width="300" alt="The controls panel while a game runs, with that game's own settings">
  &nbsp;
  <img src="docs/images/panel-custom.png" width="300" alt="Custom stabilization, started from the Mild preset">
</p>

*Left: the controls panel while a game runs, using that game's own settings. Right: Custom stabilization, started from
a preset and adjusted with the sliders.*

## What it does

- **Captures the game's own picture**, before SteamVR adds its overlays, and turns it from the pose it was drawn with to
  a smoothed one. The view stays steady while the player looks around.
- **Works with any SteamVR game.** The window title says which way the picture arrives:

  | Title says | Games | How |
  | --- | --- | --- |
  | `(game)` | OpenXR | A layer inside the game copies each image as the game hands it over |
  | `(compositor)` | OpenVR | A DLL inside SteamVR's compositor |
  | `(driver)` | Any, on Quest + Virtual Desktop | A SteamVR driver add-on |

- **Stabilization presets:** Off, Mild, Wide, Narrow, Strong, or Custom with sliders. Custom can start from any preset.
  Your own presets can be saved.
- **Both eyes:** the other eye fills the side for a wider view, lined up at the join, with the game's edge darkening
  undone. For games that draw their eyes' edges blurred, "Match the blur at the join" softens the other eye there too.
- **Settings per game**, kept apart from the general ones, and shareable as text (Copy / Paste). Some games come with
  ready-made settings in [`profiles`](profiles/README.md).
- **For OBS:** a fixed output size (720p, 1080p, 1440p), a frame rate limit (60 to start with), blur-filled black edges when the player turns fast, and a
  fullscreen mode. It can open and close with SteamVR.

## Use

1. Install (see below) and start PukeFreeSpectator.
2. Start SteamVR and a game.
3. In OBS, add a Window Capture of the PukeFreeSpectator window, with the capture method "Windows 10 (1903 and up)".
   While no game is running it's see-through, so whatever is below it in OBS shows. You can minimize the window: OBS keeps
   getting the picture.

The panel's "View" tab is about the picture and can differ per game; "App" is the same for all games. Hold the mouse over
a setting to see what it does and what to pick. The panel can be resized, and scrolls if it's too small.

Keys in the viewer: `T` controls panel, `0`-`5` presets (Off, Wide, Narrow, Mild, Strong, Custom), `E` main eye, `D`
both eyes, `X` general or this game's settings, `S` symmetric view, `B` blur-fill, `G` gamma fix, `U` level horizon.
The full user guide is [packaging/README.txt](packaging/README.txt).

## Set up a PC to build it

Run these in PowerShell, then open a new terminal. The C++ tools are a download of several GB.

```powershell
winget install --id Git.Git -e
winget install --id Microsoft.VisualStudio.2022.BuildTools -e --override "--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"
winget install --id Python.Python.3.11 -e
```

Python is only needed for the measurement scripts in `tools/lab`.

## Build and test

```powershell
git clone https://github.com/Pox4ever/PukeFreeSpectator.git
cd PukeFreeSpectator
.\build.cmd
.\build\test_stabilizer.exe
.\build\test_e2e.exe .\build\pox_layer.dll
.\build\driver_test\test_capture_driver.exe .\build\capture_driver\poxcapture\bin\win64\driver_poxcapture.dll
.\build\test_minimize.exe
.\build\test_update.exe
```

Each test ends with "all passed". They need a real graphics card, but no headset and no SteamVR. `test_minimize` shows a
viewer window for about 15 seconds; run it by itself, since other windows opening can disturb it. After changing the
controls panel, also run `tests\test_panel.ps1`: it clicks through the panel and saves pictures of it. After changing the
updater, the installer or the package, run `tests\test_install.ps1` and `tests\test_update.ps1`, which updates a viewer
from start to finish.

## Run it without the zip

For a PC where you also build it, like the one with the Valve Index:

1. Set up the PC and build, as in the two sections above. While the repository is private, `git clone` asks you to sign
   in to GitHub.
2. Close all games, open PowerShell **as administrator** in the `PukeFreeSpectator` folder and install the OpenXR part:

   ```powershell
   powershell -ExecutionPolicy Bypass -File scripts\install-layer-machine.ps1
   ```

   Do this again after a rebuild that changed `src/layer`. `scripts\uninstall-layer-machine.ps1` removes it.
3. Start SteamVR, then the viewer:

   ```powershell
   .\build\pox_viewer.exe
   ```

4. Start an OpenXR game. The window's title should say `(game)`. Then try an OpenVR game: `(compositor)`.

On a Valve Index, leave out the capture driver: it only does something with Virtual Desktop. If something doesn't work
there, follow the "Valve Index plan" in [CLAUDE.md](CLAUDE.md). On someone else's PC, sign out of GitHub (and Claude) when
you're done.

## Install from a zip

```powershell
powershell -ExecutionPolicy Bypass -File tools\make_package.ps1
```

That makes `dist\PukeFreeSpectator-<date>.zip`. Extract it and run `Install.cmd` (asks for administrator rights). The zip's
`README.txt` is the user guide; its source is [packaging/README.txt](packaging/README.txt).

An installed viewer updates itself from this project's [releases](https://github.com/Pox4ever/PukeFreeSpectator/releases):
by itself, only when asked, or not at all ("Updates" on the panel's "App" tab). To publish an update, make a release tagged
`v<version>`, for example `v2026.12.23`, and attach the zip under the name it was given.

## Where things are

| Folder | What |
| --- | --- |
| `src/viewer` | The window: stabilizer, joining the two eyes, controls panel |
| `src/layer` | OpenXR layer: captures OpenXR games from inside the game |
| `src/compositor` | DLL loaded into SteamVR's compositor: captures any other SteamVR game |
| `src/capture_driver` | SteamVR driver add-on for Quest through Virtual Desktop |
| `profiles` | Ready-made settings per game; [how to use and share them](profiles/README.md) |
| `tests` | Tests, fake games, and `capture_probe` for measuring a live game |
| `tools/lab` | Scripts that analyze what `capture_probe` records |
| `docs` | How it was worked out, with measurements |
| `CLAUDE.md` | Working notes for Claude, including the Valve Index plan |
