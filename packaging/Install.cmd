@echo off
rem Installs pox-vr-tools for all users. Windows asks for administrator rights.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0files\Install.ps1"
