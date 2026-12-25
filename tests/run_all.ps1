# =============================================================================
# wizlight_one 一键单元测试（无需硬件、不占正式端口、不碰真实数据目录）
#
# 用法（Windows PowerShell）：
#   .\tests\run_all.ps1              # 固件 host 测试（WSL gcc）+ 服务器 Python 测试
#   .\tests\run_all.ps1 -SkipHost    # 只跑服务器侧（无 WSL 时自动降级）
#
# 顺序刻意为"先固件后服务器"：固件测试产出 tests/host/out/fixture_*.wav，
# 服务器侧 TestFirmwareContract 用真实固件 WAV 验证跨语言契约。
# =============================================================================
param([switch]$SkipHost)
$root = Split-Path -Parent $PSScriptRoot
$fail = 0

if (-not $SkipHost) {
    if (Get-Command wsl.exe -ErrorAction SilentlyContinue) {
        Write-Host "== [1/2] 固件 host 单元测试（WSL gcc + ASan/UBSan）=="
        $rootWsl = (wsl.exe -d Ubuntu -- wslpath -a ($root -replace '\\', '/')).Trim()
        wsl.exe -d Ubuntu -- bash "$rootWsl/tests/host/run_host_tests.sh"
        if ($LASTEXITCODE -ne 0) { $fail = 1 }
    } else {
        Write-Warning "未找到 wsl.exe：跳过固件 host 测试（Python 契约用例将 skip）"
    }
} else {
    Write-Host "== [1/2] 已按 -SkipHost 跳过固件 host 测试 =="
}

Write-Host "`n== [2/2] clip_server 单元测试 + 进程内集成测试 =="
Push-Location (Join-Path $root "tools\clip_server")
python -m unittest test_clip_server -v
if ($LASTEXITCODE -ne 0) { $fail = 1 }
Pop-Location

Write-Host "`n== [3/3] asr_server 单元测试 =="
Push-Location (Join-Path $root "tools\asr_server")
python -m unittest test_asr_server -v
if ($LASTEXITCODE -ne 0) { $fail = 1 }
Pop-Location

Write-Host ""
if ($fail) { Write-Host "RESULT: FAIL"; exit 1 }
Write-Host "RESULT: PASS"