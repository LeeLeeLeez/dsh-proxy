// DSH-Proxy - SOCKS5 客户端（RFC 1928 + RFC 1929 用户名密码认证）
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <string>
#include <vector>
#include <cstdint>

#include "../core/Config.hpp"
#include "../core/Logger.hpp"
#include "SocketIo.hpp"

namespace Network {

class Socks5Client {
public:
    // 在已经连上代理服务器的 socket 上完成 SOCKS5 握手，并请求 CONNECT 到 targetHost:targetPort
    static bool Handshake(SOCKET s, const std::string& targetHost, uint16_t targetPort, int budgetMs) {
        const auto& config = Core::Config::Instance();
        const int sendTimeout = config.timeout.send_ms > 0 ? config.timeout.send_ms : 8000;
        const int recvTimeout = config.timeout.recv_ms > 0 ? config.timeout.recv_ms : 8000;
        (void)budgetMs;

        if (targetHost.empty()) {
            WSASetLastError(WSAEINVAL);
            return false;
        }

        // 1) 方法协商
        std::vector<uint8_t> greeting;
        greeting.push_back(0x05);
        const bool hasAuth = config.proxy.HasCredentials();
        greeting.push_back(hasAuth ? 0x02 : 0x01);
        greeting.push_back(0x00);
        if (hasAuth) greeting.push_back(0x02);

        if (!SocketIo::SendAll(s, reinterpret_cast<const char*>(greeting.data()),
                               static_cast<int>(greeting.size()), sendTimeout)) {
            Core::Logger::Error("SOCKS5: 发送方法协商失败, err=" + std::to_string(WSAGetLastError()));
            return false;
        }

        uint8_t method[2] = {0, 0};
        if (!SocketIo::RecvExact(s, method, 2, recvTimeout)) {
            const int err = WSAGetLastError();
            Core::Logger::Error("SOCKS5: 读取方法响应失败, err=" + std::to_string(err) +
                                (err == WSAETIMEDOUT || err == WSAECONNRESET
                                     ? "（该端口可能不是 SOCKS5，请确认 proxy.type/port；Clash 的混合端口通常同时支持 SOCKS5）"
                                     : ""));
            return false;
        }
        if (method[0] != 0x05) {
            Core::Logger::Error("SOCKS5: 响应版本异常 (" + std::to_string(method[0]) +
                                ")，目标端口看起来不是 SOCKS5 代理");
            return false;
        }

        // 2) 用户名密码子协商
        if (method[1] == 0x02) {
            if (!hasAuth) {
                Core::Logger::Error("SOCKS5: 代理要求认证，但配置中没有 username/password");
                return false;
            }
            if (config.proxy.username.size() > 255 || config.proxy.password.size() > 255) {
                Core::Logger::Error("SOCKS5: 用户名或密码超过 255 字节");
                return false;
            }
            std::vector<uint8_t> auth;
            auth.push_back(0x01);
            auth.push_back(static_cast<uint8_t>(config.proxy.username.size()));
            auth.insert(auth.end(), config.proxy.username.begin(), config.proxy.username.end());
            auth.push_back(static_cast<uint8_t>(config.proxy.password.size()));
            auth.insert(auth.end(), config.proxy.password.begin(), config.proxy.password.end());

            if (!SocketIo::SendAll(s, reinterpret_cast<const char*>(auth.data()), static_cast<int>(auth.size()),
                                   sendTimeout)) {
                Core::Logger::Error("SOCKS5: 发送认证请求失败, err=" + std::to_string(WSAGetLastError()));
                return false;
            }
            uint8_t authResp[2] = {0, 0};
            if (!SocketIo::RecvExact(s, authResp, 2, recvTimeout)) {
                Core::Logger::Error("SOCKS5: 读取认证结果失败, err=" + std::to_string(WSAGetLastError()));
                return false;
            }
            if (authResp[1] != 0x00) {
                Core::Logger::Error("SOCKS5: 用户名或密码错误 (status=" + std::to_string(authResp[1]) + ")");
                return false;
            }
        } else if (method[1] != 0x00) {
            Core::Logger::Error("SOCKS5: 不支持的认证方式 (" + std::to_string(method[1]) + ")");
            return false;
        }

        // 3) CONNECT 请求
        std::vector<uint8_t> request;
        request.push_back(0x05);
        request.push_back(0x01);
        request.push_back(0x00);

        in_addr v4{};
        in6_addr v6{};
        uint8_t atyp = 0x03;
        if (inet_pton(AF_INET, targetHost.c_str(), &v4) == 1) {
            atyp = 0x01;
            request.push_back(atyp);
            const uint8_t* raw = reinterpret_cast<const uint8_t*>(&v4.s_addr);
            request.insert(request.end(), raw, raw + 4);
        } else if (inet_pton(AF_INET6, targetHost.c_str(), &v6) == 1) {
            atyp = 0x04;
            request.push_back(atyp);
            const uint8_t* raw = reinterpret_cast<const uint8_t*>(&v6);
            request.insert(request.end(), raw, raw + 16);
        } else {
            if (targetHost.size() > 255) {
                Core::Logger::Error("SOCKS5: 域名过长");
                WSASetLastError(WSAEINVAL);
                return false;
            }
            atyp = 0x03;
            request.push_back(atyp);
            request.push_back(static_cast<uint8_t>(targetHost.size()));
            request.insert(request.end(), targetHost.begin(), targetHost.end());
        }
        request.push_back(static_cast<uint8_t>((targetPort >> 8) & 0xFF));
        request.push_back(static_cast<uint8_t>(targetPort & 0xFF));

        if (!SocketIo::SendAll(s, reinterpret_cast<const char*>(request.data()), static_cast<int>(request.size()),
                               sendTimeout)) {
            Core::Logger::Error("SOCKS5: 发送 CONNECT 失败, err=" + std::to_string(WSAGetLastError()) +
                                ", 目标=" + targetHost + ":" + std::to_string(targetPort));
            return false;
        }

        uint8_t header[4] = {0, 0, 0, 0};
        if (!SocketIo::RecvExact(s, header, 4, recvTimeout)) {
            Core::Logger::Error("SOCKS5: 读取 CONNECT 响应头失败, err=" + std::to_string(WSAGetLastError()) +
                                ", 目标=" + targetHost + ":" + std::to_string(targetPort));
            return false;
        }
        if (header[0] != 0x05 || header[1] != 0x00) {
            Core::Logger::Error("SOCKS5: 代理拒绝 CONNECT (REP=" + std::to_string(header[1]) + " " +
                                ReplyText(header[1]) + "), 目标=" + targetHost + ":" +
                                std::to_string(targetPort));
            WSASetLastError(WSAECONNREFUSED);
            return false;
        }

        // 4) 丢弃 BND.ADDR + BND.PORT
        const uint8_t atypResp = header[3];
        int addrLen = 0;
        if (atypResp == 0x01) {
            addrLen = 4;
        } else if (atypResp == 0x04) {
            addrLen = 16;
        } else if (atypResp == 0x03) {
            uint8_t lenByte = 0;
            if (!SocketIo::RecvExact(s, &lenByte, 1, recvTimeout)) return false;
            addrLen = lenByte;
        } else {
            Core::Logger::Error("SOCKS5: 未知 BND.ATYP=" + std::to_string(atypResp));
            return false;
        }
        if (addrLen > 0) {
            std::vector<uint8_t> trash(static_cast<size_t>(addrLen));
            if (!SocketIo::RecvExact(s, trash.data(), addrLen, recvTimeout)) return false;
        }
        uint8_t portBuf[2] = {0, 0};
        if (!SocketIo::RecvExact(s, portBuf, 2, recvTimeout)) return false;

        return true;
    }

private:
    static const char* ReplyText(uint8_t rep) {
        switch (rep) {
            case 0x01: return "通用失败";
            case 0x02: return "规则不允许";
            case 0x03: return "网络不可达";
            case 0x04: return "主机不可达";
            case 0x05: return "连接被拒绝";
            case 0x06: return "TTL 过期";
            case 0x07: return "不支持的命令";
            case 0x08: return "不支持的地址类型";
            default: return "未知错误";
        }
    }
};

}  // namespace Network
