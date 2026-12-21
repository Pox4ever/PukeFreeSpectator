<#
Checks the ready-made game profiles: that each names its game and exe, and only holds settings the viewer knows, with
values it accepts. GitHub runs this on Pull Requests that touch profiles\. Needs no build.

  powershell -ExecutionPolicy Bypass -File tests\test_profiles.ps1
#>
param([string]$Dir = '')
if (-not $Dir) { $Dir = Join-Path (Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)) 'profiles' }
$presets = 'Off', 'Mild', 'Wide', 'Narrow', 'Strong', 'Custom'
$sliders = @{ customDeadZone = 3000; customInside = 500; customOutside = 10000; customCrop = 3500 }  # hundredths
$switches = 'symmetric', 'bothEyes', 'alignSeam', 'undoVignette', 'matchBlur', 'fillEdges', 'gammaFix', 'keepUpright'
$script:fail = 0
function Bad($file, $what) { "FAIL $($file): $what"; $script:fail++ }
$owner = @{}
$files = @(Get-ChildItem -LiteralPath $Dir -File | Where-Object { $_.Name -ne 'README.md' })
foreach ($f in $files) {
    if ($f.Extension -ne '.ini') { Bad $f.Name 'only .ini files belong here'; continue }
    if ($f.Length -gt 8KB) { Bad $f.Name 'too big for a profile'; continue }
    $section = ''; $game = @{}; $set = @{}; $n = 0
    foreach ($line in [IO.File]::ReadAllLines($f.FullName, [Text.Encoding]::UTF8)) {
        $n++; $line = $line.Trim()
        if (-not $line -or $line[0] -eq ';' -or $line[0] -eq '#') { continue }
        if ($line -match '^\[(.+)\]$') { $section = $Matches[1]; if ($section -notin 'game', 'settings') { Bad $f.Name "line $($n): unknown section [$section]" }; continue }
        if ($line -notmatch '^([^=]+?)\s*=\s*(.*)$') { Bad $f.Name "line $($n): expected key=value"; continue }
        $key = $Matches[1]; $value = $Matches[2]
        $into = if ($section -eq 'game') { $game } else { $set }
        if ($into.ContainsKey($key)) { Bad $f.Name "line $($n): $key is there twice" }
        $into[$key] = $value
        if ($section -eq 'game') {
            if ($key -notin 'name', 'exe') { Bad $f.Name "line $($n): '$key' doesn't belong in a shared profile" }
        } elseif ($key -eq 'presetName') {
            if ($value -notin $presets) { Bad $f.Name "line $($n): presetName must be one of $($presets -join ', ')" }
        } elseif ($sliders.ContainsKey($key)) {
            if ($value -notmatch '^\d{1,5}$' -or [int]$value -gt $sliders[$key]) { Bad $f.Name "line $($n): $key must be 0 to $($sliders[$key])" }
        } elseif ($key -in $switches) {
            if ($value -notin '0', '1') { Bad $f.Name "line $($n): $key must be 0 or 1" }
        } else { Bad $f.Name "line $($n): unknown setting '$key'" }
    }
    if (-not $game['name']) { Bad $f.Name 'no name= under [game]' }
    $exes = @("$($game['exe'])".Split(',') | ForEach-Object { $_.Trim() } | Where-Object { $_ })
    if (-not $exes) { Bad $f.Name 'no exe= under [game]' }
    foreach ($e in $exes) {
        if ($e -notmatch '^[^\\/:*?"<>|]+\.exe$') { Bad $f.Name "'$e' isn't an exe's name (without its folder)" }
        if ($owner.ContainsKey($e)) { Bad $f.Name "'$e' is already in $($owner[$e])" } else { $owner[$e] = $f.Name }
    }
    if (-not $set.Count) { Bad $f.Name 'it changes nothing' }
}
if ($script:fail) { "test_profiles: $($script:fail) FAILED"; exit 1 } else { "test_profiles: all passed ($($files.Count))" }
