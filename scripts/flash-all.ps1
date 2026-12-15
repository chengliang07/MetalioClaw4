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
# ANSI, so non-ASCII text here breaks parsing (a Chinese comment once swallowed
# the next line and turned $baud_plan into 576000).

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

function Invoke-Git {
    param([string[]]$GitArgs)
    $prev = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $out = & git @GitArgs 2>&1
        $rc = $LASTEXITCODE
        $out | Out-Host
        return $rc
    } finally {
        $ErrorActionPreference = $prev
    }
}

function Get-ShortSha([string]$sha) {
    if ([string]::IsNullOrEmpty($sha)) { return '????????' }
    if ($sha.Length -le 7) { return $sha }
    return $sha.Substring(0, 7)
}

function Get-BaudPlan([int]$Requested) {
    $plan = @($Requested)
    foreach ($cand in @(921600, 460800, 115200)) {
        if (($cand -lt $Requested) -and ($plan -notcontains $cand)) { $plan += $cand }
    }
    return $plan
}

# 0) Only the main checkout on branch 'main' may merge and flash. Module windows
#    live in linked worktrees (wt-*) on feat/* and must only build + ask the main
#    window to flash (hard rule in AGENTS.md).
$gitEntry = Join-Path $root '.git'
if (Test-Path -LiteralPath $gitEntry -PathType Leaf) {
    Fail 'this is a linked git worktree; flashing is only allowed from the main window/checkout on branch main'
}
$branch = (git rev-parse --abbrev-ref HEAD 2>$null)
if ($LASTEXITCODE -ne 0 -or -not $branch) { Fail 'not a git repository' }
if ($branch -ne 'main') {
    Fail ("flash-all must run on branch 'main' in the main checkout (current: {0}). Module windows must only build and ask the main window to flash." -f $branch)
}

# Working tree must be clean, otherwise git silently refuses to merge.
$dirty = @(git status --porcelain | Where-Object { $_ -and $_ -notmatch 'sdkconfig$' })
if ($dirty.Count -gt 0) {
    Write-Host '[flash-all] uncommitted changes present, commit them first:' -ForegroundColor Yellow
    $dirty | ForEach-Object { Write-Host "    $_" }
    Fail 'working tree not clean'
}

$branches = @('english', 'oral', 'pet', 'podcast')
$parentRoot = Split-Path -Parent $root

# Resolve each module branch from its git ref (refs/heads/feat/<m>), not just from
# the worktree HEAD. A missing worktree or a worktree on the wrong branch is an
# error, never a silent skip: otherwise a module's commits can be omitted.
function Get-ModuleBranch {
    param([string]$Name)

    $wt = Join-Path $parentRoot "wt-$Name"
    $ref = "refs/heads/feat/$Name"

    $sha = (git rev-parse --verify --quiet $ref 2>$null)
    if ($LASTEXITCODE -ne 0 -or -not $sha) {
        Fail ("branch feat/{0} is missing; expected {1}. Recreate the module worktree with scripts/new-module.ps1 -Name {0}." -f $Name, $ref)
    }

    if (-not (Test-Path -LiteralPath $wt -PathType Container)) {
        Fail ("worktree {0} is missing; refusing to skip verification of feat/{1}. Recreate it with scripts/new-module.ps1 -Name {1}." -f $wt, $Name)
    }

    $wtBranch = (git -C $wt rev-parse --abbrev-ref HEAD 2>$null)
    if ($LASTEXITCODE -ne 0 -or $wtBranch -ne "feat/$Name") {
        Fail ("worktree {0} is on '{1}', expected 'feat/{2}'. Switch the worktree back before flashing." -f $wt, $wtBranch, $Name)
    }

    $ahead = 0
    $aheadText = (git rev-list --count "HEAD..$ref" 2>$null)
    if ($LASTEXITCODE -eq 0 -and $aheadText) { $ahead = [int]$aheadText }

    return [pscustomobject]@{
        Name  = $Name
        Ref   = $ref
        Sha   = $sha
        Short = (Get-ShortSha $sha)
        Wt    = $wt
        Ahead = $ahead
    }
}

# 1) Scan module branches.
Write-Host ("[flash-all] main = {0}" -f (Get-ShortSha (git rev-parse HEAD)))

$merged = @()
foreach ($m in $branches) {
    $s = Get-ModuleBranch $m
    $trackedDirty = @(git -C $s.Wt status --porcelain --untracked-files=no 2>$null | Where-Object { $_ -and $_ -notmatch 'sdkconfig$' })
    if ($s.Ahead -gt 0) {
        Write-Host ("  {0,-9} {1}  unmerged={2}" -f $m, $s.Short, $s.Ahead) -ForegroundColor Cyan
        $merged += $m
    } else {
        Write-Host ("  {0,-9} {1}  up to date" -f $m, $s.Short) -ForegroundColor DarkGray
    }
    if ($trackedDirty.Count -gt 0) {
        Write-Host ("  {0,-9} WARNING: {1} tracked change(s) in {2} are not committed and will NOT be included" -f $m, $trackedDirty.Count, $s.Wt) -ForegroundColor Yellow
    }
}

