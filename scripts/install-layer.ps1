# Registers the OpenXR layer for the current user. No admin rights needed.
# OpenXR games load it from then on, except games listed in disabled-games.txt.
$manifest = Join-Path (Split-Path $PSScriptRoot -Parent) 'build\XR_APILAYER_POX_stabilizer.json'
if (-not (Test-Path $manifest)) { throw "Build first: $manifest was not found." }
$key = 'HKCU:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit'
# Never use New-Item -Force here: on an existing key it deletes other programs' layer registrations.
if (-not (Test-Path $key)) { New-Item -Path $key -Force | Out-Null }
New-ItemProperty -Path $key -Name $manifest -PropertyType DWord -Value 0 -Force | Out-Null
$dir = Join-Path $env:LOCALAPPDATA 'PukeFreeSpectator'
New-Item -ItemType Directory -Force -Path $dir | Out-Null
$list = Join-Path $dir 'disabled-games.txt'
if (-not (Test-Path $list)) { New-Item -ItemType File -Path $list | Out-Null }
"Layer registered: $manifest"
"To exclude a game, add its exe name (one per line) to: $list"
