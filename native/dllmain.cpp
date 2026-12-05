// DSH-Proxy - DLL 入口
//
// 与 Antigravity-Proxy 的差别：这里不做 DLL 侧载（不改安装目录、不需要管理员），
// 而是由 dsh-proxy.exe 启动 DSH 时把本 DLL 注入主进程，再由 DLL 的 CreateProcess
// 钩子注入子进程。想彻底“双击图标也能生效”，可以后续加版本代理（version.dll 侧载）。
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <string>

#include "core/Config.hpp"
#include "core/Logger.hpp"
#include "hooks/Hooks.hpp"

namespace {

// 同一进程可能被注入两次（例如启动器注入 + 父进程钩子注入），用 PID 命名互斥量去重
HANDLE g_ownerMutex = nullptr;
bool g_ownsHooks = false;

bool ClaimProcessOwnership() {
    wchar_t name[96] = {0};
    wsprintfW(name, L"Local\\DshProxy_Hooks_%lu", static_cast<unsigned long>(GetCurrentProcessId()));
    HANDLE mutex = CreateMutexW(nullptr, FALSE, name);
    if (!mutex) return true;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return false;
    }
    g_ownerMutex = mutex;
    return true;
}

std::string CurrentProcessName() {
    char path[MAX_PATH] = {0};
    if (GetModuleFileNameA(nullptr, path, MAX_PATH) == 0) return "unknown";
    const char* base = strrchr(path, '\\');
    return base ? std::string(base + 1) : std::string(path);
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    switch (reason) {
        case DLL_PROCESS_ATTACH: {
            DisableThreadLibraryCalls(instance);

            const std::string processName = CurrentProcessName();

            auto& config = Core::Config::Instance();
            if (!config.Load()) {
                // 配置缺失/损坏时保持静默 BYPASS，绝不把宿主网络搞坏
                Core::Logger::Warn("配置加载失败，进程 " + processName + " 保持直连（BYPASS）");
                break;
            }

            Core::Logger::Info("DLL 已注入进程: " + processName +
                               " (pid=" + std::to_string(GetCurrentProcessId()) + ")");

            if (!ClaimProcessOwnership()) {
                Core::Logger::Warn("本进程已有另一份 DSH-Proxy 装好钩子，跳过重复安装");
                break;
            }

            g_ownsHooks = Hooks::Install();
            break;
        }
        case DLL_PROCESS_DETACH: {
            // 进程退出时不做事：此时其他线程状态不可控，清理反而可能崩溃
            if (reserved == nullptr && g_ownsHooks) {
                Hooks::Uninstall();
                g_ownsHooks = false;
            }
            if (g_ownerMutex) {
                CloseHandle(g_ownerMutex);
                g_ownerMutex = nullptr;
            }
            break;
        }
        default:
            break;
    }
    return TRUE;
}
