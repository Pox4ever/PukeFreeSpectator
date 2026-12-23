# How OculusMirror's Image Stabilization works

Static analysis of `C:\Program Files\Meta Horizon\Support\oculus-diagnostics\OculusMirror.exe`
(SHA-256 `249751b566dadf1159315572b1f95fd67a12589dbf684cdc51341760ad5cbf0f`, 2026-11-05).

The exe was only read, never run. The compositor side (`OVRServer_x64.exe`) was not analyzed.
Items marked *inferred* follow from the code's shape, not from a symbol or a runtime test.

## Summary

OculusMirror does not stabilize any pixels. Each frame it computes a smoothed head orientation and a
cropped FOV, then passes both to Meta's compositor through the private call
`ovri_OverrideCaptureView`. The compositor produces the stabilized image and returns it in a capture
buffer, and OculusMirror copies that to its window.

## Pipeline

`LibOVRRT` is loaded dynamically, and the `ovri_*` names are private exports that aren't in the public SDK.
The public `ovr_CreateMirrorTexture*` calls have no callers in the exe.

| Step | Call | Address |
| --- | --- | --- |
| Create the capture | `ovri_CreateCaptureBuffersD3D11(session, device, &desc, 2, &buffers)` | `0x140003189` |
| Queue a capture | `ovri_SubmitCaptureBuffers(session, buffers)` | `0x1400031c7` |
| Set the view, per frame | `0x140008160`, which calls `ovri_OverrideCaptureView(session, &pose, fov[2])` | `0x140008ce2` |
| Wait for the result | `ovri_WaitForCaptureBuffers(session, buffers, timeoutMs, &result)` | `0x140003339` |
| Get the texture | `ovri_GetCaptureBufferTextureD3D11(session, result, IID_ID3D11Texture2D, &tex)` | `0x140003447` |
| Show it | `CopyResource`, then `Present`, then queue the next capture | `0x140003465` onward |

Argument names are *inferred* from register use. The IID bytes do match `ID3D11Texture2D`.

## Why no overlays appear

`desc` carries a flags field (`0x1400b612c`). Guardian, Notifications and System GUI are opt-in:
`--IncludeGuardian`, `--IncludeNotifications` and `--IncludeSystemGui`. The help text says they are on
only when no options are given at all. If any option is passed, each one must be requested explicitly.
The compositor builds the image, so it can leave those layers out (*inferred*, compositor not analyzed).

## The algorithm

Runs once per mirror frame.

```text
// FOV: done for each eye
fov = hmdDesc.DefaultEyeFov[eye]
if SymmetricFov:  up = down = min(up, down);  left = right = min(left, right)
each tan = tan(clamp(atan(tan) - radians(CropMarginDeg), -atan(10), atan(10)))
ratio = windowAspect (halved for a both-eyes view) / ((left + right) / (up + down))
if ratio > 1:  up /= ratio;  down /= ratio
else:          left *= ratio;  right *= ratio

// Orientation
time   = ovr_GetTimeInSeconds() + LatencyMs * 0.001
state  = ovr_GetTrackingState(session, time, latencyMarker = true)
target = state.HeadPose.Orientation
pos    = state.HeadPose.Position            // never smoothed

if KeepUpright:                             // drops roll
    sinP   = 2 * (w*x - y*z)
    pitch  = asin(sinP), clamped to +-pi/2 near the poles (yaw = 0 there)
    yaw    = atan2(2 * (w*y + x*z), w*w + z*z - x*x - y*y)
    target = -(axisAngle(Y, yaw) * axisAngle(X, pitch))

if prev is all zeros:                       // first frame
    smoothed = target
else:
    c = cos(radians(DeadZoneDeg) / 2)
    d = dot(target, prev)
    t = SmoothInside * 0.01
    if c > d:                               // outside the dead zone
        t = min(1, t + (c - d) * SmoothOutside)
    smoothed = exp(t * log(target * conj(prev))) * prev   // shortest arc

prev = smoothed
ovri_OverrideCaptureView(session, { smoothed, pos }, fov)
```

The final `* prev` is *inferred*: the helper at `0x140004080` was read through its scale and
half-angle steps, but not to its end.

## Presets

From `0x1400b6000`. Names are matched by menu order, which fits the crop values.

