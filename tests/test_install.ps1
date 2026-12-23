# An install from when the project was called pox-vr-tools is cleaned up, and nothing else is touched; and SteamVR is told to
# open the viewer. Runs the installer's own Remove-OldInstall and Add-ToSteamVR against fake folders, a scratch HKCU key and a
# fake vrpathreg.
param([string]$Installer = '', [string]$Dir = (Join-Path $env:TEMP 'pox_install_test'))
if (-not $Installer) { $Installer = Join-Path (Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)) 'packaging\Install.ps1' }
$fail = 0
function Check($what, $ok) { if ($ok) { "  ok    $what" } else { "  FAIL  $what"; $script:fail++ } }
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Installer, [ref]$null, [ref]$null)
$ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -in 'Remove-OldInstall', 'Add-ToSteamVR' }, $true) | ForEach-Object { Invoke-Expression $_.Extent.Text }
if (Test-Path $Dir) { Remove-Item $Dir -Recurse -Force }
$old = "$Dir\pf\pox-vr-tools"; $new = "$Dir\pf\PukeFreeSpectator"
New-Item -ItemType Directory -Force "$old\capture_driver\poxcapture", "$new\capture_driver\poxcapture", "$Dir\local\openvr", "$Dir\vr\bin\win64" | Out-Null
Set-Content "$old\pox_layer.dll" 'x'; Set-Content "$Dir\old.lnk" 'x'
Add-Type -TypeDefinition "class P { static void Main(string[] a) { System.IO.File.AppendAllText(@`"$Dir\calls.txt`", string.Join(`" `", a) + `"\n`"); } }" -OutputAssembly "$Dir\vr\bin\win64\vrpathreg.exe" -OutputType ConsoleApplication
@{ runtime = @("$Dir\vr"); external_drivers = @('C:\Other\driver', "$old\capture_driver\poxcapture") } | ConvertTo-Json | Set-Content "$Dir\local\openvr\openvrpaths.vrpath"
$root = 'HKCU:\Software\PoxInstallTest'; if (Test-Path $root) { Remove-Item $root -Recurse -Force }
New-Item "$root\Layers" -Force | Out-Null; New-Item "$root\Apps\pox-vr-tools" -Force | Out-Null
$mine = "$new\XR_APILAYER_POX_stabilizer.json"; $vd = 'C:\Program Files\Virtual Desktop Streamer\openxr-oculus-compatibility.json'
foreach ($v in "$old\XR_APILAYER_POX_stabilizer.json", $mine, $vd) { New-ItemProperty "$root\Layers" -Name $v -PropertyType DWord -Value 0 | Out-Null }
$real = $env:LOCALAPPDATA; $env:LOCALAPPDATA = "$Dir\local"
Remove-OldInstall $old $new "$root\Layers" "$root\Apps\pox-vr-tools" @("$Dir\old.lnk", "$Dir\missing.lnk")
$left = @((Get-Item "$root\Layers").Property)
Check 'old layer registration removed' ($left -notcontains "$old\XR_APILAYER_POX_stabilizer.json")
Check 'new one and Virtual Desktop''s kept' ($left.Count -eq 2 -and $left -contains $mine -and $left -contains $vd)
Check 'old apps entry, shortcut and folder removed' (-not (Test-Path "$root\Apps\pox-vr-tools") -and -not (Test-Path "$Dir\old.lnk") -and -not (Test-Path $old))
Check 'driver moved, other drivers untouched' (((Get-Content "$Dir\calls.txt") -join '|') -eq "removedriver $old\capture_driver\poxcapture|adddriver $new\capture_driver\poxcapture")
# The real vrpathreg updates this list itself.
@{ runtime = @("$Dir\vr"); external_drivers = @('C:\Other\driver', "$new\capture_driver\poxcapture") } | ConvertTo-Json | Set-Content "$Dir\local\openvr\openvrpaths.vrpath"
$again = Remove-OldInstall $old $new "$root\Layers" "$root\Apps\pox-vr-tools" @("$Dir\old.lnk") 6>&1
Check 'a second run does nothing' (-not $again)
$env:LOCALAPPDATA = $real
Remove-Item $root -Recurse -Force

$config = "$Dir\steam\config"; $appconfig = "$config\appconfig.json"; $own = "$config\vrappconfig\pukefreespectator.viewer.vrappconfig"; $ini = "$Dir\viewer.ini"; $vrpaths = "$Dir\openvrpaths.vrpath"
$steam = 'C:\Program Files (x86)\Steam\config\steamapps.vrmanifest'; $other = "C:\Jos$([char]0xE9)\it's\other.vrmanifest"; $manifest = "$new\pukefreespectator.vrmanifest"
function Known { @(([IO.File]::ReadAllText($appconfig) | ConvertFrom-Json).manifest_paths) }
Check 'no SteamVR: nothing happens' ((Add-ToSteamVR "$Dir\none.vrpath" $manifest $ini) -eq $false)
New-Item -ItemType Directory -Force $config | Out-Null; @{ config = @($config); runtime = @("$Dir\vr") } | ConvertTo-Json | Set-Content $vrpaths
$list = @($steam, $other, 'D:\old copy\pukefreespectator.vrmanifest') | ConvertTo-Json
[IO.File]::WriteAllText($appconfig, "{ `"manifest_paths`" : $list, `"more`" : 5 }")
'startWithSteamVR=0' | Set-Content $ini
Check 'switched off by the player: left alone' ((Add-ToSteamVR $vrpaths $manifest $ini) -eq $false -and (Known).Count -eq 3 -and -not (Test-Path $own))
'startWithSteamVR=1' | Set-Content $ini
$did = Add-ToSteamVR $vrpaths $manifest $ini; $k = Known
Check "added, other apps kept, a copy elsewhere replaced: $($k -join ', ')" ($did -eq $true -and $k.Count -eq 3 -and $k[0] -eq $steam -and $k[1] -eq $other -and $k[2] -eq $manifest)
Check 'the rest of that file is kept' (([IO.File]::ReadAllText($appconfig) | ConvertFrom-Json).more -eq 5)
Check 'opens along with SteamVR' (([IO.File]::ReadAllText($own) | ConvertFrom-Json).autolaunch -eq $true)
Check 'both files start with a brace, as SteamVR writes them' ([IO.File]::ReadAllBytes($appconfig)[0] -eq 0x7B -and [IO.File]::ReadAllBytes($own)[0] -eq 0x7B)
$before = [IO.File]::ReadAllText($appconfig); [IO.File]::WriteAllText($own, '{ "autolaunch" : false }'); $did = Add-ToSteamVR $vrpaths $manifest $ini
Check 'again: nothing changes' ([IO.File]::ReadAllText($appconfig) -eq $before -and ([IO.File]::ReadAllText($own) | ConvertFrom-Json).autolaunch -eq $false)
Remove-Item $appconfig, $own; Add-ToSteamVR $vrpaths $manifest $ini | Out-Null
Check 'a SteamVR without that file yet: still a list' ([IO.File]::ReadAllText($appconfig) -match '"manifest_paths":\s*\[' -and (Known).Count -eq 1)
if ($fail) { "test_install: $fail FAILED"; exit 1 } else { 'test_install: all passed' }
