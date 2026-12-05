# native\ —— DLL Hook 版（实验性，未在本机编译验证）

脚本方案（`..\dsh-proxy.cmd`）已经能覆盖 DSH 的 Chromium 层与 Node 层。这里保留的是
`agy_proxy` 那套思路的 C++ 实现，用来兜住“连环境变量都不看的原生模块 / 子进程”。

> ⚠️ 状态：**源码完整但未编译验证**。开发这台机器上没有 MSVC / MinGW，GitHub 直连只有 ~48KB/s，
> 264MB 的便携工具链下载不下来，所以只能交付源码 + 构建命令。第一次编译大概率要修几处编译错误
>（MinGW 对 `reinterpret_cast<LPCWSTR>(&func)` 之类的函数指针转换有告警/报错）。

## 实现要点

| 模块 | 作用 |
|---|---|
| `dllmain.cpp` | DllMain：读配置、按 PID 互斥量去重、装钩子；配置不可用时静默 BYPASS |
| `hooks/Hooks.cpp` | Hook `connect` / `WSAConnect` / `socket` / `WSASocketA/W` / `closesocket` / `getaddrinfo` / `GetAddrInfoW` / `GetAddrInfoExW` / `gethostbyname` / `CreateProcessA/W` |
| `hooks/Inject.hpp` | `VirtualAllocEx + CreateRemoteThread(LoadLibraryW)` 注入 |
| `network/FakeIP.hpp` | 198.18.0.0/15 虚拟 IP ↔ 域名映射，跨进程共享内存 |
| `network/Socks5.hpp` | SOCKS5 客户端（RFC1928/1929） |
| `network/HttpConnect.hpp` | HTTP CONNECT（Basic 认证） |
| `network/SocketIo.hpp` | 阻塞/非阻塞套接字上的定长收发、`WaitConnect` |
| `core/Config.hpp` | 与 `..\config\dsh_proxy.json` 同结构的配置解析 |
| `launcher/main.cpp` | 启动 DSH（挂起）→ 注入 DLL → 恢复运行 → 等待退出 |

关键机制与 `agy_proxy` 一致：`connect()` 时把目标改写成代理地址，连上后在同一 socket 上完成
SOCKS5/CONNECT 握手，应用侧无感知；DNS 用 FakeIP 保留域名，交给上游解析。

## 构建（二选一）

### MinGW-w64（g++ ≥ 9）

```powershell
cd native
g++ -std=c++17 -O2 -shared -static -static-libgcc -static-libstdc++ `
    -D_WIN32_WINNT=0x0601 -DNOMINMAX -I. `
    -o ..\bin\dsh_proxy.dll `
    dllmain.cpp hooks\Hooks.cpp `
    third_party\minhook\buffer.c third_party\minhook\hook.c third_party\minhook\trampoline.c `
    third_party\minhook\hde\hde64.c `
    -lws2_32

g++ -std=c++17 -O2 -static -static-libgcc -static-libstdc++ `
    -D_WIN32_WINNT=0x0601 -DNOMINMAX -I. `
    -o ..\bin\dsh-proxy.exe launcher\main.cpp -lws2_32
```

### MSVC（VS Build Tools + "x64 Native Tools" 命令行）

```bat
cl /nologo /std:c++17 /O2 /EHsc /MT /D_WIN32_WINNT=0x0601 /DNOMINMAX /I. ^
   /LD dllmain.cpp hooks\Hooks.cpp third_party\minhook\buffer.c third_party\minhook\hook.c ^
   third_party\minhook\trampoline.c third_party\minhook\hde\hde64.c ws2_32.lib ^
   /Fe:..\bin\dsh_proxy.dll

cl /nologo /std:c++17 /O2 /EHsc /MT /D_WIN32_WINNT=0x0601 /DNOMINMAX /I. ^
   launcher\main.cpp ws2_32.lib /Fe:..\bin\dsh-proxy.exe
```

## 用法

```powershell
# 需要 native\config 同目录的配置（结构同 ..\config\dsh_proxy.json）
..\bin\dsh-proxy.exe --exe "D:\Program Files (x86)\DSH\DeepSeek Harness.exe"
..\bin\dsh-proxy.exe --print        # 只看解析结果
..\bin\dsh-proxy.exe --exe C:\Windows\System32\curl.exe -- https://api.github.com/zen
```

注入成功与否看 `%LOCALAPPDATA%\dsh_proxy\logs\dsh-proxy.log`。

## 与脚本方案的取舍

| | 脚本方案（默认） | DLL 方案（本目录） |
|---|---|---|
| 覆盖面 | Chromium + Node（走标准代理机制的部分） | 进程内所有 TCP + DNS |
| 需要编译器 | 否 | 是 |
| 需要管理员 | 否 | 否（同用户注入即可） |
| 抗版本升级 | 强 | 中（依赖 Hook 的 API 未变） |
| 维护成本 | 低 | 高（多进程注入、FakeIP、握手纠错） |
