// DSH-Proxy - Logger
// 轻量文件日志：多进程共享同一日志文件（追加写），每行带时间/级别/PID/进程名。
#pragma once

#include <windows.h>
#include <cstdio>
#include <string>
#include <mutex>
#include <cstdint>

namespace Core {

enum class LogLevel : int { Debug = 0, Info = 1, Warn = 2, Error = 3, Off = 4 };

class Logger {
public:
    static LogLevel ParseLevel(const std::string& text) {
        if (text == "debug") return LogLevel::Debug;
        if (text == "warn" || text == "warning") return LogLevel::Warn;
        if (text == "error") return LogLevel::Error;
        if (text == "off" || text == "none") return LogLevel::Off;
        return LogLevel::Info;
    }

    static void SetLevel(LogLevel level) { LevelRef() = level; }
    static LogLevel Level() { return LevelRef(); }
    static bool IsEnabled(LogLevel level) { return static_cast<int>(level) >= static_cast<int>(LevelRef()); }

    // 指定日志目录（不存在则创建）；为空时使用 %LOCALAPPDATA%\dsh_proxy\logs
    static void SetLogDirectory(const std::string& dir) {
        std::lock_guard<std::mutex> lock(Mutex());
        DirRef() = dir.empty() ? DefaultDirectory() : dir;
        CloseFileLocked();
    }

    static std::string GetLogDirectoryPath() {
        std::lock_guard<std::mutex> lock(Mutex());
        if (DirRef().empty()) DirRef() = DefaultDirectory();
        return DirRef();
    }

    static std::string GetLogFilePath() { return GetLogDirectoryPath() + "\\dsh-proxy.log"; }

    static void Debug(const std::string& message) { Write(LogLevel::Debug, message); }
    static void Info(const std::string& message) { Write(LogLevel::Info, message); }
    static void Warn(const std::string& message) { Write(LogLevel::Warn, message); }
    static void Error(const std::string& message) { Write(LogLevel::Error, message); }

private:
    static std::mutex& Mutex() { static std::mutex m; return m; }
    static LogLevel& LevelRef() { static LogLevel level = LogLevel::Info; return level; }
    static std::string& DirRef() { static std::string dir; return dir; }
    static FILE*& FileRef() { static FILE* fp = nullptr; return fp; }

    static std::string DefaultDirectory() {
        char buffer[MAX_PATH] = {0};
        const DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", buffer, MAX_PATH);
        std::string base = (len > 0 && len < MAX_PATH) ? std::string(buffer) : std::string("C:\\Windows\\Temp");
        return base + "\\dsh_proxy\\logs";
    }

    static void EnsureDirectory(const std::string& dir) {
        // 递归创建目录（SHCreateDirectoryEx 语义的简化实现）
        std::string path = dir;
        for (size_t i = 0; i < path.size(); ++i) {
            if (path[i] == '\\' && i > 2) {
                CreateDirectoryA(path.substr(0, i).c_str(), nullptr);
            }
        }
        CreateDirectoryA(path.c_str(), nullptr);
    }

    static void CloseFileLocked() {
        if (FileRef()) {
            fclose(FileRef());
            FileRef() = nullptr;
        }
    }

    static void Write(LogLevel level, const std::string& message) {
        if (!IsEnabled(level)) return;
        std::lock_guard<std::mutex> lock(Mutex());
        if (DirRef().empty()) DirRef() = DefaultDirectory();

        if (!FileRef()) {
            EnsureDirectory(DirRef());
            const std::string path = DirRef() + "\\dsh-proxy.log";
            FileRef() = fopen(path.c_str(), "ab");
            if (!FileRef()) return;  // 日志写不了就算了，绝不影响业务
        }

        SYSTEMTIME st{};
        GetLocalTime(&st);

        char procName[MAX_PATH] = {0};
        GetModuleFileNameA(nullptr, procName, MAX_PATH);
        const char* base = strrchr(procName, '\\');
        base = base ? base + 1 : procName;

        const char* tag = "INFO ";
        switch (level) {
            case LogLevel::Debug: tag = "DEBUG"; break;
            case LogLevel::Warn:  tag = "WARN "; break;
            case LogLevel::Error: tag = "ERROR"; break;
            default: break;
        }

        fprintf(FileRef(), "%04u-%02u-%02u %02u:%02u:%02u.%03u [%s] [pid=%lu %s] %s\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                tag, static_cast<unsigned long>(GetCurrentProcessId()), base, message.c_str());
        fflush(FileRef());
    }
};

}  // namespace Core
