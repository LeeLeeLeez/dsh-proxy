# 在桌面/开始菜单创建 "DeepSeek Harness (Proxy)" 快捷方式
# 用法：右键“使用 PowerShell 运行”，或 powershell -ExecutionPolicy Bypass -File install-shortcut.ps1
param(
    [switch]$StartMenu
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
    $link = $shell.CreateShortcut($linkPath)
    $link.TargetPath = $target
    $link.WorkingDirectory = $root
    $link.Description = '通过本地代理桥启动 DeepSeek Harness（免 TUN）'
    if ($appPath -and (Test-Path -LiteralPath $appPath)) { $link.IconLocation = "$appPath,0" }
    $link.Save()
    Write-Host "已创建快捷方式: $linkPath"
}
