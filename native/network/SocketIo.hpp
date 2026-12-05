// DSH-Proxy - Socket IO helpers
// 面向“在应用自己的 socket 上完成代理握手”的场景：必须同时兼容阻塞与非阻塞套接字。
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <chrono>
#include <cstdint>

namespace Network {
namespace SocketIo {

using SteadyClock = std::chrono::steady_clock;

inline int WaitReady(SOCKET s, bool forWrite, int timeoutMs) {
    if (timeoutMs <= 0) timeoutMs = 1;
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    const int rc = forWrite ? select(0, nullptr, &set, nullptr, &tv) : select(0, &set, nullptr, nullptr, &tv);
    if (rc <= 0) {
        if (rc == 0) WSASetLastError(WSAETIMEDOUT);
        return rc;
    }
    return 1;
}

// 等待非阻塞 connect 完成；成功返回 true
inline bool WaitConnect(SOCKET s, int timeoutMs) {
    if (WaitReady(s, true, timeoutMs) != 1) return false;
    int error = 0;
    int len = sizeof(error);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &len) != 0) return false;
    if (error != 0) {
        WSASetLastError(error);
        return false;
    }
    return true;
}

inline bool SendAll(SOCKET s, const char* data, int length, int timeoutMs) {
    auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : 5000);
    int sent = 0;
    while (sent < length) {
        const int remaining = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   deadline - SteadyClock::now()).count());
        if (remaining <= 0) {
            WSASetLastError(WSAETIMEDOUT);
            return false;
        }
        const int n = send(s, data + sent, length - sent, 0);
        if (n > 0) {
            sent += n;
            continue;
        }
        const int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK) {
            if (WaitReady(s, true, remaining) != 1) return false;
            continue;
        }
        if (err == WSAEINTR) continue;
        return false;
    }
    return true;
}

inline bool RecvExact(SOCKET s, uint8_t* buffer, int length, int timeoutMs) {
    auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : 5000);
    int received = 0;
    while (received < length) {
        const int remaining = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   deadline - SteadyClock::now()).count());
        if (remaining <= 0) {
            WSASetLastError(WSAETIMEDOUT);
            return false;
        }
        const int n = recv(s, reinterpret_cast<char*>(buffer + received), length - received, 0);
        if (n > 0) {
            received += n;
            continue;
        }
        if (n == 0) {
            WSASetLastError(WSAECONNRESET);
            return false;
        }
        const int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK) {
            if (WaitReady(s, false, remaining) != 1) return false;
            continue;
        }
        if (err == WSAEINTR) continue;
        return false;
    }
    return true;
}

}  // namespace SocketIo
}  // namespace Network
