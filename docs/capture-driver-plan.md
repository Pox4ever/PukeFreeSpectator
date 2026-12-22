# Plan: a SteamVR capture driver to replace the compositor DLL

Status: phase 0 passed, phase 1 built (2026-11-05). Background and probe results are in `oculusmirror-analysis.md`, under "A
SteamVR driver instead of the compositor DLL".

## Why

On this setup (Quest 3, Virtual Desktop, SteamVR 2.18.4) every frame passes from SteamVR's own `oculus` driver to
LibOVR's `ovr_EndFrame`, which Virtual Desktop answers. The read-only probe showed that while a game runs, layer 0 is
the game's own image (its own resolution) with a render pose, and SteamVR's overlays come in a separate layer on top.

A driver add-on reading layer 0 would give overlay-free frames with their pose for every SteamVR game, through a
documented and long-stable API, from inside SteamVR's driver process. It would replace `pox_compositor.dll`, which
depends on undocumented compositor internals and caused most of the breakage so far: a game drawing in one pass
instead of two, a DLL loaded after the game, a crash, and a buffer layout that any SteamVR update could change.

## Phase 0: confirm three things before building on them

Extend the probe (still read-only, registered for one session, then removed):

1. **Overlays only in layer 1.** Once, with XSOverlay or the dashboard visible, save small images of layer 0 and
   layer 1 to disk. Pass: no overlay pixels in layer 0.
2. **Which image is the submitted one.** Each swap chain has several images. Log `ovr_GetTextureSwapChainLength` and
   `ovr_GetTextureSwapChainCurrentIndex` at `ovr_EndFrame`, and save the image at the current index and the one
   before. Pass: one of them is consistently the newest frame (it moves when the head moves).
3. **The pose is the game's render pose.** Layer 0 carried the same pose as layer 1, so check it against the picture:
   record layer 0 images and poses for 20 s with the head moving and no thumbsticks, and run the same per-region
   analysis as `capture_probe`. Pass: correlation around 0.99, like Blade & Sorcery through the DLL.

If any of these fails, stop and write down why; the DLL stays.

### Phase 0 results (2026-11-05)

The probe was extended to publish layer 0 through the usual shared memory, so the existing viewer and `capture_probe`
could check it. Rehearsed first with a fake LibOVR handing out real swap-chain textures: 12 of 12 frames had the right
image, pose, FOV and used area for both eyes, the overlay layer was ignored, and every frame passed through unchanged.

Live, in Blade & Sorcery (3072 x 3264 per eye, sRGB):

- **Which image:** the one before the current index (the image just committed). Pose against picture fits best at
  offset 0 to +0.5 frames; the wrong image would shift that by a whole frame. Pass.
- **Pose:** per-frame correlation 0.985 sideways, 0.975 vertically, head only, against 0.992 / 0.967 through the
  DLL. Pass.
- **Overlays:** with an overlay open in the headset, it was not in the viewer. Pass.
- **Vertical FOV:** this route gives up 0.966 / down 1.428 (44° / 55°, Quest 3's lens); the DLL took up 1.428 /
  down 0.966. Settled by the per-region analysis with each convention: on this route's recording the layer's values
  leave less motion (0.64 / 0.24 px against 0.69 / 0.29 px swapped), and on the DLL's earlier B&S recording swapping
  its values raises what's removable from 80% to 90% (0.40 / 0.39 px left → 0.26 / 0.16 px). So the DLL had up and
  down swapped: OpenVR's `GetProjectionRaw` "bottom" is the up tangent and "top" the down one (Valve's
  `ComposeProjection` builds a y-up matrix from bottom − top). Fixed in the DLL, the mirror fallback and
  `fake_openvr_game`; the DLL fix applies from SteamVR's next start. This likely explains part of B&S feeling less
  stable than Into the Radius 2.
