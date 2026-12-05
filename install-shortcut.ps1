# 在桌面/开始菜单创建 "DeepSeek Harness (Proxy)" 快捷方式
# 用法（右键“使用 PowerShell 运行”，或命令行）：
#   powershell -ExecutionPolicy Bypass -File install-shortcut.ps1            # 桌面
#   powershell -ExecutionPolicy Bypass -File install-shortcut.ps1 -StartMenu # 开始菜单
#   powershell -ExecutionPolicy Bypass -File install-shortcut.ps1 -Remove    # 删除
[CmdletBinding()]
param(
    [switch]$StartMenu,
    [switch]$Remove,
    [switch]$NormalWindow   # 默认最小化启动；加这个参数则用普通窗口，方便看自检输出
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$target = Join-Path $root 'dsh-proxy.cmd'
if (-not (Test-Path -LiteralPath $target)) {
    throw "找不到 $target"
}

$configPath = Join-Path $root 'config\dsh_proxy.json'
$appPath = ''
if (Test-Path -LiteralPath $configPath) {
    try {
        $cfg = Get-Content -LiteralPath $configPath -Raw -Encoding UTF8 | ConvertFrom-Json
        if ($cfg.app -and $cfg.app.path) { $appPath = [Environment]::ExpandEnvironmentVariables($cfg.app.path) }
    } catch { }
}

$shell = New-Object -ComObject WScript.Shell
$locations = @()
if ($StartMenu) {
    $locations += (Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs')
} else {
    $locations += [Environment]::GetFolderPath('Desktop')
}

foreach ($location in $locations) {
    $linkPath = Join-Path $location 'DeepSeek Harness (Proxy).lnk'
    if ($Remove) {
        if (Test-Path -LiteralPath $linkPath) {
            Remove-Item -LiteralPath $linkPath -Force
            Write-Host "已删除: $linkPath"
        } else {
            Write-Host "不存在: $linkPath"
        }
        continue
    }
    $link = $shell.CreateShortcut($linkPath)
    $link.TargetPath = $target
    $link.WorkingDirectory = $root
    $link.Description = '通过本地代理桥启动 DeepSeek Harness（免 TUN，只代理该应用）'
    if ($appPath -and (Test-Path -LiteralPath $appPath)) { $link.IconLocation = "$appPath,0" }
    # 7 = 最小化：控制台不挡视线，需要看自检输出时点任务栏即可
    $link.WindowStyle = if ($NormalWindow) { 1 } else { 7 }
    $link.Save()
    Write-Host "已创建快捷方式: $linkPath"
    Write-Host "  目标: $target"
    Write-Host "  图标: $(if ($appPath) { $appPath } else { '(默认)' })"
}
