<#
Updates a real viewer from start to finish: a small web server here plays GitHub, and the update goes into a folder of its
own. Only the question Windows asks is left out, since the files don't go into Program Files. Uses its own settings and shared
memory, so your settings, a running game and an installed copy aren't touched; viewer windows show for about a minute. Run
build.cmd first.

  powershell -ExecutionPolicy Bypass -File tests\test_update.ps1
#>
param([string]$Dir = (Join-Path $env:TEMP 'pox_update_test'))
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$build = Join-Path $root 'build'
$installed = Join-Path $Dir 'installed'; $settings = Join-Path $Dir 'settings'; $web = Join-Path $Dir 'web'
$script:fail = 0
function Check($what, $ok) { if ($ok) { "  ok   $what" } else { "  FAIL $what"; $script:fail++ } }
if (Test-Path $Dir) { Remove-Item $Dir -Recurse -Force }
$installed, $settings, $web | ForEach-Object { New-Item -ItemType Directory -Force $_ | Out-Null }
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class W {
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindowExW(IntPtr p, IntPtr a, string c, string t);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  public struct R { public int l, t, r, b; }
}
"@
[W]::SetProcessDpiAwarenessContext([IntPtr](-4)) | Out-Null
Add-Type -AssemblyName System.Drawing

# A package as it would be released.
& "$root\tools\make_package.ps1" -Version 2026.1.2 -Dist "$Dir\dist" *> $null
$zip = "$Dir\dist\PukeFreeSpectator-2026.1.2.zip"
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
Copy-Item $zip $web

# The web server, in a process of its own. It writes down what it's asked for.
$port = 20000 + (Get-Random -Maximum 20000)
$server = "http://localhost:$port/"
@'
param($Prefix, $Web)
$l = New-Object Net.HttpListener; $l.Prefixes.Add($Prefix); $l.Start(); 'up' | Out-File "$Web\up.txt"
$end = (Get-Date).AddMinutes(5)
while ((Get-Date) -lt $end) {
    $wait = $l.GetContextAsync(); while (-not $wait.Wait(500)) { if ((Get-Date) -ge $end -or (Test-Path "$Web\stop.txt")) { exit } }
    $c = $wait.Result; $name = $c.Request.Url.AbsolutePath.Trim('/'); $name | Out-File "$Web\asked.txt" -Append -Encoding ascii
    $f = Join-Path $Web $name
    if (Test-Path $f) { $b = [IO.File]::ReadAllBytes($f); $c.Response.ContentLength64 = $b.Length; $c.Response.OutputStream.Write($b, 0, $b.Length) } else { $c.Response.StatusCode = 404 }
    $c.Response.Close()
}
'@ | Set-Content "$Dir\server.ps1"
$serverProcess = Start-Process powershell.exe -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$Dir\server.ps1`"", $server, "`"$web`"" -PassThru -WindowStyle Hidden
for ($i = 0; $i -lt 50 -and -not (Test-Path "$web\up.txt"); $i++) { Start-Sleep -Milliseconds 200 }

