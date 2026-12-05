// DSH-Proxy - HTTP 代理（CONNECT 隧道，支持 Basic 认证）
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <string>
#include <cstdint>

#include "../core/Config.hpp"
#include "../core/Logger.hpp"
#include "SocketIo.hpp"

namespace Network {

class HttpConnectClient {
public:
    // 在已连上 HTTP 代理的 socket 上建立 CONNECT 隧道
    static bool Handshake(SOCKET s, const std::string& targetHost, uint16_t targetPort, int budgetMs) {
        const auto& config = Core::Config::Instance();
        const int sendTimeout = config.timeout.send_ms > 0 ? config.timeout.send_ms : 8000;
        const int recvTimeout = config.timeout.recv_ms > 0 ? config.timeout.recv_ms : 8000;
        (void)budgetMs;

        std::string hostHeader = targetHost;
        if (targetHost.find(':') != std::string::npos && targetHost.find('[') == std::string::npos) {
            hostHeader = "[" + targetHost + "]";  // IPv6 字面量
        }

        std::string request;
        request += "CONNECT " + hostHeader + ":" + std::to_string(targetPort) + " HTTP/1.1\r\n";
        request += "Host: " + hostHeader + ":" + std::to_string(targetPort) + "\r\n";
        request += "Proxy-Connection: keep-alive\r\n";
        if (config.proxy.HasCredentials()) {
            const std::string raw = config.proxy.username + ":" + config.proxy.password;
            request += "Proxy-Authorization: Basic " + Base64(raw) + "\r\n";
        }
        request += "\r\n";

        if (!SocketIo::SendAll(s, request.c_str(), static_cast<int>(request.size()), sendTimeout)) {
            Core::Logger::Error("HTTP: 发送 CONNECT 失败, err=" + std::to_string(WSAGetLastError()));
            return false;
        }

        // 读取响应头（逐字节，避免多读走隧道内的数据）
        std::string response;
        char ch = 0;
        while (response.size() < 8192) {
            if (!SocketIo::RecvExact(s, reinterpret_cast<uint8_t*>(&ch), 1, recvTimeout)) {
                Core::Logger::Error("HTTP: 读取 CONNECT 响应失败, err=" + std::to_string(WSAGetLastError()));
                return false;
            }
            response.push_back(ch);
            const size_t n = response.size();
            if (n >= 4 && response.compare(n - 4, 4, "\r\n\r\n") == 0) break;
        }

        const size_t sp1 = response.find(' ');
        if (sp1 == std::string::npos || response.size() < sp1 + 4) {
            Core::Logger::Error("HTTP: 响应格式异常");
            return false;
        }
        const int status = std::atoi(response.c_str() + sp1 + 1);
        if (status != 200) {
            Core::Logger::Error("HTTP: 代理拒绝 CONNECT, status=" + std::to_string(status) +
                                (status == 407 ? "（代理需要认证：请配置 proxy.username/password）" : "") +
                                ", 目标=" + targetHost + ":" + std::to_string(targetPort));
            WSASetLastError(WSAECONNREFUSED);
            return false;
        }
        return true;
    }

private:
    static std::string Base64(const std::string& input) {
        static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        int value = 0;
        int bits = -6;
        for (unsigned char c : input) {
            value = (value << 8) | c;
            bits += 8;
            while (bits >= 0) {
                out.push_back(table[(value >> bits) & 0x3F]);
                bits -= 6;
            }
        }
        if (bits > -6) out.push_back(table[((value << 8) >> (bits + 8)) & 0x3F]);
        while (out.size() % 4) out.push_back('=');
        return out;
    }
};

}  // namespace Network
