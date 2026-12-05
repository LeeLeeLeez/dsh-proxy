// DSH-Proxy - 网络与进程创建钩子
//
// 设计要点（与“系统代理/TUN”方式的区别）：
//   1. 只 Hook 被注入进程内的 Winsock，不接管系统流量，也不需要 TUN / 管理员权限；
//   2. connect 时把目标改写成代理服务器地址，连接成功后在同一个 socket 上完成
//      SOCKS5 / HTTP CONNECT 握手，应用侧无感知；
//   3. getaddrinfo 返回 FakeIP（198.18.0.0/15），把域名保留到 connect 阶段，
//      真正由代理端做 DNS，避免本地 DNS 污染导致“连到了错误 IP”；
//   4. Hook CreateProcess 把 DLL 注入子进程，覆盖 Electron 的多进程结构（GPU/渲染/Node 运行时）。
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../../third_party/minhook/MinHook.h"
#include "../core/Config.hpp"
#include "../core/Logger.hpp"
#include "../network/FakeIP.hpp"
#include "../network/HttpConnect.hpp"
#include "../network/SocketIo.hpp"
#include "../network/Socks5.hpp"
#include "Inject.hpp"

namespace Hooks {
namespace {

// ---------------------------------------------------------------- 原始函数
using PFN_connect = int (WSAAPI*)(SOCKET, const struct sockaddr*, int);
using PFN_WSAConnect = int (WSAAPI*)(SOCKET, const struct sockaddr*, int, LPWSABUF, LPWSABUF, LPQOS,
                                     LPQOS);
using PFN_socket = SOCKET (WSAAPI*)(int, int, int);
using PFN_WSASocketA = SOCKET (WSAAPI*)(int, int, int, LPWSAPROTOCOL_INFOA, GROUP, DWORD);
using PFN_WSASocketW = SOCKET (WSAAPI*)(int, int, int, LPWSAPROTOCOL_INFOW, GROUP, DWORD);
using PFN_closesocket = int (WSAAPI*)(SOCKET);
using PFN_getaddrinfo = int (WSAAPI*)(PCSTR, PCSTR, const ADDRINFOA*, PADDRINFOA*);
using PFN_GetAddrInfoW = int (WSAAPI*)(PCWSTR, PCWSTR, const ADDRINFOW*, PADDRINFOW*);
using PFN_gethostbyname = struct hostent* (WSAAPI*)(const char*);
using PFN_GetAddrInfoExW = INT (WSAAPI*)(PCWSTR, PCWSTR, DWORD, LPGUID, const ADDRINFOEXW*, PADDRINFOEXW*,
                                        struct timeval*, LPOVERLAPPED, LPLOOKUPSERVICE_COMPLETION_ROUTINE,
                                        LPHANDLE);
using PFN_CreateProcessW = BOOL (WINAPI*)(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL,
                                         DWORD, LPVOID, LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION);
using PFN_CreateProcessA = BOOL (WINAPI*)(LPCSTR, LPSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL,
                                         DWORD, LPVOID, LPCSTR, LPSTARTUPINFOA, LPPROCESS_INFORMATION);

PFN_connect fpConnect = nullptr;
PFN_WSAConnect fpWSAConnect = nullptr;
PFN_socket fpSocket = nullptr;
PFN_WSASocketA fpWSASocketA = nullptr;
PFN_WSASocketW fpWSASocketW = nullptr;
PFN_closesocket fpCloseSocket = nullptr;
PFN_getaddrinfo fpGetAddrInfo = nullptr;
PFN_GetAddrInfoW fpGetAddrInfoW = nullptr;
PFN_gethostbyname fpGetHostByName = nullptr;
PFN_GetAddrInfoExW fpGetAddrInfoExW = nullptr;
PFN_CreateProcessW fpCreateProcessW = nullptr;
PFN_CreateProcessA fpCreateProcessA = nullptr;

bool g_installed = false;
bool g_enableNetwork = true;
bool g_enableChildInjection = true;
std::wstring g_dllPath;
std::string g_proxyIpV4;  // 代理服务器解析后的 IPv4 文本，避免每次 connect 重新解析

struct SocketTarget {
    std::string host;
    uint16_t port = 0;
};
std::mutex g_targetMtx;
std::unordered_map<SOCKET, SocketTarget> g_targets;

// ---------------------------------------------------------------- 小工具
std::string ToLower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string WideToUtf8(const std::wstring& input) {
    if (input.empty()) return std::string();
    const int len = WideCharToMultiByte(CP_UTF8, 0, input.c_str(), static_cast<int>(input.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (len <= 0) return std::string();
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, input.c_str(), static_cast<int>(input.size()), &out[0], len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& input) {
    if (input.empty()) return std::wstring();
    const int len = MultiByteToWideChar(CP_UTF8, 0, input.c_str(), static_cast<int>(input.size()), nullptr, 0);
    if (len <= 0) return std::wstring();
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, input.c_str(), static_cast<int>(input.size()), &out[0], len);
    return out;
}

bool IsIpLiteral(const std::string& host) {
    in_addr v4{};
    in6_addr v6{};
    return inet_pton(AF_INET, host.c_str(), &v4) == 1 || inet_pton(AF_INET6, host.c_str(), &v6) == 1;
}

bool IsLoopbackHost(const std::string& host) {
    if (host.empty()) return false;
    const std::string lower = ToLower(host);
    if (lower == "localhost" || lower == "localhost.localdomain") return true;
    if (lower == "::1") return true;

    in_addr v4{};
    if (inet_pton(AF_INET, lower.c_str(), &v4) == 1) {
        const uint32_t ip = ntohl(v4.s_addr);
        return (ip >> 24) == 127;
    }
    if (lower.rfind("::ffff:", 0) == 0) {
        in_addr mapped{};
        if (inet_pton(AF_INET, lower.substr(7).c_str(), &mapped) == 1) {
            return (ntohl(mapped.s_addr) >> 24) == 127;
        }
    }
    return false;
}

bool IsPrivateIpV4(uint32_t ipHostOrder) {
    const uint32_t a = (ipHostOrder >> 24) & 0xFF;
    const uint32_t b = (ipHostOrder >> 16) & 0xFF;
    if (a == 10) return true;
    if (a == 172 && b >= 16 && b <= 31) return true;
    if (a == 192 && b == 168) return true;
    if (a == 169 && b == 254) return true;   // link-local
    if (a == 100 && b >= 64 && b <= 127) return true;  // CGNAT
    if (a == 0 || a >= 224) return true;     // 本网/组播/保留
    return false;
}

bool IsPrivateIp(const std::string& host) {
    in_addr v4{};
    if (inet_pton(AF_INET, host.c_str(), &v4) == 1) return IsPrivateIpV4(ntohl(v4.s_addr));
    in6_addr v6{};
    if (inet_pton(AF_INET6, host.c_str(), &v6) == 1) {
        if (IN6_IS_ADDR_LOOPBACK(&v6)) return true;
        if (IN6_IS_ADDR_LINKLOCAL(&v6)) return true;
        if (IN6_IS_ADDR_SITELOCAL(&v6)) return true;
        if (IN6_IS_ADDR_V4MAPPED(&v6)) {
            uint32_t v4Host = 0;
            std::memcpy(&v4Host, reinterpret_cast<const uint8_t*>(&v6) + 12, 4);
            return IsPrivateIpV4(ntohl(v4Host));
        }
        if ((v6.u.Byte[0] & 0xFE) == 0xFC) return true;  // fc00::/7
        return false;
    }
    return false;
}

// 从 sockaddr 取出目标 host（IP 文本）与端口
bool ParseSockaddr(const sockaddr* name, int namelen, std::string* host, uint16_t* port, bool* outV4Mapped) {
    if (!name || namelen < static_cast<int>(sizeof(sockaddr))) return false;
    if (outV4Mapped) *outV4Mapped = false;

    if (name->sa_family == AF_INET) {
        if (namelen < static_cast<int>(sizeof(sockaddr_in))) return false;
        const auto* addr = reinterpret_cast<const sockaddr_in*>(name);
        char buffer[INET_ADDRSTRLEN] = {0};
        if (!inet_ntop(AF_INET, &addr->sin_addr, buffer, sizeof(buffer))) return false;
        *host = buffer;
        *port = ntohs(addr->sin_port);
        return true;
    }
    if (name->sa_family == AF_INET6) {
        if (namelen < static_cast<int>(sizeof(sockaddr_in6))) return false;
        const auto* addr = reinterpret_cast<const sockaddr_in6*>(name);
        if (IN6_IS_ADDR_V4MAPPED(&addr->sin6_addr)) {
            char buffer[INET_ADDRSTRLEN] = {0};
            if (!inet_ntop(AF_INET, reinterpret_cast<const uint8_t*>(&addr->sin6_addr) + 12, buffer,
                           sizeof(buffer))) {
                return false;
            }
            *host = buffer;
            *port = ntohs(addr->sin6_port);
            if (outV4Mapped) *outV4Mapped = true;
            return true;
        }
        char buffer[INET6_ADDRSTRLEN] = {0};
        if (!inet_ntop(AF_INET6, &addr->sin6_addr, buffer, sizeof(buffer))) return false;
        *host = buffer;
        *port = ntohs(addr->sin6_port);
        return true;
    }
    return false;
}

int GetSocketType(SOCKET s) {
    int type = 0;
    int len = sizeof(type);
    if (getsockopt(s, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &len) != 0) return 0;
    return type;
}

void RememberTarget(SOCKET s, const std::string& host, uint16_t port) {
    std::lock_guard<std::mutex> lock(g_targetMtx);
    g_targets[s] = SocketTarget{host, port};
}

void ForgetTarget(SOCKET s) {
    std::lock_guard<std::mutex> lock(g_targetMtx);
    g_targets.erase(s);
}

// 是否就是代理服务器本身（避免“代理连代理”死循环）
bool IsProxySelfTarget(const std::string& host, uint16_t port) {
    const auto& config = Core::Config::Instance();
    if (static_cast<int>(port) != config.proxy.port) return false;
    if (ToLower(host) == ToLower(config.proxy.host)) return true;
    if (!g_proxyIpV4.empty() && host == g_proxyIpV4) return true;
    return false;
}

enum class Action { Direct, Proxy };

Action DecideAction(const std::string& host, bool isIp, uint16_t port) {
    const auto& config = Core::Config::Instance();
    if (IsLoopbackHost(host)) return Action::Direct;
    if (IsProxySelfTarget(host, port)) return Action::Direct;
    if (!config.rules.IsPortProxied(port)) return Action::Direct;
    if (!config.rules.IsHostProxied(host, isIp)) return Action::Direct;
    if (isIp && config.rules.bypass_private && IsPrivateIp(host)) return Action::Direct;
    return Action::Proxy;
}

// FakeIP 只对“会被代理的公网域名”生效
bool ShouldFakeIpName(const std::string& node) {
    const auto& config = Core::Config::Instance();
    if (!config.Enabled() || !config.fakeIp.enabled) return false;
    if (node.empty() || IsIpLiteral(node) || IsLoopbackHost(node)) return false;
    if (ToLower(node) == ToLower(config.proxy.host)) return false;
    if (node.find('.') == std::string::npos) return false;  // 单标签名（mDNS/NetBIOS）保持原样
    if (!config.rules.IsHostProxied(node, false)) return false;
    return true;
}

// 用“原始”getaddrinfo 把域名解析成真实地址（已连上 FakeIP 但决定直连时使用）
bool ResolveRealAddress(const std::string& host, uint16_t port, int family, sockaddr_storage* out, int* outLen) {
    if (!out || !outLen || !fpGetAddrInfo) return false;
    addrinfo hints{};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* result = nullptr;
    const std::string service = std::to_string(port);
    if (fpGetAddrInfo(host.c_str(), service.c_str(), &hints, &result) != 0 || !result) {
        if (result) freeaddrinfo(result);
        return false;
    }
    if (result->ai_addrlen <= 0 || result->ai_addrlen > static_cast<int>(sizeof(sockaddr_storage))) {
        freeaddrinfo(result);
        return false;
    }
    std::memset(out, 0, sizeof(sockaddr_storage));
    std::memcpy(out, result->ai_addr, result->ai_addrlen);
    *outLen = static_cast<int>(result->ai_addrlen);
    freeaddrinfo(result);
    return true;
}

// 构造“代理服务器”的 sockaddr。目标 socket 是 IPv6 时使用 v4-mapped，避免额外建 socket。
bool BuildProxySockaddr(int family, sockaddr_storage* out, int* outLen) {
    const auto& config = Core::Config::Instance();
    const std::string proxyIp = g_proxyIpV4;
    if (proxyIp.empty()) return false;

    in_addr v4{};
    if (inet_pton(AF_INET, proxyIp.c_str(), &v4) != 1) return false;

    if (family == AF_INET6) {
        sockaddr_in6 addr6{};
        addr6.sin6_family = AF_INET6;
        addr6.sin6_port = htons(static_cast<u_short>(config.proxy.port));
        std::memset(&addr6.sin6_addr, 0, sizeof(addr6.sin6_addr));
        addr6.sin6_addr.u.Byte[10] = 0xFF;
        addr6.sin6_addr.u.Byte[11] = 0xFF;
        std::memcpy(&addr6.sin6_addr.u.Byte[12], &v4.s_addr, 4);
        std::memcpy(out, &addr6, sizeof(addr6));
        *outLen = static_cast<int>(sizeof(addr6));
        return true;
    }

    sockaddr_in addr4{};
    addr4.sin_family = AF_INET;
    addr4.sin_port = htons(static_cast<u_short>(config.proxy.port));
    addr4.sin_addr = v4;
    std::memcpy(out, &addr4, sizeof(addr4));
    *outLen = static_cast<int>(sizeof(addr4));
    return true;
}

bool DoProxyHandshake(SOCKET s, const std::string& host, uint16_t port) {
    const auto& config = Core::Config::Instance();
    const int budget = config.timeout.connect_ms + config.timeout.send_ms + config.timeout.recv_ms;

    sockaddr_storage peer{};
    int peerLen = sizeof(peer);
    if (getpeername(s, reinterpret_cast<sockaddr*>(&peer), &peerLen) != 0) {
        Core::Logger::Error("握手前置检查失败：socket 未连接到代理, err=" + std::to_string(WSAGetLastError()));
        WSASetLastError(WSAENOTCONN);
        return false;
    }

    if (config.proxy.type == "http") {
        if (!Network::HttpConnectClient::Handshake(s, host, port, budget)) return false;
    } else {
        if (!Network::Socks5Client::Handshake(s, host, port, budget)) return false;
    }
    return true;
}

int CallOriginalConnect(SOCKET s, const sockaddr* name, int namelen, bool isWsa) {
    if (isWsa) {
        return fpWSAConnect(s, name, namelen, nullptr, nullptr, nullptr, nullptr);
    }
    return fpConnect(s, name, namelen);
}

// ---------------------------------------------------------------- connect 主流程
int PerformConnect(SOCKET s, const struct sockaddr* name, int namelen, bool isWsa) {
    auto& config = Core::Config::Instance();
    if (!config.Enabled() || !g_enableNetwork) {
        return CallOriginalConnect(s, name, namelen, isWsa);
    }
    if (!name || namelen < static_cast<int>(sizeof(sockaddr))) {
        WSASetLastError(WSAEFAULT);
        return SOCKET_ERROR;
    }

    // 只有 TCP 需要代理；UDP 默认放开（DNS/QUIC 由上层自行处理）
    const int soType = GetSocketType(s);
    if (soType == SOCK_DGRAM) {
        std::string udpHost;
        uint16_t udpPort = 0;
        if (config.rules.block_udp && ParseSockaddr(name, namelen, &udpHost, &udpPort, nullptr) &&
            !IsLoopbackHost(udpHost)) {
            Core::Logger::Warn("已阻止 UDP 连接: " + udpHost + ":" + std::to_string(udpPort));
            WSASetLastError(WSAEACCES);
            return SOCKET_ERROR;
        }
        return CallOriginalConnect(s, name, namelen, isWsa);
    }

    std::string host;
    uint16_t port = 0;
    bool v4Mapped = false;
    if (!ParseSockaddr(name, namelen, &host, &port, &v4Mapped)) {
        return CallOriginalConnect(s, name, namelen, isWsa);
    }

    // FakeIP 还原：拿到域名后，后续路由/握手都以域名进行
    bool isFakeIp = false;
    if (config.fakeIp.enabled && !IsLoopbackHost(host)) {
        in_addr v4{};
        if (inet_pton(AF_INET, host.c_str(), &v4) == 1 && Network::FakeIP::Instance().IsFakeIP(v4.s_addr)) {
            const std::string domain = Network::FakeIP::Instance().GetDomain(v4.s_addr);
            if (!domain.empty()) {
                host = domain;
                isFakeIp = true;
            } else {
                // 落在虚拟网段却查不到域名：说明映射已过期或跨进程未同步。
                // 这种地址绝不能直连（198.18/15 是保留网段），也不能丢给代理，直接报错更利于排障。
                Core::Logger::Warn("FakeIP 映射缺失，拒绝连接: " + host + ":" + std::to_string(port));
                WSASetLastError(WSAEHOSTUNREACH);
                return SOCKET_ERROR;
            }
        }
    }

    const bool isIp = !isFakeIp && IsIpLiteral(host);
    const Action action = DecideAction(host, isIp, port);

    if (action == Action::Direct) {
        // 若目标地址仍是虚拟 IP，直连必然失败：先按域名解析出真实地址
        if (isFakeIp) {
            sockaddr_storage real{};
            int realLen = 0;
            const int family = (name->sa_family == AF_INET6 && !v4Mapped) ? AF_INET6 : AF_INET;
            if (ResolveRealAddress(host, port, family, &real, &realLen)) {
                if (Core::Logger::IsEnabled(Core::LogLevel::Debug)) {
                    Core::Logger::Debug("直连(域名重解析): " + host + ":" + std::to_string(port));
                }
                return CallOriginalConnect(s, reinterpret_cast<sockaddr*>(&real), realLen, isWsa);
            }
            Core::Logger::Warn("直连目标解析失败: " + host + ":" + std::to_string(port));
        }
        return CallOriginalConnect(s, name, namelen, isWsa);
    }

    // ---- 走代理 ----
    sockaddr_storage proxyAddr{};
    int proxyLen = 0;
    if (!BuildProxySockaddr(name->sa_family, &proxyAddr, &proxyLen)) {
        Core::Logger::Error("无法构造代理地址，请检查 proxy.host/port");
        WSASetLastError(WSAEINVAL);
        return SOCKET_ERROR;
    }

    const int rc = CallOriginalConnect(s, reinterpret_cast<sockaddr*>(&proxyAddr), proxyLen, isWsa);
    if (rc != 0) {
        const int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS) {
            if (!Network::SocketIo::WaitConnect(s, config.timeout.connect_ms)) {
                const int waitErr = WSAGetLastError();
                Core::Logger::Error("连接代理失败: " + config.proxy.host + ":" +
                                    std::to_string(config.proxy.port) + ", err=" + std::to_string(waitErr) +
                                    "（代理软件没开？端口写错了？）");
                WSASetLastError(waitErr);
                return SOCKET_ERROR;
            }
        } else {
            Core::Logger::Error("连接代理失败: " + config.proxy.host + ":" +
                                std::to_string(config.proxy.port) + ", err=" + std::to_string(err));
            WSASetLastError(err);
            return rc;
        }
    }

    if (!DoProxyHandshake(s, host, port)) {
        WSASetLastError(WSAECONNREFUSED);
        return SOCKET_ERROR;
    }

    RememberTarget(s, host, port);
    if (Core::Logger::IsEnabled(Core::LogLevel::Debug)) {
        Core::Logger::Debug("隧道就绪: " + host + ":" + std::to_string(port) + " via " + config.proxy.type +
                            " " + config.proxy.host + ":" + std::to_string(config.proxy.port));
    }
    return 0;
}

// ---------------------------------------------------------------- 网络钩子实现
int WSAAPI DetourConnect(SOCKET s, const struct sockaddr* name, int namelen) {
    if (!fpConnect) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    return PerformConnect(s, name, namelen, false);
}

int WSAAPI DetourWSAConnect(SOCKET s, const struct sockaddr* name, int namelen, LPWSABUF callerData,
                            LPWSABUF calleeData, LPQOS sqos, LPQOS gqos) {
    if (!fpWSAConnect) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    // 未使用的 QoS/数据参数在代理路径上无法保留（握手要占用这条连接），因此仅在有附加参数时退回原生行为
    if (callerData || calleeData || sqos || gqos) {
        return fpWSAConnect(s, name, namelen, callerData, calleeData, sqos, gqos);
    }
    return PerformConnect(s, name, namelen, true);
}

// IPv6 socket 关闭 V6ONLY，允许连到 IPv4 代理（v4-mapped）
void ConfigureSocketForProxy(SOCKET s, int family) {
    if (s == INVALID_SOCKET || family != AF_INET6) return;
    DWORD v6Only = 0;
    setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6Only), sizeof(v6Only));
}

