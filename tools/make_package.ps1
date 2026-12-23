<#
Builds the package to give someone: dist\PukeFreeSpectator-<version>\ and the same as a zip beside it. Run build.cmd first;
this only collects what it built, with the install scripts and README from packaging\.

  make_package.ps1 [-Version 2026.11.08] [-Dist <another folder than dist>]
#>
param([string]$Version = (Get-Date -Format 'yyyy.MM.dd'), [string]$Dist = '')
$ErrorActionPreference = 'Stop'
if ($Version -notmatch '^\d{1,8}(\.\d{1,8}){0,5}$') { throw "The version must be numbers with dots, like 2026.12.23 or 2026.12.23.1: the viewer compares them." }
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$build = Join-Path $root 'build'
$packaging = Join-Path $root 'packaging'

# What goes in, from where. The package layout: launchers and README at the top, everything else under files\, which
# Install.ps1 copies as is into Program Files\PukeFreeSpectator.
$files = [ordered]@{
    'files\pox_viewer.exe'                                         = Join-Path $build 'pox_viewer.exe'
    'files\pox_compositor.dll'                                     = Join-Path $build 'pox_compositor.dll'
    'files\pox_layer.dll'                                          = Join-Path $build 'pox_layer.dll'
    'files\pukefreespectator.vrmanifest'                           = Join-Path $build 'pukefreespectator.vrmanifest'
    'files\XR_APILAYER_POX_stabilizer.json'                        = Join-Path $build 'XR_APILAYER_POX_stabilizer.json'
    'files\capture_driver\poxcapture\driver.vrdrivermanifest'      = Join-Path $build 'capture_driver\poxcapture\driver.vrdrivermanifest'
    'files\capture_driver\poxcapture\bin\win64\driver_poxcapture.dll' = Join-Path $build 'capture_driver\poxcapture\bin\win64\driver_poxcapture.dll'
    'files\tools\capture_driver.ps1'                               = Join-Path $root 'tools\capture_driver.ps1'
    'files\Install.ps1'                                            = Join-Path $packaging 'Install.ps1'
    'files\Uninstall.ps1'                                          = Join-Path $packaging 'Uninstall.ps1'
    'files\Update.ps1'                                             = Join-Path $packaging 'Update.ps1'
    'files\Collect-Logs.ps1'                                       = Join-Path $packaging 'Collect-Logs.ps1'
    'files\README.txt'                                             = Join-Path $packaging 'README.txt'
    'README.txt'                                                   = Join-Path $packaging 'README.txt'
    'Install.cmd'                                                  = Join-Path $packaging 'Install.cmd'
    'Uninstall.cmd'                                                = Join-Path $packaging 'Uninstall.cmd'
    'Collect-Logs.cmd'                                             = Join-Path $packaging 'Collect-Logs.cmd'
    'Capture driver (Quest + Virtual Desktop only).cmd'           = Join-Path $packaging 'Capture driver (Quest + Virtual Desktop only).cmd'
}
foreach ($p in Get-ChildItem (Join-Path $root 'profiles') -Filter *.ini) { $files["files\profiles\$($p.Name)"] = $p.FullName }
foreach ($k in $files.Keys) { if (-not (Test-Path -LiteralPath $files[$k])) { throw "Missing $($files[$k]). Run build.cmd first." } }

# The binaries must be the build's newest: a viewer still running from build\ can leave pox_viewer.exe older than
# pox_viewer_new.exe (build.cmd renames the running one aside first, so normally they match).
$newViewer = Join-Path $build 'pox_viewer_new.exe'
if ((Test-Path $newViewer) -and (Get-FileHash $newViewer).Hash -ne (Get-FileHash $files['files\pox_viewer.exe']).Hash) {
    throw 'build\pox_viewer.exe differs from pox_viewer_new.exe: close the viewer and run build.cmd again.'
}

$name = "PukeFreeSpectator-$Version"
$dist = if ($Dist) { $Dist } else { Join-Path $root 'dist' }
$out = Join-Path $dist $name
$zip = "$out.zip"
if (Test-Path $out) { Remove-Item $out -Recurse -Force }
if (Test-Path $zip) { Remove-Item $zip -Force }
foreach ($k in $files.Keys) {
    $to = Join-Path $out $k
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $to) | Out-Null
    Copy-Item -LiteralPath $files[$k] -Destination $to
}
"$Version`r`nbuilt $(Get-Date -Format 'yyyy-MM-dd HH:mm')" | Set-Content (Join-Path $out 'files\version.txt') -Encoding ascii
Compress-Archive -Path (Join-Path $out '*') -DestinationPath $zip
$size = [math]::Round((Get-Item $zip).Length / 1MB, 2)
Write-Host "Package: $zip ($size MB)"
Write-Host "Folder:  $out"
Write-Host "To publish it as an update: a GitHub release tagged v$Version with that zip attached, under that name."
