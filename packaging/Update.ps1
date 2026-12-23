<#
Installs an update the viewer downloaded. The viewer runs this one, the installed copy, as administrator: Windows asks the
player first. Not meant to be run by hand; use Install.cmd from the package for that.

The package is copied into a folder that only administrators can write to and checked there, so that nothing can change it
between the check and the install. Then the new version's own Install.ps1 does the rest, with -Quiet. Later versions must
keep taking that. What happened is in update.log, beside this file.

-TestTarget <folder> installs the files into that folder only, for the tests.
#>
param([Parameter(Mandatory = $true)][string]$Zip, [Parameter(Mandatory = $true)][string]$Sha256, [string]$TestTarget = '')
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$log = Join-Path $here 'update.log'
$work = Join-Path $here ('update-' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
$code = 1
function Say($text) { "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') $text" | Out-File $log -Append -Encoding utf8 }
try {
    Say "installing $(Split-Path -Leaf $Zip)"
    New-Item -ItemType Directory -Path $work | Out-Null
    $package = Join-Path $work 'package.zip'
    Copy-Item -LiteralPath $Zip -Destination $package
    if ((Get-FileHash -LiteralPath $package -Algorithm SHA256).Hash -ne $Sha256) { throw 'The package is not the one that was checked.' }
    Expand-Archive -LiteralPath $package -DestinationPath (Join-Path $work 'package')
    $install = Join-Path $work 'package\files\Install.ps1'
    if (-not (Test-Path -LiteralPath $install)) { throw 'The package has no installer.' }
    & $install -Quiet -TestTarget $TestTarget *>&1 | ForEach-Object { Say "  $_" }
    Say 'done'
    $code = 0
} catch {
    Say "failed: $($_.Exception.Message)"
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
exit $code
