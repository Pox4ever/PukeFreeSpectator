<p align="center"><img src="docs/images/PS_Banner.jpeg" alt="PukeFreeSpectator: VR view stabilizer for streaming"></p>

# PukeFreeSpectator

A stabilized spectator view of your VR game in a desktop window: smooth like a camera instead of shaking with your head,
without SteamVR's overlays. For streaming and recording with OBS. Automatic: no per-game setup.

**[Download](https://github.com/Pox4ever/PukeFreeSpectator/releases/latest)** ·
[User guide](packaging/README.txt) ·
[Report a problem](https://github.com/Pox4ever/PukeFreeSpectator/issues) ·
[Buy me a beer](https://ko-fi.com/pox4ever)

<p>
  <img src="docs/images/panel.png" width="270" alt="The View tab while a game runs, with that game's own settings">
  <img src="docs/images/panel-custom.png" width="270" alt="Custom stabilization, started from the Mild preset">
  <img src="docs/images/panel-app.png" width="270" alt="The App tab: main eye, output size, frame rate, what shows without a game, and updates">
</p>

*The controls panel: a game with its own settings, Custom stabilization with its sliders, and the App tab.*

## What it does

- **Shows the game's own picture**, taken before SteamVR adds its overlays, and turns it from where your head was to a
  smoothed view. The picture stays steady while you look around.
- **Works with OpenXR and OpenVR games** in SteamVR, without setting anything up per game.
- **Stabilization presets:** Off, Mild, Wide, Narrow, Strong, or Custom with sliders. You can save your own.
- **Both eyes:** the other eye fills the side for a wider view, lined up where the two pictures meet.
- **Settings per game**, kept apart from the general ones, and shareable as text (Copy / Paste). Some games come with
  ready-made settings in [`profiles`](profiles/README.md).
- **For OBS:** a fixed output size (720p, 1080p, 1440p), a frame rate limit, and blurred instead of black edges when you turn
  fast. While no game is running, the window is transparent, black, or shows your own picture or GIF.

### What it's been tried on

| Headset | OpenXR games | OpenVR games |
| --- | --- | --- |
| Quest 3 through Virtual Desktop | Works | Works |
| Valve Index | Works | Captured, but how steady it looks still needs checking |
| Others | Should work, not tried | Not tried |

## Install

You need Windows 10 or 11 (64-bit) and SteamVR.

1. Download the zip from the [latest release](https://github.com/Pox4ever/PukeFreeSpectator/releases/latest) and extract all
   of it.
2. Double-click `Install.cmd` and allow it as administrator. If Windows says "Windows protected your PC", click "More info",
   then "Run anyway": the files aren't signed.
3. Only for a Quest through Virtual Desktop: also run `Capture driver (Quest + Virtual Desktop only).cmd`.

It updates itself from this page's releases: by itself, only when you ask, or not at all ("Updates" on the panel's "App"
tab). `Uninstall.cmd`, or Windows' Settings > Apps, removes it.

**Online games with anti-cheat:** a small part of this loads into OpenXR games. Leave it out of such a game by adding the
game's exe name to a list; the [user guide](packaging/README.txt) says where.

## Use

1. Start PukeFreeSpectator. After the first time it opens and closes along with SteamVR, unless you turn that off.
2. Start SteamVR and a game. The window title says where the picture comes from: `(game)`, `(compositor)` or `(driver)`.
   After SteamVR starts it can take 20 seconds.
3. In OBS, add a Window Capture and pick the PukeFreeSpectator window. Leave the rest as it is. If the picture is in
   your way, click "Hide picture" in the controls: OBS keeps getting it.

The panel's "View" tab is about the picture and can differ per game; "App" is the same for all games. Hold the mouse over
a setting to see what it does and what to pick.

| Key | | Key | |
| --- | --- | --- | --- |
| `T` | Show or hide the panel | `E` | Main eye |
| `0` to `5` | Off, Wide, Narrow, Mild, Strong, Custom | `D` | Both eyes |
| `X` | General or this game's settings | `S` | Symmetric view |
| `U` | Keep the horizon level | `B` | Blur-fill the black edges |
| `F` | Fullscreen | `G` | Gamma fix |

**If a game needs every frame it can get,** set "Frame rate" on the "App" tab to 30. With the graphics card full (RTX 5090,
4608x4896 per eye) the viewer costs the game about 1 to 1.5 ms per frame at 60 pictures a second, and about half of that at
30. Most of it is Windows putting the picture on the screen.

## Something doesn't work?

**OBS shows nothing or black?**

- If it worked before an update: open the source's properties and pick the PukeFreeSpectator window again. That's needed once
  after updating from version 2026.12.24 or older.
- With version 2026.12.24 or older, set the source's capture method to "Windows 10 (1903 and up)", or update.

**Anything else?**

Open an [issue](https://github.com/Pox4ever/PukeFreeSpectator/issues) with the game, your headset, what the window title says and
what you saw. `Collect-Logs.cmd` in the zip puts the logs on your desktop. They can contain your Windows user name (in
folder names), so look through them before attaching them: issues are public.

## Buy me a beer

PukeFreeSpectator is free. If it saved your viewers' stomachs, you can buy me a beer:

<p align="center">
  <a href="https://ko-fi.com/pox4ever"><img src="docs/images/buy-me-a-beer.svg" width="600" alt="Buy me a beer at ko-fi.com/pox4ever"></a>
</p>

---

# For developers

How a picture gets from the game to the window:

| Title says | Games | How |
| --- | --- | --- |
| `(game)` | OpenXR | A layer inside the game copies each image as the game hands it over |
| `(compositor)` | OpenVR | A DLL inside SteamVR's compositor |
| `(driver)` | Any, on Quest + Virtual Desktop | A SteamVR driver add-on |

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
.\build\test_idle.exe
.\build\test_update.exe
```

Each test ends with "all passed". They need a real graphics card, but no headset and no SteamVR. `test_minimize` shows a
viewer window for about 20 seconds; run it by itself, since other windows opening can disturb it. `test_idle` shows some for
about a minute. After changing the controls panel, also run `tests\test_panel.ps1`: it clicks through the panel and saves
pictures of it. After changing the updater, the installer or the package, run `tests\test_install.ps1` and
`tests\test_update.ps1`, which updates a viewer from start to finish.

## Run it without the zip

On a PC where you also build it:

1. Set up the PC and build, as in the two sections above.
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

The capture driver only does something with a Quest through Virtual Desktop. If something doesn't work on a Valve Index,
follow the "Valve Index plan" in [CLAUDE.md](CLAUDE.md).

## Make the zip and publish an update

```powershell
powershell -ExecutionPolicy Bypass -File tools\make_package.ps1
```

That makes `dist\PukeFreeSpectator-<date>.zip`, with [packaging/README.txt](packaging/README.txt) as its user guide. Installed
viewers update themselves from this project's releases: make one tagged `v<version>`, for example `v2026.12.23`, and attach
the zip under the name it was given. "Updates and releases" in [CLAUDE.md](CLAUDE.md) has the rules for versions.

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

## Licence

The code is [MIT](LICENSE): use it, change it and share it, as long as the licence text stays with it.

Not covered by it:

- **The logo, the banner and the program's icon** (`docs/images/PS_Logo.jpeg`, `docs/images/PS_Banner.jpeg`,
  `src/viewer/pukefreespectator.ico`): © 2026 Pox, all rights reserved. If you share a changed version, use your own.
- **The headers in [`third_party`](third_party/README.md)**, which keep their own licences: OpenVR from Valve and OpenXR from
  Khronos.
