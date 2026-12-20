<#
Clicks and keys through the controls panel of a real viewer, checks what it saved, and photographs each state into -Dir
to look over. Uses its own settings folder and shared memory, so your settings and a running game aren't touched; viewer
windows do flash up for about a minute. Run build.cmd first.

  powershell -ExecutionPolicy Bypass -File tests\test_panel.ps1
#>
param([string]$Exe = '', [string]$Dir = (Join-Path $env:TEMP 'pox_panel_test'))
if (-not $Exe) { $Exe = Join-Path (Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)) 'build\pox_viewer.exe' }
$Exe = (Resolve-Path $Exe).Path
$Settings = Join-Path $Dir 'settings'
New-Item -ItemType Directory -Force $Settings | Out-Null
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class U {
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindowExW(IntPtr p, IntPtr a, string c, string t);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode, EntryPoint="SendMessageW")] public static extern IntPtr SendText(IntPtr h, uint m, IntPtr w, string l);
  [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  public struct R { public int l, t, r, b; }
}
"@
[U]::SetProcessDpiAwarenessContext([IntPtr](-4)) | Out-Null
$env:POX_VIEWER_TEST_DIR = $Settings; $env:POX_CAPTURE_TEST_SUFFIX = '.paneltest'; $env:POX_VIEWER_TEST_CAPTURABLE_PANEL = '1'
$cmd = @{}; $i = 0; foreach ($n in 'None','Preset','EditCopy','DeletePreset','Eye','BothEyes','AlignSeam','UndoVignette','Upright','Symmetric','Gamma','FillEdges','Compositor','ShowOverlays','MirrorFallback','OutputSize','Fullscreen','Slider','BackToDefaults','SavePreset','Closed') { $cmd[$n] = $i; $i++ }
$script:fail = 0
function Win($class) { $h = [IntPtr]::Zero; while (($h = [U]::FindWindowExW([IntPtr]::Zero, $h, $class, [NullString]::Value)) -ne [IntPtr]::Zero) { $q = 0; [U]::GetWindowThreadProcessId($h, [ref]$q) | Out-Null; if ($q -eq $script:p.Id) { return $h } } }
function Start-It { $script:p = Start-Process $Exe -PassThru; Start-Sleep -Seconds 2; $script:panel = Win 'PoxVrControls'; $script:main = Win 'PoxVrViewer' }
function Stop-It { [U]::PostMessageW($script:main, 0x10, 0, 0) | Out-Null; if (-not $script:p.WaitForExit(8000)) { 'did not exit'; $script:fail++; $script:p.Kill() } }
function Where-Is($n, $ix) { [U]::SendMessageW($script:panel, 0x8029, [IntPtr]($cmd[$n] + 256 * $ix), [IntPtr]::Zero).ToInt64() }
function Click($n, $ix = 0, $dx = 0) { $at = Where-Is $n $ix; if ($at -eq -1) { return $false }; $at = [IntPtr]($at + $dx); [U]::SendMessageW($script:panel, 0x200, 0, $at) | Out-Null; [U]::SendMessageW($script:panel, 0x201, 1, $at) | Out-Null; [U]::SendMessageW($script:panel, 0x202, 0, $at) | Out-Null; Start-Sleep -Milliseconds 60; return $true }
function Key($k) { [U]::PostMessageW($script:panel, 0x100, [IntPtr]$k, 0) | Out-Null; Start-Sleep -Milliseconds 60 }
function Shot($name) { Start-Sleep -Milliseconds 450; $r = New-Object U+R; [U]::GetWindowRect($script:panel, [ref]$r) | Out-Null; $b = New-Object Drawing.Bitmap ($r.r - $r.l), ($r.b - $r.t); $g = [Drawing.Graphics]::FromImage($b); $dc = $g.GetHdc(); [U]::PrintWindow($script:panel, $dc, 2) | Out-Null; $g.ReleaseHdc($dc); $b.Save("$Dir\$name.png", 'Png'); "  $name $($b.Width)x$($b.Height)" }
function Ini($k) { $m = Select-String -Path "$Settings\viewer.ini" -Pattern "^$k=(.*)$"; if ($m) { $m.Matches[0].Groups[1].Value } }
function Check($what, $ok) { if (-not $ok) { "FAIL $what"; $script:fail++ } }
$names = @{ BothEyes='bothEyes'; AlignSeam='alignSeam'; UndoVignette='undoVignette'; Upright='keepUpright'; Symmetric='symmetric'; Gamma='gammaFix'; FillEdges='fillEdges'; Compositor='compositorCapture'; ShowOverlays='showOverlays'; MirrorFallback='useMirror' }

