# 在任意 worktree 里编译：自动设置 IDF 环境并启用 ccache。
#
# 用法：
#   powershell -NoProfile -ExecutionPolicy Bypass -File scriptsuild.ps1
#   powershell -NoProfile -ExecutionPolicy Bypass -File scriptsuild.ps1 -Clean
#
# ccache 缓存目录：D:\Espressif\ccache-cache（多个 worktree 共用，跨目录命中）
#
# 关于 CMake 重配置：
#   固件里的提交号（APP_GIT_COMMIT）是在 CMake 配置阶段执行 git rev-parse 写进去的，
#   增量编译不会刷新它，导致设备启动日志一直显示旧提交号（2026-12-01 因此误判"改动没烧上去"）。
#   但每次都重跑配置会让编译从约 1 分钟变成 5~15 分钟，所以只在 HEAD 变化时重配置；
#   其他配置变更（sdkconfig 等）由 ninja 自身依赖规则触发重配置。

param(
    [switch]$Clean
)

$repoRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'idf-env.ps1')

$python = 'D:\Espressif\tools\python\v5.5.6\venv\Scripts\python.exe'
$idfPy = Join-Path $env:IDF_PATH 'tools\idf.py'

Push-Location $repoRoot
try {
    $rev = (git rev-parse --short HEAD) 2>$null
    Write-Host "[build] $repoRoot @ $rev" -ForegroundColor Cyan

    $stamp = Join-Path $repoRoot 'build\.provenance_head'

    if ($Clean) {
        Write-Host '[build] 清理构建目录...' -ForegroundColor Yellow
        & $python $idfPy fullclean 2>$null | Out-Null
        Remove-Item $stamp -ErrorAction SilentlyContinue
    }

    $sw = [System.Diagnostics.Stopwatch]::StartNew()

    $headFull = (git rev-parse HEAD).Trim()
    $needReconf = $true
    if ((Test-Path $stamp) -and (Test-Path (Join-Path $repoRoot 'build\build.ninja'))) {
        $prev = Get-Content $stamp -Raw -ErrorAction SilentlyContinue
        if (($null -ne $prev) -and ($prev.Trim() -eq $headFull)) { $needReconf = $false }
    }
    if ($needReconf) {
        Write-Host '[build] HEAD 变化或首次构建，重跑 CMake 配置（刷新固件提交号）...' -ForegroundColor Yellow
        & $python -u $idfPy reconfigure 2>&1 | Out-Null
        if ($LASTEXITCODE -ne 0) {
            Write-Host '[build] reconfigure 失败' -ForegroundColor Red
            exit 1
        }
        Set-Content -Path $stamp -Value $headFull -NoNewline -Encoding ascii
    }

    & $python -u $idfPy -DCMAKE_NINJA_FORCE_RESPONSE_FILE=ON --ccache build 2>&1 |
        Tee-Object -FilePath (Join-Path $repoRoot 'build.log') | Out-Null
    $code = $LASTEXITCODE
    $sw.Stop()

    if ($code -ne 0) {
        Write-Host ("[build] 编译失败（{0:N0} 秒），日志：build.log" -f $sw.Elapsed.TotalSeconds) -ForegroundColor Red
        Select-String -Path (Join-Path $repoRoot 'build.log') -Pattern 'error:' | Select-Object -First 8 |
            ForEach-Object { Write-Host ('  ' + $_.Line.Trim()) -ForegroundColor Red }
        exit 1
    }

    Write-Host ("[build] 编译完成（{0:N0} 秒）" -f $sw.Elapsed.TotalSeconds) -ForegroundColor Green
} finally {
    Pop-Location
}

exit 0
