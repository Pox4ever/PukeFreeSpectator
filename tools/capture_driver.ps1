<#
Registers the pox capture driver with SteamVR, or removes it.

  capture_driver.ps1 install   register the driver (and remove the old read-only probe if it's still registered)
  capture_driver.ps1 remove    unregister it
  capture_driver.ps1 off       keep it registered but idle (a file it checks when SteamVR starts)
  capture_driver.ps1 on        undo "off"
  capture_driver.ps1 status    what's registered, whether it's off, and the end of its log

Changes take effect the next time SteamVR starts. -Folder points at another copy of the driver folder (the one holding
driver.vrdrivermanifest); by default it's the build output next to this script.
#>
param(
    [Parameter(Position = 0)][ValidateSet('install', 'remove', 'off', 'on', 'status')][string]$Action = 'status',
    [string]$Folder = ''
)
$ErrorActionPreference = 'Stop'
# Windows PowerShell 5.1 doesn't fill $PSScriptRoot in parameter defaults, so the default is set here: the installed
# layout (Program Files\PukeFreeSpectator\tools\..\capture_driver\poxcapture), else the build output in the project.
if (-not $Folder) {
    $here = Split-Path -Parent $MyInvocation.MyCommand.Path
    $Folder = Join-Path $here '..\capture_driver\poxcapture'
    if (-not (Test-Path $Folder)) { $Folder = Join-Path $here '..\build\capture_driver\poxcapture' }
}

$vrpaths = Join-Path $env:LOCALAPPDATA 'openvr\openvrpaths.vrpath'
if (-not (Test-Path $vrpaths)) { throw "SteamVR's path file wasn't found ($vrpaths). Is SteamVR installed and has it run once?" }
$paths = Get-Content $vrpaths -Raw | ConvertFrom-Json
$runtime = @($paths.runtime)[0]
$vrpathreg = Join-Path $runtime 'bin\win64\vrpathreg.exe'
if (-not (Test-Path $vrpathreg)) { throw "vrpathreg.exe wasn't found at $vrpathreg" }
$dataDir = Join-Path $env:LOCALAPPDATA 'PukeFreeSpectator'
$offFile = Join-Path $dataDir 'capture_driver_off'
$log = Join-Path $dataDir 'capture_driver.log'

function Registered { @($paths.external_drivers) | Where-Object { $_ } }
function Say-Restart {
    if (Get-Process vrserver -ErrorAction SilentlyContinue) { Write-Host 'SteamVR is running: restart it for this to take effect.' }
    else { Write-Host 'Takes effect when SteamVR next starts.' }
}

switch ($Action) {
    'install' {
        $full = (Resolve-Path $Folder).Path
        if (-not (Test-Path (Join-Path $full 'driver.vrdrivermanifest'))) { throw "No driver.vrdrivermanifest in $full. Build first (build.cmd)." }
        if (-not (Test-Path (Join-Path $full 'bin\win64\driver_poxcapture.dll'))) { throw "No bin\win64\driver_poxcapture.dll in $full. Build first (build.cmd)." }
        foreach ($old in Registered | Where-Object { $_ -match '\\poxprobe\\?$' }) {
            & $vrpathreg removedriver $old
            Write-Host "Removed the old probe: $old"
        }
        & $vrpathreg adddriver $full
        Write-Host "Registered the capture driver: $full"
        Say-Restart
    }
    'remove' {
        $removed = $false
        foreach ($d in Registered | Where-Object { $_ -match '\\poxcapture\\?$' }) {
            & $vrpathreg removedriver $d
            Write-Host "Removed: $d"
            $removed = $true
        }
        if (-not $removed) { Write-Host 'The capture driver was not registered.' } else { Say-Restart }
    }
    'off' {
        New-Item -ItemType Directory -Force $dataDir | Out-Null
        Set-Content -Path $offFile -Value 'The pox capture driver stays idle while this file exists.' -Encoding ascii
        Write-Host "Off: $offFile"
        Say-Restart
    }
    'on' {
        if (Test-Path $offFile) { Remove-Item $offFile; Write-Host 'On again.'; Say-Restart } else { Write-Host 'It was not off.' }
    }
    'status' {
        $ours = @(Registered | Where-Object { $_ -match '\\poxcapture\\?$' })
        $probe = @(Registered | Where-Object { $_ -match '\\poxprobe\\?$' })
        Write-Host ("Capture driver: " + $(if ($ours) { "registered ($($ours -join ', '))" } else { 'not registered' }))
        if ($probe) { Write-Host "Old probe still registered: $($probe -join ', ')  (install removes it)" }
        Write-Host ("Switch: " + $(if (Test-Path $offFile) { 'off' } else { 'on' }))
        if (Test-Path $log) { Write-Host "`nEnd of $log`:"; Get-Content $log -Tail 12 }
    }
}