- **One layer whenever no overlay is visible (found 2026-12-22).** Into the Radius showed "waiting for a game" most of the
  time: in its first 3 minutes (loading included) 14365 frames had one layer and 1495 were copied. Not the headset's standby, the controllers, dropped frames or
  the dashboard: all stayed the same across a gap. Switching a transparent 1 cm overlay on and off every 4 seconds
  decided it: 353 to 361 frames per 4 s in all 8 periods with it, 0 in 8 of the 9 without (in the other one, some other
  overlay was probably visible). It went unnoticed because XSOverlay often shows something. The viewer now keeps such an
  overlay up. Cost, copying included: about 0.9 ms of GPU time per frame.
- **Layer count alternates** between one and two layers frame by frame at times (seen while B&S was loading). Only
  two-layer frames are published, so some frames may be skipped then.

## Phase 1: the capture driver

Status (2026-11-06): built, registered in place of the probe, and running live in Blade & Sorcery. Log: installed
10 ms after SteamVR loaded it (one pointer each to ovr_EndFrame and ovr_SubmitFrame2), sharing 3072 x 3264 sRGB with
both eyes; first minute 5129 frames, 3885 copied, 26 without a game layer, 1218 before the viewer opened. Shared memory
over 5 s: 450 frames (90 per second) from vrserver, none skipped. The viewer says "overlay-free capture (driver)".

- **Code:** `src/capture_driver/capture_driver.cpp`, built to `build/capture_driver/poxcapture` (manifest plus
  `bin/win64/driver_poxcapture.dll`). Install, remove, off/on and status: `tools/capture_driver.ps1`. It writes
  `capture_driver.log` in `%LOCALAPPDATA%\PukeFreeSpectator`; a file `capture_driver_off` there keeps it idle.
- **Beyond the probe:** it checks every 2 s that the oculus driver's pointers still lead to it, and looks them up
  again if a new LibOVR session rewrote them. Copying stops for good after 20 exceptions. At shutdown it puts the
  pointers back and waits for frames still inside it. It logs a one-line summary every minute.
- **Taking turns with the other sources:** it steps aside while an OpenXR game's own layer is publishing (a producer
  that is neither vrserver nor vrcompositor). The compositor DLL already steps aside for anyone. All three now
  reclaim the shared header (`pox::ClaimHeader`) when they publish after another source has, so the viewer always
  opens the right textures. Without that, the DLL resuming in a menu after the driver would have left the viewer
  waiting.
- **Viewer:** the title and panel say which source is in use: "overlay-free capture (driver / compositor / game)".
- **The compositor DLL as fallback only (2026-11-06):** the driver holds a named event (`pox::CaptureDriverActiveName`)
  open while it's hooked in. The viewer doesn't load the DLL into vrcompositor while that event exists, and gives a
  freshly started SteamVR 20 s for the driver to hook in first; without the driver (another headset, or switched off)
  it loads the DLL as before, also if the driver stops later in the run. The read-only probe is no longer built (its
  source stays, marked retired, until the project is under version control).
- **Jitter from two sources at once (found 2026-11-06, Into the Radius 2):** the shared memory got 180 frames a second,
  alternating between the driver and the game's OpenXR layer, with poses 71° apart (LibOVR's space against the game's).
  The installed layer was an older build that never reclaimed the header, so the driver never saw it and never stepped
  aside, and the viewer kept failing to open frames under a header naming the other source. Fixed three ways: the
  driver also steps aside for frames that aren't its own (by generation) under a header that still names it; the
  viewer's reader keeps what it has open when opening another source fails; and the viewer restarts the stabilizer
  when the source changes. The installed layer must be updated too (`scripts\install-layer-machine.ps1`, as
  administrator, with the game closed). Rehearsal case added: an older layer publishing without renaming the header.
- **Teleports in Into the Radius 2 (found 2026-11-06):** with one source only, about 4% of frames still had a picture
  that didn't move with its pose (worst 17 px); the poses themselves were regular (each frame's step within 0.85 to
  1.14 of its neighbours'). Through the driver instead the same game was worse (correlation 0.893 / 0.766 against the
  layer's 0.954 / 0.910), so the game itself causes it. Only 2 of 39 bad steps fell on a skipped refresh. The bad
  frames held the picture from about three frames earlier, one turn of the swapchain: the game is sometimes still
  drawing on the GPU when it calls xrEndFrame, so a copy made then gets the image's previous contents. The OpenXR layer
  now publishes each frame one xrEndFrame later, image and pose together (`TestDelayedPublish`); a frame later the
  drawing is done. One frame of delay doesn't matter to a stabilized spectator view. Live, after reinstalling: worst
  frame 5.3 px (was 17), 99th percentile 3.4 px (was 9.5), sideways correlation 0.981 (was 0.954); steps off by more
  than 3 px 1% (was 4%), all small.
