# 汇总四个模块分支 -> 合并 -> 编译 -> 增量烧录（只写 app/资源，不碰 NVS）
#
# 为什么要有这个脚本：
#   2026-11-30 出现过"为了快速验证闹钟，改完立即烧录"的情况，
#   连续几轮漏掉了 oral / pet 分支的提交，设备上跑的不是最新代码。
#   把固定动作收敛到一个脚本，避免靠记忆执行。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File .\scripts\flash-all.ps1
#   powershell -ExecutionPolicy Bypass -File .\scripts\flash-all.ps1 -SkipBuild
#   powershell -ExecutionPolicy Bypass -File .\scripts\flash-all.ps1 -Baud 115200
#
# 前置：工作区必须干净（有未提交改动会直接退出并提示）。

param(
    [switch]$SkipBuild,
    [int]$Baud = 460800,
    [string]$Port = 'COM12',
    [string]$LastFlashed = ''
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$env:GIT_SSH_COMMAND = 'ssh -o BatchMode=yes -o ConnectTimeout=20 -o StrictHostKeyChecking=accept-new'

function Fail($msg) {
    Write-Host "[flash-all] 失败：$msg" -ForegroundColor Red
    exit 1
}

# 0) 工作区必须干净：否则 git 会静默拒绝合并
$dirty = git status --porcelain | Where-Object { $_ -notmatch 'sdkconfig$' }
if ($dirty) {
    Write-Host "[flash-all] 有未提交改动，请先提交：" -ForegroundColor Yellow
    $dirty | ForEach-Object { Write-Host "    $_" }
    Fail '工作区不干净'
}

$beforeHead = (git rev-parse --short HEAD)
Write-Host "[flash-all] main = $beforeHead"

# 1) 扫描四个模块分支
$merged = @()
foreach ($m in 'english', 'oral', 'pet', 'podcast') {
    $wt = Join-Path (Split-Path -Parent $root) "wt-$m"
    if (-not (Test-Path $wt)) { continue }
    Push-Location $wt
    $ahead = (git rev-list --count "main..HEAD" 2>$null)
    $head = (git rev-parse --short HEAD)
    Pop-Location
    if ($ahead -gt 0) {
        Write-Host ("  {0,-9} {1} 未合入 {2} 个提交" -f $m, $head, $ahead) -ForegroundColor Cyan
        $merged += $m
    } else {
        Write-Host ("  {0,-9} {1} 已是最新" -f $m, $head) -ForegroundColor DarkGray
    }
}

# 2) 合并
foreach ($m in $merged) {
    if (Test-Path '.git\index.lock') { Remove-Item '.git\index.lock' -Force }
    git merge --no-ff "feat/$m" -m "merge: feat/$m" | Out-Host
    $conflict = git status --porcelain | Where-Object { $_ -match '^(UU|AA|DD|AU|UA)' }
    if ($conflict) {
        Write-Host "[flash-all] 合并冲突，需人工解决：" -ForegroundColor Red
        $conflict | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
}

# 3) 强制校验：所有分支 HEAD 必须是 main 的祖先
foreach ($m in 'english', 'oral', 'pet', 'podcast') {
    $wt = Join-Path (Split-Path -Parent $root) "wt-$m"
    if (-not (Test-Path $wt)) { continue }
    Push-Location $wt
    $head = (git rev-parse HEAD)
    Pop-Location
    git merge-base --is-ancestor $head $beforeHead 2>$null
    git merge-base --is-ancestor $head HEAD 2>$null
    if ($LASTEXITCODE -ne 0) {
        Fail "$m 的 HEAD $($head.Substring(0,7)) 未合入 main，禁止烧录"
    }
}
Write-Host ("[flash-all] 合并后 main = {0}（四分支均已包含）" -f (git rev-parse --short HEAD)) -ForegroundColor Green

# 4) 编译
if (-not $SkipBuild) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root 'scripts\build.ps1')
    if ($LASTEXITCODE -ne 0) { Fail '编译失败' }
}

# 5) 增量烧录：默认只写 app；资源/模型变了才追加；绝不写 0x0 整包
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
Write-Host ("[flash-all] 写入分区：app{0}{1}（NVS 不动，WiFi 密码保留）" -f $(if ($needModels) { ' + 模型' } else { '' }), $(if ($needAssets) { ' + 资源' } else { '' }))

$ok = $false
for ($try = 1; $try -le 5; $try++) {
    & $py -m esptool @fargs
    if ($LASTEXITCODE -eq 0) { $ok = $true; break }
    Write-Host "[flash-all] 第 $try 次失败，重试" -ForegroundColor Yellow
    Start-Sleep -Seconds 5
}
if (-not $ok) { Fail '烧录失败（检查 USB / 是否需要彻底断电）' }

# 6) 推送
Set-Location $root
for ($i = 1; $i -le 3; $i++) {
    git -c core.sshCommand="$env:GIT_SSH_COMMAND" push ssh-ci HEAD:refs/heads/main 2>&1 | Out-Host
    if ($LASTEXITCODE -eq 0) { break }
    Start-Sleep -Seconds 3
}

Write-Host "[flash-all] 完成，固件 = $(git rev-parse --short HEAD)" -ForegroundColor Green
if ($merged.Count -gt 0) {
    Write-Host "[flash-all] 本次带入的分支：$($merged -join ', ')"
} else {
    Write-Host '[flash-all] 本次没有新的分支提交'
}