# 2) Merge.
function Merge-ModuleBranch {
    param([string]$Name, [string]$Note = '')

    $lock = Join-Path $root '.git\index.lock'
    if (Test-Path -LiteralPath $lock) {
        Fail ("{0} exists; another git process may be running. Wait for it to finish, then remove the lock manually only if you are sure it is stale." -f $lock)
    }

    $msg = "merge: feat/$Name"
    $noteText = ''
    if ($Note) {
        $msg = "merge: feat/$Name ($Note)"
        $noteText = " ($Note)"
    }
    Write-Host ("[flash-all] git merge --no-ff feat/{0}{1}" -f $Name, $noteText)
    $rc = Invoke-Git -GitArgs @('merge', '--no-ff', "refs/heads/feat/$Name", '-m', $msg)
    $conflict = @(git status --porcelain | Where-Object { $_ -match '^(UU|AA|DD|AU|UA)' })
    if ($conflict.Count -gt 0) {
        Write-Host '[flash-all] merge conflict, resolve manually:' -ForegroundColor Red
        $conflict | ForEach-Object { Write-Host "    $_" }
        Fail 'merge conflict'
    }
    if ($rc -ne 0) {
        Fail ("git merge feat/{0} failed (exit {1})" -f $Name, $rc)
    }
}

# 3) Hard verification: every branch ref HEAD must be an ancestor of main.
function Assert-AllBranchesMerged {
    foreach ($m in $branches) {
        $s = Get-ModuleBranch $m
        git merge-base --is-ancestor $s.Sha HEAD 2>$null
        if ($LASTEXITCODE -ne 0) {
            Fail ("{0} HEAD {1} is NOT merged into main, refusing to flash (new commits may have arrived; rerun flash-all)" -f $m, $s.Short)
        }
    }
}

foreach ($m in $merged) {
    Merge-ModuleBranch -Name $m
}
Assert-AllBranchesMerged
Write-Host ("[flash-all] merged main = {0} (all four branches included)" -f (Get-ShortSha (git rev-parse HEAD))) -ForegroundColor Green

# 4) Build, then RE-SCAN branches and rebuild if a module window committed during
#    the build. A build takes 6-15 minutes; without this loop a commit pushed while
#    building silently misses the firmware (2026-12-01: cc06d35 landed after the
#    scan and was not in the flashed image).
function Get-LateBranches {
    $late = @()
    foreach ($m in $branches) {
        $s = Get-ModuleBranch $m
        if ($s.Ahead -gt 0) {
            Write-Host ("  {0,-9} {1}  arrived during build (unmerged={2})" -f $m, $s.Short, $s.Ahead) -ForegroundColor Yellow
            $late += $m
        }
    }
    return $late
}

if (-not $SkipBuild) {
    $rebuilds = 0
    while ($true) {
        $prevEap = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root 'scripts\build.ps1')
        $buildRc = $LASTEXITCODE
        $ErrorActionPreference = $prevEap
        if ($buildRc -ne 0) { Fail 'build failed' }

        Write-Host '[flash-all] post-build branch re-scan...'
        $late = @(Get-LateBranches)
        if ($late.Count -eq 0) { break }
        if ($rebuilds -ge 2) {
            Fail ("branches kept committing during build ({0}); ask them to pause, then rerun" -f ($late -join ','))
        }
        foreach ($m in $late) {
            Merge-ModuleBranch -Name $m -Note 'arrived during build'
            if ($merged -notcontains $m) { $merged += $m }
        }
        Assert-AllBranchesMerged
        $rebuilds++
        Write-Host ("[flash-all] merged late commits, rebuilding #{0} (main = {1})" -f $rebuilds, (Get-ShortSha (git rev-parse HEAD))) -ForegroundColor Yellow
    }
}

# 5) Verify that the generated provenance header matches the final HEAD before
#    flashing. This also protects -SkipBuild: never flash a binary built from an
#    older commit after branches were merged.
function Assert-BuildCommit {
    $header = Join-Path $root 'build\esp-idf\main\generated\app_git_info.h'
    if (-not (Test-Path -LiteralPath $header -PathType Leaf)) {
        Fail ("missing {0}; run a build first (or drop -SkipBuild)" -f $header)
    }
    $headFull = (git rev-parse HEAD 2>$null)
    if ($LASTEXITCODE -ne 0 -or -not $headFull) { Fail 'cannot resolve HEAD' }
    $content = Get-Content -LiteralPath $header -Raw -Encoding UTF8
    $match = [regex]::Match($content, 'APP_GIT_COMMIT\s+"([^"]+)"')
    if (-not $match.Success) { Fail ("cannot read APP_GIT_COMMIT from {0}" -f $header) }
    $built = $match.Groups[1].Value
    if (-not $headFull.StartsWith($built)) {
        Fail ("build commit {0} does not match current HEAD {1}; rebuild before flashing (drop -SkipBuild or rerun flash-all)" -f $built, (Get-ShortSha $headFull))
    }
    Write-Host ("[flash-all] build commit matches HEAD: {0}" -f $built) -ForegroundColor DarkGray
}

