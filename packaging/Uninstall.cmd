@echo off
rem Removes pox-vr-tools. Windows asks for administrator rights. Settings and logs are kept.
if exist "%ProgramFiles%\pox-vr-tools\Uninstall.ps1" (
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%ProgramFiles%\pox-vr-tools\Uninstall.ps1"
) else (
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0files\Uninstall.ps1"
)
