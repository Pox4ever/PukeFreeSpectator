@echo off
rem Installs PukeFreeSpectator for all users. Windows asks for administrator rights.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0files\Install.ps1"
