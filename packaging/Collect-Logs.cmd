@echo off
rem Puts PukeFreeSpectator's and SteamVR's logs in one zip on your desktop, to send when something doesn't work.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0files\Collect-Logs.ps1"
pause
