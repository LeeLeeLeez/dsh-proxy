// DSH-Proxy - 启动器
//
// 作用：读配置 -> 构造启动参数 -> 以挂起状态启动 DeepSeek Harness -> 注入 dsh_proxy.dll
//      -> 恢复运行 -> 等待退出。
// 这样不需要 TUN、不需要管理员权限、也不修改安装目录里的任何文件。
#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "../core/Config.hpp"
#include "../hooks/Inject.hpp"

namespace {

void SetupConsole() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    // 让控制台也能正确显示中文标题
    SetConsoleTitleW(L"DSH-Proxy Launcher");
}

void Print(const std::string& text) { std::printf("%s\n", text.c_str()); }

bool FileExistsW(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring ExpandEnvW(const std::wstring& input) {
    wchar_t buffer[MAX_PATH * 2] = {0};
    const DWORD len = ExpandEnvironmentStringsW(input.c_str(), buffer, MAX_PATH * 2);
    if (len == 0 || len >= MAX_PATH * 2) return input;
    return std::wstring(buffer);
}

std::wstring GetExeDirectoryW() {
    wchar_t path[MAX_PATH * 2] = {0};
    GetModuleFileNameW(nullptr, path, MAX_PATH * 2);
    const std::wstring full(path);
    const size_t pos = full.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : full.substr(0, pos);
}

// 按常见安装位置猜测 DSH 主程序
std::wstring GuessAppPath() {
    std::vector<std::wstring> candidates;
    candidates.push_back(L"%ProgramFiles%\\DSH\\DeepSeek Harness.exe");
    candidates.push_back(L"%ProgramFiles(x86)%\\DSH\\DeepSeek Harness.exe");
    candidates.push_back(L"%LOCALAPPDATA%\\Programs\\DSH\\DeepSeek Harness.exe");
    candidates.push_back(L"%LOCALAPPDATA%\\Programs\\DeepSeek Harness\\DeepSeek Harness.exe");
    for (const auto& candidate : candidates) {
        const std::wstring expanded = ExpandEnvW(candidate);
        if (FileExistsW(expanded)) return expanded;
    }
    return std::wstring();
}

std::wstring QuoteArg(const std::wstring& arg) {
    if (arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    for (wchar_t ch : arg) {
        if (ch == L'"') out += L'\\';
        out += ch;
    }
    out += L"\"";
    return out;
}

std::wstring BuildProxySwitch(const Core::ProxyConfig& proxy) {
    const std::wstring host = std::wstring(proxy.host.begin(), proxy.host.end());
    const std::wstring port = std::to_wstring(proxy.port);
    if (proxy.type == "http") return L"http://" + host + L":" + port;
    return L"socks5://" + host + L":" + port;
}

void PrintUsage() {
    Print("DSH-Proxy Launcher - 让 DeepSeek Harness 不走 TUN 也能用代理");
    Print("");
    Print("用法:");
    Print("  dsh-proxy.exe                       启动配置里的 DSH 主程序（自动探测安装路径）");
    Print("  dsh-proxy.exe --exe <路径> [参数...] 启动指定程序（便于自测）");
    Print("  dsh-proxy.exe --config <路径>       指定配置文件");
    Print("  dsh-proxy.exe --no-switch           不给 Chromium 追加 --proxy-server");
    Print("  dsh-proxy.exe --no-inject           只打启动参数、不注入 DLL（排查用）");
    Print("  dsh-proxy.exe --print               打印解析后的配置与启动命令");
    Print("");
    Print("示例:");
    Print("  dsh-proxy.exe");
    Print("  dsh-proxy.exe --exe \"C:\\Windows\\System32\\curl.exe\" -- https://api.ipify.org");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetupConsole();

    std::wstring explicitConfig;
    std::wstring explicitExe;
    std::vector<std::wstring> appArgs;
    bool noSwitch = false;
    bool noInject = false;
    bool printOnly = false;
    bool passthroughMode = false;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (passthroughMode) {
            appArgs.push_back(arg);
        } else if (arg == L"--") {
            passthroughMode = true;
        } else if (arg == L"--exe" && i + 1 < argc) {
            explicitExe = argv[++i];
        } else if (arg == L"--config" && i + 1 < argc) {
            explicitConfig = argv[++i];
        } else if (arg == L"--no-switch") {
            noSwitch = true;
        } else if (arg == L"--no-inject") {
            noInject = true;
        } else if (arg == L"--print") {
            printOnly = true;
        } else if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
            PrintUsage();
            return 0;
        } else {
            appArgs.push_back(arg);  // 其余参数原样透传
        }
    }

    auto& config = Core::Config::Instance();
    const std::string configPathA(explicitConfig.begin(), explicitConfig.end());
    if (!config.Load(configPathA)) {
        Print("[错误] 配置文件加载失败。请确认 dsh_proxy.json 存在于：");
        Print("       启动器所在目录，或 %LOCALAPPDATA%\\dsh_proxy\\");
        return 2;
    }

    // ---- 目标程序 ----
    std::wstring appPath = explicitExe;
    if (appPath.empty()) {
        appPath = std::wstring(config.appPath.begin(), config.appPath.end());
        appPath = ExpandEnvW(appPath);
    }
    if (appPath.empty()) appPath = GuessAppPath();
    if (appPath.empty()) {
        Print("[错误] 没找到 DeepSeek Harness 主程序，请在配置里填写 app.path，或用 --exe 指定");
        return 2;
    }
    if (!FileExistsW(appPath)) {
        Print("[错误] 目标程序不存在: " + std::string(appPath.begin(), appPath.end()));
        return 2;
    }

    // ---- 组装命令行 ----
    std::wstring commandLine = QuoteArg(appPath);
    for (const auto& arg : config.appArgs) {
        commandLine += L" ";
        commandLine += QuoteArg(std::wstring(arg.begin(), arg.end()));
    }
    if (config.Enabled() && config.chromiumProxySwitch && !noSwitch) {
        if (config.proxy.HasCredentials() && config.proxy.type == "socks5") {
            Print("[提示] 代理配置了用户名/密码：Chromium 层不支持 SOCKS5 认证，本次不追加 --proxy-server，");
            Print("       仅靠 DLL 钩子兜底（DNS 由本机解析）。如需完全远端 DNS，请换无认证入口或 http 代理。");
        } else {
            commandLine += L" --proxy-server=" + QuoteArg(BuildProxySwitch(config.proxy));
        }
    }
    for (const auto& arg : appArgs) {
        commandLine += L" ";
        commandLine += QuoteArg(arg);
    }

    const std::wstring exeDir = GetExeDirectoryW();
    std::wstring dllPath = exeDir + L"\\dsh_proxy.dll";
    wchar_t envDll[MAX_PATH * 2] = {0};
    if (GetEnvironmentVariableW(L"DSH_PROXY_DLL", envDll, MAX_PATH * 2) > 0) dllPath = envDll;

    Print("DSH-Proxy 启动器");
    Print("  配置文件 : " + config.loadedFrom);
    Print("  目标程序 : " + std::string(appPath.begin(), appPath.end()));
    Print("  代理     : " + config.proxy.type + " " + config.proxy.host + ":" +
          std::to_string(config.proxy.port) + (config.proxy.HasCredentials() ? "（带认证）" : ""));
    Print("  注入 DLL : " + std::string(dllPath.begin(), dllPath.end()) + (noInject ? "（已禁用）" : ""));
    Print("  启动命令 : " + std::string(commandLine.begin(), commandLine.end()));
    Print("  日志     : " + Core::Logger::GetLogFilePath());

    if (printOnly) return 0;

    if (!noInject && !FileExistsW(dllPath)) {
        Print("[错误] 找不到 DLL: " + std::string(dllPath.begin(), dllPath.end()));
        Print("       请先运行 scripts\\build.ps1，或把 DLL 放到启动器同目录。");
        return 2;
    }

    // ---- 启动（挂起）+ 注入 + 恢复 ----
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    std::vector<wchar_t> cmdBuffer(commandLine.begin(), commandLine.end());
    cmdBuffer.push_back(L'\0');

    const DWORD flags = CREATE_SUSPENDED;
    if (!CreateProcessW(appPath.c_str(), cmdBuffer.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si,
                        &pi)) {
        Print("[错误] 创建进程失败, GetLastError=" + std::to_string(GetLastError()));
        return 3;
    }

    bool injected = false;
    if (!noInject) {
        injected = Inject::InjectDll(pi.hProcess, dllPath);
        if (!injected) {
            Print("[警告] DLL 注入失败（GetLastError=" + std::to_string(GetLastError()) + "）");
            Print("       程序会继续启动，但只有 Chromium 层走代理，Node 侧流量可能直连。");
        } else {
            Print("[完成] 已注入 dsh_proxy.dll (pid=" + std::to_string(pi.dwProcessId) + ")");
        }
    }

    ResumeThread(pi.hThread);

    Print("[运行中] 关闭 DSH 后本窗口自动退出。日志实时写入上面的路径。");
    WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Print("[退出] DSH 已结束, exit code=" + std::to_string(exitCode));
    return static_cast<int>(exitCode);
}
