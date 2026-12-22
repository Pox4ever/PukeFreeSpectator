# PukeFreeSpectator

A stabilized, overlay-free desktop view of a VR game, like OculusMirror's Image Stabilization but for any SteamVR game.
It has to be automatic: no per-game setup, overlays hidden. Developed on a Quest 3 through Virtual Desktop and SteamVR.

**Current goal: make it work on a Valve Index.** Start at "Valve Index plan".

## How a frame gets to the viewer

Three sources write to the same shared memory (`src/common/shared.h`, protocol v2). They take turns; the window title
says which one is sending.

| Title says | Source | Games | Tied to a headset? |
| --- | --- | --- | --- |
| `(game)` | `src/layer`, an OpenXR API layer inside the game | OpenXR | No |
| `(driver)` | `src/capture_driver`, a SteamVR driver add-on hooking driver_oculus's pointers to LibOVR | Any, on Quest + Virtual Desktop | Yes: does nothing on an Index |
| `(compositor)` | `src/compositor/pox_compositor.cpp`, a DLL the viewer loads into vrcompositor.exe | OpenVR | Only ever measured on Quest + Virtual Desktop |

- The layer goes first; the driver steps aside for it; the DLL steps aside for anyone.
- The viewer loads the DLL only if the driver isn't hooked in (a named event), and waits until vrcompositor is 20 s old.
- The viewer (`src/viewer/viewer.cpp`, `warp_renderer.h`) rotates each picture from the pose it was rendered with to a
  smoothed pose. Picture and pose must belong together: a mismatch of one frame shows as jitter or a jump.

## Build, test, deploy

`build.cmd` builds everything. It works while the viewer or SteamVR runs (it renames locked files aside), but a running
program keeps its old copy until restarted. Then run the three tests listed in README.md.

The controls panel is `src/viewer/panel.h`, drawn with Direct2D in software so that OBS and RTSS can't hook it. After
changing it, also run `tests/test_panel.ps1` and look at the pictures it takes. The panel is per-monitor DPI aware in a
process that otherwise isn't, so calls about its window need the `RealPixels` guard.

What must be refreshed after a change:

- **Viewer:** restart it. `build\pox_viewer.exe` loads the DLL from its own folder, so use the `build` copy while
  developing, not the installed one in Program Files.
- **Compositor DLL:** restart SteamVR, then start the viewer.
- **Layer:** `scripts\install-layer-machine.ps1` as administrator with the game closed, then restart the game. An old
  installed layer once fought the driver and caused jitter: compare file hashes before debugging.
- **Driver:** restart SteamVR. `tools\capture_driver.ps1 status|install|remove|off|on`.

`tools\make_package.ps1` builds the installable zip from `build`.

## Game profiles

`src/viewer/game_profiles.h`. Ready-made ones are in `profiles/` (copied to `build\profiles` and into the package); the
player's own are in `%LOCALAPPDATA%\PukeFreeSpectator\profiles` and win, key by key. While one is in use, `settings` in
viewer.cpp holds the game's values and the general ones wait in `general_`. The game is known from the layer's process, or
from SteamVR (`GetCurrentSceneFocusProcess`) for the driver, the DLL and the mirror. Only put settings in `profiles/` that
someone has seen to be better in that game. "Reset" deletes the player's own file, which brings the ready-made values
back; until then their lines hide any change made to the ready-made profile. The panel's "View" tab holds
what can differ per game, "App" what never does; keep it that way. Every setting has a tip with a suggestion (`TipFor` in
panel.h; `test_panel.ps1` checks that none is missing).

## Names

The project was called `pox-vr-tools` until 2026-12-20. Files (`pox_viewer.exe`, `pox_layer.dll`), the window classes and the
shared memory names still start with `pox`: OBS sources and already installed copies find the viewer by them, so leave
them. `src/common/data_dir.h` copies settings over from the old folder the first time; the installers remove the layer's old
registration, since two would load it twice. A layer installed before the rename still reads and logs in
`%LOCALAPPDATA%\pox-vr-tools`.

## Logs

In `%LOCALAPPDATA%\PukeFreeSpectator`: `pox_compositor.log`, `layer.log`, `capture_driver.log`, `viewer.ini`. SteamVR's are in
`<Steam>\logs` (`vrcompositor.txt`, `vrserver.txt`).

The Claude desktop app can see a private copy of `%LOCALAPPDATA%` and `HKCU`. If a log looks missing or stale, read it by
its absolute path, and run registration tools (`vrpathreg`, `capture_driver.ps1`) outside the app with
`Invoke-CimMethod Win32_Process Create`.

## Valve Index plan

### What's known and what isn't

- The layer should work as is: nothing in it depends on the headset. Not tried on an Index.
- **The compositor DLL is the risk.** Everything it relies on was found in *driver direct mode* (vrcompositor.txt:
  "Headset is using driver direct mode"), which is how Virtual Desktop connects. An Index uses SteamVR's normal direct
  mode, where the compositor draws to the display itself. That may be a different code path with different buffers.
