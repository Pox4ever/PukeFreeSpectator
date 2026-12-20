# PukeFreeSpectator

A stabilized spectator view of a VR game in a desktop window: smooth like a camera instead of shaking with the player's
head, without SteamVR's overlays. For streaming and recording with OBS.

Works today on a Quest 3 through Virtual Desktop and SteamVR. **Valve Index is the next target and hasn't been tried.**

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
```

Each test ends with "all passed". They need a real graphics card, but no headset and no SteamVR.

## Install

```powershell
powershell -ExecutionPolicy Bypass -File tools\make_package.ps1
```

That makes `dist\PukeFreeSpectator-<date>.zip`. Extract it and run `Install.cmd` (asks for administrator rights). The zip's
`README.txt` is the user guide; its source is [packaging/README.txt](packaging/README.txt).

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
