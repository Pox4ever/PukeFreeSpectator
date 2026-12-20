# Removes the all-users layer registration and its installed files. Run it as administrator.
#Requires -RunAsAdministrator
$target = Join-Path $env:ProgramFiles 'PukeFreeSpectator'
$key = 'HKLM:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit'
if (Test-Path $key) {
    foreach ($name in (Get-Item $key).Property) {
        if ($name -like '*XR_APILAYER_POX_stabilizer.json') {
            Remove-ItemProperty -Path $key -Name $name
            "Removed registration: $name"
        }
    }
}
if (Test-Path $target) {
    Remove-Item -LiteralPath $target -Recurse -Force
    "Removed folder: $target"
}
