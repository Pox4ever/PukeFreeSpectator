# An install from when the project was called pox-vr-tools is cleaned up, and nothing else is touched. Runs the installer's
# own Remove-OldInstall against fake folders, a scratch HKCU key and a fake vrpathreg.
param([string]$Installer = '', [string]$Dir = (Join-Path $env:TEMP 'pox_install_test'))
if (-not $Installer) { $Installer = Join-Path (Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)) 'packaging\Install.ps1' }
$fail = 0
function Check($what, $ok) { if ($ok) { "  ok    $what" } else { "  FAIL  $what"; $script:fail++ } }
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Installer, [ref]$null, [ref]$null)
$fn = $ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Remove-OldInstall' }, $true)[0]
Invoke-Expression $fn.Extent.Text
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
if ($fail) { "test_install: $fail FAILED"; exit 1 } else { 'test_install: all passed' }