function Offer($version, $sha) { "{`"tag_name`":`"v$version`",`"assets`":[{`"name`":`"PukeFreeSpectator-$version.zip`",`"browser_download_url`":`"${server}PukeFreeSpectator-$version.zip`",`"digest`":`"sha256:$sha`"}]}" | Set-Content "$web\latest" -Encoding ascii }
function Asked { if (Test-Path "$web\asked.txt") { @(Get-Content "$web\asked.txt").Count } else { 0 } }
function Installed-Version { (Get-Content "$installed\version.txt" -TotalCount 1).Trim() }
# The installed copy as it was before the update, and the settings to open it with.
function Reset-Install($updates) {
    Get-ChildItem $installed | Remove-Item -Recurse -Force
    Copy-Item "$Dir\dist\PukeFreeSpectator-2026.1.2\files\*" $installed -Recurse
    '2026.1.1' | Set-Content "$installed\version.txt" -Encoding ascii
    'old' | Set-Content "$installed\README.txt" -Encoding ascii
    Remove-Item "$settings\*" -Recurse -Force
    "[viewer]`r`nupdates=$updates" | Set-Content "$settings\viewer.ini" -Encoding ascii
    Remove-Item "$web\asked.txt" -ErrorAction SilentlyContinue
}
function Viewers { @(Get-Process pox_viewer -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$installed\*" }) }
function Win($class, $id) { $h = [IntPtr]::Zero; while (($h = [W]::FindWindowExW([IntPtr]::Zero, $h, $class, [NullString]::Value)) -ne [IntPtr]::Zero) { $q = 0; [W]::GetWindowThreadProcessId($h, [ref]$q) | Out-Null; if ($q -eq $id) { return $h } } }
function Open-It { $p = Start-Process "$installed\pox_viewer.exe" -PassThru; Start-Sleep -Milliseconds 1500; $p }
function Close-All { foreach ($v in Viewers) { $id = $v.Id; Wait-For { Win 'PoxVrViewer.Mozilla' $id } 5 | Out-Null; $h = Win 'PoxVrViewer.Mozilla' $id; if ($h) { [W]::PostMessageW($h, 0x10, 0, 0) | Out-Null }; if (-not $v.WaitForExit(8000)) { 'did not exit'; $script:fail++; $v.Kill(); $v.WaitForExit() } } }
function Wait-For([scriptblock]$what, $seconds = 20) { $end = (Get-Date).AddSeconds($seconds); while ((Get-Date) -lt $end) { if (& $what) { return $true }; Start-Sleep -Milliseconds 200 }; $false }
# Clicks "Updates" (31) or its button (32) on the App tab (28, second), the way test_panel.ps1 does.
function Click($p, $command, $index = 0) {
    $panel = Win 'PoxVrControls' $p.Id
    foreach ($at in @((28 + 256), ($command + 256 * $index))) {
        $where = [W]::SendMessageW($panel, 0x8029, [IntPtr]$at, [IntPtr]::Zero)
        if ($where.ToInt64() -eq -1) { return $false }
        0x200, 0x201, 0x202 | ForEach-Object { [W]::SendMessageW($panel, $_, [IntPtr]([int]($_ -eq 0x201)), $where) | Out-Null }
        Start-Sleep -Milliseconds 100
    }
    $true
}
function Tip($p, $command, $index = 0) { [W]::SendMessageW((Win 'PoxVrControls' $p.Id), 0x802A, [IntPtr]($command + 256 * $index), [IntPtr]::Zero).ToInt64() }
function Shot($p, $name) { Start-Sleep -Milliseconds 450; $h = Win 'PoxVrControls' $p.Id; $r = New-Object W+R; [W]::GetWindowRect($h, [ref]$r) | Out-Null; $b = New-Object Drawing.Bitmap ($r.r - $r.l), ($r.b - $r.t); $g = [Drawing.Graphics]::FromImage($b); $dc = $g.GetHdc(); [W]::PrintWindow($h, $dc, 2) | Out-Null; $g.ReleaseHdc($dc); $b.Save("$Dir\$name.png", 'Png') }
function Open-Tab($p, $index) { $h = Win 'PoxVrControls' $p.Id; $where = [W]::SendMessageW($h, 0x8029, [IntPtr](28 + 256 * $index), [IntPtr]::Zero); 0x200, 0x201, 0x202 | ForEach-Object { [W]::SendMessageW($h, $_, [IntPtr]([int]($_ -eq 0x201)), $where) | Out-Null } }
function Can-Click($p, $command) { $panel = Win 'PoxVrControls' $p.Id; [W]::SendMessageW($panel, 0x8029, [IntPtr]$command, [IntPtr]::Zero).ToInt64() -ne -1 }

$env:POX_VIEWER_TEST_DIR = $settings; $env:POX_CAPTURE_TEST_SUFFIX = '.updatetest'; $env:POX_UPDATE_TEST_SERVER = $server
try {
    '-- automatic: installs before a game, and the new viewer takes over'
    Offer '2026.1.2' $hash; Reset-Install 0; $old = Open-It
    Check 'the old viewer closed by itself' (Wait-For { $old.HasExited })
    Check 'the new one is open' (Wait-For { (Viewers).Count -eq 1 -and (Viewers)[0].Id -ne $old.Id })
    Check "the files are the new ones: $(Installed-Version)" ((Installed-Version) -eq '2026.1.2' -and (Get-Content "$installed\README.txt" -TotalCount 1) -ne 'old')
    Start-Sleep -Seconds 3
    Check 'and it stays open, being the latest' ((Viewers).Count -eq 1 -and -not (Test-Path "$installed\update-*"))
    Close-All
    Check 'the settings are kept' ((Get-Content "$settings\viewer.ini" -Raw) -match 'updates=0')

    '-- tell me: nothing until the button is clicked'
    Reset-Install 1; $old = Open-It; Start-Sleep -Seconds 2
    Check "only looked: $(Asked) request" ((Asked) -eq 1 -and -not $old.HasExited -and (Installed-Version) -eq '2026.1.1')
    Shot $old 'view'; Open-Tab $old 1; Shot $old 'offered'
    0..2 | ForEach-Object { Check "choice $_ has a tip with a suggestion" ((Tip $old 31 $_) -eq 2) }; Check 'the button has a tip' ((Tip $old 32) -eq 1); Tip $old 31 | Out-Null; Shot $old 'tip'
    Check 'the button is there' (Click $old 32)
    Check 'then it updates' ((Wait-For { $old.HasExited }) -and (Wait-For { (Installed-Version) -eq '2026.1.2' -and (Viewers).Count -eq 1 }))
    Close-All

    '-- off: never asks, but the button does'
    Reset-Install 2; $old = Open-It; Start-Sleep -Seconds 2
    Check 'nothing asked' ((Asked) -eq 0)
    Open-Tab $old 1; Shot $old 'off'
    Click $old 32 | Out-Null; Check 'asked after a click, and nothing installed' ((Wait-For { (Asked) -eq 1 }) -and -not $old.HasExited -and (Installed-Version) -eq '2026.1.1')
    Start-Sleep -Seconds 1; Check 'choosing "Tell me" checks again, and the viewer lives' ((Click $old 31 1) -and (Wait-For { (Asked) -eq 2 }) -and -not (Start-Sleep -Seconds 1) -and -not $old.HasExited)
    Close-All

    '-- a damaged download is not installed'
    Offer '2026.1.2' ('0' * 64); Reset-Install 0; $old = Open-It; Start-Sleep -Seconds 6
    Check 'still the old one' (-not $old.HasExited -and (Installed-Version) -eq '2026.1.1' -and -not (Test-Path "$settings\update\*.zip"))
    Open-Tab $old 1; Shot $old 'damaged'; Close-All
    '-- nor one that was changed after it was downloaded'
    $changed = "$Dir\changed.zip"; Copy-Item $zip $changed; Add-Content $changed 'x'
    $u = Start-Process powershell.exe -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$installed\Update.ps1`"", '-Zip', "`"$changed`"", '-Sha256', $hash, '-TestTarget', "`"$installed`"" -PassThru -WindowStyle Hidden -Wait
    Check "refused: $(Get-Content "$installed\update.log" -Tail 1)" ($u.ExitCode -eq 1 -and (Installed-Version) -eq '2026.1.1' -and -not (Test-Path "$installed\update-*"))

    '-- the same or an older version is left alone, and so is no answer'
    Offer '2026.1.1' $hash; Reset-Install 0; $old = Open-It; Start-Sleep -Seconds 2; Check "looked, and that was it: $(Asked)" ((Asked) -eq 1 -and -not $old.HasExited); Close-All
    Remove-Item "$web\latest"; Reset-Install 0; $old = Open-It; Start-Sleep -Seconds 2; Check 'nothing there: the viewer just works' ((Asked) -eq 1 -and -not $old.HasExited); Close-All

    '-- during a game it waits, and a version is tried by itself once'
    Offer '2026.1.2' $hash; Reset-Install 0
    $game = Start-Process "$build\fake_game.exe" -ArgumentList "`"$build\pox_layer.dll`" 60" -PassThru -WindowStyle Hidden; Start-Sleep -Seconds 1
    $old = Open-It; $ready = Wait-For { Test-Path "$settings\update\PukeFreeSpectator-2026.1.2.zip" }; Start-Sleep -Seconds 6
    Check 'downloaded, not installed' ($ready -and -not $old.HasExited -and (Installed-Version) -eq '2026.1.1')
    if (-not $game.HasExited) { $game.Kill() }
    Check 'installed once the game is closed' ((Wait-For { $old.HasExited }) -and (Wait-For { (Installed-Version) -eq '2026.1.2' -and (Viewers).Count -eq 1 }))
    Close-All
    Reset-Install 0; Add-Content "$settings\viewer.ini" 'triedUpdate=2026.1.2'; $old = Open-It; Start-Sleep -Seconds 6
    Check 'not a second time by itself' (-not $old.HasExited -and (Installed-Version) -eq '2026.1.1')
    Check 'but the button still works' ((Click $old 32) -and (Wait-For { $old.HasExited }) -and (Wait-For { (Viewers).Count -eq 1 }))
    Close-All
    '-- a copy that was built here is left alone'
    Reset-Install 0; Remove-Item "$installed\version.txt"; $old = Open-It; Start-Sleep -Seconds 1
    Check 'nothing asked, and no button' ((Asked) -eq 0 -and (Click $old 28 1) -and -not (Can-Click $old 32)); Shot $old 'built_here'; Close-All
} finally {
    'stop' | Out-File "$web\stop.txt"
    Close-All
    if ($game -and -not $game.HasExited) { $game.Kill() }
}
"Pictures: $Dir"
if ($script:fail) { "test_update.ps1: $($script:fail) FAILED"; exit 1 } else { 'test_update.ps1: all passed' }