| Preset | Smooth outside | Smooth inside (%) | Dead zone (deg) | FOV crop (deg) | Latency (ms) |
| --- | --- | --- | --- | --- | --- |
| Wide | 15 | 2 | 4 | 10 | 75 |
| Narrow | 6 | 1.5 | 6 | 17.5 | 75 |
| Mild | 50 | 3 | 3 | 6 | 75 |

## Other behaviour

- Stabilization is view mode `100003` (`0x186a3`). `100000` is off and clears `prev`. `100001` and
  `100002` lock the view to the left or right Touch controller.
- Stabilization can also set `ClientFovTanAngleMultiplierX/Y` and `server:UseFovStencil` through
  `ovr_SetFloat` and `ovr_SetBool`. This makes the game render a wider image, which is what gives the
  crop margin spare pixels. These settings only reach apps on Meta's runtime.

## Things to change in a reimplementation

- **Frame rate:** `t` isn't scaled by delta time, so smoothing strength changes with frame rate. Use
  `1 - pow(1 - t, dt * 90)` or similar.
- **Double cover:** the dead-zone test uses `dot` without `abs`, so `q` and `-q` read as far apart.
  Use `abs(dot)`.

## What this means for Virtual Desktop

The `ovri_*` capture path needs Meta's compositor to be handling the game's frames. With Virtual
Desktop the game runs on SteamVR or VDXR instead, so this exact mechanism can't be reused. The smoothing
math can be, but the tool has to get the eye image another way and do the warp itself.

For a rotation-only warp, map each output pixel to the source eye texture with:

```text
H = K_src * R_src^-1 * R_smoothed * K_out^-1
```

`K` is built from the FOV tangents, `R_src` from the pose the game rendered with, and `R_smoothed` from
the algorithm above. Using the render pose rather than the latest head pose is what keeps the output
stable.

| Route | Covers | Eye image and pose | Overlay-free | Risk |
| --- | --- | --- | --- | --- |
| OpenXR API layer on `xrEndFrame` | OpenXR games, on VDXR or SteamVR | Exact, from the projection layer | Yes, it reads the game's own layer | Runs inside the game, so anti-cheat may object |
| `IVRCompositor::GetMirrorTextureD3D11` from a separate app | OpenVR games on SteamVR | Texture yes, exact render pose not guaranteed | Unverified, must be tested | Lowest, nothing is injected |
| `openvr_api.dll` proxy that hooks `Submit` | OpenVR games, per game | Exact, from the submit call | Yes | Modifies game files, so anti-cheat may object. Avoid in online games |

None of these routes has been tested yet.

### Chosen first route: OpenXR API layer

A file-name scan of the installed Steam games (2026-11-05) found these runtime libraries:

| Game | Library found | API |
| --- | --- | --- |
| Into the Radius 2 | `openxr_loader.dll` | OpenXR |
| BeamNG.drive | `openxr_loader.dll` | OpenXR |
| SLEEP AWAKE | `openxr_loader.dll` | OpenXR (engine file, may not be used) |
| Black Mesa | `openvr_api.dll` | OpenVR |
| Stellar Blade | `openvr_api.dll`, `OVRPlugin.dll` | Engine files, may not be used |

Metro Awakening and Blade & Sorcery matched none of the searched names, so their API is still unknown.

Using SteamVR doesn't limit a game to OpenVR, because OpenXR games can run on SteamVR's OpenXR runtime.
The same layer would also work on VDXR, which is installed with Virtual Desktop and can serve as a test
runtime. OpenVR games like Black Mesa need one of the other two routes later.

Planned shape: a layer inside the game copies the projection layer's eye texture and render pose on
`xrEndFrame` into a shared texture. A separate viewer app applies the smoothing and warp, then shows the
window, which keeps the cost inside the game low.

### Revised design: not tied to any game

The goal changed to a tool that, like OculusMirror, isn't tied to a game, with overlays optional. The
viewer now has two capture sources:

- **SteamVR mirror (`GetMirrorTextureD3D11`):** works with any game SteamVR runs, with nothing loaded into
  the game. OpenVR documents it as the "undistorted composited image", so overlays are expected to be in
  it, and no public option to exclude them was found.
- **OpenXR layer:** hides overlays because it reads the game's own image, but only for OpenXR games.