- The DLL works on SteamVR 2.18.4 and 2.19.7 (v1796954977) with the Quest. So if the Index PC runs 2.19.7 and it fails
  there, the cause is the Index's mode, not a SteamVR change. The capture driver hasn't been run on 2.19.7.

What the DLL expects, all in `pox_compositor.cpp`:

1. A 400-byte constant buffer per eye, updated once per frame with `Map(WRITE_DISCARD)` (`kEyeBufferSize`, `HookMap`).
2. In it: the eye's camera matrix at `0x00` (rotation transposed, position in the last row) and the image index 0-2 at
   `0x180` (`LooksLikeEyeBuffer`).
3. Each eye's three images, shared textures of the same size, bound together at pixel shader slots 0-2 right after that
   eye's buffer (`OnViewsBound`), and named `ColorTextureSet-Process<pid>-Image<n>`.

### Baseline to compare with (Quest, SteamVR 2.19.7, Blade & Sorcery, 2026-12-20)

```
18:13:04  vrcompositor starts
18:13:25  pox_compositor loaded in pid 43960; device hooks: 1
18:13:26  context 1 hooked: 1
18:13:26  context search 1: 1 found
18:13:26  eyes identified, separation 64.3 mm
18:37:32  eye 0 now uses images 3072x3264, view format 29, name 'ColorTextureSet-Process2168-Image0'
18:37:32  eye 1 now uses images 3072x3264, view format 29, name 'ColorTextureSet-Process2168-Image0'
18:37:32  sharing the game's image: 3072x3264, view format 29, generation 1, second eye yes
```

90 frames per second from vrcompositor, no gaps, no pose jumps. The first five lines came before any game was running,
so on the Index the buffer layout can be checked with just SteamVR open.

To repeat this on the Quest after a SteamVR update: `tools\capture_driver.ps1 off`, restart SteamVR and the viewer, start
a game; then `on` and restart SteamVR.

### On the Index PC

1. Build, run the tests, install the layer (administrator), don't install the capture driver.
2. Note the SteamVR version and the mode from vrcompositor.txt, and the Index's refresh rate (80, 90, 120 or 144 Hz).
3. **OpenXR game first**: title `(game)`. This checks the viewer itself on that PC.
4. **OpenVR game** (Alyx): title `(compositor)`. Read `pox_compositor.log`. A good start, in order:
   - `pox_compositor loaded in pid N; device hooks: 1`
   - `context search 1: N found`
   - `eyes identified, separation ~60-70 mm`
   - `eye 0 now uses images WxH ...` and `eye 1 now uses images ...`
   - `sharing the game's image: WxH ...`
5. Have the player judge steadiness, then measure (next section).

### If the title stays on "waiting for a game"

The first missing log line says where it stops:

- **No log file:** the DLL didn't load. Is the viewer's "Capture any game through SteamVR" on? Is SteamVR running as
  administrator (the viewer then needs it too)?
- **`context search`: 0 found:** the compositor's context isn't recognized (`FindAndPatchContexts`).
- **No `eyes identified`:** no 400-byte buffer matched. Create
  `%LOCALAPPDATA%\PukeFreeSpectator\pox_compositor_trace.txt` (beside the log), restart SteamVR and look for `REJECT` lines.
  None at all means the size differs: log the sizes of all `WRITE_DISCARD` buffers written twice per frame, and look for
  one holding a rotation matrix.
- **No `eye N now uses images`:** the pictures are bound differently. Put `binds` in that trace file to log every place a
  game image is bound or copied.

`src/compositor/compositor_probe.cpp` is the original exploration probe (not built by `build.cmd`); it dumps buffers and
bindings, and `pox_inject.exe <dll>` loads a DLL into the compositor. `tests/fake_openvr_game.cpp` is a real OpenVR app
with red (left) and blue (right) markers and known poses. Use it to check the pairing without a game.

### If it captures but looks wrong

- **Eyes are canted on the Index** (turned a few degrees outward). Check that the matrix in the buffer is the eye's pose
  including that turn, not the head's: the two eyes' orientations should differ by the angle in
  `GetEyeToHeadTransform`. If they don't, compose it in `Publisher::Describe`. Wrong cant shows as the two eyes not
  meeting at the join, and as a slight swim with one eye.
- `OrderEyes` picks left and right by position along the first eye's right vector. A few degrees of cant doesn't
  change that.
- **FOV:** `GetProjectionRaw` names are swapped: `bottom` is the up tangent, `top` the down one. Already handled.
- **Rates above 90 Hz, or motion smoothing:** SteamVR may show one game image for several refreshes. Publishing is per new
  image index, so that should be fine; check with `producers.py`.
- The lens mask, its blur fill and the vignette removal are measured from the picture, not assumed per headset.

## Measuring instead of guessing