function Push-Main {
    Set-Location $root
    # git writes progress to stderr; with ErrorActionPreference=Stop that aborts the
    # script even when the push actually succeeded, so relax it for these calls.
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $pushOk = $false
    try {
        for ($i = 1; $i -le 3; $i++) {
            git -c "core.sshCommand=$env:GIT_SSH_COMMAND" push ssh-ci HEAD:refs/heads/main 2>&1 | Out-Host
            $pushRc = $LASTEXITCODE
            if ($pushRc -eq 0) { $pushOk = $true; break }
            Write-Host ("[flash-all] push attempt {0}/3 failed (exit {1})" -f $i, $pushRc) -ForegroundColor Yellow
            if ($i -lt 3) { Start-Sleep -Seconds 3 }
        }
    } finally {
        $ErrorActionPreference = $prevEap
    }
    return $pushOk
}

Assert-AllBranchesMerged
Assert-BuildCommit

$binDir = Join-Path $root 'build'
$appBin = Join-Path $binDir 'xiaozhi.bin'
if (-not (Test-Path -LiteralPath $appBin -PathType Leaf)) { Fail ("missing {0}; build first" -f $appBin) }

# 6) Incremental flash: app only by default; assets/models only when changed.
#    Never write a merged image at 0x0 - that erases the NVS partition (WiFi password).
$needAssets = $false
$needModels = $false
if ($LastFlashed) {
    $changed = @(git diff --name-only "$LastFlashed..HEAD")
    $needAssets = @($changed | Where-Object { $_ -match 'xingzhi-assets' }).Count -gt 0
    $needModels = @($changed | Where-Object { $_ -match 'srmodels' }).Count -gt 0
}

$flashParts = @('0x400000', 'xiaozhi.bin')
if ($needModels) {
    $modelBin = Join-Path $binDir 'srmodels\srmodels.bin'
    if (-not (Test-Path -LiteralPath $modelBin -PathType Leaf)) { Fail ("missing {0} (model change detected)" -f $modelBin) }
    $flashParts += @('0x111000', 'srmodels/srmodels.bin')
}
if ($needAssets) {
    $assetsBin = Join-Path $binDir 'mmap_build\xingzhi-assets\resources\resources.bin'
    if (-not (Test-Path -LiteralPath $assetsBin -PathType Leaf)) { Fail ("missing {0} (assets change detected)" -f $assetsBin) }
    $flashParts += @('0xf00000', 'mmap_build/xingzhi-assets/resources/resources.bin')
}

$parts = 'app'
if ($needModels) { $parts += ' + models' }
if ($needAssets) { $parts += ' + assets' }
Write-Host ("[flash-all] flashing partitions: {0} (base offset 0x400000; NVS untouched)" -f $parts)

$py = 'D:\Espressif\tools\python\v5.5.6\venv\Scripts\python.exe'
if (-not (Test-Path -LiteralPath $py -PathType Leaf)) { Fail ("python not found: {0}" -f $py) }

# Baud fallback: try the requested baud first, then lower standard rates. Do NOT
# kill every python process: a busy COM port is handled by retrying esptool.
$baud_plan = @(Get-BaudPlan $Baud)
Write-Host ("[flash-all] baud plan: {0}" -f ($baud_plan -join ' -> '))

$ok = $false
Push-Location $binDir
try {
    foreach ($b in $baud_plan) {
        $args_b = @('--chip', 'esp32p4', '--port', $Port, '--baud', "$b", 'write_flash') + $flashParts
        for ($try = 1; $try -le 2; $try++) {
            Write-Host ("[flash-all] esptool baud={0} attempt {1}/2" -f $b, $try)
            $prevEap = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            & $py -m esptool @args_b
            $flashRc = $LASTEXITCODE
            $ErrorActionPreference = $prevEap
            if ($flashRc -eq 0) { $ok = $true; break }
            Write-Host "[flash-all] flash failed at $b baud (attempt $try)" -ForegroundColor Yellow
            Start-Sleep -Seconds 3
        }
        if ($ok) { break }
        if ($b -ne $baud_plan[-1]) { Write-Host '[flash-all] retrying at lower baud' -ForegroundColor Yellow }
    }
} finally {
    Pop-Location
}
if (-not $ok) { Fail 'flash failed (check USB / power cycle the device; close any other tool holding the port, then rerun)' }

# 7) Push. A failed push must exit non-zero and must not print done.
if (-not (Push-Main)) { Fail 'push to ssh-ci main failed after 3 attempts; firmware was flashed locally but remote main is NOT updated' }

Write-Host ("[flash-all] done, firmware = {0}" -f (Get-ShortSha (git rev-parse HEAD))) -ForegroundColor Green
if ($merged.Count -gt 0) {
    Write-Host ("[flash-all] branches merged this round: {0}" -f ($merged -join ', '))
} else {
    Write-Host '[flash-all] no new branch commits this round'
}