With overlays hidden the viewer uses the layer when the game provides frames, and otherwise falls back to
the mirror and says so in the title. LIV's First Person Stabilizer (`VIVR.exe`) is documented as not
working with OpenXR or Easy Anti-Cheat games, so the layer covers OpenXR games it can't.

Not solved yet: hiding overlays in OpenVR games. The candidate is capturing inside `vrcompositor.exe`, which
receives each game's image before overlays are added and would avoid touching games. It would rely on
SteamVR internals, could break on updates, and would need reverse engineering (REA and Ghidra).

### Test status

Verified on this PC with a fake OpenXR runtime and no headset:

- Unit tests of the smoothing and FOV math.
- The real layer DLL capturing from D3D11 and D3D12, including array swapchains and sub-rectangles.
- The warp matches a real camera at the smoothed pose (0.16 average error out of 255).
- The real viewer window: frame-to-frame change 0.76 on Wide against 43.37 with stabilization off.

This testing caught a bug the automated test had missed: the layer could overwrite a texture while the
viewer's GPU work was still queued, pairing an image with another frame's pose. The viewer now claims the
slot it reads and copies it before use.

Measured in Into the Radius 2 on SteamVR with `tests/mirror_probe.cpp` (20 s of head movement, 90 Hz):

| Pose compared with image motion | Yaw correlation | Yaw gain | Pitch correlation | Pitch gain |
| --- | --- | --- | --- | --- |
| Render pose (`Compositor_FrameTiming.m_HmdPose`) | 0.982 | 1.15 | 0.919 | 0.99 |
| Latest pose (`GetDeviceToAbsoluteTrackingPose`) | 0.968 | 1.18 | 0.917 | 1.11 |

- An earlier run with less deliberate movement separated the two more clearly: the render pose had a gain
  of 1.11 and 0.98, and the latest pose 1.60 and 1.31. So the viewer uses the render pose by default.
- The mirror image changes at the same rate as the frame index, about 90 times per second, so the viewer
  now warps each image once.
- Pairing an image with the same frame's pose left the least shake: 0.142 and 0.089 deg per frame for yaw
  and pitch, against raw motion of 0.308 and 0.149. Moving the pairing a frame either way made it worse.
- That leftover is real, not measurement noise: with the head nearly still the measured motion is only
  about 0.02 degrees per frame. The likely cause is SteamVR warping the image after the game renders it,
  so no pose available to an outside app matches the mirror exactly (not confirmed).
- In a real game, Wide and Off looked the same apart from the crop. A replay of the captured motion through
  the stabilizer agrees: 0.280 degrees per frame on Wide against 0.308 with it off.

So the mirror route can't currently stabilize. It would need image-based motion tracking, or access to the
pose the compositor warps to. An exact pose should remove this mismatch, and the OpenXR layer provides one.

