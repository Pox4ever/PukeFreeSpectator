@echo off
rem Removes PukeFreeSpectator. Windows asks for administrator rights. Settings and logs are kept.
if exist "%ProgramFiles%\PukeFreeSpectator\Uninstall.ps1" (
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%ProgramFiles%\PukeFreeSpectator\Uninstall.ps1"
) else (
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0files\Uninstall.ps1"
)