SOCKET WSAAPI DetourSocket(int family, int type, int protocol) {
    const SOCKET s = fpSocket ? fpSocket(family, type, protocol) : INVALID_SOCKET;
    ConfigureSocketForProxy(s, family);
    return s;
}

SOCKET WSAAPI DetourWSASocketA(int family, int type, int protocol, LPWSAPROTOCOL_INFOA info, GROUP group,
                               DWORD flags) {
    const SOCKET s = fpWSASocketA ? fpWSASocketA(family, type, protocol, info, group, flags) : INVALID_SOCKET;
    ConfigureSocketForProxy(s, family);
    return s;
}

SOCKET WSAAPI DetourWSASocketW(int family, int type, int protocol, LPWSAPROTOCOL_INFOW info, GROUP group,
                               DWORD flags) {
    const SOCKET s = fpWSASocketW ? fpWSASocketW(family, type, protocol, info, group, flags) : INVALID_SOCKET;
    ConfigureSocketForProxy(s, family);
    return s;
}

int WSAAPI DetourCloseSocket(SOCKET s) {
    ForgetTarget(s);
    if (!fpCloseSocket) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    return fpCloseSocket(s);
}

// ---------------------------------------------------------------- DNS 钩子（FakeIP）
int WSAAPI DetourGetAddrInfo(PCSTR nodeName, PCSTR serviceName, const ADDRINFOA* hints, PADDRINFOA* result) {
    if (!fpGetAddrInfo) return EAI_FAIL;
    if (!nodeName || !result) return fpGetAddrInfo(nodeName, serviceName, hints, result);

    const std::string node(nodeName);
    if (!ShouldFakeIpName(node)) return fpGetAddrInfo(nodeName, serviceName, hints, result);

    const int family = hints ? hints->ai_family : AF_UNSPEC;
    if (family != AF_UNSPEC && family != AF_INET && family != AF_INET6) {
        return fpGetAddrInfo(nodeName, serviceName, hints, result);
    }

    const uint32_t fakeIp = Network::FakeIP::Instance().Alloc(node);
    if (fakeIp == 0) return fpGetAddrInfo(nodeName, serviceName, hints, result);

    std::string fakeNode = Network::FakeIP::IpToString(fakeIp);
    if (family == AF_INET6) fakeNode = "::ffff:" + fakeNode;

    const int rc = fpGetAddrInfo(fakeNode.c_str(), serviceName, hints, result);
    if (rc == 0) return 0;
    Core::Logger::Warn("FakeIP 解析失败，回退真实解析: " + node);
    return fpGetAddrInfo(nodeName, serviceName, hints, result);
}