Confirmed in a headset (Into the Radius 2, SteamVR's OpenXR runtime, Quest 3 through Virtual Desktop): with
the OpenXR layer, the viewer reported "overlay-free capture" and the player found Wide "a lot steadier" than
Off. The game's image was 5640x6000. A normal Steam launch on DX12 also worked for all presets, with correct
colours, and neither overlays nor the SteamVR interface appeared in the viewer.

Running tools from the Claude desktop app has a trap. It's a packaged app, so anything it starts gets a private
copy of `%LOCALAPPDATA%` and of HKCU. Programs outside it, like Steam games, never see those writes, and the app
can't see some of theirs. That's why a per-user registration made from the app loaded only in a game started
from the app, and why the game's real `layer.log` seemed empty. All-users (HKLM) changes and elevated scripts
are real. To inspect the real files from inside the app, start a process through WMI (`Win32_Process.Create`).

The layer is installed for all users in `C:\Program Files\PukeFreeSpectator`, so rerun
`scripts/install-layer-machine.ps1` after each rebuild. `scripts/install-layer.ps1` should work for per-user
installs when run from a normal terminal, though that hasn't been tested.

Still not verified:

- Whether a game listed in `disabled-games.txt` is excluded in a real Steam launch. A test covers the list
  next to the DLL, and the real log shows Steam launches run the check, but no real game has been listed yet.
- Whether overlays appear in the mirror.
- The layer on the VDXR runtime.
- The frame-rate cost of copying a very large image, and any shimmer from shrinking it for the window.

### OpenVR games: capture inside the compositor (in progress)

`vrcompositor.exe` only has a D3D11 renderer (`CD3D11VRRenderer`). `ImportTextureFromSharedHandle`
(`0x140139ed0` in this build) imports each game's Color, Depth and Motion textures, three images each, under
names like `ColorTextureSet-Process%u-Image%u`.

First probe run (`src/compositor/compositor_probe.cpp`, loaded with `pox_inject.exe`, test app
`fake_openvr_game.exe`):

- SteamVR kept running with the probe loaded.
- The hook on `OpenSharedResource` works, because the device vtable lives in `d3d11.dll` and is shared. It
  saw six 2048x2048 textures, format 29 (`R8G8B8A8_UNORM_SRGB`), misc 0x2: three images per eye.
- Immediate-context vtables are heap-allocated per object, so the real context has to come from
  `GetImmediateContext` on the device passed to the open hook.
- The test app ran at 90 fps once the headset was active.
- The `SceneTextureIndexConstantBuffer` path wasn't used in this mode, and neither was a per-frame 32x32
  readback, which was all zeros. No draw hook fired either, cause unknown.

The useful find is two unnamed 400-byte constant buffers, one per eye, each written once per frame with
`WRITE_DISCARD`:

| Bytes | Contents |
| --- | --- |
| `0x00`-`0x3F` | Eye camera matrix, rotation transposed relative to the game's, eye position in the last row |
| `0x40`-`0x7F` | The same matrix again |
| `0x80`-`0xBF` | Inverse of that matrix |
| `0x180` | Index (0-2) of the current image in that eye's set |

Measured against the test app's own per-frame poses: 99.1% of records match a game frame to within 0.00001, so
this is the game's exact render pose, not a warp target. The two buffers are about 64 mm apart along the camera's
right vector (the first row of the stored matrix, since the rotation is transposed), and the first written is the
left eye.

Each frame is rendered in two passes. Each pass writes both eye buffers and then binds one eye's three images at
pixel shader slots 0-2. The first pass after the index changes is the left eye. Images are named
`ColorTextureSet-Process<pid>-Image<n>`, which identifies the process that submitted them.

`src/compositor/pox_compositor.cpp` uses this. On a new image index it copies that image and publishes it with the
shared memory protocol the layer uses. It publishes only while the owning process is running and isn't under
`steamapps\common\SteamVR`, and it defers to the OpenXR layer when that's active. The viewer loads it into
`vrcompositor.exe` automatically (`C` toggles this), and restarting SteamVR removes it.

Finding the context. Waiting for `OpenSharedResource` fails when the game was already running before the DLL
loaded. Blade & Sorcery showed nothing for two minutes, until opening a mod menu made the compositor open a new
texture. While a game runs, the compositor made none of the device calls hooked (`GetImmediateContext`,
`CreateBuffer`, `CreateTexture2D`, view creation, `OpenSharedResource1`, `OpenSharedResourceByName`) for at least
8 seconds. So on load, the DLL now scans its process's private memory for function tables matching its own context's
first 48 entries. The slots it patches are left out of the comparison, since an older copy may already have changed
them. Each patched table keeps its own originals, because one may lead to an older copy and another straight to
`d3d11.dll`. Tested by loading it into a running SteamVR with Blade & Sorcery running: it found 4 tables (the
compositor's plus older copies' own), hooked them, and was publishing both eyes within a second. The device hooks
stay for a compositor whose device appears later.

Both eyes. When the viewer asks for both, the DLL publishes once both eye buffers have been written with the main eye's
new image index, or the main eye alone if the eyes keep showing different indices. Confirmed in Blade & Sorcery:
"second eye yes", 3072x3264 per eye. Publishing on the image bind was tried first and failed in I Expect You To Die 2
(OpenVR through Unity's plugin): there the compositor writes each eye buffer once per frame, not twice, and after the
game's first seconds it never binds the game's images in any hooked context, as a pixel, vertex or compute shader
input, nor copies or resolves them. How it reads them then is still unknown. Because the eyes' images are only
learned from those binds, a DLL copy loaded after the game started never learns them in that game.

I Expect You To Die 2 in gameplay, measured with `tests/capture_probe.cpp` (2026-11-05): image and pose pair well,
with correlation 0.95 yaw and 0.85 pitch at offset 0, slightly better at -1 (0.96 and 0.90), so the pose may be one
frame newer than the image. Its intro screen ("This Is a Seated Experience") has a panel that moves on its own, with
image-to-pose correlation 0.47, so it can't be stabilized.

Retracted: that recording also seemed to show the image turning 1.24 times as much as the pose, which I put down to
nearby objects. The fake game (`fake_game ... head,noise`), where the truth is known, gave the same 1.19-1.26 from
the analysis alone: it converted pixels to angles with the tangent range divided evenly, which overstates the angle
near the middle of the picture. The whole-picture motion also counted the player's moving hands, and the replayed
smoothing counted its own slow following as shake.

The method now (`tools/lab/analyze_tiles.py` over `capture_probe`'s 4 x 3 regions): project each region's
centre through the recorded poses, predict where it moves in pixels, and take the median leftover over regions.
Checked on the fake game: with distant scenery the rotation-only leftover is 0.03 deg sideways and 0.07 deg
vertically, the noise floor; with the eyes 10 cm in front of the pivot and a wall 0.4 m from them, it's 0.114 deg
sideways, falling to 0.027-0.038 deg when the eye's travel is included at 0.35-0.5 m. Vertical figures are about twice
as coarse, since the probe's picture is squeezed vertically.

Blade & Sorcery gameplay with that method (20 s, both eyes on, 2026-11-05): the head's pose accounts for only about
40% of the picture's side-to-side shake (2.43 px of 5.74 px; per-frame correlation 0.58, against 0.995 in the fake
game), and about half up and down (correlation 0.81). Rotation-only leaves 1.87 deg sideways and 0.57 deg vertically.
No pose timing offset from -3 to +3 frames helps sideways; vertically a quarter frame later is marginally best. Adding
the eye's travel makes it slightly worse at every distance. Regions disagree with each other far more than in the fake
game (median spread 1.91 px against 0.37), so much of the motion is the scene's own: hands, weapons, bodies, and
probably the game's camera rig (thumbstick turning and moving, its physics-driven body), none of which the headset
pose contains. A head-pose stabilizer can't remove that; only stabilizing on the picture's own motion could. The player
confirmed they were turning and moving with the thumbstick during this recording.

Blade & Sorcery again without the thumbsticks (20 s): the head pose now matches the picture as well as in the fake game
(per-frame correlation 0.992 sideways, 0.967 vertically). Rotation-only removes 87% of the sideways shake, leaving
0.148 deg, and about 55% vertically, leaving 0.28 deg (vertical is the coarser measurement). Best at pose offset 0.
Adding the eye's travel helps at no distance; the nearer the assumed distance, the worse. So SteamVR capture and the
rotation warp work as intended in this game, and the shake the player sees comes from thumbstick motion, which isn't in
the head pose.

A crash, now fixed: the table search also matched the search's own copy of the reference table on its stack. Normal
mode only patches slots inside that copy, so nothing happened, but a tracing build patching slots 57 and 67 wrote
past its end and crashed vrcompositor.exe (access violation, 2026-11-05 20:33). The search now skips that copy and
compares all 70 slots, covering every slot any build patches. A file `pox_compositor_trace.txt` beside the DLL's log turns
on the event trace; containing "binds", it traces where game images are bound, copied or resolved.

Tested with `tests/fake_openvr_game.cpp`, a real OpenVR app on real SteamVR with red and blue eye markers:

- The left view was pure red on 12 of 12 samples. The right view was pure blue on 12 of 12, though an older DLL
  copy without the off-switch was still loaded for that run.
- After the app exited, the view dropped back to the mirror fallback instead of freezing.

Tested on a real OpenVR game, Blade & Sorcery (`-vrmode openvr`, 3072x3264 per eye, DX11), through a normal Steam
launch. The viewer loaded the DLL by itself on a clean SteamVR start and reported "overlay-free capture", and the
player found it stable, but less so than Into the Radius 2. Measured with `tests/capture_probe.cpp`:

- Image and pose pair correctly: correlation is best at offset 0 in both runs (0.975 and 0.988 yaw, 0.946 and 0.922
  pitch), and clearly worse a frame either way.
- The picture moved 12-36% more than rotation alone explains. Part of this is parallax: in the near-wall run, yaw
  leftover correlates with sideways eye travel (-0.645), implying a distance of about 1.2 m. Pitch barely does
  (0.157), and removing the fit only took yaw leftover from 0.133 to 0.102 degrees, so parallax isn't the whole story.
  A rotation-only warp can't remove parallax. That would need the game's depth, which the compositor imports when
  a game submits it, and hasn't been tried.
- Head motion in these runs was large, about 5.7 degrees per 100 ms. That leaves the 4-degree dead zone, so Wide
  deliberately follows and only reduced it to about 5.4. These are big test movements, not small shakes.
- Fixed: the viewer timed smoothing from source frames arriving 11 or 22 ms apart while showing steady 60 Hz frames,
  which made the camera step unevenly. It now times by its own refresh, and the player found Wide steadier with it.

Not tested yet:

- The `M` option, and how Blade & Sorcery looks with `E` swapped and overlays open.
- Games that submit one side-by-side texture, whose bounds aren't handled yet.
- Frame-rate cost, and whether the first-pass rule survives a dropped frame at the moment a game's images are first
  seen. That could swap the eyes for that session.
- SteamVR updates. These details come from one build (2.18.4). The content checks should turn capture off rather
  than show junk, but they haven't been exercised against a changed build.
- Whether any anti-cheat system objects to a DLL in `vrcompositor.exe`. It's not in the game, but that isn't proof.

On a Valve Index (2026-12-23, SteamVR 2.19.7), where SteamVR drives the headset itself, three things differ:

- The game's images are bound on a deferred context, whose commands run later on the immediate one. Before each eye's
  images, another 400-byte buffer is bound at slot 3 there, not one of the two being written. Each frame: write both eye
  buffers, record (left eye twice, then right eye twice), write both again, execute.
- `0x00` and `0x80` aren't each other's inverse: `0x00` is the headset's eye, turned outward by 5 degrees, and `0x80` the game's
  view, straight ahead. `0xC0` is the game's projection, and `0x100` and `0x140` look like the inverse projections of the
  headset's eye and of the game. So the shader looks from the headset's eye into the game's picture.
- The poses are for the refresh being drawn, and move on while a late game's last picture stays up. They never exactly
  match the game's own (`m_HmdPose` in SteamVR's frame timing), unlike on the Quest. The other buffers written each frame
  (304, 80, 16 and 12 bytes) hold no poses.

### A SteamVR driver instead of the compositor DLL (investigated, not built)

SteamVR's documented driver interface for direct mode, `IVRDriverDirectModeComponent_009` (`openvr_driver.h`), has
SteamVR call the headset driver's `SubmitLayer` once per layer per frame, then `Present`. Each call carries, per eye,
the shared texture, its valid bounds, the projection, and `mHmdPose`, "HMD pose used to render this layer". ALVR's
driver (`alvr/server_openvr/cpp/platform/win32/OvrDirectModeComponent.cpp`, `FrameRender.cpp`) receives several
layers per frame and blends them itself: layer 0 opaque as the base, later layers alpha-blended on top, each
reprojected from its own pose. If SteamVR does the same for Virtual Desktop's driver, a driver could read the game's
layer alone, overlay-free, with its exact pose, through a documented, versioned interface for any SteamVR game.

On this PC (SteamVR 2.18.4 logs, 2026-11-05): the compositor reports "Headset is using driver direct mode", and Virtual
Desktop's driver implements `IVRDriverDirectModeComponent_009`. VD itself logs "Installing
IVRServerDriverHost::TrackedDeviceAdded hook" and "Shimming new TrackedDeviceClass_HMD with CHMDShimDriver": it wraps the
headset's driver as it's added, the same technique a capture driver would use one level further in. Error 475
(`VRInitError_Compositor_CreateDriverDirectModeResolveTextures`) also appeared at 20:14 and 20:40, so it's an occasional
start-up failure of this setup, not caused by the capture DLL.

Unknown: whether SteamVR passes VD's driver the game and overlays as separate layers, or composites them first. The
compositor's "resolve textures" for driver direct mode and its distortion pass ("RenderDistort" textures seen by the
DLL) could mean one composited layer. Also unknown: whether a second wrapper can sit safely beside VD's own hook.
Settling both needs a read-only probe driver that only logs `SubmitLayer` calls per frame, registered with
`vrpathreg` and removed after one session.

