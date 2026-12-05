// DSH-Proxy - FakeIP
// 用一个保留网段（默认 198.18.0.0/15）承载“域名 -> 虚拟 IP”，让应用在 connect()
// 阶段还能拿回原始域名，从而把域名交给代理端解析（远端 DNS，免污染）。
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <string>
#include <unordered_map>
#include <mutex>
#include <vector>
#include <cstring>
#include <cstdint>
#include <charconv>
#include <cctype>

#include "../core/Config.hpp"
#include "../core/Logger.hpp"

namespace Network {

class FakeIP {
public:
    static FakeIP& Instance() {
        static FakeIP instance;
        instance.EnsureInitialized();
        return instance;
    }

    bool IsFakeIP(uint32_t ipNetworkOrder) {
        EnsureInitialized();
        std::lock_guard<std::mutex> lock(m_mtx);
        const uint32_t ip = ntohl(ipNetworkOrder);
        return m_networkSize > 0 && (ip & m_mask) == m_baseIp;
    }

    // 为域名分配虚拟 IP，返回网络字节序；失败返回 0
    uint32_t Alloc(const std::string& domain) {
        EnsureInitialized();
        std::lock_guard<std::mutex> lock(m_mtx);

        auto existing = m_domainToIp.find(domain);
        if (existing != m_domainToIp.end()) return htonl(existing->second);

        if (m_networkSize <= 2) {
            Core::Logger::Warn("FakeIP: 地址池过小，无法分配 (networkSize=" + std::to_string(m_networkSize) + ")");
            return 0;
        }

        const uint32_t offset = m_cursor++;
        if (m_cursor >= m_networkSize - 1) m_cursor = 1;

        const uint32_t newIp = m_baseIp | offset;
        auto stale = m_ipToDomain.find(newIp);
        if (stale != m_ipToDomain.end()) {
            m_domainToIp.erase(stale->second);
            m_ipToDomain.erase(stale);
        }

        m_ipToDomain[newIp] = domain;
        m_domainToIp[domain] = newIp;
        shared_put(newIp, domain);

        if (Core::Logger::IsEnabled(Core::LogLevel::Debug)) {
            Core::Logger::Debug("FakeIP: " + domain + " -> " + IpToString(htonl(newIp)));
        }
        return htonl(newIp);
    }

    // 虚拟 IP -> 域名；未命中返回空串
    std::string GetDomain(uint32_t ipNetworkOrder) {
        EnsureInitialized();
        std::lock_guard<std::mutex> lock(m_mtx);
        const uint32_t ip = ntohl(ipNetworkOrder);

        auto it = m_ipToDomain.find(ip);
        if (it != m_ipToDomain.end()) return it->second;

        const std::string shared = shared_get(ip);
        if (!shared.empty()) {
            m_ipToDomain[ip] = shared;
            m_domainToIp[shared] = ip;
            return shared;
        }
        return std::string();
    }

    static std::string IpToString(uint32_t ipNetworkOrder) {
        char buffer[INET_ADDRSTRLEN] = {0};
        in_addr addr{};
        addr.s_addr = ipNetworkOrder;
        if (inet_ntop(AF_INET, &addr, buffer, sizeof(buffer))) return std::string(buffer);
        return std::string();
    }

private:
    FakeIP() = default;

    // ---- 跨进程共享映射：Electron 的 DNS 解析与 connect 常常不在同一进程 ----
    static constexpr uint32_t kSharedMagic = 0x44535058;  // "DSPX"
    static constexpr uint32_t kSharedCapacity = 2048;
    static constexpr size_t kSharedDomainMax = 255;

    struct SharedEntry {
        uint32_t ip = 0;
        uint64_t tick = 0;
        char domain[kSharedDomainMax + 1] = {0};
    };

    struct SharedTable {
        uint32_t magic = 0;
        uint32_t capacity = 0;
        uint32_t cursor = 0;
        uint32_t reserved = 0;
        SharedEntry entries[kSharedCapacity];
    };

    void EnsureInitialized() {
        std::call_once(m_initOnce, [this]() {
            std::lock_guard<std::mutex> lock(m_mtx);
            std::string cidr = Core::Config::Instance().fakeIp.cidr;
            if (cidr.empty()) cidr = "198.18.0.0/15";
            if (!parseCidr(cidr, m_baseIp, m_mask)) {
                Core::Logger::Error("FakeIP: CIDR 解析失败 (" + cidr + ")，回退 198.18.0.0/15");
                parseCidr("198.18.0.0/15", m_baseIp, m_mask);
            }
            m_networkSize = ~m_mask + 1;
            m_cursor = 1;
            Core::Logger::Info("FakeIP: CIDR=" + cidr + ", 容量=" + std::to_string(m_networkSize));
        });
    }