int WSAAPI DetourGetAddrInfoW(PCWSTR nodeName, PCWSTR serviceName, const ADDRINFOW* hints, PADDRINFOW* result) {
    if (!fpGetAddrInfoW) return EAI_FAIL;
    if (!nodeName || !result) return fpGetAddrInfoW(nodeName, serviceName, hints, result);

    const std::string node = WideToUtf8(nodeName);
    if (!ShouldFakeIpName(node)) return fpGetAddrInfoW(nodeName, serviceName, hints, result);

    const int family = hints ? hints->ai_family : AF_UNSPEC;
    if (family != AF_UNSPEC && family != AF_INET && family != AF_INET6) {
        return fpGetAddrInfoW(nodeName, serviceName, hints, result);
    }

    const uint32_t fakeIp = Network::FakeIP::Instance().Alloc(node);
    if (fakeIp == 0) return fpGetAddrInfoW(nodeName, serviceName, hints, result);

    std::string fakeNode = Network::FakeIP::IpToString(fakeIp);
    if (family == AF_INET6) fakeNode = "::ffff:" + fakeNode;
    const std::wstring fakeNodeW = Utf8ToWide(fakeNode);

    const int rc = fpGetAddrInfoW(fakeNodeW.c_str(), serviceName, hints, result);
    if (rc == 0) return 0;
    return fpGetAddrInfoW(nodeName, serviceName, hints, result);
}

