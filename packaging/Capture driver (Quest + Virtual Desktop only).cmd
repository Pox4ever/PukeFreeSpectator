@echo off
rem Only for a Quest on Virtual Desktop: registers the capture driver with SteamVR. Not for Valve Index or other headsets.
rem Install PukeFreeSpectator first. Run again with 'remove' to take it out: this file remove
set ACTION=%1
if "%ACTION%"=="" set ACTION=install
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%ProgramFiles%\PukeFreeSpectator\tools\capture_driver.ps1" %ACTION%
pause