    static bool parseCidr(const std::string& cidr, uint32_t& outBase, uint32_t& outMask) {
        const size_t slash = cidr.find('/');
        if (slash == std::string::npos) return false;
        const std::string ipPart = cidr.substr(0, slash);
        const std::string bitsPart = cidr.substr(slash + 1);

        uint32_t bits = 0;
        auto rc = std::from_chars(bitsPart.data(), bitsPart.data() + bitsPart.size(), bits, 10);
        if (rc.ec != std::errc() || bits > 32) return false;

        in_addr addr{};
        if (inet_pton(AF_INET, ipPart.c_str(), &addr) != 1) return false;

        outMask = (bits == 0) ? 0 : (0xFFFFFFFFu << (32 - bits));
        outBase = ntohl(addr.s_addr) & outMask;
        return true;
    }

    bool lockShared() {
        if (!m_sharedMutex) return false;
        const DWORD wait = WaitForSingleObject(m_sharedMutex, 200);
        return wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
    }

    void unlockShared() {
        if (m_sharedMutex) ReleaseMutex(m_sharedMutex);
    }

    void ensureShared() {
        std::call_once(m_sharedOnce, [this]() {
            m_sharedMutex = CreateMutexA(nullptr, FALSE, "Local\\DshProxy_FakeIP_Mutex");
            m_sharedMap = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                             static_cast<DWORD>(sizeof(SharedTable)),
                                             "Local\\DshProxy_FakeIP_Map");
            if (!m_sharedMap) return;
            const DWORD createErr = GetLastError();
            m_shared = static_cast<SharedTable*>(MapViewOfFile(m_sharedMap, FILE_MAP_ALL_ACCESS, 0, 0,
                                                               sizeof(SharedTable)));
            if (!m_shared) {
                CloseHandle(m_sharedMap);
                m_sharedMap = nullptr;
                return;
            }
            const bool needInit = (createErr != ERROR_ALREADY_EXISTS) || (m_shared->magic != kSharedMagic);
            if (needInit) {
                if (!lockShared()) return;
                std::memset(m_shared, 0, sizeof(SharedTable));
                m_shared->magic = kSharedMagic;
                m_shared->capacity = kSharedCapacity;
                unlockShared();
            }
        });
    }

    void shared_put(uint32_t ipHostOrder, const std::string& domain) {
        if (domain.empty()) return;
        ensureShared();
        if (!m_shared || !lockShared()) return;
        const uint32_t index = m_shared->cursor++ % kSharedCapacity;
        SharedEntry& entry = m_shared->entries[index];
        entry.ip = ipHostOrder;
        entry.tick = GetTickCount64();
        std::memset(entry.domain, 0, sizeof(entry.domain));
        const size_t n = domain.size() < kSharedDomainMax ? domain.size() : kSharedDomainMax;
        if (n > 0) std::memcpy(entry.domain, domain.data(), n);
        unlockShared();
    }

    std::string shared_get(uint32_t ipHostOrder) {
        ensureShared();
        if (!m_shared || !lockShared()) return std::string();
        const SharedEntry* best = nullptr;
        uint64_t bestTick = 0;
        for (uint32_t i = 0; i < kSharedCapacity; ++i) {
            const SharedEntry& entry = m_shared->entries[i];
            if (entry.ip == ipHostOrder && entry.domain[0] != '\0' && entry.tick >= bestTick) {
                bestTick = entry.tick;
                best = &entry;
            }
        }
        const std::string result = best ? std::string(best->domain) : std::string();
        unlockShared();
        return result;
    }

    std::unordered_map<uint32_t, std::string> m_ipToDomain;
    std::unordered_map<std::string, uint32_t> m_domainToIp;
    std::mutex m_mtx;
    std::once_flag m_initOnce;
    std::once_flag m_sharedOnce;

    uint32_t m_baseIp = 0;
    uint32_t m_mask = 0;
    uint32_t m_networkSize = 0;
    uint32_t m_cursor = 1;

    HANDLE m_sharedMap = nullptr;
    HANDLE m_sharedMutex = nullptr;
    SharedTable* m_shared = nullptr;
};

}  // namespace Network