Correction and a better hook point: every driver logs the same interface list, Lighthouse included, so that list only
reflects the SDK version. The headset is added by SteamVR's own `oculus` driver (VD then shims it), and vrserver has
loaded `VirtualDesktop.LibOVRRT64_1.dll`, VD's stand-in for Meta's LibOVR. So frames go: compositor, then SteamVR's
oculus driver, then LibOVR's `ovr_EndFrame`/`ovr_SubmitFrame`, answered by VD. LibOVR's frame submission is a public,
long-stable API in which each layer has a type (eye view with render pose, quad, and so on).

The probe (`src/driver_probe/`, built to `build/driver_probe/poxprobe`) is a SteamVR driver add-on with no devices. From
its per-frame callback it finds driver_oculus's pointers to VD's `ovr_EndFrame`/`ovr_SubmitFrame`, points them at a
pass-through, and logs layer counts, types, flags and raw bytes for the first frames, for each new set of layer types,
and every 900 frames. It restores the pointers at shutdown. Rehearsed with a fake LibOVR and fake oculus driver: all
40 frames passed through with results unchanged, and calls still worked after the probe was unloaded. Registered on
2026-11-05 with `vrpathreg adddriver`; remove with `vrpathreg removedriver <that folder>`.

Results (2026-11-05, second run; the first hooked nothing because the scan skipped sections spanning several memory
regions, and VD exports `ovr_SubmitFrame2`, not `ovr_SubmitFrame`). driver_oculus keeps a table of 79 LibOVR pointers at
`+0xdb330`, with `ovr_EndFrame` at `+0xdb400`; frames go through `ovr_EndFrame`. Layers are `ovrLayerEyeFov` (type 1)
with the current header (Type, Flags, 128 reserved bytes), then ColorTexture[2], Viewport[2], Fov[2], RenderPose[2],
SensorSampleTime. Decoded values match: the headset's FOV (1.376/0.839/1.428/0.966), eye positions 64 mm apart at head
height, timestamps 11 ms apart.

