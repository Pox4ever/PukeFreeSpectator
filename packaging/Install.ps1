<#
Installs PukeFreeSpectator for all users: the viewer, the SteamVR capture DLL and the OpenXR layer, into
C:\Program Files\PukeFreeSpectator. Run through Install.cmd, which asks for administrator rights.

-Quiet is for Update.ps1, which installs an update for a running viewer: nothing to press, and the viewer stays open (it
starts the new one itself). A problem is passed on as an error.

-TestTarget <folder> installs the files into that folder only (no registry, no shortcuts, no admin needed), to check
the package.
#>
param([switch]$Quiet, [string]$TestTarget = '')
# Started without administrator rights (from Install.cmd): ask Windows for them and run again.
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin -and -not $TestTarget -and -not $Quiet) {
    try { Start-Process powershell.exe -Verb RunAs -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$($MyInvocation.MyCommand.Path)`"" }
    catch { Write-Host 'Install needs administrator rights; Windows asked and the answer was no.' -ForegroundColor Red; Read-Host 'Press Enter to close' | Out-Null }
    exit
}
$ErrorActionPreference = 'Stop'
$source = Split-Path -Parent $MyInvocation.MyCommand.Path
$testing = [bool]$TestTarget

function Pause-End { if (-not $testing -and -not $Quiet) { Write-Host ''; Read-Host 'Press Enter to close' | Out-Null } }

try {
    if (-not $testing) {
        $admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
        if (-not $admin) { throw 'Run Install.cmd: it needs administrator rights.' }
        if (-not [Environment]::Is64BitOperatingSystem) { throw 'PukeFreeSpectator needs 64-bit Windows.' }
    }
    $required = 'pox_viewer.exe', 'pox_compositor.dll', 'pox_layer.dll', 'XR_APILAYER_POX_stabilizer.json', 'Uninstall.ps1', 'Update.ps1', 'Collect-Logs.ps1'
    foreach ($f in $required) { if (-not (Test-Path (Join-Path $source $f))) { throw "The package is incomplete: $f is missing. Extract the whole zip and run Install.cmd again." } }
    $target = if ($testing) { $TestTarget } else { Join-Path $env:ProgramFiles 'PukeFreeSpectator' }

    # A running viewer would hold its files; it's safe to close.
    $viewer = Get-Process pox_viewer -ErrorAction SilentlyContinue
    if ($viewer -and -not $testing -and -not $Quiet) {
        # Ask first: killing it leaves what it shares with a running game in a bad state, which older layers don't notice.
        Write-Host 'Closing the running viewer...'
        $viewer | ForEach-Object { [void]$_.CloseMainWindow() }
        $viewer | Wait-Process -Timeout 5 -ErrorAction SilentlyContinue
        $viewer | Where-Object { -not $_.HasExited } | Stop-Process -Force
        Start-Sleep -Milliseconds 500
    }

    New-Item -ItemType Directory -Force -Path $target | Out-Null
    # Leftovers from an earlier update (files that were in use then) can go now, if nothing holds them any more.
    Get-ChildItem $target -Recurse -Filter '*.replaced-*' -ErrorAction SilentlyContinue | ForEach-Object { Remove-Item $_.FullName -Force -ErrorAction SilentlyContinue }

    # Copies a file over its installed copy. A DLL in use (SteamVR holds the capture DLL, a running game the layer)
    # can't be overwritten, but Windows lets it be renamed: the new file goes in beside it and is used from the next start.
    function Copy-Over($from, $to) {
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $to) | Out-Null
        try {
            Copy-Item -LiteralPath $from -Destination $to -Force
        } catch {
            $aside = "$to.replaced-$([Guid]::NewGuid().ToString('N').Substring(0, 8))"
            Rename-Item -LiteralPath $to -NewName (Split-Path -Leaf $aside)
            Copy-Item -LiteralPath $from -Destination $to -Force
            Write-Host "  $(Split-Path -Leaf $to) was in use; the new copy is used from the next time it starts."
        }
        Unblock-File -LiteralPath $to -ErrorAction SilentlyContinue  # no "downloaded from the internet" warnings
    }
    Write-Host "Installing into $target"
    Get-ChildItem $source -Recurse -File | Where-Object { $_.Name -ne 'Install.ps1' } | ForEach-Object {
        $relative = $_.FullName.Substring($source.Length + 1)
        Copy-Over $_.FullName (Join-Path $target $relative)
    }
    Copy-Over (Join-Path $source 'Install.ps1') (Join-Path $target 'Install.ps1')

    if ($testing) { Write-Host 'Test install done (files only).'; return }

    # The OpenXR layer, for all users, the way other VR tools register theirs.
    $manifest = Join-Path $target 'XR_APILAYER_POX_stabilizer.json'
    $key = 'HKLM:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit'
    # Never New-Item -Force on an existing key: it would delete other programs' layer registrations.
    if (-not (Test-Path $key)) { New-Item -Path $key -Force | Out-Null }
    New-ItemProperty -Path $key -Name $manifest -PropertyType DWord -Value 0 -Force | Out-Null
    Write-Host 'OpenXR layer registered.'

    # An install from when this was called pox-vr-tools: its layer must go, or games would load the layer twice.
    function Remove-OldInstall($oldTarget, $newTarget, $layerKey, $appsKey, $links) {
        $found = $false
        if (Test-Path $layerKey) {
            foreach ($name in (Get-Item $layerKey).Property) {
                if ($name -like '*\pox-vr-tools\XR_APILAYER_POX_stabilizer.json') { Remove-ItemProperty -Path $layerKey -Name $name; $found = $true }
            }
        }
        foreach ($l in $links) { if (Test-Path $l) { Remove-Item $l -Force; $found = $true } }
        if (Test-Path $appsKey) { Remove-Item $appsKey -Recurse -Force; $found = $true }
        # The capture driver, if it was registered from the old folder, moves to the new one.
        $vrpaths = Join-Path $env:LOCALAPPDATA 'openvr\openvrpaths.vrpath'
        $old = Join-Path $oldTarget 'capture_driver\poxcapture'
        if (Test-Path $vrpaths) {
            $paths = Get-Content $vrpaths -Raw | ConvertFrom-Json
            $vrpathreg = Join-Path (@($paths.runtime)[0]) 'bin\win64\vrpathreg.exe'
            if ((@($paths.external_drivers) | Where-Object { $_ -and $_.TrimEnd('\') -eq $old }) -and (Test-Path $vrpathreg)) {
                & $vrpathreg removedriver $old
                & $vrpathreg adddriver (Join-Path $newTarget 'capture_driver\poxcapture')
                Write-Host 'Capture driver moved to the new folder.'
            }
        }
        if (Test-Path $oldTarget) {
            $found = $true
            try { Remove-Item -LiteralPath $oldTarget -Recurse -Force }
            catch { Write-Host "The old folder $oldTarget is still in use. It does nothing any more; delete it after closing SteamVR and games." -ForegroundColor Yellow }
        }
        if ($found) { Write-Host 'Removed the install from its old name, pox-vr-tools.' }
    }
    Remove-OldInstall (Join-Path $env:ProgramFiles 'pox-vr-tools') $target $key 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\pox-vr-tools' @(
        (Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\pox-vr-tools.lnk'), (Join-Path $env:PUBLIC 'Desktop\pox-vr-tools.lnk'))

    # SteamVR opens an app along with itself only if it knew it before it started. The viewer registers itself too, but only
    # once it has met a running SteamVR. Without this, the first SteamVR start after installing didn't open it. Writes the same
    # two files as SteamVR does. Returns whether SteamVR will open it.
    function Add-ToSteamVR($vrpaths, $manifest, $viewerIni) {
        if (-not (Test-Path $vrpaths)) { return $false }
        if ((Test-Path $viewerIni) -and (Select-String -Path $viewerIni -Pattern '^startWithSteamVR=0' -Quiet)) { return $false }  # the player's choice
        $config = "$(@((Get-Content $vrpaths -Raw | ConvertFrom-Json).config)[0])"
        if (-not $config -or -not (Test-Path $config)) { return $false }
        $plain = New-Object Text.UTF8Encoding $false  # as SteamVR writes them, without a mark in front
        $appconfig = Join-Path $config 'appconfig.json'
        $apps = if (Test-Path $appconfig) { Get-Content $appconfig -Raw -Encoding UTF8 | ConvertFrom-Json } else { [pscustomobject]@{ manifest_paths = @() } }
        $known = @($apps.manifest_paths | Where-Object { $_ })
        if ($known -notcontains $manifest) {
            # A copy in another folder gives way to this one.
            $list = @($known | Where-Object { $_ -notlike '*\pukefreespectator.vrmanifest' }) + $manifest
            $apps | Add-Member -NotePropertyName manifest_paths -NotePropertyValue $list -Force
            [IO.File]::WriteAllText($appconfig, ($apps | ConvertTo-Json -Depth 10), $plain)
        }
        $own = Join-Path $config 'vrappconfig\pukefreespectator.viewer.vrappconfig'
        if (-not (Test-Path $own)) {
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $own) | Out-Null
            [IO.File]::WriteAllText($own, "{`r`n   `"autolaunch`" : true,`r`n   `"last_launch_time`" : `"0`"`r`n}`r`n", $plain)
        }
        return $true
    }
    # While SteamVR runs it would write over this; then the viewer does it when it's opened.
    if (-not (Get-Process vrserver -ErrorAction SilentlyContinue)) {
        try {
            if (Add-ToSteamVR (Join-Path $env:LOCALAPPDATA 'openvr\openvrpaths.vrpath') (Join-Path $target 'pukefreespectator.vrmanifest') (Join-Path $env:LOCALAPPDATA 'PukeFreeSpectator\viewer.ini')) {
                Write-Host 'It opens along with SteamVR.'
            }
        } catch { Write-Host "Could not add it to SteamVR's apps; the viewer does that when it's opened. ($($_.Exception.Message))" }
    }

    # Shortcuts in the Start menu and on the desktop, for every user.
    $shell = New-Object -ComObject WScript.Shell
    $exe = Join-Path $target 'pox_viewer.exe'
    foreach ($lnk in (Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\PukeFreeSpectator.lnk'), (Join-Path $env:PUBLIC 'Desktop\PukeFreeSpectator.lnk')) {
        $s = $shell.CreateShortcut($lnk)
        $s.TargetPath = $exe
        $s.WorkingDirectory = $target
        $s.Description = 'Stabilized spectator view for VR'
        $s.Save()
    }
    Write-Host 'Shortcuts added (Start menu and desktop).'

    # An entry in Settings > Apps, so it can be removed from there too.
    $version = if (Test-Path (Join-Path $target 'version.txt')) { (Get-Content (Join-Path $target 'version.txt') -TotalCount 1).Trim() } else { '' }
    $apps = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\PukeFreeSpectator'
    if (-not (Test-Path $apps)) { New-Item -Path $apps | Out-Null }
    $uninstall = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $target 'Uninstall.ps1')`""
    $values = @{ DisplayName = 'PukeFreeSpectator'; DisplayVersion = $version; Publisher = 'PukeFreeSpectator'; InstallLocation = $target;
                 DisplayIcon = $exe; UninstallString = $uninstall }
    foreach ($k in $values.Keys) { New-ItemProperty -Path $apps -Name $k -PropertyType String -Value $values[$k] -Force | Out-Null }
    foreach ($k in 'NoModify', 'NoRepair') { New-ItemProperty -Path $apps -Name $k -PropertyType DWord -Value 1 -Force | Out-Null }

    Write-Host ''
    Write-Host "PukeFreeSpectator $version is installed." -ForegroundColor Green
    Write-Host 'Start it from the desktop shortcut, then start SteamVR and a game. README.txt has the details.'
} catch {
    if ($Quiet) { throw }
    Write-Host ''
    Write-Host "Install failed: $($_.Exception.Message)" -ForegroundColor Red
} finally {
    Pause-End
}
