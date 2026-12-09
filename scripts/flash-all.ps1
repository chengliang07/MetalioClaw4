# Aggregate the four module branches -> merge -> build -> incremental flash.
#
# Why this script exists:
#   On 2026-11-30, while debugging the alarm feature, several flash rounds skipped
#   the "aggregate branches first" rule and shipped firmware that was missing
#   oral (2 commits) and pet (3 commits). The fixed procedure now lives here so it
#   cannot be skipped by memory.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File .\scripts\flash-all.ps1
#   powershell -ExecutionPolicy Bypass -File .\scripts\flash-all.ps1 -SkipBuild
#   powershell -ExecutionPolicy Bypass -File .\scripts\flash-all.ps1 -Baud 115200
#   powershell -ExecutionPolicy Bypass -File .\scripts\flash-all.ps1 -LastFlashed b8cde21
#
# NOTE: keep this file ASCII-only. Windows PowerShell 5.1 reads BOM-less files as
# ANSI, so non-ASCII text here breaks parsing.

param(
    [switch]$SkipBuild,
    [int]$Baud = 921600,
    [string]$Port = 'COM12',
    [string]$LastFlashed = ''
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$env:GIT_SSH_COMMAND = 'ssh -o BatchMode=yes -o ConnectTimeout=20 -o StrictHostKeyChecking=accept-new'

function Fail($msg) {
    Write-Host "[flash-all] FAIL: $msg" -ForegroundColor Red
    exit 1
}

$branches = @('english', 'oral', 'pet', 'podcast')

# 0) Working tree must be clean, otherwise git silently refuses to merge.
$dirty = git status --porcelain | Where-Object { $_ -notmatch 'sdkconfig$' }
if ($dirty) {
    Write-Host '[flash-all] uncommitted changes present, commit them first:' -ForegroundColor Yellow
    $dirty | ForEach-Object { Write-Host "    $_" }
    Fail 'working tree not clean'
}

Write-Host ("[flash-all] main = {0}" -f (git rev-parse --short HEAD))

# 1) Scan module branches.
$merged = @()
foreach ($m in $branches) {
    $wt = Join-Path (Split-Path -Parent $root) "wt-$m"
    if (-not (Test-Path $wt)) { continue }
    Push-Location $wt
    $ahead = (git rev-list --count 'main..HEAD' 2>$null)
    $head = (git rev-parse --short HEAD)
    Pop-Location
    if ($ahead -gt 0) {
        Write-Host ("  {0,-9} {1}  unmerged={2}" -f $m, $head, $ahead) -ForegroundColor Cyan
        $merged += $m
    } else {
        Write-Host ("  {0,-9} {1}  up to date" -f $m, $head) -ForegroundColor DarkGray
    }
}

# 2) Merge.
foreach ($m in $merged) {
    if (Test-Path '.git\index.lock') { Remove-Item '.git\index.lock' -Force }
    git merge --no-ff "feat/$m" -m "merge: feat/$m" | Out-Host
    $conflict = git status --porcelain | Where-Object { $_ -match '^(UU|AA|DD|AU|UA)' }
    if ($conflict) {
        Write-Host '[flash-all] merge conflict, resolve manually:' -ForegroundColor Red
        $conflict | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
}

# 3) Hard verification: every branch HEAD must be an ancestor of main.
foreach ($m in $branches) {
    $wt = Join-Path (Split-Path -Parent $root) "wt-$m"
    if (-not (Test-Path $wt)) { continue }
    Push-Location $wt
    $head = (git rev-parse HEAD)
    Pop-Location
    git merge-base --is-ancestor $head HEAD 2>$null
    if ($LASTEXITCODE -ne 0) {
        Fail ("{0} HEAD {1} is NOT merged into main, refusing to flash" -f $m, $head.Substring(0, 7))
    }
}
Write-Host ("[flash-all] merged main = {0} (all four branches included)" -f (git rev-parse --short HEAD)) -ForegroundColor Green

# 4) Build, then RE-SCAN branches and rebuild if a module window committed during
#    the build. A build takes 6-15 minutes; without this loop a commit pushed while
#    building silently misses the firmware (2026-12-01: cc06d35 landed after the
#    scan and was not in the flashed image).
function Get-LateBranches {
    $late = @()
    foreach ($m in $branches) {
        $wt = Join-Path (Split-Path -Parent $root) "wt-$m"
        if (-not (Test-Path $wt)) { continue }
        Push-Location $wt
        $ahead = (git rev-list --count 'main..HEAD' 2>$null)
        $head = (git rev-parse --short HEAD)
        Pop-Location
        if ($ahead -gt 0) {
            Write-Host ("  {0,-9} {1}  arrived during build (unmerged={2})" -f $m, $head, $ahead) -ForegroundColor Yellow
            $late += $m
        }
    }
    return $late
}

if (-not $SkipBuild) {
    $rebuilds = 0
    while ($true) {
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root 'scripts\build.ps1')
        if ($LASTEXITCODE -ne 0) { Fail 'build failed' }

        Write-Host '[flash-all] post-build branch re-scan...'
        $late = Get-LateBranches
        if ($late.Count -eq 0) { break }
        if ($rebuilds -ge 2) {
            Fail ("branches kept committing during build ({0}); ask them to pause, then rerun" -f ($late -join ','))
        }
        foreach ($m in $late) {
            if (Test-Path '.git\index.lock') { Remove-Item '.git\index.lock' -Force }
            git merge --no-ff "feat/$m" -m "merge: feat/$m (arrived during build)" | Out-Host
            $conflict = git status --porcelain | Where-Object { $_ -match '^(UU|AA|DD|AU|UA)' }
            if ($conflict) {
                Write-Host '[flash-all] merge conflict after rebuild:' -ForegroundColor Red
                $conflict | ForEach-Object { Write-Host "    $_" }
                exit 1
            }
            $merged += $m
        }
        $rebuilds++
        Write-Host ("[flash-all] merged late commits, rebuilding #{0} (main = {1})" -f $rebuilds, (git rev-parse --short HEAD)) -ForegroundColor Yellow
    }
}

# 5) Incremental flash: app only by default; assets/models only when changed.
#    Never write a merged image at 0x0 - that erases the NVS partition (WiFi password).
$needAssets = $false
$needModels = $false
if ($LastFlashed) {
    $changed = git diff --name-only "$LastFlashed..HEAD"
    $needAssets = ($changed | Where-Object { $_ -match 'xingzhi-assets' }).Count -gt 0
    $needModels = ($changed | Where-Object { $_ -match 'srmodels' }).Count -gt 0
}

$py = 'D:\Espressif\tools\python\v5.5.6\venv\Scripts\python.exe'
Set-Location (Join-Path $root 'build')
Get-Process python -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Seconds 2

$fargs = @('--chip', 'esp32p4', '--port', $Port, '--baud', "$Baud", 'write_flash', '0x400000', 'xiaozhi.bin')
if ($needModels) { $fargs += @('0x111000', 'srmodels/srmodels.bin') }
if ($needAssets) { $fargs += @('0xf00000', 'mmap_build/xingzhi-assets/resources/resources.bin') }

$parts = 'app'
if ($needModels) { $parts += ' + models' }
if ($needAssets) { $parts += ' + assets' }
Write-Host ("[flash-all] flashing partitions: {0} (NVS untouched)" -f $parts)

$ok = $false
# 先按默认波特率烧；不稳就自动降速，避免固定等待 5 次白耗时间
$baud_plan = @($Baud)
if ($Baud -ne 460800) { $baud_plan += 460800 }
if ($Baud -ne 115200) { $baud_plan += 115200 }
foreach ($b in $baud_plan) {
    $args_b = @()
    for ($i = 0; $i -lt $fargs.Count; $i++) {
        if ($fargs[$i] -eq "$Baud") { $args_b += "$b" } else { $args_b += $fargs[$i] }
    }
    for ($try = 1; $try -le 2; $try++) {
        & $py -m esptool @args_b
        if ($LASTEXITCODE -eq 0) { $ok = $true; break }
        Write-Host "[flash-all] flash failed at $b baud (attempt $try)" -ForegroundColor Yellow
        Start-Sleep -Seconds 3
    }
    if ($ok) { break }
    Write-Host "[flash-all] retrying at lower baud" -ForegroundColor Yellow
}
if (-not $ok) { Fail 'flash failed (check USB / power cycle the device)' }

# 6) Push.
Set-Location $root
# git writes progress to stderr; with ErrorActionPreference=Stop that aborts the
# script even when the push actually succeeded, so relax it for these calls.
$prevEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
for ($i = 1; $i -le 3; $i++) {
    git -c core.sshCommand="$env:GIT_SSH_COMMAND" push ssh-ci HEAD:refs/heads/main 2>&1 | Out-Host
    if ($LASTEXITCODE -eq 0) { break }
    Start-Sleep -Seconds 3
}
$ErrorActionPreference = $prevEap

Write-Host ("[flash-all] done, firmware = {0}" -f (git rev-parse --short HEAD)) -ForegroundColor Green
if ($merged.Count -gt 0) {
    Write-Host ("[flash-all] branches merged this round: {0}" -f ($merged -join ', '))
} else {
    Write-Host '[flash-all] no new branch commits this round'
}