// 只处理同步调用（异步/Overlapped 请求保持原样，此时由 connect 按真实 IP 走代理）
INT WSAAPI DetourGetAddrInfoExW(PCWSTR nodeName, PCWSTR serviceName, DWORD nameSpace, LPGUID provider,
                                const ADDRINFOEXW* hints, PADDRINFOEXW* result, struct timeval* timeout,
                                LPOVERLAPPED overlapped, LPLOOKUPSERVICE_COMPLETION_ROUTINE completionRoutine,
                                LPHANDLE handle) {
    if (!fpGetAddrInfoExW) return EAI_FAIL;
    const bool sync = (overlapped == nullptr && completionRoutine == nullptr);
    if (!sync || !nodeName || !result) {
        return fpGetAddrInfoExW(nodeName, serviceName, nameSpace, provider, hints, result, timeout, overlapped,
                                completionRoutine, handle);
    }

    const std::string node = WideToUtf8(nodeName);
    if (!ShouldFakeIpName(node)) {
        return fpGetAddrInfoExW(nodeName, serviceName, nameSpace, provider, hints, result, timeout, overlapped,
                                completionRoutine, handle);
    }

    const int family = hints ? hints->ai_family : AF_UNSPEC;
    if (family != AF_UNSPEC && family != AF_INET && family != AF_INET6) {
        return fpGetAddrInfoExW(nodeName, serviceName, nameSpace, provider, hints, result, timeout, overlapped,
                                completionRoutine, handle);
    }

    const uint32_t fakeIp = Network::FakeIP::Instance().Alloc(node);
    if (fakeIp == 0) {
        return fpGetAddrInfoExW(nodeName, serviceName, nameSpace, provider, hints, result, timeout, overlapped,
                                completionRoutine, handle);
    }
    std::string fakeNode = Network::FakeIP::IpToString(fakeIp);
    if (family == AF_INET6) fakeNode = "::ffff:" + fakeNode;
    const std::wstring fakeNodeW = Utf8ToWide(fakeNode);

    const INT rc = fpGetAddrInfoExW(fakeNodeW.c_str(), serviceName, nameSpace, provider, hints, result, timeout,
                                    overlapped, completionRoutine, handle);
    if (rc == 0) return 0;
    return fpGetAddrInfoExW(nodeName, serviceName, nameSpace, provider, hints, result, timeout, overlapped,
                            completionRoutine, handle);
}

