# Installs the layer for all users, the way Virtual Desktop registers its own layer. Run it as administrator.
# The DLL is copied to Program Files because an all-users layer must not load from a folder any program can
# change. Rerun this after rebuilding to update the installed copy.
#Requires -RunAsAdministrator
$build = Join-Path (Split-Path $PSScriptRoot -Parent) 'build'
foreach ($f in 'pox_layer.dll', 'XR_APILAYER_POX_stabilizer.json') {
    if (-not (Test-Path (Join-Path $build $f))) { throw "Build first: $f was not found in $build." }
}
$target = Join-Path $env:ProgramFiles 'pox-vr-tools'
New-Item -ItemType Directory -Force -Path $target | Out-Null
Copy-Item (Join-Path $build 'pox_layer.dll'), (Join-Path $build 'XR_APILAYER_POX_stabilizer.json') -Destination $target -Force
$manifest = Join-Path $target 'XR_APILAYER_POX_stabilizer.json'
$key = 'HKLM:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit'
# Never use New-Item -Force here: on an existing key it deletes other programs' layer registrations.
if (-not (Test-Path $key)) { New-Item -Path $key -Force | Out-Null }
New-ItemProperty -Path $key -Name $manifest -PropertyType DWord -Value 0 -Force | Out-Null
"Layer installed for all users: $manifest"
"Remove it with: scripts\uninstall-layer-machine.ps1"
