# Viewer wishlist

Requested by the user. All four are built and pass automated tests, but haven't been judged in real use.

## 1. Option to never mirror SteamVR

Built. The SteamVR mirror is off by default, so the window stays black until a game is captured. The panel has an
option to use it as a fallback, and "Show overlays" still uses it.

## 2. Buttons that OBS doesn't capture

Built. A separate control panel (`T`) holds the presets and options. It's a separate window, and Game Capture only
copies the viewer's swap chain, so it can't appear there. Window and Display Capture see it like any window (it was
marked `WDA_EXCLUDEFROMCAPTURE` until 2026-12-21, which only kept it out of the player's own screenshots).

## 3. Named presets

Built. Picking Custom shows the sliders, and "Save as preset" stores them under a chosen name, for example one per
game. Saved presets are in `%LOCALAPPDATA%\PukeFreeSpectator\presets.ini`.

Possible follow-up: choose a preset automatically for each game. The capture DLL already knows which process
submitted the image, so this is possible, but it hasn't been requested.

## 4. Better OBS integration

Built. Use **Game Capture** on `pox_viewer.exe` with OBS's default settings. "Output size" gives OBS a fixed resolution.

Since 2026-12-24 the window is locked to a fixed size: no resizing, maximizing or snapping (`LockOrFreeSize`). Before, it only
kept its shape, and Window Capture, which gets the window as it is on the screen, got whatever size it was dragged to. If it's
moved to a monitor with another scaling, it's sized again. The price: no small window on the screen with a 1080p output any more.
Hiding the picture does that job.

On a 1080p screen a window with a 1080p picture doesn't fit, and it covered the controls, which went away with it when it was
minimized. So since 2026-12-24:

- The controls are a window of their own, with their own place on the taskbar. They no longer stay on top of the picture: T
  brings them to the front if something covers them.
- While they're closed, minimized or behind the picture, "Press T for settings" is in the corner of the picture (`hint.h`). A click
  on it opens them, since the key only works while the viewer has the keyboard. It's a window of its own above the viewer's:
  Window and Game Capture don't have it, and Display Capture leaves it out (`WDA_EXCLUDEFROMCAPTURE`).
- "Hide picture" moves the picture out of sight, as minimizing does. Hidden, it doesn't have to fit on the screen, so it has the
  whole output size (`MoveOutOfSight`, `WM_GETMINMAXINFO`). `test_minimize` records 1920x1080 that way on a screen it
  pretends is 900 pixels high.
- OBS needs two pictures to follow a new size: the first only makes it prepare for that size (`on_frame_arrived` in its
  winrt-capture.cpp). Without a game nothing in the window changes, so from 720p to 1080p OBS kept a 1281x721 piece of it until
  something moved. The viewer now refreshes its window six times after a new size (`RefreshNewSize`). `test_idle` checks it with a
  recorder that works as OBS does (`ObsCapture`).
- What OBS gets then changes size when the picture is hidden or shown. OBS's "Fit to Screen" evens that out: it gives the source
  a box as big as the scene.

Tested against OBS 32.2.2 with `fake_game` feeding the real viewer: hooked in 6 of 6 starts in either order, stayed live
for a 60-second run, recovered after a window resize, and delivered 1920x1080 from a 1280x720 window. The user confirmed
it stays live in a real VR game (2026-11-05).

### See-through while waiting for a game

Without a game, the viewer's window is see-through instead of black, so OBS shows the sources below it (2026-12-22). The
main window has no surface of its own (`WS_EX_NOREDIRECTIONBITMAP`); the picture is in a child window (`PoxVrPicture`)
that's hidden while there's nothing to show (`ShowNothing`). Releasing the swap chain instead doesn't work: Windows keeps
showing its last frame as opaque. Drawing during a game is unchanged.

Checked with Windows.Graphics.Capture, which OBS's Window Capture uses: alpha 0 before, between and after games, 255
during them, also after a resize. OBS blends by that alpha (`winrt-capture.cpp`). In fullscreen it stays black, since an
invisible window over the whole screen would swallow clicks. For Game Capture the last frame is cleared with alpha 0,
which needs its "Allow Transparency"; that's not tried in OBS.

A game that sends nothing for a second, as in a long loading screen, counts as waiting. That used to be black.

Since 2026-12-24 it's a choice, "While no game is running" on the App tab: transparent (the default), black, or a picture or
GIF of the player's. The picture is drawn into the viewer's own swap chain, so Game Capture and a fixed output size work
with it too. That swap chain has no transparency on the screen, so see-through parts of a picture come out black. For that,
"Transparent" with the picture below it in OBS does the job.

### Window Capture on "Automatic" (2026-12-24)

OBS's Window Capture starts on the capture method "Automatic", and that gave black. OBS then goes by the window's class name
(`choose_method` in `window-capture.c`, the same in 30.0.0, 33.0.3 and today's source): "Chrome" or "Mozilla" anywhere in it,
or one of a list of whole names, gets Windows.Graphics.Capture. Everything else gets BitBlt, which can't see a picture drawn by
the graphics card. So the viewer's window class is now `PoxVrViewer.Mozilla`.

Checked in OBS 33.0.3 with a new source and nothing changed but the window: the old name gives black, the new one the moving
picture. Other ways that were looked at:

- **`SDL_app`**, one of the whole names: OBS finds a window again by its class, and Steam and many games use that one too.
- **Making BitBlt work:** needs a window with a surface of its own, so no more see-through while waiting for a game.

The cost: a source made with an older version looks for the old class and shows nothing until the window is picked again,
once. That also goes for Game Capture set to this window.

### Why Game Capture used to freeze

RivaTuner Statistics Server (RTSS, installed with MSI Afterburner) loads `RTSSHooks64.dll` into every program and patches
DXGI's `Present`, `Present1` and `ResizeBuffers`. OBS patches the same functions. With RTSS's patch in place, OBS either
delivered one frame and froze with no error, or looped on "capture stopped".

`src/viewer/rtss_guard.h` removes RTSS's patch from the viewer's own process. If RTSS changes how it patches, the guard
stops matching and the freeze returns. The manual fix then is to set RTSS's "Application detection level" to None for
`pox_viewer.exe`. Other overlays that patch `Present` could cause the same freeze; only RTSS is handled.

To check whether the hook is live, read the texture named by `CaptureHook_HookInfo<pid>`: an attached hook with no errors
in OBS's log can still be frozen.

## 5. Fill the black edges

Built, on by default (`B`, or "Blur-fill the black edges" on the panel). When the stabilized view looks past the captured
picture, for example during a fast head turn, it shows a mirror image of the picture instead of black. The mirror image
gets blurrier (up to 64 texels) and slightly darker the farther it is from the edge. `test_e2e` checks that the picture
itself is unchanged, the join has no visible step, and a texture's unused area never shows up in the fill. Not yet
judged in a real game. It costs a copy of the picture and a mip chain per frame; the GPU cost hasn't been measured.

## 6. Both eyes

Built, on by default. The panel's "Main (dominant) eye" picks the eye the view is seen from (`E` swaps it). "Other eye
fills the side" (`D`) adds the other eye for what the main eye can't see, and the view widens to cover both. The main
eye's area is untouched, so the centre has no doubling. The other eye takes over across a band 6% of the main eye's
width at its edge.

Because the eyes are about 6 cm apart, nearby things don't line up at the join on their own. "Line up the eyes at the
join" runs a compute shader each frame that tries 64 depths, from infinitely far to 25 cm, and draws the other eye's
strip as if it were at the depth where both eyes match best along the join. Things at other depths inside the strip can
show slight doubling. A plain join (a flat wall colour) keeps the last answer.

Per-row depth (2026-11-05): with one depth for the whole join, Blade & Sorcery showed a nearby wheel and pillar twice
whenever the far sky decided the depth. The join is now searched in 48 rows, each with its own depth. The lens mask's
black pixels are skipped, and rows with nothing to go by (plain sky) borrow from their neighbours and the join as a whole.
The cross-fade is half as wide (3% of the main eye), and where the eyes still disagree after lining up, the main eye is
kept instead of blended, so a leftover misfit shows as a small step rather than a ghost. Checked offline on frames
grabbed from the game: the doubled pillar edge lines up. The "glare" on that side was partly real: the left eye sees a
large glowing planet that's outside the right eye's view.

Light band (2026-11-05): the rest of the "glare" was the brightness matching. Measured on game frames, the main eye is
as bright as the other right up to its edge (median main/other 0.96 to 1.01), so there was nothing to correct, and a
per-pixel brightening that only goes one way turned the small differences between the eyes' views into a band up to
25% brighter. Removed. The dark line it had been hiding along the black mask's edge came from bilinear filtering mixing
in the mask's black; near the join the main eye is now filtered with mask texels left out. Tests: black masks 3% and 9%
wide leave the join within 0.1 of 255 of the true view. Left as is: with the view lagging about 20° behind the head, the
far edge of the other eye's own mask can show as a thin black wedge.

Game vignettes (2026-11-06): Into the Radius 2 darkens each eye's picture toward its edges, around the picture's own
centre, so at the join the eyes differ (right/left 0.29 at the right eye's edge, 1.0 in the middle, 1.15 past it) and
the other eye's side showed as a lighter bar. Brightening per pixel had caused the B&S light band, so instead:

- **One shape for the whole picture:** brightness exp(-a d^2), d the distance from the picture's centre (1 at the middle
  of an edge). A compute pass fits a from a 32 x 32 grid of points both eyes see (heavy blur, black mask left out,
  worst-fitting fifth dropped), followed over about a second, ignored below 0.15 (content alone moves it that much in
  B&S) and in full from 0.3. Then both eyes are divided by it. Into the Radius 2: 0.487; B&S frames: -0.04 to 0.06,
  so nothing is undone there.
- **The very edge:** Into the Radius 2 also darkens the outermost ~6% of the picture steeply (the main eye at half the
  other's brightness at its edge even with the vignette undone). Rather than brighten that, the join moves inward
  past it: the main/other brightness in 1%-wide strips from the edge, averaged along the join and over time; the join
  starts after the outermost strip below 0.9 of the innermost ones, at most 10% in. Into the Radius 2: 5%; B&S: 0 to
  3%. A wrong reading only moves the join a little; it can't change brightness.
- **Setting:** "Undo the game's edge darkening" in the panel (on by default) covers both.
- **Checked:** on the grabbed Into the Radius 2 frame the join now matches the left eye alone within 1 of 255 in every
  row band (it was a 58 → 46 step). Tests: a synthetic vignette of 0.48 is measured as 0.474 / 0.481 and the join lands
  within 0.8 of 255 of the true view; with the setting off the same scene is 40 to 58 darker at the join; scenes without
  a vignette measure 0 and keep the join where it was.

Mask fill (2026-11-06): with both eyes, a fast turn showed the other eye's own black mask as black, because the edge
fill only covered points outside both pictures and the mask is inside one. Each eye's working copy is now made by a
small pass that writes alpha = 1 for picture and 0 for exact black (the mask); averaged down the mip chain, colour /
alpha is the picture with the mask left out. A point in a mask now counts as outside that picture: the other eye takes
it, or the fill does, from the first blur level where that spot is mostly picture. The edge fill and the join's blurs
also leave the mask out. Test: the other eye with a 12% mask on its far side, view turned 30°: no black pixels, 89% of
the true brightness against 90% for the same view without a mask. Checked on grabbed frames: the black wedge in B&S
at a 20° lag and Into the Radius 2's at 25° are filled.

Black shadows are not mask (2026-12-20): Into the Radius 2 showed a second staircase in the middle of the picture, only
inside dark areas. Its deep shadows are exactly black, which the mask fill took for lens mask, so the other eye's
shifted picture (or blur) showed through them. Now the mask is learned by shape: for every 4th row, how far out on each
side the picture has ever been lit, widening at once and shrinking back very slowly; only black beyond that is mask. It
starts over when the main eye changes. The older rule that hands dark pixels to the other eye, which worked within 12%
of every side, now only applies on the side of the join. Until a spot at the picture's side has been lit once, a shadow
there still counts as mask. Test (`TestBlackShadows`): black shadow pixels replaced went from 100% to 0.0%, and the lens
mask is still filled. Confirmed live on the same stairs.

`test_e2e` checks it against a camera at the main eye with the wider view, using this headset's measured FOVs:
- far scenery: uncovered area 19.5% with one eye, 0% with both, strip error 0.15 of 255;
- a wall 1 m away, facing it: depth found 1.00 m, strip error 64.5 without the join search and 0.31 with it;
- head turned, one eye canted 3 degrees, view lagging: far scenery still 0.15, the wall 61-91 without the search and
  2.8-4.3 with it, since a turned wall isn't at one distance;
- both eyes through the real layer in D3D11 and D3D12, including both eyes side by side in one image.

Dark bar at the join: pictures darken toward their edges (lens falloff, or the runtime's mask), and the user saw a
dark vertical bar there in Blade & Sorcery. Near the join, the main eye is now brightened to match the other eye's
brightness. Where it's nearly black, the other eye takes over instead. The brightness is compared at two blur levels
and the milder correction wins: a heavy blur alone is pulled down by a black mask beside pixels that aren't dark,
which over-brightened them into the light bar the user then saw in I Expect You To Die 2. Tests, next to the join:
- gradual darkening to 35% over the last 10%: was 17-22 too dark (worst column 35-46), now 0.2 (worst 0.7);
- a hard black mask on the last 3%: the heavy-blur-only version was up to 28 too bright, now at most 3.3;
- both together: at most 1.4 off.

Shared memory is now version 2 (`Local\PoxVrTools.Capture.v2`), so a layer from before this change and the new viewer
don't see each other: the machine-wide layer has to be reinstalled. The compositor DLL publishes both eyes when the
compositor binds an eye's images, after both eye buffers are written for that pass. It ran in Blade & Sorcery through
SteamVR and delivered both eyes, but the user hasn't judged the result yet.

Depth per tile at the join (2026-12-20, parked): to stop near things at the sides from jumping, each row was split into
6 columns, each searched alone. It passed the tests and looked better on frames grabbed from Into the Radius 2, but
live the user found it worse than one depth per row: branches broke apart at the join. The work is in
`docs/parked/join-tiles.patch` (apply with `git apply`), with its own notes in the wishlist part of the patch. Two
findings in it hold for the per-row join too, untried there: the depth is along the main eye's axis but used along the
output view's (10-25% off at the sides when the view lags 12 degrees), and a dark branch against the sky can be handed
over to the other eye as if it were the picture darkening toward its edge, leaving its outlines.

Blurry edges (2026-12-21, tried and undone): The Midnight Walk draws each eye's outer part at lower resolution: at
the main eye's edge its fine detail was 30-50% of the other eye's at the same place, about 90% some 0.2 (of the main
eye's width) further in. A tree across the join showed blurred beside sharp. Moving the join inward to where the main
eye is sharp (measured per strip in `cs_vignette`, 0.16-0.20 there, Into the Radius 2 unchanged) removed that, but put
the join over near things in the middle of the picture (a log about a metre away), which bent and ghosted there:
worse. Instead, the switch "Match the blur at the join" (`matchBlur`, off by default, per game): `cs_blur` finds the
blur level at which the other eye's fine detail matches the main eye's just inside its edge (0.02-0.05), followed
slowly, and the drawing samples the other eye at that level at the join, back to sharp 0.12 past the main eye's edge.
Measured on grabbed frames: The Midnight Walk 1.7-2.1, Into the Radius 2 0-0.15. A dark band that seemed to sit at the
join there was the tree itself (the other eye alone shows it too). seam_lab: `POX_LAB_MATCHBLUR=1`, and it prints each
row's join depth and the brightness strips.

Join depth in dark scenes (2026-12-21): The Midnight Walk's pause menu (black with light text, a few metres away)
was doubled with "Line up the eyes at the join" on and nearly right with it off. Games' pictures are read through an
sRGB view, so the search compared linear light: the dark menu fell under the "black lens mask" cut-off (0.004 linear
is 12/255 in the picture) and bright fog alone picked 0.4-0.5 m. Now the search compares the square root of linear
(close to how bright it looks), with the game's edge darkening undone, and leaves out the mask by the copy's coverage
where it's known. A row whose best fit is the nearest depth tried (25 cm) is a brightness slope, not an answer, and
borrows from its neighbours. Menu rows now 4-8 m; Into the Radius 2 grabs unchanged to the eye.

Cracks in the blur fill, a colour step at the join, doubling with the undoing off (2026-12-21, The Midnight Walk):
- The fill took the first blur level with enough picture, which drew a line at every change of level. `Fill` now fades
  from each level into the next, and from one eye's fill into the other's by how far away their picture is.
- The game's filters mix black into the outermost ~30 of 3072 texels, a dark line beside the fill. `cs_rim` measures
  whether a picture has such a rim (Into the Radius 2 hasn't) and `cs_trim` leaves it out of the coverage like the mask.
- `cs_tint` measures main/other per colour at 24 heights just inside the join, after the vignette, and the other eye is
  multiplied by it there, letting go over a third of the main eye's width.
- The vignette is always measured and always left out when the eyes are compared, also when it isn't undone in the
  picture. Then the brightness step at the join still shows, but nothing is doubled.
- `cs_glow`, `GlowMatch`: a glow is drawn from what each eye sees, so beside a light it can be much brighter in one eye,
  which 24 heights can't follow (nor quickly enough while the head turns). What `cs_tint` leaves is measured in 96 rows
  right at the join and the main eye is brought to the other's there, letting go over 0.3 of the width inward and
  spreading over more rows the further in. Detail isn't touched, so nothing doubles. On a small glow of 50 or 130 against
  80 the join was up to 2.4x as sharp as the glow itself; now at most 1.4x (`TestGlowAtJoin`). Limited to 1.57x.
  **Don't compare the eyes away from the join:** the first version matched the blurred light at every pixel, and a near
  trunk, which stands elsewhere in each eye, got light and dark stripes beside it (`TestNearPostByJoin`).

Drawing costs about 0.7 ms per frame on an RTX 5090 (0.5 before), starting up 0.6 s (0.3 before).

## 7. Distance-aware stabilization (parked: measured no gain)

Why: the warp only corrects rotation. Turning the head also moves the eyes, which sit about 10 cm in front of the neck's
pivot, and leaning moves them more. Nearby things then move more than the rotation explains. How much this matters in
real games isn't measured yet: an earlier "1.24 times" figure for I Expect You To Die 2 came from an analysis error
(see `oculusmirror-analysis.md`). The corrected method finds the effect and the right distance in the fake game. Blade
& Sorcery renders through SteamVR (Unity's OpenVR plugin); the OpenXR instance the layer sees comes from Meta's plugin,
which never starts a session.

Plan, in order:
1. **Measure first.** `capture_probe` now records 12 regions; `analyze_tiles.py` predicts each region's motion from the
   poses, with and without the eye's travel at a range of distances. Validated on the fake game (see the analysis doc).
   Blade & Sorcery, head only: the eye's travel helps at no distance, and rotation alone removes 87% of the sideways
   shake. With thumbstick movement, the head pose explains only about 40% of it, which no head-pose method can fix.
   I Expect You To Die 2 (seated, a desk within reach, 20 s): the eye's travel helps at no distance either. That
   recording is noisier: only about 6 of 12 regions had enough detail (plain walls, the lens mask), and the vertical
   motion barely follows the head (correlation 0.19), most likely the player's hands in view. Rotation alone removes
   about 64% sideways there.
   **Decision: parked.** Neither game shows a gain from the eye's position, so steps 2-6 aren't worth building now.
2. **Steady the position, not only the rotation.** The stabilizer also smooths the eye's position, with its own dead
   zone, and the output camera sits at that smoothed position. A setting picks how strongly, off by default at first.
3. **Distance from the two eyes.** Generalize the join search into a coarse grid, about 16 x 9 tiles over the main eye,
   each finding the distance at which both eyes agree, smoothed over time. Tiles with no detail borrow from their
   neighbours, or fall back to a far distance.
4. **Warp through that distance.** Each output ray hits the scene at its tile's distance from the smoothed position, and
   that point is looked up from the real eye. Exact for things at the estimated distance; things at other distances in
   the same tile keep a smaller error than now.
5. **Test** against a camera really placed at the smoothed position, in scenes with a near wall, a far background, and
   both, with the head turning and leaning. Then compare in the games with `capture_probe`.
6. **Later, optionally:** use the game's own depth where it's available. SteamVR imports a depth texture when a game
   submits one, and OpenXR has a depth layer extension. That gives exact per-pixel distance but needs hole filling where
   things hidden in the real view become visible.

Costs and limits: needs both eyes (single-eye capture would keep rotation only). A coarse grid can't separate a hand from
the wall right behind it within one tile, so edges of near objects may wobble slightly. Moving the output camera shows a
little of what the eye didn't see, filled by the existing edge fill.

## 8. Video memory (measured 2026-12-22, not a leak)

Task Manager showed 1.2 GB for the viewer in Into the Radius 2, with both eyes and blur-fill on. That's the render size:
4608x4896 per eye, so 86 MB per picture. Measured 1173 MB; the pictures add up to 1090:

| What | Pictures | MB |
| --- | --- | --- |
| Shared with the game (`kSlots` = 4, two eyes) | 8 | 688 |
| The reader's own copies (`local_`, `localOther_`) | 2 | 172 |
| Copies with smaller versions for blurring and lining up (`MipCopy`) | 2 x 4/3 | 229 |
| Window, Direct3D and driver (the remainder) | | about 80 |

**The shared 688 MB is counted twice.** Windows adds it to both the game and the viewer, but it exists once: a test with
8 shared pictures of this size showed about 700 MB in each of two programs, while the card's total rose by 736 MB for the
first and 38 MB for the second. So the viewer itself takes about 480 MB, and everything together about 1.2 GB.

It grows with the render size: about 12.7 pictures plus 80 MB. Calculated for 2016x2240 per eye: about 300 MB. Without
"Other eye fills the side" the picture part halves.

What could be saved without changing the picture:

1. **Skip the reader's own copies: 172 MB, and one full copy per eye less per frame. Built (2026-12-23), so the table's
   second row is gone** and it's about 10.7 pictures now. The viewer reads the shared pictures directly, and the slot stays
   claimed (`viewerReadingSlot`) until the graphics card is through with them. `capture_probe`, `seam_lab` and the tests
   still get copies. Measured with a fake game: 135 MB instead of 151 at 1440x1440 per eye, 368 instead of 427 at
   2740x2740. The viewer also sleeps while it waits for the graphics card now, but no clear processor saving was measured:
   2.5-4.1% of a core instead of 5.6-14.4% at the small size, 5.9-7.2% instead of 1.2-5.5% at the big one. Graphics card use
   is the same (7.4% and 7.7%). In Blade & Sorcery on an Index at 116 pictures a second the viewer took about 20% of an
   RTX 3080 Ti; with the frame rate limit (section 9) it takes 9%.
2. **Three shared slots instead of four: another 172 MB.** Riskier: every source and the viewer must agree on it
   (a new protocol version), and with a stuck fence the reader needs the frame from three frames ago.
3. **Copy only the strip of the other eye that's shown.** Could save the most, but the mask, darkening and join
   measurements use more of that picture than is shown. Needs its own investigation.

4. **Copies at half size when the picture is drawn at half its size or smaller. Built (2026-12-24).** At 4608x4896 per eye
   and a 1080p output there are more than two texels for every pixel, so the full-size copy was mostly skipped over. `MipCopy`
   now leaves out its largest level then (`HalfIsEnough`). Measured on a RTX 5090 at 4608x4896: the viewer's memory 817 MB
   instead of 996, its drawing 0.33 ms instead of 0.41. The picture gets better too: on saved frames of Into the Radius 2,
   against a drawing 4 times finer, the error fell from 1.9-2.5 to 1.2-1.8 of 255, and pixels more than 16 off from
   0.5-0.75% to 0.13-0.27%. That was shimmer in leaves and gravel. Below that limit (an Index's 2740x2740, or 3072x3264,
   at 1080p) nothing changes.

Not worth doing: capturing at a lower size. That does change the picture.

### What the viewer costs the game (measured 2026-12-24)

A fake game that keeps the RTX 5090 full, 11 ms a frame at 4608x4896 per eye, sent through the real layer. What each setup adds
to the game's frame:

| Setup | Added |
| --- | --- |
| Only the layer's copies, no drawing | 0.1 ms |
| The viewer at 60 pictures a second | 1.0 to 1.5 ms |
| The same, drawing nothing but still showing a picture | 0.8 ms |
| The same, drawing but never calling `Present` | 0.3 ms |
| 60, minimized | 0.2 ms less than shown |
| 30 pictures a second | 0.5 ms |

So most of it is Windows putting a new picture on the screen, which any window that changes 60 times a second costs. The
half-size copies made no difference here that could be told from the noise. Tried and left out:

- **Low graphics priority** (`SetGPUThreadPriority(-7)`) halves the cost, but only because the viewer then gets to draw 15 to 25
  pictures a second instead of about 55. High priority costs the game more.
- **Three buffers instead of two:** no difference.
- **Copying only the frames that will be drawn** (two of three at 90 Hz with the limit at 60): could save 0.03 ms of the 0.1.
  Not worth a new protocol version.

## 9. Frame rate limit (built 2026-12-23)

"Frame rate" on the App tab: no limit, 30, 60 (the default) or 120 pictures a second. `FrameLimiter` divides time into turns
and draws the newest picture at the start of each. In Blade & Sorcery (116 a second) it brought the viewer from 20.8% to
9.1% of the graphics card. With a fake game making 120 a second: 6% at 60, 12-13% at 120 and without a limit.

What a 60 fps recording gets was measured with a game that colours every frame differently, on a 165 Hz screen. "Repeated"
is how many of the recording's frames show the same picture as the one before:

| Recorded as | No limit | 60 | 120 |
| --- | --- | --- | --- |
| OBS 33.0.3 does with Window Capture | 15.8% | 17.8% | 14.0% |
| OBS's newest source does (`MinUpdateInterval`, not released yet) | 3.7% | 16.9% | 4.0% |
| Game Capture (calculated from when the viewer draws, not recorded) | 0.8% | 1.2% | 0.4% |

So with today's OBS the limit hardly matters: Windows hands over about 50 pictures a second whatever the viewer does, since it
keeps 1/60 s between them and that rounds up to 3 refreshes of the screen. Once OBS has the newer way, 120 will record
smoother than 60, for twice the graphics card use: look at the default again then. Not tried: a real OBS recording, Game
Capture, and a 60 or 120 Hz screen.

## 10. Dark sides on a Valve Index (fixed 2026-12-23, seen live with one eye, not yet with both)

In Blade & Sorcery the sides showed black patches and a hard, angled edge between the eyes, worse with "Undo the game's edge
darkening" on. The game doesn't darken its edges (measured 0.00 to 0.03). Two causes:

- **Glow in the mask.** The game draws light glows over the black lens mask too: 1 to 3 of 255, up to 20 beside a light. The
  mask was learned as "never lit", so those parts passed for picture and were shown as black.
- **A round mask.** The Index's mask covers 23% of each picture and starts at 5% of the width in the middle, far more in the
  corners. The join, its depth search, brightness match and blending were all measured from a straight side, so near the
  corners they looked at black. "Undo" also matches brightness by distance from that side, hence worse with it on.

Now SteamVR's own shape of the mask is used (it matched the pictures within 0.15% of the width), and the join follows its
edge. `TestRoundLensMask`: the largest step between neighbouring pixels went from 120-156 of 255 to 3 at most, and a game that
draws no mask looks exactly as before.

The first version passed every test and still failed live, in two ways. It stopped using the shape once 1% of the mask was
clearly lit, and a torch just past the lens edge lit more than that: filled one moment, black two seconds later. It now
compares the brightness on both sides of the edge, and needs a second of the same answer to change its mind. And the shape
was only passed on with "Other eye fills the side" on, so with one eye the blur fill left the sides black. The test now has a
torch behind the mask, and one eye as well as both, turned either way; the first version fails 7 of its checks.

To repeat it on saved frames: put `mask0.bin` and `mask1.bin` (left and right eye, 512 pairs of floats, see `lens_mask.h`)
beside them for `seam_lab render`. `POX_LAB_NOMASK=1` ignores them, and `POX_LAB_LEAK=1` starts with a frame that has light in
the mask, which is what brings the fault out.

### Optional

**Spout2 output:** the viewer would publish its image as a shared GPU texture for a Spout plugin in OBS, which isn't
installed here. Only worth adding if Game Capture turns out not to be good enough.

## 11. Updates (built 2026-12-23)

The viewer finds new versions among the project's GitHub releases and installs them, by itself or on a click (how that works and
how to publish one: "Updates and releases" in CLAUDE.md). Choices made:

- **At the start, not before it.** The viewer opens as always and looks meanwhile, so a slow or missing connection never holds it
  up. With an update it closes and opens again after a few seconds.
- **Not while SteamVR opened it.** Windows asks for permission on the desktop, which nobody sees with a headset on. The update is
  downloaded and waits until SteamVR closes.
- **One try per version.** After a "no" to Windows, or an update that failed, only the button tries that version again.
- Seen live on 2026-12-23: 2026.12.23.1 updated itself to 2026.12.23.2 in Program Files, and SteamVR then opened the new one.
  Not yet seen: an update that waited for SteamVR to close, and a first install that SteamVR opens without the viewer having
  been opened by hand.
