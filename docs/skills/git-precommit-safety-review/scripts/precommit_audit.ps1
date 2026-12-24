# precommit_audit.ps1 — 提交前安全截留检查（只读，不修改暂存区/工作区）
# 用法：在仓库根目录执行  pwsh scripts/precommit_audit.ps1
# 输出：INTERCEPT（命中截留规则）/ TRACKED（已跟踪敏感文件）/ SECRET（diff 新增行命中秘密关键词）

$ErrorActionPreference = 'Stop'
Set-Location (git rev-parse --show-toplevel).Trim()

# 截留规则：路径正则 -> 类别 / 原因
$interceptRules = @(
    @{ Name = '凭据/密钥'; Regex = '(^|/)\.env(\.|$)|sdkconfig(\.old|\.bak)?$|\.(pem|key|p12|pfx|asc)$|id_rsa'; Note = '含凭据或本机配置，不入库' },
    @{ Name = '本机IDE配置'; Regex = '^\.vscode/settings\.json$'; Note = '串口号/本机路径，不入库' },
    @{ Name = '隐私录音/数据'; Regex = '(^|/)data/|\.wav$|wizlight_data|exports/.*\.csv$'; Note = '家庭语音/训练数据，不入库' },
    @{ Name = '构建产物'; Regex = '(^|/)(build|build_[^/]*)/|managed_components/|__pycache__/|\.pyc$|tests/host/(build|out)/'; Note = '可重建产物，不入库' }
)

# 秘密关键词（匹配 diff 文本）
$secretPatterns = @(
    'CONFIG_WIFI_PASSWORD="[^"]+"', 'CONFIG_WIFI_SSID="[^"]+"',
    'password\s*[:=]\s*"?[^\s"]{4,}', 'token\s*[:=]\s*"?[A-Za-z0-9_\-\.]{8,}',
    'secret\s*[:=]', 'api[_-]?key\s*[:=]', 'bearer\s+[A-Za-z0-9_\-\.]{8,}',
    'BEGIN [A-Z ]*PRIVATE KEY'
)

Write-Host "=== 改动清单 (git status --short) ==="
$status = @(git status --short)
$status

Write-Host "`n=== 截留文件检查 ==="
$intercept = @()
foreach ($line in $status) {
    if (-not $line.Trim()) { continue }
    $path = $line.Substring(3).Trim().Trim('"')
    foreach ($rule in $interceptRules) {
        if ($path -match $rule.Regex) {
            Write-Host ("[INTERCEPT] {0}  <{1}> {2}" -f $path, $rule.Name, $rule.Note)
            $intercept += $path
            break
        }
    }
}
if ($intercept.Count -eq 0) { Write-Host "无文件名命中截留规则。" }

Write-Host "`n=== 已跟踪的敏感/配置文件（gitignore 不保护，改动需人工确认） ==="
$tracked = @(git ls-files)
$trackedSensitive = $tracked | Where-Object { $_ -match 'sdkconfig$|^\.vscode/settings\.json$|\.env$|\.wav$' }
if ($trackedSensitive) { $trackedSensitive | ForEach-Object { Write-Host "[TRACKED] $_" } }
else { Write-Host "无。" }

Write-Host "`n=== diff 秘密关键词扫描（仅新增行 +） ==="
$diffs = @()
$diffs += git diff --cached --unified=0
$diffs += git diff --unified=0
$hit = $false
foreach ($d in $diffs) {
    if (-not $d.StartsWith('+') -or $d.StartsWith('+++')) { continue }
    foreach ($p in $secretPatterns) {
        if ($d -match $p) {
            Write-Host "[SECRET] $d"
            $hit = $true
            break
        }
    }
}
if (-not $hit) { Write-Host "diff 新增行未命中秘密关键词。" }

Write-Host "`n=== 汇总 ==="
Write-Host ("截留文件 {0} 个；提交前请显式 git add 源码路径，不要 git add . / -A。" -f $intercept.Count)
