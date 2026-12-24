@echo off
setlocal
set "ROOT=%~dp0"
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%i"
if not defined VSROOT (
  echo Visual Studio C++ Build Tools were not found.
  exit /b 1
)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

set "OUT=%ROOT%build"
if not exist "%OUT%\obj" mkdir "%OUT%\obj"
set "CFLAGS=/nologo /std:c++20 /EHsc /O2 /W4 /wd4100 /MT /DUNICODE /D_UNICODE /I "%ROOT%third_party\openxr\include" /I "%ROOT%third_party\openvr" /Fo"%OUT%\obj\\" /Fd"%OUT%\obj\\""

cl %CFLAGS% /LD "%ROOT%src\layer\pox_layer.cpp" /Fe"%OUT%\pox_layer.dll" /link d3d11.lib d3d12.lib dxgi.lib shell32.lib ole32.lib advapi32.lib || exit /b 1
copy /y "%ROOT%src\layer\XR_APILAYER_POX_stabilizer.json" "%OUT%\" >nul

rem A running viewer locks its exe, but Windows allows renaming it, so the new build can go in beside it.
rc /nologo /fo "%OUT%\obj\viewer.res" "%ROOT%src\viewer\viewer.rc" || exit /b 1
cl %CFLAGS% "%ROOT%src\viewer\viewer.cpp" "%OUT%\obj\viewer.res" /Fe"%OUT%\pox_viewer_new.exe" /link /SUBSYSTEM:WINDOWS d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib shell32.lib ole32.lib comctl32.lib dwmapi.lib windowsapp.lib || exit /b 1
del /q "%OUT%\pox_viewer_old*.exe" >nul 2>nul
if exist "%OUT%\pox_viewer.exe" ren "%OUT%\pox_viewer.exe" "pox_viewer_old%RANDOM%.exe"
copy /y "%OUT%\pox_viewer_new.exe" "%OUT%\pox_viewer.exe" >nul || exit /b 1
copy /y "%ROOT%src\viewer\pukefreespectator.vrmanifest" "%OUT%\" >nul
if not exist "%OUT%\profiles" mkdir "%OUT%\profiles"
del /q "%OUT%\profiles\*.ini" >nul 2>nul
copy /y "%ROOT%profiles\*.ini" "%OUT%\profiles\" >nul || exit /b 1

cl %CFLAGS% "%ROOT%tests\test_stabilizer.cpp" /Fe"%OUT%\test_stabilizer.exe" || exit /b 1
cl %CFLAGS% "%ROOT%tests\test_e2e.cpp" /Fe"%OUT%\test_e2e.exe" /link d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib user32.lib || exit /b 1
cl %CFLAGS% "%ROOT%tests\fake_game.cpp" /Fe"%OUT%\fake_game.exe" /link d3d11.lib dxgi.lib d3dcompiler.lib user32.lib || exit /b 1

cl %CFLAGS% "%ROOT%tests\test_update.cpp" /Fe"%OUT%\test_update.exe" /link user32.lib shell32.lib ole32.lib windowsapp.lib || exit /b 1

cl %CFLAGS% "%ROOT%tests\test_minimize.cpp" /Fe"%OUT%\test_minimize.exe" /link d3d11.lib dxgi.lib user32.lib windowsapp.lib || exit /b 1
cl %CFLAGS% "%ROOT%tests\test_idle.cpp" /Fe"%OUT%\test_idle.exe" /link d3d11.lib dxgi.lib d3dcompiler.lib dwmapi.lib user32.lib windowsapp.lib || exit /b 1

cl %CFLAGS% "%ROOT%tests\mirror_probe.cpp" /Fe"%OUT%\mirror_probe.exe" /link d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib user32.lib shell32.lib ole32.lib || exit /b 1

rem SteamVR locks pox_compositor.dll once loaded. Windows still allows renaming a loaded DLL, so move it aside.
rem The new build takes effect the next time SteamVR starts.
cl %CFLAGS% /LD "%ROOT%src\compositor\pox_compositor.cpp" /Fe"%OUT%\pox_compositor_new.dll" /link d3d11.lib dxgi.lib shell32.lib ole32.lib || exit /b 1
del /q "%OUT%\pox_compositor_old*.dll" "%OUT%\pox_compositor_t*.dll" >nul 2>nul
if exist "%OUT%\pox_compositor.dll" ren "%OUT%\pox_compositor.dll" "pox_compositor_old%RANDOM%.dll"
copy /y "%OUT%\pox_compositor_new.dll" "%OUT%\pox_compositor.dll" >nul || exit /b 1
cl %CFLAGS% "%ROOT%src\compositor\inject.cpp" /Fe"%OUT%\pox_inject.exe" || exit /b 1
cl %CFLAGS% "%ROOT%tests\fake_openvr_game.cpp" /Fe"%OUT%\fake_openvr_game.exe" /link d3d11.lib dxgi.lib d3dcompiler.lib user32.lib shell32.lib ole32.lib || exit /b 1

rem The capture driver: an add-on folder with the manifest and bin\win64\driver_poxcapture.dll. SteamVR locks the DLL
rem while it runs, so the new build goes in beside it and takes effect when SteamVR next starts.
set "CAPTURE=%OUT%\capture_driver\poxcapture"
if not exist "%CAPTURE%\bin\win64" mkdir "%CAPTURE%\bin\win64"
copy /y "%ROOT%src\capture_driver\driver.vrdrivermanifest" "%CAPTURE%\" >nul
cl %CFLAGS% /LD "%ROOT%src\capture_driver\capture_driver.cpp" /Fe"%CAPTURE%\bin\win64\driver_poxcapture_new.dll" || exit /b 1
del /q "%CAPTURE%\bin\win64\driver_poxcapture_old*.dll" >nul 2>nul
if exist "%CAPTURE%\bin\win64\driver_poxcapture.dll" ren "%CAPTURE%\bin\win64\driver_poxcapture.dll" "driver_poxcapture_old%RANDOM%.dll"
copy /y "%CAPTURE%\bin\win64\driver_poxcapture_new.dll" "%CAPTURE%\bin\win64\driver_poxcapture.dll" >nul || exit /b 1
rem Its rehearsal: fakes of Virtual Desktop's LibOVR and SteamVR's oculus driver, under their real names, beside the test.
set "DRIVERTEST=%OUT%\driver_test"
if not exist "%DRIVERTEST%" mkdir "%DRIVERTEST%"
cl %CFLAGS% /LD "%ROOT%tests\fake_libovr.cpp" /Fe"%DRIVERTEST%\VirtualDesktop.LibOVRRT64_1.dll" || exit /b 1
cl %CFLAGS% /LD "%ROOT%tests\fake_oculus_driver.cpp" /Fe"%DRIVERTEST%\driver_oculus.dll" || exit /b 1
cl %CFLAGS% "%ROOT%tests\test_capture_driver.cpp" /Fe"%DRIVERTEST%\test_capture_driver.exe" /link d3d11.lib d3d12.lib dxgi.lib || exit /b 1

cl %CFLAGS% "%ROOT%tests\capture_probe.cpp" /Fe"%OUT%\capture_probe.exe" /link d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib user32.lib shell32.lib ole32.lib || exit /b 1

echo Build OK: %OUT%