`build\capture_probe.exe out.csv 20` records 20 s of picture motion and poses. **Close the viewer first**, or add
`--passive` to read along with it. Move only the
head, no thumbsticks: stick motion isn't in the head pose and looks like a capture fault. Then, in `tools/lab`:

| Script | Tells you | Good |
| --- | --- | --- |
| `head_vs_picture.py out.csv` | Does the picture move as the head does? | Correlation about 0.98 or more |
| `frame_outliers.py out.csv` | Worst mismatched frames | Median < 0.5 px, few over 3 px |
| `frame_match.py out.csv` | Repeated, skipped or late pictures | Over 95% "right" |
| `analyze_tiles.py out.csv` | How much shake rotation can remove | 85% or more |
| `producers.py 10` | Who sends each frame, pose jumps. Works with the viewer open | One source, no jumps |

Always run them with `python -I`. `build_lab.cmd` builds `seam_lab.exe`, which saves live frame pairs and draws the viewer's
output from them offline: the way to fix the join between the eyes without a headset on.

Earlier mistakes worth not repeating: converting pixels to angles with an evenly divided tangent range invents a 1.2x
gain; a recording with stick motion made good capture look broken; per-pixel brightness matching between the eyes made a
light band.

## Known traps

- **Never kill a program that reads the shared frames** (the viewer, `capture_probe`, `seam_lab`; `timeout` kills too). It
  leaves the shared fence at `UINT64_MAX` for good (measured on D3D11 and D3D12; a normal exit doesn't), so waits return
  at once and the reader gets each slot's old picture: exactly 4 frames behind its pose, which looks like no stabilizing
  at all until the game restarts. The installer used to do this. Now every source makes new textures when it sees it
  (`kFenceStuck`), the reader takes the oldest frame meanwhile (which also covers an older layer in a running game), and
  the installers ask the viewer to close first. `layer.log` says "a program reading the frames was killed".
- **SteamVR hands the capture driver the game's own image only while some overlay is visible.** With none it flattens
  everything into one layer, which the driver skips, so the title flickered between `(driver)` and "waiting for a game"
  in Into the Radius (2026-12-22). The viewer now keeps a transparent 1 cm overlay up while the driver is hooked in
  (`KeepLayersApart`). With the dashboard open there's still one layer, and nothing is sent. `capture_driver.log` counts
  these frames as "without a game layer".
- **RTSS** (RivaTuner) patches DXGI Present in every program and can freeze OBS Game Capture of the viewer.
  `src/viewer/rtss_guard.h` undoes it.
- **The layer copies each image when the game releases it** (`xrReleaseSwapchainImage`), on the game's own queue,
  and publishes it with the pose at that frame's `xrEndFrame`. The spec says all drawing into the image is queued by
  then, and nothing of a later frame can be. Copying at `xrEndFrame` (a game may still be drawing: Into the Radius 2)
  or a frame later (the earlier fix) depended on the game's timing. In Into the Radius 2, mid-session (once right
  after the Quest's battery died), the frame-later copy lost the pairing: `frame_match.py` 28% right, `analyze_tiles.py`
  19% removable, and the viewer followed the head. Restarting SteamVR and the game cleared it. The new way is not yet
  confirmed live. `layer.log` says once a minute how many frames were copied at release and how many at `xrEndFrame`
  (the fallback when a frame's views moved). `%LOCALAPPDATA%\PukeFreeSpectator\layer_mode.txt` holding `late` or
  `now` switches the way while the game runs, to compare. `POX_VIEWER_POSE_LOG=<file>` logs the viewer's head and
  view per frame, to tell the capture apart from the smoothing.
- Windows PowerShell 5.1: `$PSScriptRoot` is empty in parameter defaults.
- Tests used to load the compositor DLL into the player's running SteamVR (their viewer couldn't see the capture driver
  under test names), which left the game unstabilized until SteamVR restarted. A viewer under test
  (`POX_CAPTURE_TEST_SUFFIX`) now never touches SteamVR. If stabilization stops mid-session, check
  `pox_compositor.log` for a `loaded` line nobody expected.
- The join code is mirror-symmetric (checked with `POX_LAB_MIRROR=1` in seam_lab, 3 of 255 at most). A difference
  between left and right as main eye comes from the game's pictures, not the code.
- A list of one pair, `@(@('a','b'))`, flattens in PowerShell. Several scripted edits silently did nothing that way.

## Where the history is

- `docs/capture-driver-plan.md`: the driver, how the sources take turns, the jitter and teleport investigations.
- `docs/oculusmirror-analysis.md`: OculusMirror's algorithm, and how the compositor DLL finds frames ("OpenVR games:
  capture inside the compositor"). Read that section before changing the DLL.
- `docs/viewer-wishlist.md`: the viewer's features, the join between the eyes, vignettes, what was parked, and where the
  video memory goes (1.2 GB at 4608x4896 per eye is expected, not a leak).