- **Rehearsal:** `build/driver_test/test_capture_driver.exe` with a fake LibOVR (real D3D11 swap chains) and a fake
  oculus driver: frames right with both eyes and one, either eye main (24 of 24); nothing copied without a viewer or
  for SteamVR's single-layer frames; steps aside for an OpenXR layer and takes over after; finds rewritten pointers
  again (125 ms); restores them at shutdown and frames still pass after unloading; idle with the off switch.

A SteamVR driver add-on (`poxcapture`) in `src/capture_driver/`, built like the probe:

- **Hook:** the probe's method. From the per-frame callback, find driver_oculus's pointers to VD's `ovr_EndFrame`
  and `ovr_SubmitFrame2` and point them at a pass-through. Restore them at shutdown. If nothing is found (another
  headset or runtime), do nothing at all.
- **Which layer:** with two or more layers, layer 0 (if it's an eye layer). With one layer, SteamVR has composited
  everything, overlays included, so publish nothing; the viewer then shows "waiting" or its mirror fallback.
- **Copy:** get the D3D11 texture with `ovr_GetTextureSwapChainBufferDX` at the index found in phase 0, copy both
  eyes on the same device and thread that's submitting the frame (that device isn't ours to use from other threads),
  signal a shared fence, and publish with the existing shared-memory protocol (version 2). Pose, FOV and the used
  area come from the layer itself. The viewer needs no change to read it.
- **Cost:** two GPU copies per frame on the submitting thread, only while the viewer is running, just as the layer
  and the DLL behave now.
- **Safety:** every step behind error handling that falls back to passing the frame through untouched. Nothing ever
  blocks or alters what goes to the headset.

## Phase 2: fitting it into the viewer

- **One source at a time:** today the DLL defers to the OpenXR layer. The driver becomes the first choice, and both
  the layer and the DLL defer to it while it's publishing. Open question: OpenXR games could keep using the layer,
  since it runs inside the game and is equally exact.
- **Installing:** a script (or a panel button) that registers and removes the driver with `vrpathreg`, outside the
  Claude app. When the driver is active, the viewer stops loading the DLL into the compositor.
- **Panel:** show which source is in use (driver, layer, DLL, mirror).

## Phase 3: tests and retiring the DLL

- **Rehearsal:** extend the fake LibOVR and fake oculus driver so the fake LibOVR hands out real D3D11 swap-chain
  textures, then run the driver against them with the real viewer reading the result, as `test_e2e` does for the
  layer.
- **Live:** Blade & Sorcery, I Expect You To Die 2, Half-Life: Alyx and Into the Radius 1, head only, with
  `capture_probe`. Pass: per-frame correlation about 0.99 and no overlays in the picture with XSOverlay open.
- If all pass, the driver becomes the default and the DLL an option for setups without SteamVR's oculus driver.

## Limits and risks

- **Only for setups where frames pass through SteamVR's oculus driver and LibOVR**, which is how Virtual Desktop
  works. A Valve Index or Quest Link would need different hooks.
- **Menus and the dashboard** have no separate game layer, so nothing is captured then.
- **Startup:** a bug in a driver can stop SteamVR starting. Mitigation: the rehearsal before every live run, and
  removing it takes one `vrpathreg removedriver`.
- **Virtual Desktop also hooks SteamVR** (it shims the headset device). The driver hooks a different place, the
  oculus driver's LibOVR pointers, and the probe ran alongside VD without trouble, but a VD update could still
  change things.
- **Anti-cheat:** the driver lives in SteamVR's process, not the game's, like the compositor DLL.