Remove-Item "$Settings\*" -Force -ErrorAction SilentlyContinue
"-- every switch, one by one"
Start-It; Stop-It; $before = @{}; foreach ($n in $names.Keys) { $before[$n] = Ini $names[$n] }
Start-It
foreach ($n in $names.Keys) { if ($n -ne 'BothEyes') { Check "click $n" (Click $n) } }
Check 'click BothEyes' (Click 'BothEyes')
Click 'AlignSeam' | Out-Null   # one eye now: this switch is disabled, so it must stay as it was
Stop-It
foreach ($n in $names.Keys) { Check "$n flipped ($($before[$n]) -> $(Ini $names[$n]))" ((Ini $names[$n]) -ne $before[$n]) }
"-- presets, eye, output size"
Start-It
Click 'Eye' 1 | Out-Null; Click 'OutputSize' 2 | Out-Null; Click 'Preset' 2 | Out-Null; Stop-It
Check "eye is $(Ini eye)" ((Ini 'eye') -eq '1'); Check "outputSize is $(Ini outputSize)" ((Ini 'outputSize') -eq '2'); Check "preset is $(Ini presetName)" ((Ini 'presetName') -eq 'Wide')
"-- Custom: sliders, save, delete"
Start-It
Check 'edit a copy' (Click 'EditCopy'); Check 'slider 0' (Click 'Slider' 0); Check 'slider 2, left' (Click 'Slider' 2 -60)
Shot 'custom'
$edit = [U]::FindWindowExW($script:panel, [IntPtr]::Zero, 'Edit', [NullString]::Value)
Click 'SavePreset' | Out-Null; Shot 'noname'
[U]::SendText($edit, 0xC, [IntPtr]::Zero, ('Su' + [char]0xE3 + 've')) | Out-Null; Click 'SavePreset' | Out-Null
Shot 'saved'
Stop-It
Check "saved preset selected: $(Ini presetName)" ((Ini 'presetName') -like 'Su*ve'); Check "dead zone is $(Ini customDeadZone)" ((Ini 'customDeadZone') -eq '1500')
Start-It; Check 'delete offered' (Click 'DeletePreset'); Stop-It
Check "back on Strong after delete: $(Ini presetName)" ((Ini 'presetName') -eq 'Strong')
"-- keyboard only: shortcut, Tab, Space, slider arrows"
Start-It
Key 0x35; [U]::PostMessageW($script:panel, 0x7, 0, 0) | Out-Null
for ($k = 0; $k -lt 9; $k++) { Key 0x09 }   # Fullscreen, six presets, two sliders
Key 0x27; Key 0x27; Shot 'keyboard'
$edit = [U]::FindWindowExW($script:panel, [IntPtr]::Zero, 'Edit', [NullString]::Value); $e = New-Object U+R; $o = New-Object U+R
[U]::GetWindowRect($edit, [ref]$e) | Out-Null; [U]::GetWindowRect($script:panel, [ref]$o) | Out-Null
$save = (Where-Is 'SavePreset' 0) -shr 16; $mid = ($e.t + $e.b) / 2 - $o.t; "  name box centre $mid px down, Save button $save px (title bar apart)"
Check 'name box beside its button after a shortcut' ([Math]::Abs($mid - $save) -lt 60)
Stop-It
Check "5 chose Custom: $(Ini presetName)" ((Ini 'presetName') -eq 'Custom'); "  dead zone after two right arrows: $(Ini customDeadZone)"
"-- focus ring, small screen with scrolling, live source"
Start-It; Click 'Preset' 5 | Out-Null; Key 0x09; Key 0x09; Shot 'focus'; Stop-It
$env:POX_VIEWER_TEST_SCREEN_HEIGHT = '900'
Start-It
Check 'last switch starts below the small window' ((Where-Is 'MirrorFallback' 0) -shr 16 -gt 900)
for ($k = 0; $k -lt 12; $k++) { [U]::SendMessageW($script:panel, 0x20A, [IntPtr](-120 * 65536), 0) | Out-Null }
$was = Ini 'useMirror'
Check 'reachable after scrolling' ((((Where-Is 'MirrorFallback' 0) -shr 16) -band 0xFFFF) -lt 900)
Click 'MirrorFallback' | Out-Null; Shot 'small'
Stop-It; Check 'and clickable there' ((Ini 'useMirror') -ne $was)
$env:POX_VIEWER_TEST_SCREEN_HEIGHT = $null
Remove-Item "$Settings\viewer.ini"
$b = Split-Path $Exe
$g = Start-Process "$b\fake_game.exe" -ArgumentList "`"$b\pox_layer.dll`" 14" -PassThru -WindowStyle Hidden
Start-It; Start-Sleep -Seconds 4; Shot 'live'
$t = New-Object Text.StringBuilder 200; "  main title: " + (Get-Process -Id $script:p.Id).MainWindowTitle
$m = $script:panel; $script:panel = $script:main; Shot 'main'; $script:panel = $m
Stop-It; if (-not $g.HasExited) { $g.Kill() }
"Pictures: $Dir"
if ($script:fail) { "test_panel: $($script:fail) FAILED"; exit 1 } else { 'test_panel: all passed' }
