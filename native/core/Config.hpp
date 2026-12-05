// DSH-Proxy - 配置
// 单一 JSON 配置文件，DLL 与 launcher 共用。查找顺序：
//   1) 环境变量 DSH_PROXY_CONFIG 指定的路径
//   2) 模块（DLL/EXE）所在目录下的 dsh_proxy.json
//   3) %LOCALAPPDATA%\dsh_proxy\dsh_proxy.json
#pragma once

#include <windows.h>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <cstdint>
#include <algorithm>
#include <cctype>

#include "../../third_party/nlohmann/json.hpp"
#include "Logger.hpp"

namespace Core {

struct ProxyConfig {
    std::string type = "socks5";      // socks5 | http
    std::string host = "127.0.0.1";
    int port = 7892;
    std::string username;
    std::string password;

    bool HasCredentials() const { return !username.empty() || !password.empty(); }
    bool IsValid() const { return port > 0 && port <= 65535 && !host.empty(); }
};

struct FakeIpConfig {
    bool enabled = true;
    std::string cidr = "198.18.0.0/15";
};

struct TimeoutConfig {
    int connect_ms = 8000;
    int send_ms = 8000;
    int recv_ms = 8000;
};

// 分流规则：默认全部 TCP 走代理，只对明确应该直连的目标放行。
struct RulesConfig {
    bool bypass_private = true;                 // 局域网/私有地址直连
    bool block_udp = false;                     // true: 阻断 UDP（QUIC 会被迫回退 TCP）
    std::vector<uint16_t> direct_ports;          // 直连端口，如 [53, 22]
    std::vector<uint16_t> proxy_ports;           // 非空时：只有这些端口走代理
    std::vector<std::string> direct_domains;     // 后缀匹配直连，如 ".local"、"corp.example.com"
    std::vector<std::string> proxy_domains;      // 非空时：只有匹配的域名走代理

    bool IsPortProxied(uint16_t port) const {
        if (std::find(direct_ports.begin(), direct_ports.end(), port) != direct_ports.end()) return false;
        if (!proxy_ports.empty()) {
            return std::find(proxy_ports.begin(), proxy_ports.end(), port) != proxy_ports.end();
        }
        return true;
    }

    // host 为域名或 IP 字面量（此时 isIp=true）
    bool IsHostProxied(const std::string& host, bool isIp) const {
        if (isIp) return true;  // IP 直连由私有网段/端口规则决定，见 ShouldBypassIp()
        std::string lower = ToLower(host);
        for (const auto& suffix : direct_domains) {
            std::string s = ToLower(suffix);
            if (s.empty()) continue;
            if (lower.size() >= s.size() && lower.compare(lower.size() - s.size(), s.size(), s) == 0) {
                return false;
            }
        }
        if (!proxy_domains.empty()) {
            for (const auto& suffix : proxy_domains) {
                std::string s = ToLower(suffix);
                if (s.empty()) continue;
                if (lower.size() >= s.size() && lower.compare(lower.size() - s.size(), s.size(), s) == 0) {
                    return true;
                }
            }
            return false;
        }
        return true;
    }

    static std::string ToLower(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return value;
    }
};

class Config {
public:
    ProxyConfig proxy;
    FakeIpConfig fakeIp;
    TimeoutConfig timeout;
    RulesConfig rules;

    std::string logLevel = "info";
    std::string logDir;

    bool childInjection = true;
    std::vector<std::string> childTargets;  // 额外需要注入的子进程名（不含 .exe 亦可）

    bool chromiumProxySwitch = true;        // 给 Chromium 层追加 --proxy-server

    std::string appPath;                    // launcher 启动的目标 EXE
    std::vector<std::string> appArgs;       // 额外启动参数

    std::string loadedFrom;                 // 实际读取到的配置文件路径（排障用）

    static Config& Instance() {
        static Config instance;
        return instance;
    }

    // 依次尝试多个位置；返回是否读取成功
    bool Load(const std::string& explicitPath = std::string()) {
        std::vector<std::string> candidates;
        if (!explicitPath.empty()) {
            candidates.push_back(explicitPath);
        } else {
            char env[MAX_PATH] = {0};
            const DWORD envLen = GetEnvironmentVariableA("DSH_PROXY_CONFIG", env, MAX_PATH);
            if (envLen > 0 && envLen < MAX_PATH) candidates.push_back(env);

            const std::string moduleDir = GetModuleDirectory();
            if (!moduleDir.empty()) candidates.push_back(moduleDir + "\\dsh_proxy.json");

            char localAppData[MAX_PATH] = {0};
            const DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", localAppData, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                candidates.push_back(std::string(localAppData) + "\\dsh_proxy\\dsh_proxy.json");
            }
        }

        for (const auto& path : candidates) {
            if (LoadFromFile(path)) return true;
        }

        Core::Logger::Error("未找到可用的配置文件，已尝试：");
        for (const auto& path : candidates) Core::Logger::Error("  - " + path);
        return false;
    }

    bool LoadFromFile(const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in.is_open()) return false;

