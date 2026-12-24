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
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref P p);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode, EntryPoint="SendMessageW")] public static extern IntPtr SendText(IntPtr h, uint m, IntPtr w, string l);
  [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int w, int t, uint f);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] static extern bool GetGUIThreadInfo(uint thread, ref G g);
  public static bool HasMouse(IntPtr h) { uint q; var g = new G(); g.size = Marshal.SizeOf(typeof(G)); return GetGUIThreadInfo(GetWindowThreadProcessId(h, out q), ref g) && g.capture == h; }
  struct G { public int size, flags; public IntPtr active, focus, capture, menu, move, caret; public R r; }
  public struct R { public int l, t, r, b; }
  public struct P { public int x, y; }
}
"@
[U]::SetProcessDpiAwarenessContext([IntPtr](-4)) | Out-Null
$env:POX_VIEWER_TEST_DIR = $Settings; $env:POX_CAPTURE_TEST_SUFFIX = '.paneltest';
$cmd = @{}; $i = 0; foreach ($n in 'None','Preset','EditCopy','DeletePreset','Eye','BothEyes','AlignSeam','UndoVignette','Upright','Symmetric','Gamma','FillEdges','Compositor','ShowOverlays','MirrorFallback','OutputSize','Fullscreen','Slider','BackToDefaults','SavePreset','Closed','GameSettings','CopyGame','PasteGame','StartWithSteamVR','StartFrom','MatchBlur','ResetGame','Tab','Resized','FrameRate','Updates','UpdateNow','Idle','IdlePicture') { $cmd[$n] = $i; $i++ }
$script:fail = 0
$checkProfiles = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) 'test_profiles.ps1'
function Win($class) { $h = [IntPtr]::Zero; while (($h = [U]::FindWindowExW([IntPtr]::Zero, $h, $class, [NullString]::Value)) -ne [IntPtr]::Zero) { $q = 0; [U]::GetWindowThreadProcessId($h, [ref]$q) | Out-Null; if ($q -eq $script:p.Id) { return $h } } }
function Start-It { $script:p = Start-Process $Exe -PassThru; Start-Sleep -Seconds 2; $script:panel = Win 'PoxVrControls'; $script:main = Win 'PoxVrViewer.Mozilla' }
function Stop-It { [U]::PostMessageW($script:main, 0x10, 0, 0) | Out-Null; if (-not $script:p.WaitForExit(8000)) { 'did not exit'; $script:fail++; $script:p.Kill() } }
function Where-Is($n, $ix) { [U]::SendMessageW($script:panel, 0x8029, [IntPtr]($cmd[$n] + 256 * $ix), [IntPtr]::Zero).ToInt64() }
# Windows cancels a click if another window takes the front before the button is up again, and any program may do that while
# this runs. So press until the panel holds the mouse; it never does for a switch that's disabled.
function Press($at) { foreach ($try in 1..5) { [U]::SendMessageW($script:panel, 0x201, 1, $at) | Out-Null; if ([U]::HasMouse($script:panel)) { return } } }
# On the other tab? Then go there first, as a player would.
function Click($n, $ix = 0, $dx = 0) { $at = Where-Is $n $ix; if ($at -eq -1 -and $n -ne 'Tab') { foreach ($tab in 0, 1) { Click 'Tab' $tab | Out-Null; $at = Where-Is $n $ix; if ($at -ne -1) { break } } }; if ($at -eq -1) { return $false }; $at = [IntPtr]($at + $dx); [U]::SendMessageW($script:panel, 0x200, 0, $at) | Out-Null; Press $at; [U]::SendMessageW($script:panel, 0x202, 0, $at) | Out-Null; Start-Sleep -Milliseconds 60; return $true }
function Key($k) { [U]::PostMessageW($script:panel, 0x100, [IntPtr]$k, 0) | Out-Null; Start-Sleep -Milliseconds 60 }
function Shot($name) { Start-Sleep -Milliseconds 450; $r = New-Object U+R; [U]::GetWindowRect($script:panel, [ref]$r) | Out-Null; $b = New-Object Drawing.Bitmap ($r.r - $r.l), ($r.b - $r.t); $g = [Drawing.Graphics]::FromImage($b); $dc = $g.GetHdc(); [U]::PrintWindow($script:panel, $dc, 2) | Out-Null; $g.ReleaseHdc($dc); $b.Save("$Dir\$name.png", 'Png'); "  $name $($b.Width)x$($b.Height)" }
function Ini($k) { $m = Select-String -Path "$Settings\viewer.ini" -Pattern "^$k=(.*)$"; if ($m) { $m.Matches[0].Groups[1].Value } }
function Check($what, $ok) { if (-not $ok) { "FAIL $what"; $script:fail++ } }
$names = @{ BothEyes='bothEyes'; AlignSeam='alignSeam'; UndoVignette='undoVignette'; MatchBlur='matchBlur'; Upright='keepUpright'; Symmetric='symmetric'; Gamma='gammaFix'; FillEdges='fillEdges'; Compositor='compositorCapture'; ShowOverlays='showOverlays'; MirrorFallback='useMirror'; StartWithSteamVR='startWithSteamVR' }

