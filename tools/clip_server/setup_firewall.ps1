# clip_server 防火墙放行（Windows 上“ESP32 发现不到服务器”的第一嫌疑人）
# 需管理员权限运行：右键“使用 PowerShell 运行”，或在管理员终端执行本脚本。
# 用法：.\setup_firewall.ps1 [-HttpPort 8390] [-UdpPort 38901]
param(
    [int]$HttpPort = 8390,
    [int]$UdpPort = 38901
)

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
           ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Error "需要管理员权限。请在管理员 PowerShell 中重新运行本脚本。"
    exit 1
}

netsh advfirewall firewall delete rule name="WizRec Discovery UDP $UdpPort" | Out-Null
netsh advfirewall firewall delete rule name="WizRec HTTP TCP $HttpPort" | Out-Null
netsh advfirewall firewall add rule name="WizRec Discovery UDP $UdpPort" `
    dir=in action=allow protocol=UDP localport=$UdpPort profile=private,domain
netsh advfirewall firewall add rule name="WizRec HTTP TCP $HttpPort" `
    dir=in action=allow protocol=TCP localport=$HttpPort profile=private,domain

Write-Host "已放行：UDP $UdpPort（发现）、TCP $HttpPort（上传），仅专用/域网络。"
Write-Host "若当前网络被识别为“公用网络”，请在 设置→网络 中改为“专用”，否则规则不生效。"