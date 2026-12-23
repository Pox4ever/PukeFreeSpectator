<#
Gathers what's needed to see why PukeFreeSpectator misbehaves on this PC into one zip on the desktop: its own logs and
settings, SteamVR's logs, and a short system summary (Windows, graphics cards, SteamVR version, what's installed and
registered). Nothing is sent anywhere; send the zip yourself. Run through Collect-Logs.cmd, as your normal user.

-Out <file.zip> writes the zip somewhere else.
#>
param([string]$Out = '')
$ErrorActionPreference = 'Continue'
$stamp = Get-Date -Format 'yyyy-MM-dd_HHmm'
if (-not $Out) { $Out = Join-Path ([Environment]::GetFolderPath('Desktop')) "PukeFreeSpectator-logs-$stamp.zip" }
$work = Join-Path $env:TEMP "PukeFreeSpectator-logs-$stamp"
New-Item -ItemType Directory -Force -Path $work | Out-Null

# Our own files: logs, settings, the list of games the layer leaves alone.
$data = Join-Path $env:LOCALAPPDATA 'PukeFreeSpectator'
if (Test-Path $data) { Copy-Item (Join-Path $data '*') (New-Item -ItemType Directory -Force -Path (Join-Path $work 'PukeFreeSpectator')) -Recurse -Force }
$tempLayerLog = Join-Path $env:TEMP 'PukeFreeSpectator-layer.log'
if (Test-Path $tempLayerLog) { Copy-Item $tempLayerLog (Join-Path $work 'PukeFreeSpectator') -Force }

$updateLog = Join-Path $env:ProgramFiles 'PukeFreeSpectator\update.log'
if (Test-Path $updateLog) { Copy-Item $updateLog $work -Force }

# SteamVR's logs: the server (which headset, which drivers), the compositor (where the capture DLL runs) and the
# viewer's own SteamVR connection.
$steam = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath
if ($steam) {
    $logs = Join-Path $steam 'logs'
    $vrlogs = New-Item -ItemType Directory -Force -Path (Join-Path $work 'steamvr-logs')
    foreach ($name in 'vrserver.txt', 'vrserver.previous.txt', 'vrcompositor.txt', 'vrcompositor.previous.txt', 'vrclient_pox_viewer.txt', 'vrmonitor.txt') {
        $p = Join-Path $logs $name
        if (Test-Path $p) { Copy-Item $p $vrlogs -Force }
    }
}

# A short summary of the system.
$summary = New-Object System.Collections.Generic.List[string]
$summary.Add("Collected: $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')")
$os = Get-CimInstance Win32_OperatingSystem -ErrorAction SilentlyContinue
if ($os) { $summary.Add("Windows: $($os.Caption) $($os.Version) build $($os.BuildNumber)") }
foreach ($gpu in Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue) {
    $summary.Add("Graphics: $($gpu.Name), driver $($gpu.DriverVersion), $($gpu.CurrentHorizontalResolution)x$($gpu.CurrentVerticalResolution) @ $($gpu.CurrentRefreshRate) Hz")
}
$installed = Join-Path $env:ProgramFiles 'PukeFreeSpectator'
$summary.Add('')
$summary.Add("PukeFreeSpectator installed in $installed`: $(Test-Path $installed)")
if (Test-Path (Join-Path $installed 'version.txt')) { $summary.Add("Version: $((Get-Content (Join-Path $installed 'version.txt') -TotalCount 1).Trim())") }
foreach ($f in Get-ChildItem $installed -Recurse -File -ErrorAction SilentlyContinue) {
    $summary.Add("  $($f.FullName.Substring($installed.Length + 1))  $($f.Length) bytes  $($f.LastWriteTime.ToString('yyyy-MM-dd HH:mm'))")
}
$summary.Add('')
$summary.Add('OpenXR:')
$active = (Get-ItemProperty 'HKLM:\SOFTWARE\Khronos\OpenXR\1' -ErrorAction SilentlyContinue).ActiveRuntime
$summary.Add("  active runtime: $active")
foreach ($k in 'HKLM:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit', 'HKCU:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit') {
    if (Test-Path $k) { foreach ($p in (Get-Item $k).Property) { $summary.Add("  layer ($($k.Substring(0, 4))): $p = $((Get-ItemProperty $k).$p)") } }
}
$summary.Add('')
$vrpaths = Join-Path $env:LOCALAPPDATA 'openvr\openvrpaths.vrpath'
if (Test-Path $vrpaths) {
    $paths = Get-Content $vrpaths -Raw | ConvertFrom-Json
    $runtime = @($paths.runtime)[0]
    $summary.Add("SteamVR: $runtime")
    $version = Join-Path $runtime 'bin\version.txt'
    if (Test-Path $version) { $summary.Add("  version: $((Get-Content $version -TotalCount 1).Trim())") }
    foreach ($d in @($paths.external_drivers) | Where-Object { $_ }) { $summary.Add("  external driver: $d") }
} else {
    $summary.Add('SteamVR: not found (no openvrpaths.vrpath)')
}
$summary.Add('')
$summary.Add('Running now:')
foreach ($p in Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '^(vrserver|vrcompositor|vrmonitor|pox_viewer|obs64|RTSS|VirtualDesktop.*)$' }) {
    $summary.Add("  $($p.Name) (pid $($p.Id))")
}
$summary | Set-Content (Join-Path $work 'system.txt') -Encoding utf8

if (Test-Path $Out) { Remove-Item $Out -Force }
Compress-Archive -Path (Join-Path $work '*') -DestinationPath $Out -Force
Remove-Item $work -Recurse -Force
Write-Host "Saved: $Out" -ForegroundColor Green
Write-Host 'Send this file to whoever is helping you. It contains logs and settings only.'
