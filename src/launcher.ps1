# DSH-Proxy 启动器
#
# 流程：读配置 -> 启动本地代理桥(127.0.0.1) -> 给 DSH 注入 Chromium 代理参数 + Node 环境变量 -> 启动 -> 退出时收摊
# 特点：不改安装目录、不装服务、不开 TUN、不需要管理员权限；只影响由本启动器拉起的这一个应用。
[CmdletBinding()]
param(
    # 注意：参数名不要叫 $Config——PowerShell 变量名大小写不敏感，后面解析出的 $config 会被这个
    # [string] 类型的参数强制转成字符串，导致 $config.proxy 变成 null。
    [Alias('Config')][string]$ConfigFile = "",
    [int]$Port = 0,
    [switch]$DryRun,
    [switch]$NoSwitch,
    [switch]$NoEnvProxy,
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$AppArgs = @()
)

$ErrorActionPreference = 'Stop'
# 控制台统一 UTF-8：否则子进程（node）的 UTF-8 输出会被按 GBK 解码成乱码
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }
try { $OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$rootDir = Split-Path -Parent $scriptDir

function Write-Step([string]$Text) { Write-Host "  $Text" }
function Write-Head([string]$Text) { Write-Host ("`n" + $Text) -ForegroundColor Cyan }
function Write-Warn2([string]$Text) { Write-Host "  [警告] $Text" -ForegroundColor Yellow }
function Write-Err2([string]$Text) { Write-Host "  [错误] $Text" -ForegroundColor Red }

# ---------------------------------------------------------------- 配置
function Resolve-ConfigPath([string]$Explicit) {
    $candidates = @()
    if ($Explicit) { $candidates += $Explicit }
    if ($env:DSH_PROXY_CONFIG) { $candidates += $env:DSH_PROXY_CONFIG }
    $candidates += (Join-Path $rootDir 'config\dsh_proxy.json')
    if ($env:LOCALAPPDATA) { $candidates += (Join-Path $env:LOCALAPPDATA 'dsh_proxy\dsh_proxy.json') }
    foreach ($candidate in $candidates) {
        if ($candidate -and (Test-Path -LiteralPath $candidate)) { return (Resolve-Path -LiteralPath $candidate).Path }
    }
    return $null
}

$configPath = Resolve-ConfigPath $ConfigFile
if (-not $configPath) {
    Write-Err2 "找不到配置文件 dsh_proxy.json"
    Write-Step "可放在 config\dsh_proxy.json（默认），或用 -Config 指定路径。"
    exit 2
}

$config = Get-Content -LiteralPath $configPath -Raw -Encoding UTF8 | ConvertFrom-Json

$proxy = $config.proxy
if (-not $proxy -or -not $proxy.port) {
    Write-Err2 "配置里缺少 proxy.host / proxy.port"
    exit 2
}
$proxyType = if ($proxy.type) { $proxy.type.ToLower() } else { 'socks5' }
if ($proxyType -ne 'socks5' -and $proxyType -ne 'http') {
    Write-Err2 "proxy.type 只能是 socks5 或 http（当前：$proxyType）"
    exit 2
}

$bridgePort = if ($Port -gt 0) { $Port } elseif ($config.bridge -and $config.bridge.port) { [int]$config.bridge.port } else { 17890 }

# ---------------------------------------------------------------- 目标程序
function Expand-Path2([string]$Path) {
    if (-not $Path) { return '' }
    return [Environment]::ExpandEnvironmentVariables($Path)
}

$appPath = ''
if ($config.app -and $config.app.path) { $appPath = Expand-Path2 $config.app.path }
if (-not $appPath -or -not (Test-Path -LiteralPath $appPath)) {
    $guesses = @(
        "$env:ProgramFiles\DSH\DeepSeek Harness.exe",
        "${env:ProgramFiles(x86)}\DSH\DeepSeek Harness.exe",
        "$env:LOCALAPPDATA\Programs\DSH\DeepSeek Harness.exe",
        "$env:LOCALAPPDATA\Programs\DeepSeek Harness\DeepSeek Harness.exe"
    )
    foreach ($guess in $guesses) {
        if ($guess -and (Test-Path -LiteralPath $guess)) { $appPath = $guess; break }
    }
}
if (-not $appPath -or -not (Test-Path -LiteralPath $appPath)) {
    Write-Err2 "没找到 DeepSeek Harness 主程序，请在 $configPath 里填写 app.path"
    exit 2
}

# ---------------------------------------------------------------- 运行时（用来跑桥）
function Resolve-NodeHost() {
    if ($config.runtime -and $config.runtime.node -and (Test-Path -LiteralPath $config.runtime.node)) {
        return @{ File = $config.runtime.node; ElectronAsNode = $false; Label = 'config.runtime.node' }
    }
    $sys = Get-Command node -ErrorAction SilentlyContinue
    if ($sys) { return @{ File = $sys.Source; ElectronAsNode = $false; Label = 'system node' } }
    # 兜底：直接用 DSH 自带的 Electron 以纯 Node 模式运行（Node 24，无需额外安装）
    return @{ File = $appPath; ElectronAsNode = $true; Label = 'DSH bundled node' }
}

$nodeHost = Resolve-NodeHost
$bridgeScript = Join-Path $scriptDir 'bridge.mjs'
$selftestScript = Join-Path $scriptDir 'selftest.mjs'

function Test-PortOpen([string]$HostName, [int]$PortNumber, [int]$TimeoutMs = 300) {
    $client = $null
    try {
        $client = New-Object System.Net.Sockets.TcpClient
        $iar = $client.BeginConnect($HostName, $PortNumber, $null, $null)
        if (-not $iar.AsyncWaitHandle.WaitOne($TimeoutMs)) { return $false }
        $client.EndConnect($iar)
        return $true
    } catch {
        return $false
    } finally {
        if ($client) { $client.Close() }
    }
}

Write-Head "DSH-Proxy"
Write-Step "配置文件 : $configPath"
Write-Step "目标程序 : $appPath"
Write-Step "上游代理 : $proxyType $($proxy.host):$($proxy.port)"
Write-Step "本地桥   : http://127.0.0.1:$bridgePort"
Write-Step "运行时   : $($nodeHost.Label) -> $($nodeHost.File)"

if (Test-PortOpen -HostName '127.0.0.1' -PortNumber $bridgePort -TimeoutMs 500) {
    # 重复双击 / 已经由本启动器拉起过：不要报错吓人，直接提示已在运行
    $runningDsh = Get-Process -Name 'DeepSeek Harness' -ErrorAction SilentlyContinue
    if ($runningDsh) {
        Write-Head "已经在运行"
        Write-Step "检测到代理桥（端口 $bridgePort）与 DeepSeek Harness 都在运行，无需重复启动。"
        Write-Step "如需切换代理，请先完全退出 DSH（含托盘图标）再打开本启动器。"
        exit 0
    }

    # DSH 已退出但桥还在：多半是启动器被强制结束（关窗口/任务管理器）留下的孤儿进程，自动清理
    $ownerPid = (Get-NetTCPConnection -LocalPort $bridgePort -State Listen -ErrorAction SilentlyContinue | Select-Object -First 1).OwningProcess
    if ($ownerPid) {
        $ownerProc = Get-CimInstance Win32_Process -Filter "ProcessId=$ownerPid" -ErrorAction SilentlyContinue
        if ($ownerProc -and $ownerProc.Name -eq 'node.exe' -and $ownerProc.CommandLine -match 'bridge\.mjs') {
            Write-Step "发现上次残留的代理桥 (pid=$ownerPid)，正在清理..."
            Stop-Process -Id $ownerPid -Force -ErrorAction SilentlyContinue
            Start-Sleep -Milliseconds 800
        }
    }

    if (Test-PortOpen -HostName '127.0.0.1' -PortNumber $bridgePort -TimeoutMs 500) {
        Write-Warn2 "端口 $bridgePort 被其他程序占用（不是本工具的桥）。"
        Write-Step "请改配置里的 bridge.port，或在任务管理器结束占用该端口的进程后重试。"
        exit 3
    }
}

# ---------------------------------------------------------------- 启动桥
$bridgeProc = $null
function Start-Bridge() {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $nodeHost.File
    $argList = @()
    $argList += "`"$bridgeScript`""
    $argList += '--config'
    $argList += "`"$configPath`""
    $argList += '--port'
    $argList += "$bridgePort"
    $psi.Arguments = ($argList -join ' ')
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.WorkingDirectory = $rootDir

    # 走 Electron 内置 Node 时才需要 ELECTRON_RUN_AS_NODE，借当前进程环境变量传递（子进程会继承）
    $hadFlag = $null -ne [Environment]::GetEnvironmentVariable('ELECTRON_RUN_AS_NODE', 'Process')
    if ($nodeHost.ElectronAsNode) { $env:ELECTRON_RUN_AS_NODE = '1' }
    try {
        return [System.Diagnostics.Process]::Start($psi)
    } finally {
        if ($nodeHost.ElectronAsNode) {
            if ($hadFlag) { $env:ELECTRON_RUN_AS_NODE = '' } else { Remove-Item -Path 'Env:ELECTRON_RUN_AS_NODE' -ErrorAction SilentlyContinue }
        }
    }
}

try {
    $bridgeProc = Start-Bridge
} catch {
    Write-Err2 "代理桥启动失败：$($_.Exception.Message)"
    exit 4
}

$ready = $false
for ($i = 0; $i -lt 40; $i++) {
    if (Test-PortOpen -HostName '127.0.0.1' -PortNumber $bridgePort -TimeoutMs 200) { $ready = $true; break }
    if ($bridgeProc.HasExited) { break }
    Start-Sleep -Milliseconds 250
}

if (-not $ready) {
    $stderr = ''
    try { $stderr = $bridgeProc.StandardError.ReadToEnd() } catch { }
    $stdout = ''
    try { $stdout = $bridgeProc.StandardOutput.ReadToEnd() } catch { }
    Write-Err2 "代理桥没有起来（端口 $bridgePort 无响应）"
    if ($stdout) { Write-Step $stdout.Trim() }
    if ($stderr) { Write-Step $stderr.Trim() }
    try { if (-not $bridgeProc.HasExited) { $bridgeProc.Kill() } } catch { }
    exit 4
}

Write-Step "代理桥已就绪 (pid=$($bridgeProc.Id))"

$bridgeUrl = "http://127.0.0.1:$bridgePort"
$noProxyList = 'localhost,127.0.0.1,::1'

# ---------------------------------------------------------------- 环境变量（Node 侧）
$envBackup = @{}
foreach ($name in @('NODE_USE_ENV_PROXY', 'HTTP_PROXY', 'HTTPS_PROXY', 'ALL_PROXY', 'NO_PROXY',
                    'http_proxy', 'https_proxy', 'no_proxy', 'NODE_OPTIONS', 'DSH_PROXY_BRIDGE',
                    'ELECTRON_RUN_AS_NODE')) {
    $envBackup[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
}

# 从被“污染”的终端（例如某些 IDE / 自动化工具会把 ELECTRON_RUN_AS_NODE 留在环境里）启动时，
# 这个变量会让 Electron 应用退化成纯 Node 模式，从而拒绝 --proxy-server（报 bad option）。
# 启动 DSH 前必须清掉它；NODE_OPTIONS 也一并清理，避免把父进程的预加载塞给应用。
if ($env:ELECTRON_RUN_AS_NODE) {
    Write-Step "已清理父进程遗留的 ELECTRON_RUN_AS_NODE（否则 DSH 会以纯 Node 模式启动）"
    Remove-Item -Path 'Env:ELECTRON_RUN_AS_NODE' -ErrorAction SilentlyContinue
}
Remove-Item -Path 'Env:NODE_OPTIONS' -ErrorAction SilentlyContinue

$useEnvProxy = -not $NoEnvProxy
if ($useEnvProxy) {
    $env:NODE_USE_ENV_PROXY = '1'
    $env:HTTP_PROXY = $bridgeUrl
    $env:HTTPS_PROXY = $bridgeUrl
    $env:NO_PROXY = $noProxyList
    $env:http_proxy = $bridgeUrl
    $env:https_proxy = $bridgeUrl
    $env:no_proxy = $noProxyList
    # Node 24 的 fetch/undici 只认 HTTP(S)_PROXY，不认 ALL_PROXY，这里显式不设置以免误导
    Write-Step "已注入 Node 环境变量代理（NODE_USE_ENV_PROXY=1）"
}

# ---------------------------------------------------------------- Node 层补丁（可选）
# 用 NODE_OPTIONS=--require 让 ws / http.request 也走代理。
# 注意：实测 DeepSeek Harness 会把 NODE_OPTIONS 过滤掉（Electron 只放行白名单），
# 补丁进不了它的主进程与 agent 运行时，所以默认关闭；对普通 node 子进程仍然有效。
$preloadEnabled = $false
if ($config.PSObject.Properties.Name -contains 'node_preload') { $preloadEnabled = ($config.node_preload -eq $true) }
$preloadScript = Join-Path $scriptDir 'node-proxy.cjs'
if ($useEnvProxy -and $preloadEnabled -and (Test-Path -LiteralPath $preloadScript)) {
    # Node 解析 NODE_OPTIONS 时会把反斜杠当转义符吃掉，这里统一用正斜杠（Node on Windows 认正斜杠）
    $preloadForNode = $preloadScript.Replace('\', '/')
    if ($preloadForNode -match ' ') { $requireFlag = '--require "' + $preloadForNode + '"' }
    else { $requireFlag = '--require ' + $preloadForNode }
    $existingOptions = [Environment]::GetEnvironmentVariable('NODE_OPTIONS', 'Process')
    if ($existingOptions -and $existingOptions -notmatch 'node-proxy\.cjs') {
        $env:NODE_OPTIONS = "$existingOptions $requireFlag"
    } elseif (-not $existingOptions) {
        $env:NODE_OPTIONS = $requireFlag
    }
    $env:DSH_PROXY_BRIDGE = $bridgeUrl
    Write-Step "Node 层补丁已启用（对普通 node 子进程生效；DSH 会过滤 NODE_OPTIONS）"
}

# ---------------------------------------------------------------- 自检
function Invoke-SelfTest() {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $nodeHost.File
    $args2 = @()
    $args2 += "`"$selftestScript`""
    $args2 += $bridgeUrl
    $psi.Arguments = ($args2 -join ' ')
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.WorkingDirectory = $rootDir
    # 环境变量沿用当前进程（启动器已设置 NODE_USE_ENV_PROXY / HTTP(S)_PROXY 指向本地桥）
    $proc = [System.Diagnostics.Process]::Start($psi)
    $out = $proc.StandardOutput.ReadToEnd()
    $err = $proc.StandardError.ReadToEnd()
    $proc.WaitForExit()
    if ($out) { Write-Host $out.TrimEnd() }
    if ($err) { Write-Host $err.TrimEnd() }
    return $proc.ExitCode
}

Write-Head "链路自检（通过本地桥访问外网）"
$selftestCode = Invoke-SelfTest
if ($selftestCode -ne 0) {
    Write-Warn2 "自检未完全通过：上游代理可能没启动，或端口/账号不对。"
    Write-Step "查看日志：$(Join-Path ($env:LOCALAPPDATA) 'dsh_proxy\logs\bridge.log')"
    if ($DryRun) {
        try { if (-not $bridgeProc.HasExited) { $bridgeProc.Kill() } } catch { }
        exit 5
    }
} else {
    Write-Step "自检通过：流量已能从上游代理出去。"
}

if ($DryRun) {
    Write-Head "DryRun：不启动 DSH，清理代理桥"
    try { if (-not $bridgeProc.HasExited) { $bridgeProc.Kill() } } catch { }
    exit 0
}

# ---------------------------------------------------------------- 启动 DSH
$arguments = @()
$switchEnabled = -not $NoSwitch
if ($config.chromium -and $config.chromium.append_proxy_switch -eq $false) { $switchEnabled = $false }
if ($switchEnabled) {
    $arguments += "--proxy-server=$bridgeUrl"
    $arguments += "--proxy-bypass-list=localhost;127.0.0.1;[::1]"
}
if ($config.app -and $config.app.args) { $arguments += $config.app.args }
if ($AppArgs) { $arguments += $AppArgs }

$existing = Get-Process -Name 'DeepSeek Harness' -ErrorAction SilentlyContinue
if ($existing) {
    Write-Warn2 "检测到已有一个 DeepSeek Harness 在运行（pid=$($existing.Id -join ','))。"
    Write-Step "DSH 是单实例应用：新参数可能不会生效。建议完全退出后再用启动器打开。"
}

Write-Head "启动 DeepSeek Harness"
Write-Step "参数: $($arguments -join ' ')"

$exitCode = 0
$appProc = $null
try {
    # GUI 程序用 & 调用时 PowerShell 不会等待，这里显式用 Process 启动并 WaitForExit
    $psiApp = New-Object System.Diagnostics.ProcessStartInfo
    $psiApp.FileName = $appPath
    $quoted = @()
    foreach ($argument in $arguments) {
        if ($argument -match '[\s"]') { $quoted += '"' + ($argument -replace '"', '\"') + '"' } else { $quoted += $argument }
    }
    $psiApp.Arguments = ($quoted -join ' ')
    $psiApp.UseShellExecute = $false
    $psiApp.WorkingDirectory = (Split-Path -Parent $appPath)
    # 快捷方式以最小化启动 cmd 时，不把“最小化”传染给 DSH 主窗口
    try { $psiApp.WindowStyle = [System.Diagnostics.ProcessWindowStyle]::Normal } catch { }
    $appProc = [System.Diagnostics.Process]::Start($psiApp)
    Write-Step "已启动 (pid=$($appProc.Id))，关闭 DSH 后本窗口自动退出。"
    $appProc.WaitForExit()
    $exitCode = $appProc.ExitCode
} catch {
    Write-Err2 "启动失败：$($_.Exception.Message)"
    $exitCode = 6
} finally {
    # 还原环境（本进程即将退出，主要是礼貌性处理）
    foreach ($name in $envBackup.Keys) {
        if ($null -eq $envBackup[$name]) {
            Remove-Item -Path "Env:$name" -ErrorAction SilentlyContinue
        } else {
            Set-Item -Path "Env:$name" -Value $envBackup[$name] -ErrorAction SilentlyContinue
        }
    }
    try {
        if ($bridgeProc -and -not $bridgeProc.HasExited) {
            $bridgeProc.Kill()
            Write-Step "代理桥已关闭。"
        }
    } catch { }
}

Write-Host ""
Write-Host "DSH 已退出 (exit=$exitCode)。日志：$(Join-Path ($env:LOCALAPPDATA) 'dsh_proxy\logs')" -ForegroundColor DarkGray
exit $exitCode
