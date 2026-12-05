// DSH-Proxy - 远程 DLL 注入
// launcher 注入 DSH 主进程、DLL 在 CreateProcess 钩子里注入子进程，都走这里。
// 用 CreateRemoteThread + LoadLibraryW：目标进程与注入方同用户/同完整性级别即可，无需管理员。
#pragma once

#include <windows.h>
#include <string>

namespace Inject {

// 取“本段代码所在模块”的完整路径：在 DLL 内调用得到 DLL 路径，在 EXE 内调用得到 EXE 路径。
inline std::wstring GetCurrentModulePathW() {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&GetCurrentModulePathW), &module)) {
        return std::wstring();
    }
    wchar_t path[MAX_PATH] = {0};
    if (GetModuleFileNameW(module, path, MAX_PATH) == 0) return std::wstring();
    return std::wstring(path);
}

inline std::wstring GetDirectoryOf(const std::wstring& fullPath) {
    const size_t pos = fullPath.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : fullPath.substr(0, pos);
}

// 把 dllPath 加载进 process；成功返回 true
inline bool InjectDll(HANDLE process, const std::wstring& dllPath) {
    if (!process || dllPath.empty()) return false;

    const SIZE_T bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) return false;

    if (!WriteProcessMemory(process, remote, dllPath.c_str(), bytes, nullptr)) {
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }

    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    auto loadLibraryW = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        GetProcAddress(kernel32, "LoadLibraryW"));
    if (!loadLibraryW) {
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }

    HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibraryW, remote, 0, nullptr);
    if (!thread) {
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }

    const DWORD wait = WaitForSingleObject(thread, 15000);
    DWORD exitCode = 0;
    if (wait == WAIT_OBJECT_0) GetExitCodeThread(thread, &exitCode);
    CloseHandle(thread);
    VirtualFreeEx(process, remote, 0, MEM_RELEASE);

    // LoadLibraryW 的返回值是模块句柄，0 表示加载失败
    return exitCode != 0;
}

}  // namespace Inject
