@echo off
rem Builds seam_lab.exe into build\lab. Saves live frame pairs and draws the viewer's output from them, offline:
rem   seam_lab grab <dir> <count> <ms>
rem   seam_lab render <dir> <n> <out.png> [yawDeg] [zoom] [strong]
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%i"
if not defined VSROOT (
  echo Visual Studio C++ Build Tools were not found.
  exit /b 1
)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "OUT=%~dp0..\..\build\lab"
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /std:c++20 /EHsc /O2 /W3 /MT /DUNICODE /D_UNICODE "%~dp0seam_lab.cpp" /Fo"%OUT%\\" /Fe"%OUT%\seam_lab.exe" || exit /b 1
echo Built %OUT%\seam_lab.exe