Remove-Item "$Settings\*" -Recurse -Force -ErrorAction SilentlyContinue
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
Check "frame rate starts at 60: $(Ini frameRate)" ((Ini 'frameRate') -eq '60')
Start-It; Click 'FrameRate' 3 | Out-Null; Stop-It; Check "frame rate is $(Ini frameRate)" ((Ini 'frameRate') -eq '120')
Start-It; Click 'FrameRate' 0 | Out-Null; Stop-It; Check "no limit is $(Ini frameRate)" ((Ini 'frameRate') -eq '0')
Check "eye is $(Ini eye)" ((Ini 'eye') -eq '1'); Check "outputSize is $(Ini outputSize)" ((Ini 'outputSize') -eq '2'); Check "preset is $(Ini presetName)" ((Ini 'presetName') -eq 'Wide')
"-- without a game: nothing, black or a picture"
$pick = "$Settings\pick.ini"; $picture = "$Settings\pause " + [char]0xE9 + [char]0x72AC + '.png'; $bitmap = New-Object Drawing.Bitmap 64, 36; $bitmap.Save($picture, 'Png'); $bitmap.Dispose()
Check "starts with nothing: $(Ini idle)" ((Ini 'idle') -eq '0')
Start-It; Click 'Idle' 1 | Out-Null; Check 'no picture to change yet' ((Where-Is 'IdlePicture' 0) -eq -1); Click 'Idle' 2 | Out-Null; Stop-It
Check "asking for a picture and getting none changes nothing: $(Ini idle)" ((Ini 'idle') -eq '1')
"[pick]`npath=$picture" | Set-Content $pick -Encoding Unicode
$before = @(Get-Content "$Settings\viewer.ini" | Where-Object { $_ -notlike 'idle*' })
Start-It; Click 'Idle' 2 | Out-Null; Start-Sleep -Milliseconds 300; Shot 'idle_picture'; Stop-It
Check "a picture is chosen, whatever its name: $(Ini idle) $(Ini idlePicture)" ((Ini 'idle') -eq '2' -and (Ini 'idlePicture') -eq $picture)
Check 'the other settings are as they were' (-not (Compare-Object $before @(Get-Content "$Settings\viewer.ini" | Where-Object { $_ -notlike 'idle*' })))
Start-It; Click 'Idle' 0 | Out-Null; Click 'Idle' 2 | Out-Null; Stop-It; Check "and remembered: $(Ini idlePicture)" ((Ini 'idle') -eq '2' -and (Ini 'idlePicture') -eq $picture)
"[pick]`npath=$Settings\gone.png" | Set-Content $pick -Encoding Unicode
Start-It; Click 'IdlePicture' | Out-Null; Start-Sleep -Milliseconds 300; Shot 'idle_gone'; Click 'Idle' 0 | Out-Null; Stop-It; Check "another one: $(Ini idlePicture)" ((Ini 'idlePicture') -eq "$Settings\gone.png")
Remove-Item $pick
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
"-- Custom: start from Mild"
Start-It; Click 'Preset' 5 | Out-Null; Check 'start from Mild offered' (Click 'StartFrom' 1); Shot 'startfrom'; Stop-It
Check "Custom kept: $(Ini presetName)" ((Ini 'presetName') -eq 'Custom'); Check "Mild's values: dead zone $(Ini customDeadZone), outside $(Ini customOutside), crop $(Ini customCrop)" ((Ini 'customDeadZone') -eq '300' -and (Ini 'customOutside') -eq '5000' -and (Ini 'customCrop') -eq '600')
"-- keyboard only: shortcut, Tab, Space, slider arrows"
Start-It
Key 0x35; [U]::PostMessageW($script:panel, 0x7, 0, 0) | Out-Null
for ($k = 0; $k -lt 15; $k++) { Key 0x09 }   # Fullscreen, two tabs, six presets, four to start from, two sliders
Key 0x27; Key 0x27; Shot 'keyboard'
$edit = [U]::FindWindowExW($script:panel, [IntPtr]::Zero, 'Edit', [NullString]::Value); $e = New-Object U+R; $o = New-Object U+R
[U]::GetWindowRect($edit, [ref]$e) | Out-Null; [U]::GetWindowRect($script:panel, [ref]$o) | Out-Null
$save = (Where-Is 'SavePreset' 0) -shr 16; $mid = ($e.t + $e.b) / 2 - $o.t; "  name box centre $mid px down, Save button $save px (title bar apart)"
Check 'name box beside its button after a shortcut' ([Math]::Abs($mid - $save) -lt 60)
Stop-It
Check "5 chose Custom: $(Ini presetName)" ((Ini 'presetName') -eq 'Custom'); "  dead zone after two right arrows: $(Ini customDeadZone)"
"-- output size: the window's picture area becomes that many screen pixels, and stays so when clicked again"
function ClientSize { $c = New-Object U+R; [U]::GetClientRect($script:main, [ref]$c) | Out-Null; $o = New-Object U+P; $e = New-Object U+P; $e.x = $c.r; $e.y = $c.b; [U]::ClientToScreen($script:main, [ref]$o) | Out-Null; [U]::ClientToScreen($script:main, [ref]$e) | Out-Null; "$($e.x - $o.x)x$($e.y - $o.y)" }
Start-It
foreach ($s in @(@(2, '1920x1080'), @(2, '1920x1080'), @(2, '1920x1080'), @(1, '1280x720'), @(3, '2560x1440'), @(1, '1280x720'))) {
  Click 'OutputSize' $s[0] | Out-Null; Start-Sleep -Milliseconds 300; $got = ClientSize
  Check "output size $($s[0]): window $got, want $($s[1]) (or smaller of that shape on a small screen)" ($got -eq $s[1])
}
Click 'OutputSize' 2 | Out-Null; Stop-It; Start-It; $got = ClientSize
Check "opened again with 1080p chosen: window $got, want 1920x1080" ($got -eq '1920x1080')
Stop-It
"-- focus ring, small screen with scrolling, live source"
Start-It; Click 'Preset' 5 | Out-Null; Key 0x09; Key 0x09; Shot 'focus'; Stop-It
$env:POX_VIEWER_TEST_SCREEN_HEIGHT = '600'
Start-It
Check 'last switch starts below the small window' ((Where-Is 'Gamma' 0) -shr 16 -gt 600)
for ($k = 0; $k -lt 12; $k++) { [U]::SendMessageW($script:panel, 0x20A, [IntPtr](-120 * 65536), 0) | Out-Null }
$was = Ini 'gammaFix'
Check 'reachable after scrolling' ((((Where-Is 'Gamma' 0) -shr 16) -band 0xFFFF) -lt 600)
Click 'Gamma' | Out-Null; Shot 'small'
Stop-It; Check 'and clickable there' ((Ini 'gammaFix') -ne $was); Check "a small screen isn't taken for the player's own size: $(Ini panelHeight)" ((Ini 'panelHeight') -eq '0')
$env:POX_VIEWER_TEST_SCREEN_HEIGHT = $null
"-- tabs, and a tip for every setting"
function Tip($n, $ix = 0) { [U]::SendMessageW($script:panel, 0x802A, [IntPtr]($cmd[$n] + 256 * $ix), [IntPtr]::Zero).ToInt64() }
Start-It; Click 'Preset' 5 | Out-Null
Check 'App settings are not on View' ((Where-Is 'Compositor' 0) -eq -1 -and (Where-Is 'Gamma' 0) -ne -1)
foreach ($n in 'Upright', 'BothEyes', 'AlignSeam', 'UndoVignette', 'MatchBlur', 'Symmetric', 'FillEdges', 'Gamma') { Check "$n has a tip with a suggestion" ((Tip $n) -eq 2) }
0..5 | ForEach-Object { Check "preset $_ has a tip with a suggestion" ((Tip 'Preset' $_) -eq 2) }; 0..3 | ForEach-Object { Check "slider $_ too" ((Tip 'Slider' $_) -eq 2) }
foreach ($n in 'SavePreset', 'BackToDefaults') { Check "$n has a tip" ((Tip $n) -eq 1) }
Tip 'Symmetric' | Out-Null; Shot 'tip_symmetric'; Tip 'Slider' 3 | Out-Null; Shot 'tip_crop'
Click 'Tab' 1 | Out-Null; Check 'and the other way round' ((Where-Is 'Compositor' 0) -ne -1 -and (Where-Is 'Gamma' 0) -eq -1); Shot 'app'
foreach ($n in 'Compositor', 'ShowOverlays', 'MirrorFallback', 'StartWithSteamVR') { Check "$n has a tip with a suggestion" ((Tip $n) -eq 2) }
Check 'a copy built here has nothing to update' ((Where-Is 'Updates' 0) -eq -1 -and (Where-Is 'UpdateNow' 0) -eq -1)
0..1 | ForEach-Object { Check "eye $_ too" ((Tip 'Eye' $_) -eq 2) }; 0..3 | ForEach-Object { Check "output size $_ too" ((Tip 'OutputSize' $_) -eq 2); Check "frame rate $_ too" ((Tip 'FrameRate' $_) -eq 2) }
Tip 'Compositor' | Out-Null; Shot 'tip_app'; Tip 'FrameRate' 2 | Out-Null; Shot 'tip_framerate'
Click 'Tab' 0 | Out-Null; Stop-It
Start-It; Key 0x09; Key 0x09; $soon = Tip 'None'; Start-Sleep -Milliseconds 900
Check 'a tip comes up by itself, after a moment' ($soon -eq 0 -and (Tip 'None') -eq 1)
Click 'Gamma' | Out-Null; Check 'and goes on a click' ((Tip 'None') -eq 0); Stop-It
"-- resizing: wider, shorter, scrolled by wheel and bar, and kept for the next time"
function PanelSize { $c = New-Object U+R; [U]::GetClientRect($script:panel, [ref]$c) | Out-Null; $c }
function Resize($w, $h) { $c = PanelSize; $o = New-Object U+R; [U]::GetWindowRect($script:panel, [ref]$o) | Out-Null; [U]::SetWindowPos($script:panel, [IntPtr]::Zero, 0, 0, $w + ($o.r - $o.l) - $c.r, $h + ($o.b - $o.t) - $c.b, 0x16) | Out-Null; Start-Sleep -Milliseconds 100 }
Start-It; Click 'Tab' 0 | Out-Null; $full = PanelSize; $w = [int]($full.r * 1.3)
Resize $w 500; $got = PanelSize; Check "sized to $($w)x500: $($got.r)x$($got.b)" ($got.r -eq $w -and $got.b -eq 500)
Check 'the switches moved along with the edge' (((Where-Is 'Preset' 5) -band 0xFFFF) -gt $full.r * 0.8); Shot 'resized'
$low = (Where-Is 'Gamma' 0) -shr 16; [U]::SendMessageW($script:panel, 0x20A, [IntPtr](-120 * 65536), 0) | Out-Null
Check 'the wheel scrolls' (((Where-Is 'Gamma' 0) -shr 16) -lt $low)
$x = $got.r - 6
for ($k = 0; $k -lt 3; $k++) {  # a real mouse moving meanwhile can take the drag away
  [U]::SendMessageW($script:panel, 0x201, 1, [IntPtr]($x + 20 * 65536)) | Out-Null; [U]::SendMessageW($script:panel, 0x200, 1, [IntPtr]($x + 499 * 65536)) | Out-Null; [U]::SendMessageW($script:panel, 0x202, 0, [IntPtr]($x + 499 * 65536)) | Out-Null
  $y = ((Where-Is 'Gamma' 0) -shr 16); if ($y -lt 500) { break }
}
Check "dragging the bar down shows the last switch: at $y" ($y -gt 0 -and $y -lt 500); Shot 'resized_end'
$was = Ini 'gammaFix'; Click 'Gamma' | Out-Null
Click 'Tab' 1 | Out-Null; $app = PanelSize; Click 'Tab' 0 | Out-Null; $got = PanelSize; Check "back from App ($($app.b) high) it's as before: $($got.r)x$($got.b)" ([Math]::Abs($got.b - 500) -le 1 -and $got.r -eq $w)
Stop-It; Check 'a switch works after scrolling' ((Ini 'gammaFix') -ne $was)
Start-It; $got = PanelSize; Check "opened at the same size: $($got.r)x$($got.b)" ([Math]::Abs($got.b - 500) -le 2 -and [Math]::Abs($got.r - $w) -le 2)
Resize $got.r 5000; $got = PanelSize; Check "no taller than what's in it: $($got.b), was $($full.b)" ($got.b -eq $full.b)
Resize 50 50; $got = PanelSize; Check "nor smaller than usable: $($got.r)x$($got.b)" ([Math]::Abs($got.r - $full.r) -le 1 -and $got.b -ge 200)
Stop-It; Remove-Item "$Settings\viewer.ini"
"-- live source; the picture is hidden while there's no game, so that OBS shows what's below it"
function Picture-Shown { [U]::IsWindowVisible([U]::FindWindowExW($script:main, [IntPtr]::Zero, 'PoxVrPicture', [NullString]::Value)) }
Remove-Item "$Settings\viewer.ini" -ErrorAction SilentlyContinue
$b = Split-Path $Exe
Start-It; Check 'no picture while waiting' (-not (Picture-Shown)); Stop-It
$g = Start-Process "$b\fake_game.exe" -ArgumentList "`"$b\pox_layer.dll`" 14" -PassThru -WindowStyle Hidden
Start-It; Start-Sleep -Seconds 4; Shot 'live'
$t = New-Object Text.StringBuilder 200; "  main title: " + (Get-Process -Id $script:p.Id).MainWindowTitle
$m = $script:panel; $script:panel = $script:main; Shot 'main'; $script:panel = $m
Check 'picture shown during a game' (Picture-Shown)
if (-not $g.HasExited) { $g.Kill() }; Start-Sleep -Milliseconds 1800; Check 'and hidden after it' (-not (Picture-Shown)); Stop-It
"-- a game's own settings: ready-made, changed, switched off, and for a game without any"
function Own($k) { $f = "$Settings\profiles\fake_game.ini"; if (Test-Path $f) { $m = Select-String -Path $f -Pattern "^$k=(.*)$"; if ($m) { $m.Matches[0].Groups[1].Value } } }
function Start-Game { $script:g = Start-Process "$b\fake_game.exe" -ArgumentList "`"$b\pox_layer.dll`" 60" -PassThru -WindowStyle Hidden; Start-Sleep -Seconds 4 }
function Stop-Game { if (-not $script:g.HasExited) { $script:g.Kill() }; $script:g.WaitForExit(); Start-Sleep -Milliseconds 2500 }
Remove-Item "$Settings\*" -Recurse -Force
New-Item -ItemType Directory -Force "$Settings\readymade" | Out-Null
"[game]`nname=Fake Game`nexe=Fake_Game.exe`n[settings]`nsymmetric=0`npresetName=Mild" | Set-Content "$Settings\readymade\Anything.ini" -Encoding ascii
Start-It
Check 'no game card without a game' ((Where-Is 'GameSettings' 0) -eq -1)
Start-Game
$t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "ready-made profile used: $t" ($t -like '*| Mild |*')
Check 'game card shown' ((Where-Is 'GameSettings' 0) -ne -1); Shot 'game_own'
Click 'Gamma' | Out-Null; Start-Sleep -Milliseconds 800
Check "change kept for the game, and only that: gamma '$(Own gammaFix)', preset '$(Own presetName)'" ((Own 'gammaFix') -eq '1' -and -not (Own 'presetName'))
Click 'CopyGame' | Out-Null; New-Item -ItemType Directory -Force "$Settings\copied" | Out-Null
Copy-Item "$Settings\clipboard.txt" "$Settings\copied\Fake Game.ini"; Shot 'game_copied'
$copied = @(Get-Content "$Settings\clipboard.txt"); Check "every setting is copied" (-not ('presetName', 'symmetric', 'bothEyes', 'alignSeam', 'undoVignette', 'matchBlur', 'fillEdges', 'gammaFix', 'keepUpright' | Where-Object { -not ($copied -like "$_=*") }))
Check 'the copied text passes the check for profiles' (-not (& $checkProfiles -Dir "$Settings\copied" | Select-String 'FAIL'))
$text = "look:`n" + [IO.File]::ReadAllText("$Settings\clipboard.txt").Replace('presetName=Mild', 'presetName=Narrow')
[IO.File]::WriteAllText("$Settings\clipboard.txt", $text); Click 'PasteGame' | Out-Null
$t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "pasted settings used at once: $t" ($t -like '*| Narrow |*' -and (Own 'presetName') -eq 'Narrow')
[IO.File]::WriteAllText("$Settings\clipboard.txt", "[game]`nname=Other`nexe=Other.exe`n[settings]`nsymmetric=0"); Click 'PasteGame' | Out-Null
$t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "another game's are kept for later: $t" ($t -like '*| Narrow |*' -and (Test-Path "$Settings\profiles\Other.ini"))
[IO.File]::WriteAllText("$Settings\clipboard.txt", 'not settings'); Click 'PasteGame' | Out-Null; Shot 'game_badpaste'
Click 'Preset' 2 | Out-Null; Start-Sleep -Milliseconds 800
"-- reset: back to the ready-made settings"
Check 'can be reset once changed' ((Where-Is 'ResetGame' 0) -ne -1); Shot 'game_changed'
$rest = [IO.File]::ReadAllText("$Settings\viewer.ini"); Click 'ResetGame' | Out-Null
$t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "ready-made again: $t" ($t -like '*| Mild |*' -and -not (Own 'presetName') -and -not (Own 'gammaFix'))
Check 'nothing left to reset' ((Where-Is 'ResetGame' 0) -eq -1); Check 'the general settings are as they were' ([IO.File]::ReadAllText("$Settings\viewer.ini") -eq $rest); Shot 'game_reset'
Stop-Game
$t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "general settings back after the game: $t" ($t -like '*| Strong |*')
Check 'card gone with the game' ((Where-Is 'GameSettings' 0) -eq -1)
Start-Game
Click 'GameSettings' 0 | Out-Null; $t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "swapped to general: $t" ((Own 'use') -eq '0' -and $t -like '*| Strong |*'); Shot 'game_general'
Click 'Symmetric' | Out-Null; Start-Sleep -Milliseconds 800
Check "a general change is saved at once, not in the game's: $(Ini symmetric), '$(Own symmetric)'" ((Ini 'symmetric') -eq '0' -and (Own 'symmetric') -ne '1')
Click 'Symmetric' | Out-Null
Key 0x58; $t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "X swaps to the game's: $t" ($t -like '*| Mild |*')
Key 0x58; $t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "X swaps back: $t" ($t -like '*| Strong |*')
Click 'GameSettings' 1 | Out-Null; $t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "and to the game's again: $t" ((Own 'use') -eq '1' -and $t -like '*| Mild |*')
Stop-It
Check "the game's settings stayed out of the general ones: gamma $(Ini gammaFix), symmetric $(Ini symmetric), $(Ini presetName)" ((Ini 'gammaFix') -eq '0' -and (Ini 'symmetric') -eq '1' -and (Ini 'presetName') -eq 'Strong')
Remove-Item "$Settings\readymade\*", "$Settings\profiles\*"
Start-It; Start-Sleep -Seconds 2
Check 'off for a game without a profile' (-not (Test-Path "$Settings\profiles\fake_game.ini"))
Click 'GameSettings' 1 | Out-Null
Check 'choosing its own starts one from the current settings' ((Own 'use') -eq '1' -and (Own 'presetName') -eq 'Strong' -and (Own 'exe') -eq 'fake_game.exe')
Shot 'game_yours'; Click 'Preset' 1 | Out-Null; Start-Sleep -Milliseconds 800; Click 'ResetGame' | Out-Null
$t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "reset without a ready-made one goes back to general: $t" ($t -like '*| Strong |*' -and -not (Test-Path "$Settings\profiles\fake_game.ini"))
Click 'GameSettings' 1 | Out-Null
"-- pasting never touches the general settings"
function General { (Get-Content "$Settings\viewer.ini" | Where-Object { $_ -notlike 'panelVisible*' }) -join '|' }
Click 'GameSettings' 0 | Out-Null; Start-Sleep -Milliseconds 800; $general = General
$paste = "[game]`nname=Fake Game`nexe=fake_game.exe`n[settings]`npresetName=Custom`ncustomDeadZone=2500`ncustomCrop=300`nsymmetric=0`nfillEdges=0`ngammaFix=1`nbothEyes=0"
[IO.File]::WriteAllText("$Settings\clipboard.txt", $paste.Replace('fake_game.exe', 'Elsewhere.exe')); Click 'PasteGame' | Out-Null; Start-Sleep -Milliseconds 800
$t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "another game's, with General chosen: $t" ((General) -eq $general -and $t -like '*| Strong |*' -and (Own 'use') -eq '0')
[IO.File]::WriteAllText("$Settings\clipboard.txt", $paste); Click 'PasteGame' | Out-Null; Start-Sleep -Milliseconds 800
$t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "this game's, with General chosen, shows the game's own: $t" ((General) -eq $general -and $t -like '*| Custom |*' -and (Own 'customDeadZone') -eq '2500')
Click 'CopyGame' | Out-Null; $copied = @(Get-Content "$Settings\clipboard.txt")
$want = 'presetName=Custom', 'customOutside=\d+', 'customInside=\d+', 'customDeadZone=2500', 'customCrop=300', 'keepUpright=\d', 'symmetric=0', 'gammaFix=1', 'fillEdges=0', 'bothEyes=0', 'alignSeam=\d', 'undoVignette=\d', 'matchBlur=\d'
Check "with Custom, the sliders are copied too: $copied" (-not ($want | Where-Object { -not ($copied -match "^$_`$") }))
Key 0x58; Start-Sleep -Milliseconds 800; Shot 'game_general_after_paste'
$t = (Get-Process -Id $script:p.Id).MainWindowTitle; Check "General is as it was: $t" ((General) -eq $general -and $t -like '*| Strong |*')
Stop-It; Check 'also after closing' ((General) -eq $general); Stop-Game
Check 'the profiles in the project are fine' (-not (& $checkProfiles | Select-String 'FAIL'))
"Pictures: $Dir"
if ($script:fail) { "test_panel: $($script:fail) FAILED"; exit 1 } else { 'test_panel: all passed' }
