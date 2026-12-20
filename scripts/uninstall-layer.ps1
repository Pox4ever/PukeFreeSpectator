# Removes this project's layer registration for the current user. Other layers are left alone.
$key = 'HKCU:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit'
if (-not (Test-Path $key)) { 'Nothing to remove.'; return }
$removed = 0
foreach ($name in (Get-Item $key).Property) {
    if ($name -like '*XR_APILAYER_POX_stabilizer.json') {
        Remove-ItemProperty -Path $key -Name $name
        "Removed: $name"
        $removed++
    }
}
if ($removed -eq 0) { 'Nothing to remove.' }
