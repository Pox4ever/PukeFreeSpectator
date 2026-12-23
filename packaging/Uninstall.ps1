<#
Removes PukeFreeSpectator: the OpenXR layer registration, the capture driver registration (if it was set up), the
shortcuts, the Settings > Apps entry and C:\Program Files\PukeFreeSpectator. Settings and logs in
%LOCALAPPDATA%\PukeFreeSpectator are kept. Run through Uninstall.cmd (or from Settings > Apps), as administrator.
#>
# Started without administrator rights (from Uninstall.cmd): ask Windows for them and run again.
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    try { Start-Process powershell.exe -Verb RunAs -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$($MyInvocation.MyCommand.Path)`"" }
    catch { Write-Host 'Uninstall needs administrator rights; Windows asked and the answer was no.' -ForegroundColor Red; Read-Host 'Press Enter to close' | Out-Null }
    exit
}
$ErrorActionPreference = 'Stop'
function Pause-End { Write-Host ''; Read-Host 'Press Enter to close' | Out-Null }
try {
    $admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    if (-not $admin) { throw 'Run Uninstall.cmd: it needs administrator rights.' }
    $target = Join-Path $env:ProgramFiles 'PukeFreeSpectator'

    $viewer = Get-Process pox_viewer -ErrorAction SilentlyContinue
    if ($viewer) {
        # Ask first: killing it leaves what it shares with a running game in a bad state, which older layers don't notice.
        Write-Host 'Closing the running viewer...'
        $viewer | ForEach-Object { [void]$_.CloseMainWindow() }
        $viewer | Wait-Process -Timeout 5 -ErrorAction SilentlyContinue
        $viewer | Where-Object { -not $_.HasExited } | Stop-Process -Force
        Start-Sleep -Milliseconds 500
    }

    # The capture driver, if it was registered with SteamVR (Quest + Virtual Desktop setups).
    $vrpaths = Join-Path $env:LOCALAPPDATA 'openvr\openvrpaths.vrpath'
    if (Test-Path $vrpaths) {
        $paths = Get-Content $vrpaths -Raw | ConvertFrom-Json
        $vrpathreg = Join-Path (@($paths.runtime)[0]) 'bin\win64\vrpathreg.exe'
        foreach ($d in @($paths.external_drivers) | Where-Object { $_ -and $_ -match '\\poxcapture\\?$' }) {
            if (Test-Path $vrpathreg) { & $vrpathreg removedriver $d; Write-Host "Capture driver unregistered: $d" }
        }
        # The viewer registers itself as a SteamVR app, to start along with SteamVR. Only its line goes.
        $appconfig = Join-Path "$(@($paths.config)[0])" 'appconfig.json'
        if ((Test-Path $appconfig) -and (Get-Content $appconfig -Raw) -match 'pukefreespectator\.vrmanifest') {
            $apps = Get-Content $appconfig -Raw -Encoding UTF8 | ConvertFrom-Json
            $apps.manifest_paths = @(@($apps.manifest_paths) | Where-Object { $_ -notlike '*pukefreespectator.vrmanifest' })
            [IO.File]::WriteAllText($appconfig, ($apps | ConvertTo-Json -Depth 10), (New-Object Text.UTF8Encoding $false))  # without a mark in front, as SteamVR does
            Write-Host 'Removed from SteamVR''s apps.'
        }
    }

    $key = 'HKLM:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit'
    if (Test-Path $key) {
        foreach ($name in (Get-Item $key).Property) {
            if ($name -like '*XR_APILAYER_POX_stabilizer.json') { Remove-ItemProperty -Path $key -Name $name; Write-Host 'OpenXR layer unregistered.' }
        }
    }
    foreach ($lnk in (Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\PukeFreeSpectator.lnk'), (Join-Path $env:PUBLIC 'Desktop\PukeFreeSpectator.lnk')) {
        if (Test-Path $lnk) { Remove-Item $lnk -Force }
    }
    $apps = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\PukeFreeSpectator'
    if (Test-Path $apps) { Remove-Item $apps -Recurse -Force }

    if (Test-Path $target) {
        # This script runs from that folder when started from Settings > Apps, so it can't delete itself there; the
        # folder goes once nothing holds its files (SteamVR holds the capture DLL, a running game the layer).
        try {
            Remove-Item -LiteralPath $target -Recurse -Force
            Write-Host "Removed $target"
        } catch {
            Write-Host "Some files in $target are in use (SteamVR or a game is running?). Close them and run Uninstall again to remove the rest." -ForegroundColor Yellow
        }
    }
    Write-Host ''
    Write-Host 'PukeFreeSpectator is uninstalled. Your settings and logs stay in %LOCALAPPDATA%\PukeFreeSpectator; delete that folder too if you like.' -ForegroundColor Green
} catch {
    Write-Host ''
    Write-Host "Uninstall failed: $($_.Exception.Message)" -ForegroundColor Red
} finally {
    Pause-End
}