struct hostent* WSAAPI DetourGetHostByName(const char* name) {
    if (!fpGetHostByName) return nullptr;
    if (!name) return fpGetHostByName(name);

    const std::string node(name);
    if (!ShouldFakeIpName(node)) return fpGetHostByName(name);

    const uint32_t fakeIp = Network::FakeIP::Instance().Alloc(node);
    if (fakeIp == 0) return fpGetHostByName(name);
    const std::string fakeNode = Network::FakeIP::IpToString(fakeIp);
    return fpGetHostByName(fakeNode.c_str());
}

// ---------------------------------------------------------------- 子进程注入
std::wstring GetProcessImagePathW(DWORD pid) {
    if (pid == 0) return std::wstring();
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return std::wstring();
    wchar_t path[MAX_PATH * 2] = {0};
    DWORD size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
    std::wstring result;
    if (QueryFullProcessImageNameW(process, 0, path, &size)) result.assign(path, size);
    CloseHandle(process);
    return result;
}

std::wstring BaseNameW(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

std::wstring FirstTokenW(const std::wstring& commandLine) {
    size_t i = 0;
    while (i < commandLine.size() && (commandLine[i] == L' ' || commandLine[i] == L'\t')) ++i;
    std::wstring token;
    if (i < commandLine.size() && commandLine[i] == L'"') {
        ++i;
        while (i < commandLine.size() && commandLine[i] != L'"') token.push_back(commandLine[i++]);
    } else {
        while (i < commandLine.size() && commandLine[i] != L' ' && commandLine[i] != L'\t') {
            token.push_back(commandLine[i++]);
        }
    }
    return token;
}

bool ShouldInjectChild(const std::wstring& exePath) {
    auto& config = Core::Config::Instance();
    if (!config.childInjection || exePath.empty()) return false;

    const std::string childBaseUtf8 = ToLower(WideToUtf8(BaseNameW(exePath)));
    const std::string childDirUtf8 = ToLower(WideToUtf8(Inject::GetDirectoryOf(exePath)));

    wchar_t selfPath[MAX_PATH * 2] = {0};
    GetModuleFileNameW(nullptr, selfPath, MAX_PATH * 2);
    const std::string selfBaseUtf8 = ToLower(WideToUtf8(BaseNameW(selfPath)));
    const std::string selfDirUtf8 = ToLower(WideToUtf8(Inject::GetDirectoryOf(selfPath)));

    if (childBaseUtf8.empty()) return false;
    if (childBaseUtf8 == "conhost.exe" || childBaseUtf8 == "dsh-proxy.exe") return false;
    if (childBaseUtf8 == selfBaseUtf8) return true;
    if (!selfDirUtf8.empty() && childDirUtf8 == selfDirUtf8) return true;

    for (const auto& target : config.childTargets) {
        if (target.empty()) continue;
        if (childBaseUtf8 == target) return true;
        if (childBaseUtf8 == target + ".exe") return true;
    }
    return false;
}

void InjectChildIfNeeded(HANDLE process, DWORD pid, const std::wstring& exeHint) {
    if (!g_enableChildInjection || g_dllPath.empty()) return;
    std::wstring exePath = exeHint;
    if (exePath.empty()) exePath = GetProcessImagePathW(pid);
    if (!ShouldInjectChild(exePath)) return;

    if (Inject::InjectDll(process, g_dllPath)) {
        Core::Logger::Info("已注入子进程: " + WideToUtf8(BaseNameW(exePath)) + " (pid=" + std::to_string(pid) + ")");
    } else {
        Core::Logger::Warn("子进程注入失败: " + WideToUtf8(exePath) + " (pid=" + std::to_string(pid) +
                           ")，该进程的流量不会走代理");
    }
}

BOOL WINAPI DetourCreateProcessW(LPCWSTR applicationName, LPWSTR commandLine, LPSECURITY_ATTRIBUTES processAttr,
                                 LPSECURITY_ATTRIBUTES threadAttr, BOOL inheritHandles, DWORD creationFlags,
                                 LPVOID environment, LPCWSTR currentDirectory, LPSTARTUPINFOW startupInfo,
                                 LPPROCESS_INFORMATION processInfo) {
    if (!fpCreateProcessW) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    const bool callerSuspended = (creationFlags & CREATE_SUSPENDED) != 0;
    DWORD flags = creationFlags;
    if (!callerSuspended) flags |= CREATE_SUSPENDED;

    const BOOL ok = fpCreateProcessW(applicationName, commandLine, processAttr, threadAttr, inheritHandles,
                                     flags, environment, currentDirectory, startupInfo, processInfo);
    if (ok && processInfo) {
        std::wstring hint;
        if (applicationName && *applicationName) {
            hint = applicationName;
        } else if (commandLine) {
            hint = FirstTokenW(commandLine);
        }
        InjectChildIfNeeded(processInfo->hProcess, processInfo->dwProcessId, hint);
        if (!callerSuspended) ResumeThread(processInfo->hThread);
    }
    return ok;
}

BOOL WINAPI DetourCreateProcessA(LPCSTR applicationName, LPSTR commandLine, LPSECURITY_ATTRIBUTES processAttr,
                                 LPSECURITY_ATTRIBUTES threadAttr, BOOL inheritHandles, DWORD creationFlags,
                                 LPVOID environment, LPCSTR currentDirectory, LPSTARTUPINFOA startupInfo,
                                 LPPROCESS_INFORMATION processInfo) {
    if (!fpCreateProcessA) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    // 统一转成宽字符走注入路径；ANSI 环境块与 STARTUPINFO 不做转换以免破坏语义
    auto widen = [](const char* text) -> std::wstring {
        if (!text) return std::wstring();
        const int len = MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
        if (len <= 0) return std::wstring();
        std::wstring out(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(CP_ACP, 0, text, -1, &out[0], len);
        if (!out.empty() && out.back() == L'\0') out.pop_back();
        return out;
    };

    std::wstring appW = widen(applicationName);
    std::wstring cmdW = widen(commandLine);
    std::wstring cwdW = widen(currentDirectory);

    static std::wstring desktop;
    static std::wstring title;
    STARTUPINFOW siW{};
    if (startupInfo) {
        siW = STARTUPINFOW{};
        siW.cb = sizeof(STARTUPINFOW);
        siW.lpReserved = nullptr;
        siW.lpDesktop = nullptr;
        siW.lpTitle = nullptr;
        siW.dwX = startupInfo->dwX;
        siW.dwY = startupInfo->dwY;
        siW.dwXSize = startupInfo->dwXSize;
        siW.dwYSize = startupInfo->dwYSize;
        siW.dwXCountChars = startupInfo->dwXCountChars;
        siW.dwYCountChars = startupInfo->dwYCountChars;
        siW.dwFillAttribute = startupInfo->dwFillAttribute;
        siW.dwFlags = startupInfo->dwFlags;
        siW.wShowWindow = startupInfo->wShowWindow;
        siW.cbReserved2 = startupInfo->cbReserved2;
        siW.lpReserved2 = startupInfo->lpReserved2;
        siW.hStdInput = startupInfo->hStdInput;
        siW.hStdOutput = startupInfo->hStdOutput;
        siW.hStdError = startupInfo->hStdError;
        if (startupInfo->lpDesktop) {
            desktop = widen(startupInfo->lpDesktop);
            siW.lpDesktop = const_cast<LPWSTR>(desktop.c_str());
        }
        if (startupInfo->lpTitle) {
            title = widen(startupInfo->lpTitle);
            siW.lpTitle = const_cast<LPWSTR>(title.c_str());
        }
    }

    const BOOL ok = DetourCreateProcessW(applicationName ? appW.c_str() : nullptr,
                                         commandLine ? &cmdW[0] : nullptr, processAttr, threadAttr,
                                         inheritHandles, creationFlags, environment,
                                         currentDirectory ? cwdW.c_str() : nullptr,
                                         startupInfo ? &siW : nullptr, processInfo);
    return ok;
}

// ---------------------------------------------------------------- 安装/卸载
bool ResolveProxyAddress() {
    const auto& config = Core::Config::Instance();
    if (!config.Enabled()) return false;
    if (IsIpLiteral(config.proxy.host)) {
        g_proxyIpV4 = config.proxy.host;
        return true;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    if (getaddrinfo(config.proxy.host.c_str(), nullptr, &hints, &result) != 0 || !result) {
        if (result) freeaddrinfo(result);
        Core::Logger::Error("代理服务器地址解析失败: " + config.proxy.host);
        return false;
    }
    char buffer[INET_ADDRSTRLEN] = {0};
    auto* addr = reinterpret_cast<sockaddr_in*>(result->ai_addr);
    if (inet_ntop(AF_INET, &addr->sin_addr, buffer, sizeof(buffer))) g_proxyIpV4 = buffer;
    freeaddrinfo(result);
    return !g_proxyIpV4.empty();
}

void LogConfigSummary() {
    const auto& config = Core::Config::Instance();
    Core::Logger::Info("---- DSH-Proxy 运行参数 ----");
    Core::Logger::Info("代理: " + config.proxy.type + " " + config.proxy.host + ":" +
                       std::to_string(config.proxy.port) +
                       (config.proxy.HasCredentials() ? "（带认证）" : "（无认证）"));
    Core::Logger::Info("解析后代理地址: " + (g_proxyIpV4.empty() ? std::string("(未解析)") : g_proxyIpV4));
    Core::Logger::Info("FakeIP: " + std::string(config.fakeIp.enabled ? "开" : "关") + ", " + config.fakeIp.cidr);
    Core::Logger::Info("子进程注入: " + std::string(config.childInjection ? "开" : "关"));
    Core::Logger::Info("----------------------------");
}

bool CreateHookChecked(const wchar_t* moduleName, const char* procName, LPVOID detour, LPVOID* original) {
    const MH_STATUS status = MH_CreateHookApi(moduleName, procName, detour, original);
    if (status != MH_OK) {
        Core::Logger::Warn("Hook " + std::string(procName) + " 失败, 状态=" + std::to_string(status));
        return false;
    }
    return true;
}

}  // namespace

bool Install() {
    auto& config = Core::Config::Instance();
    if (g_installed) return true;
    if (!config.Enabled()) {
        Core::Logger::Warn("代理未启用（proxy.port=0 或 host 为空），本进程保持 BYPASS");
        return false;
    }

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    g_dllPath = Inject::GetCurrentModulePathW();
    g_enableChildInjection = config.childInjection;

    ResolveProxyAddress();
    LogConfigSummary();

    if (MH_Initialize() != MH_OK) {
        Core::Logger::Error("MinHook 初始化失败，代理不可用");
        return false;
    }

    if (g_enableNetwork) {
        CreateHookChecked(L"ws2_32.dll", "socket", reinterpret_cast<LPVOID>(DetourSocket),
                          reinterpret_cast<LPVOID*>(&fpSocket));
        CreateHookChecked(L"ws2_32.dll", "WSASocketA", reinterpret_cast<LPVOID>(DetourWSASocketA),
                          reinterpret_cast<LPVOID*>(&fpWSASocketA));
        CreateHookChecked(L"ws2_32.dll", "WSASocketW", reinterpret_cast<LPVOID>(DetourWSASocketW),
                          reinterpret_cast<LPVOID*>(&fpWSASocketW));
        CreateHookChecked(L"ws2_32.dll", "connect", reinterpret_cast<LPVOID>(DetourConnect),
                          reinterpret_cast<LPVOID*>(&fpConnect));
        CreateHookChecked(L"ws2_32.dll", "WSAConnect", reinterpret_cast<LPVOID>(DetourWSAConnect),
                          reinterpret_cast<LPVOID*>(&fpWSAConnect));
        CreateHookChecked(L"ws2_32.dll", "closesocket", reinterpret_cast<LPVOID>(DetourCloseSocket),
                          reinterpret_cast<LPVOID*>(&fpCloseSocket));
        CreateHookChecked(L"ws2_32.dll", "getaddrinfo", reinterpret_cast<LPVOID>(DetourGetAddrInfo),
                          reinterpret_cast<LPVOID*>(&fpGetAddrInfo));
        CreateHookChecked(L"ws2_32.dll", "GetAddrInfoW", reinterpret_cast<LPVOID>(DetourGetAddrInfoW),
                          reinterpret_cast<LPVOID*>(&fpGetAddrInfoW));
        CreateHookChecked(L"ws2_32.dll", "GetAddrInfoExW", reinterpret_cast<LPVOID>(DetourGetAddrInfoExW),
                          reinterpret_cast<LPVOID*>(&fpGetAddrInfoExW));
        CreateHookChecked(L"ws2_32.dll", "gethostbyname", reinterpret_cast<LPVOID>(DetourGetHostByName),
                          reinterpret_cast<LPVOID*>(&fpGetHostByName));
    }

    CreateHookChecked(L"kernel32.dll", "CreateProcessW", reinterpret_cast<LPVOID>(DetourCreateProcessW),
                      reinterpret_cast<LPVOID*>(&fpCreateProcessW));
    CreateHookChecked(L"kernel32.dll", "CreateProcessA", reinterpret_cast<LPVOID>(DetourCreateProcessA),
                      reinterpret_cast<LPVOID*>(&fpCreateProcessA));

    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        Core::Logger::Error("启用 Hook 失败，代理不可用");
        return false;
    }

    g_installed = true;
    Core::Logger::Info("Hook 安装完成");
    return true;
}

void Uninstall() {
    if (!g_installed) return;
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    g_installed = false;
}

// 供 dllmain 在需要时关闭网络钩子（例如只做子进程注入的 NetworkService 场景）
void SetNetworkEnabled(bool enabled) { g_enableNetwork = enabled; }

}  // namespace Hooks
