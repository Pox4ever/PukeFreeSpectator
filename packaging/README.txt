PukeFreeSpectator
=================

A stabilized spectator view of your VR game, in a window on your desktop: smooth like a camera instead of shaking
with your head, without SteamVR's overlays. Made for streaming or recording (OBS can capture the window).


What you need
-------------
- Windows 10 or 11, 64-bit.
- SteamVR. Works with any headset SteamVR runs (Valve Index, Quest through Virtual Desktop, and others).
- Administrator rights once, to install.


Install
-------
1. Extract the whole zip somewhere (any folder).
2. Double-click Install.cmd. Windows asks for administrator rights: say yes.
   It installs into C:\Program Files\PukeFreeSpectator and adds a "PukeFreeSpectator" shortcut to the desktop and Start menu.
3. Only if you use a Quest through Virtual Desktop: also run "Capture driver (Quest + Virtual Desktop only).cmd".
   Valve Index and other headsets: skip this, it does nothing for them.

If Windows says "Windows protected your PC" when you run something from the zip: click "More info", then "Run anyway".
The files aren't signed, which is why it asks.


Use
---
1. Start PukeFreeSpectator (desktop shortcut). A window and a small controls panel open.
   It also opens by itself whenever SteamVR starts, and closes when SteamVR does. (If SteamVR was running while you
   installed: from the next time on, after you opened PukeFreeSpectator once yourself.) To stop that,
   turn off "Open with SteamVR" in the panel (or in SteamVR's settings, under Startup / Shutdown overlay apps).
2. Start SteamVR and a game, as usual.
3. The window title says where the picture comes from:
     "overlay-free capture (game)"        an OpenXR game, captured inside the game
     "overlay-free capture (compositor)"  any other SteamVR game, captured inside SteamVR
     "overlay-free capture (driver)"      Quest + Virtual Desktop with the capture driver
     "waiting for a game"                 nothing captured yet (menus and the SteamVR dashboard aren't captured)
   On a Valve Index, SteamVR games show "(compositor)". It can take up to 20 seconds after SteamVR starts.

Controls: T shows or hides the controls panel, and brings it to the front if something covers it. While it's
hidden, a small reminder of that is on the picture; click it to open the panel too. OBS and recordings don't get the reminder.
Hold the mouse over a setting to see what it does and what to pick.
Drag the panel's edges to resize it; if it's too small for everything, it scrolls. The presets (Wide, Narrow, Mild, Strong) set how steady the view is;
"Off" shows your head movement unchanged. "Custom" has sliders: click a preset under "Start from a preset" to load
its values, adjust them, and save the result under a name if you like. In the panel you can pick your dominant eye, use both eyes for a wider view,
blur-fill the black edges that appear when you turn fast, and set the output size for OBS.
With an output size of 720p, 1080p or 1440p the window takes that size and can't be resized, so that OBS always gets the same
picture. Choose "Window" to resize it by hand.
"Match the blur at the join" (under Eyes, off by default) helps in games that draw the edges of each eye blurred: there
something crossing the join between the eyes can look doubled, sharp on one side and smeared on the other.

Settings per game: a new game uses your general settings. While it runs, the panel shows its name with two buttons,
"General settings" and "This game's own"; press X to swap between them and compare. The game's own start as a copy of
the general ones. Changes are saved at once, to whichever of the two is chosen, and that choice is used the next time
you play. Some games come with their own settings ready-made. The line below the buttons says whether you're using those
and how many you changed; "Reset" puts them back. What's on the panel's "App" tab, like your main eye and the output
size, is the same for every game. "Copy" puts a game's settings on the clipboard as text, to send to someone else;
to use settings you got, copy their text and press "Paste".

OBS: add a "Window Capture" and pick the PukeFreeSpectator window. The capture method can stay on "Automatic".
Did OBS lose the picture after an update from version 2026.12.24 or older? Pick the window again in the source's properties,
once.
"While no game is running", on the panel's "App" tab, is what the window shows then, on your screen and in OBS:
- Transparent (how it starts): you see through it. Put a picture or a "be right back" scene below it in OBS's source list, and
  that shows instead. In fullscreen it's black.
- Black.
- Picture: a picture or GIF of yours. It's shown whole, with black around it if its shape is different; parts of it that are
  transparent are black too. Leave the file where it is, or choose it again.
A game that sends no picture for a second, like in a long loading screen, counts as no game.
The picture and the controls are two windows. If the picture is in your way, click "Hide picture" in the controls, or minimize
it: OBS keeps getting it. "Show picture", or the picture's window on the taskbar, brings it back.
Is your screen too small for the output size you chose? Then the picture is smaller while it's on your screen, and has its full
size while it's hidden. To fill your scene either way, right-click the source in OBS once and choose Transform > Fit to Screen.
"Frame rate" on the panel's "App" tab is the most pictures drawn a second. Set it to what you stream or record at; it starts
at 60. "No limit" takes about twice as much from the graphics card, and is only for watching on a fast screen.
"Game Capture" works too; there, tick "Allow Transparency" for the same effect.


Updates
-------
When it opens, PukeFreeSpectator asks GitHub (where it's published) whether there's a newer version. If so, it downloads and
installs that before a game starts, and opens again. Windows asks you to allow it, as it did for the install. If SteamVR
opened it, it waits until SteamVR closes, so that nothing interrupts you while you play. Say no, and it won't ask again for
that version; the "Update" button still installs it.
On the panel's "App" tab, under Updates, you can choose "Tell me" (it only says when there's a new version) or "Off" (it
never looks by itself). "Check now" looks at once. Your settings are kept. Nothing about you or your PC is sent.


Games with anti-cheat
---------------------
The OpenXR part loads into OpenXR games. For an online game with anti-cheat, leave it out: add the game's exe name
(for example SomeGame-Win64-Shipping.exe) on its own line to
  %LOCALAPPDATA%\PukeFreeSpectator\disabled-games.txt
(paste that path into Explorer's address bar to get there).


Something doesn't work?
-----------------------
Double-click Collect-Logs.cmd. It puts a zip of the logs on your desktop (PukeFreeSpectator's and SteamVR's logs, settings,
and a short system summary: Windows version, graphics card, SteamVR version; no other files, and nothing is sent).
Send that zip to whoever gave you this, and say which game and what you saw.


Uninstall
---------
Double-click Uninstall.cmd (or remove "PukeFreeSpectator" in Settings > Apps). Close SteamVR and games first.
Your settings and logs stay in %LOCALAPPDATA%\PukeFreeSpectator; delete that folder too if you want them gone.
