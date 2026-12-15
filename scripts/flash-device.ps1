# Main-window-only flashing entry: acquire the global flash lock, then delegate
# to scripts/flash-all.ps1 (aggregate branches -> build -> app-only flash -> push).
#
# Why the lock: there is only one serial port. Two windows flashing at once kick
# each other off the bus ("Could not open COMxx: PermissionError").
#
# Why a wrapper: this script used to flash every partition from build/flash_args
# (bootloader, partition table, otadata, model, assets, factory_test) and was
# referenced from module-window instructions. Daily flashing must be app-only
# via flash-all.ps1, and only the main window may flash.
#
# Usage (main checkout, branch main only):
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\flash-device.ps1
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\flash-device.ps1 -Port COM5
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\flash-device.ps1 -SkipBuild
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\flash-device.ps1 -Force
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\flash-device.ps1 -LastFlashed b8cde21
#
# Keep this file ASCII-only: BOM-less PowerShell 5.1 reads UTF-8 as ANSI.

param(
    [string]$Port = 'COM12',
    [int]$Baud = 921600,
    [switch]$SkipBuild,
    [switch]$Force,
    [string]$LastFlashed = ''
)

$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent $PSScriptRoot
$lockRoot = Split-Path -Parent $repoRoot
$lockPath = Join-Path $lockRoot '.flash.lock'

function Write-Step($text) { Write-Host "[flash] $text" -ForegroundColor Cyan }
function Write-Warn($text) { Write-Host "[flash] $text" -ForegroundColor Yellow }

# Only the main checkout on branch 'main' may flash. Module windows work in
# linked worktrees (wt-*) on feat/* and must ask the main window to flash.
$gitEntry = Join-Path $repoRoot '.git'
if (Test-Path -LiteralPath $gitEntry -PathType Leaf) {
    Write-Host '[flash] REFUSED: this is a linked worktree. Only the main window may flash.' -ForegroundColor Red
    Write-Host '[flash] Module windows: commit -> push -> scripts\build.ps1; ask the main window to merge and flash.' -ForegroundColor Yellow
    exit 2
}
$branch = (git -C $repoRoot rev-parse --abbrev-ref HEAD 2>$null)
if ($LASTEXITCODE -ne 0 -or $branch -ne 'main') {
    Write-Host ("[flash] REFUSED: must run on branch 'main' in the main checkout (current: {0})." -f $branch) -ForegroundColor Red
    Write-Host '[flash] Module windows: commit -> push -> scripts\build.ps1; ask the main window to merge and flash.' -ForegroundColor Yellow
    exit 2
}

if (-not (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'flash-all.ps1') -PathType Leaf)) {
    Write-Host '[flash] FAIL: scripts\flash-all.ps1 not found' -ForegroundColor Red
    exit 1
}

# ---- flash lock ----------------------------------------------------------
$lockStream = $null
try {
    if ($Force -and (Test-Path -LiteralPath $lockPath)) {
        Write-Warn "force lock: removing $lockPath"
        Remove-Item -LiteralPath $lockPath -Force
    }
    $lockStream = [System.IO.File]::Open($lockPath, 'CreateNew', 'Write', 'None')
    $info = @{
        pid       = $PID
        repo      = $repoRoot
        port      = $Port
        startedAt = (Get-Date).ToString('s')
        user      = $env:USERNAME
    } | ConvertTo-Json -Compress
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($info)
    $lockStream.Write($bytes, 0, $bytes.Length)
    $lockStream.Flush()
} catch {
    $holder = ''
    if (Test-Path -LiteralPath $lockPath) {
        try { $holder = Get-Content -LiteralPath $lockPath -Raw } catch { }
    }
    Write-Host ''
    Write-Host 'Device is being used by another window.' -ForegroundColor Red
    Write-Host "  lock file: $lockPath"
    Write-Host "  holder:    $holder"
    Write-Host '  If you are sure no other window is flashing, retry with -Force.'
    Write-Host ''
    exit 2
}

$code = 1
try {
    Write-Step "flash lock acquired: $lockPath"
    Write-Step 'delegating to scripts\flash-all.ps1 (merge -> build -> app-only flash -> push)'
    $fwd = @(
        '-NoProfile', '-ExecutionPolicy', 'Bypass',
        '-File', (Join-Path $PSScriptRoot 'flash-all.ps1'),
        '-Port', $Port,
        '-Baud', "$Baud"
    )
    if ($SkipBuild) { $fwd += '-SkipBuild' }
    if ($LastFlashed) { $fwd += @('-LastFlashed', $LastFlashed) }
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    & powershell @fwd
    $code = $LASTEXITCODE
    $ErrorActionPreference = $prevEap
} finally {
    if ($lockStream) {
        try { $lockStream.Close(); $lockStream.Dispose() } catch { }
    }
    if (Test-Path -LiteralPath $lockPath) {
        try { Remove-Item -LiteralPath $lockPath -Force } catch { }
    }
    Write-Step 'lock released'
}

exit $code
