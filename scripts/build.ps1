# 在任意 worktree 里编译：自动设置 IDF 环境并启用 ccache。
#
# 用法：
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build.ps1
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build.ps1 -Clean
#
# ccache 缓存目录：D:\Espressif\ccache-cache（多个 worktree 共用，跨目录命中）
#
# 关于提交号：
#   固件里的提交号（APP_GIT_COMMIT）由 main/git_info.cmake 在编译时生成并写入头文件，
#   只在 git HEAD/分支 ref 变化时才重跑生成脚本（见 main/CMakeLists.txt）；
#   普通增量编译不会重新配置，也不会因此重编整个工程。

param(
    [switch]$Clean
)

$repoRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'idf-env.ps1')

$python = 'D:\Espressif\tools\python\v5.5.6\venv\Scripts\python.exe'
$idfPy = Join-Path $env:IDF_PATH 'tools\idf.py'

function Get-SdkconfigMap {
    param([string]$Path)
    $map = @{}
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $map }
    foreach ($line in (Get-Content -LiteralPath $Path -Encoding UTF8)) {
        if ($line -match '^(CONFIG_[A-Za-z0-9_]+)=(.*)$') {
            $map[$Matches[1]] = $Matches[2].Trim()
        } elseif ($line -match '^# (CONFIG_[A-Za-z0-9_]+) is not set$') {
            $map[$Matches[1]] = 'n'
        }
    }
    return $map
}

# 对比本地 sdkconfig 与 sdkconfig.defaults：只提示，不自动覆盖本地文件。
# 本地手改（例如 TCP 缓冲 32K）不会进 CI/发布包；漏改 defaults 会让本地与发布不一致。
function Show-SdkconfigDrift {
    $defaultsPath = Join-Path $repoRoot 'sdkconfig.defaults'
    $localPath = Join-Path $repoRoot 'sdkconfig'
    if (-not (Test-Path -LiteralPath $defaultsPath -PathType Leaf)) { return }
    if (-not (Test-Path -LiteralPath $localPath -PathType Leaf)) {
        Write-Host '[build] local sdkconfig not found; it will be generated from sdkconfig.defaults.' -ForegroundColor DarkGray
        return
    }
    $defaults = Get-SdkconfigMap $defaultsPath
    $local = Get-SdkconfigMap $localPath
    $drift = @()
    foreach ($key in ($defaults.Keys | Sort-Object)) {
        $defaultVal = [string]$defaults[$key]
        if ($local.ContainsKey($key)) { $localVal = [string]$local[$key] } else { $localVal = '<missing>' }
        if ($defaultVal -ne $localVal) {
            $drift += [pscustomobject]@{ Key = $key; Defaults = $defaultVal; Local = $localVal }
        }
    }
    if ($drift.Count -eq 0) { return }
    Write-Host ''
    Write-Host ("[build] WARNING: local sdkconfig differs from sdkconfig.defaults in {0} key(s):" -f $drift.Count) -ForegroundColor Yellow
    $drift | ForEach-Object {
        Write-Host ("  {0}: defaults={1}  local={2}" -f $_.Key, $_.Defaults, $_.Local) -ForegroundColor Yellow
    }
    Write-Host '[build] Local sdkconfig is NOT overwritten. CI/release builds use sdkconfig.defaults only.' -ForegroundColor Yellow
    Write-Host '[build] Sync the intended value into sdkconfig.defaults, or move/delete local sdkconfig to regenerate it.' -ForegroundColor Yellow
    Write-Host ''
}

Push-Location $repoRoot
try {
    $rev = (git rev-parse --short HEAD) 2>$null
    Write-Host "[build] $repoRoot @ $rev" -ForegroundColor Cyan

    Show-SdkconfigDrift

    if ($Clean) {
        Write-Host '[build] 清理构建目录...' -ForegroundColor Yellow
        & $python $idfPy fullclean 2>$null | Out-Null
    }

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    # 提交号由 main/git_info.cmake 在编译时生成，所以不需要 reconfigure。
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