- One layer, 4608 x 4896 (SteamVR's resolution), one fixed swap chain: before the game started, during what was likely
  the dashboard, and after quitting. SteamVR has composited everything into it.
- Two layers while the game ran: layer 0 is a different swap chain at 4301 x 4570 (the game's own resolution, likely
  Half-Life: Alyx's adaptive resolution), layer 1 the 4608 x 4896 one; both with the same pose and timestamp.

So during play SteamVR passes the game's own image to the headset driver untouched, as layer 0 with its pose, and puts
overlays in a separate layer on top. Not yet checked: the pixels, to confirm overlays are only in layer 1; which
swap-chain index holds the submitted image; whether the pose is the game's render pose (it equals layer 1's). A capture
driver built on this would read layer 0 through `ovr_GetTextureSwapChainBufferDX`. It applies to Virtual Desktop
setups, where frames pass through SteamVR's oculus driver and LibOVR. The probe was removed with `vrpathreg
removedriver` after this run.

Those three points were then checked live in Blade & Sorcery (phase 0 of `capture-driver-plan.md`): overlays are only
in layer 1, the submitted image is the one before the current swap-chain index, and the layer's pose fits the picture
(correlation 0.985 / 0.975). The layer's FOV also showed that the compositor DLL had up and down swapped, from reading
OpenVR's `GetProjectionRaw` top/bottom literally: "bottom" is the up tangent. Fixed; on the DLL's B&S recording the
removable share of the shake goes from 80% to 90%.

### Setup on this PC (2026-11-05)

- SteamVR and the Virtual Desktop driver are installed.
- The active OpenXR runtime was VDXR at last check. It changed from Meta's during this work.
- Visual Studio 2022 Build Tools and the Windows SDK are installed.
- Ghidra 12.2 should be able to run with the installed JDK 25, and would be needed for the compositor work.

## Method and limits

- REA itself was not run. Its install was blocked by a permission check, and its native analysis needs
  Ghidra, IDA, Hopper, Kuna, Rizin or objdump, none of which are installed here.
- A small custom PE parser and x86-64 decoder were used instead. It failed on 1,237 of 150,481 swept
  instructions, mostly outside the code discussed here.
- `ovr_*` names in the generated listings are shifted by one entry, because of how the name-to-slot map
  was built. Names here were corrected by checking arguments and struct offsets. For example, the
  `DefaultEyeFov` offset identifies `ovr_GetHmdDesc`.