        std::stringstream buffer;
        buffer << in.rdbuf();
        std::string text = buffer.str();
        // 容忍 UTF-8 BOM
        if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
            text.erase(0, 3);
        }

        try {
            const auto root = nlohmann::json::parse(text);
            Apply(root);
            loadedFrom = path;
            Core::Logger::SetLevel(Logger::ParseLevel(logLevel));
            if (!logDir.empty()) Core::Logger::SetLogDirectory(logDir);
            Core::Logger::Info("配置已加载: " + path);
            return true;
        } catch (const std::exception& ex) {
            Core::Logger::Error("配置文件解析失败: " + path + ", " + ex.what());
            return false;
        }
    }

    bool Enabled() const { return proxy.IsValid(); }

    // 模块所在目录（DLL 或 EXE）
    static std::string GetModuleDirectory() {
        char path[MAX_PATH] = {0};
        HMODULE module = nullptr;
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCSTR>(&ModuleAnchor), &module)) {
            return std::string();
        }
        if (GetModuleFileNameA(module, path, MAX_PATH) == 0) return std::string();
        std::string full(path);
        const size_t pos = full.find_last_of("\\/");
        return pos == std::string::npos ? std::string() : full.substr(0, pos);
    }

private:
    // 仅用作 GetModuleHandleExA(FROM_ADDRESS) 的模块定位锚点：
    // DLL 中指向 DLL 模块，静态链接进 EXE 时指向 EXE 模块。
    static void ModuleAnchor() {}

    void Apply(const nlohmann::json& root) {
        auto get_bool = [](const nlohmann::json& node, const char* key, bool fallback) {
            if (node.contains(key) && node[key].is_boolean()) return node[key].get<bool>();
            return fallback;
        };
        auto get_int = [](const nlohmann::json& node, const char* key, int fallback) {
            if (node.contains(key) && node[key].is_number_integer()) return node[key].get<int>();
            return fallback;
        };
        auto get_str = [](const nlohmann::json& node, const char* key, const std::string& fallback) {
            if (node.contains(key) && node[key].is_string()) return node[key].get<std::string>();
            return fallback;
        };

        if (root.contains("proxy") && root["proxy"].is_object()) {
            const auto& p = root["proxy"];
            proxy.type = RulesConfig::ToLower(get_str(p, "type", proxy.type));
            proxy.host = get_str(p, "host", proxy.host);
            proxy.port = get_int(p, "port", proxy.port);
            proxy.username = get_str(p, "username", proxy.username);
            proxy.password = get_str(p, "password", proxy.password);
        }

        if (root.contains("fake_ip") && root["fake_ip"].is_object()) {
            const auto& f = root["fake_ip"];
            fakeIp.enabled = get_bool(f, "enabled", fakeIp.enabled);
            fakeIp.cidr = get_str(f, "cidr", fakeIp.cidr);
        }

        if (root.contains("timeouts") && root["timeouts"].is_object()) {
            const auto& t = root["timeouts"];
            timeout.connect_ms = get_int(t, "connect_ms", timeout.connect_ms);
            timeout.send_ms = get_int(t, "send_ms", timeout.send_ms);
            timeout.recv_ms = get_int(t, "recv_ms", timeout.recv_ms);
        }

        if (root.contains("rules") && root["rules"].is_object()) {
            const auto& r = root["rules"];
            rules.bypass_private = get_bool(r, "bypass_private", rules.bypass_private);
            rules.block_udp = get_bool(r, "block_udp", rules.block_udp);
            rules.direct_ports.clear();
            if (r.contains("direct_ports") && r["direct_ports"].is_array()) {
                for (const auto& item : r["direct_ports"]) {
                    if (item.is_number_integer()) rules.direct_ports.push_back(static_cast<uint16_t>(item.get<int>()));
                }
            }
            rules.proxy_ports.clear();
            if (r.contains("proxy_ports") && r["proxy_ports"].is_array()) {
                for (const auto& item : r["proxy_ports"]) {
                    if (item.is_number_integer()) rules.proxy_ports.push_back(static_cast<uint16_t>(item.get<int>()));
                }
            }
            rules.direct_domains.clear();
            if (r.contains("direct_domains") && r["direct_domains"].is_array()) {
                for (const auto& item : r["direct_domains"]) {
                    if (item.is_string()) rules.direct_domains.push_back(item.get<std::string>());
                }
            }
            rules.proxy_domains.clear();
            if (r.contains("proxy_domains") && r["proxy_domains"].is_array()) {
                for (const auto& item : r["proxy_domains"]) {
                    if (item.is_string()) rules.proxy_domains.push_back(item.get<std::string>());
                }
            }
        }

        logLevel = get_str(root, "log_level", logLevel);
        if (root.contains("log") && root["log"].is_object()) {
            logDir = get_str(root["log"], "dir", logDir);
            logLevel = get_str(root["log"], "level", logLevel);
        }

        if (root.contains("child_injection") && root["child_injection"].is_object()) {
            const auto& c = root["child_injection"];
            childInjection = get_bool(c, "enabled", childInjection);
            childTargets.clear();
            if (c.contains("processes") && c["processes"].is_array()) {
                for (const auto& item : c["processes"]) {
                    if (item.is_string()) childTargets.push_back(RulesConfig::ToLower(item.get<std::string>()));
                }
            }
        }

        if (root.contains("chromium") && root["chromium"].is_object()) {
            chromiumProxySwitch = get_bool(root["chromium"], "append_proxy_switch", chromiumProxySwitch);
        }

        if (root.contains("app") && root["app"].is_object()) {
            const auto& a = root["app"];
            appPath = get_str(a, "path", appPath);
            appArgs.clear();
            if (a.contains("args") && a["args"].is_array()) {
                for (const auto& item : a["args"]) {
                    if (item.is_string()) appArgs.push_back(item.get<std::string>());
                }
            }
        }
    }
};

}  // namespace Core
