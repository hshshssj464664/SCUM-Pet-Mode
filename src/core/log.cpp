#include "core/log.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <unordered_map>
#include <vector>

namespace pet::log {
namespace {

std::mutex            g_mutex;
std::wstring          g_logPath;
std::atomic<int>      g_level{static_cast<int>(Level::Info)};
std::wstring          g_directory;
std::wstring          g_sessionStamp;
std::atomic<uint64_t> g_startTick{0};

std::mutex                                                             g_throttleMutex;
std::unordered_map<std::string, std::chrono::steady_clock::time_point> g_throttleMap;

constexpr const char* kLevelNames[] = {"TRACE", "DEBUG", "INFO ", "WARN ", "ERROR"};

// Assumes g_mutex is held.
void WriteLocked(Level level, std::string_view message) {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    const uint64_t start = g_startTick.load(std::memory_order_relaxed);
    const uint64_t elapsed = (start == 0) ? 0 : (::GetTickCount64() - start) / 1000;

    const std::string line = std::format("{:02}:{:02}:{:02}.{:03} [+{:>6}s] [{}] {}\n", st.wHour, st.wMinute,
                                         st.wSecond, st.wMilliseconds, elapsed,
                                         kLevelNames[static_cast<int>(level)], message);
    if (!g_logPath.empty()) {
        // Open, append and close for every record.
        //
        // Holding the handle open for the life of the process makes the log
        // unreadable to anything that opens it with an exclusive share mode --
        // an FTP server, for instance -- which makes debugging a live game
        // server needlessly painful. The cost is one open/close per line, which
        // is nothing at this volume.
        FILE* file = nullptr;
        if (_wfopen_s(&file, g_logPath.c_str(), L"ab") == 0 && file != nullptr) {
            std::fwrite(line.data(), 1, line.size(), file);
            std::fclose(file);
        }
    }
    if (static_cast<int>(level) >= static_cast<int>(Level::Warn) && ::IsDebuggerPresent()) {
        ::OutputDebugStringA(line.c_str());
    }
}

// UTF-8 view of a wide string, used only for log lines that echo a path.
std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0,
                                             nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), needed, nullptr,
                          nullptr);
    return out;
}

std::wstring BuildLogPath() {
    wchar_t buf[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring hostPath = buf;

    const auto slash = hostPath.find_last_of(L"\\/");
    const std::wstring dir = (slash == std::wstring::npos) ? L"." : hostPath.substr(0, slash);

    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    g_sessionStamp = std::format(L"{:04}{:02}{:02}_{:02}{:02}{:02}", st.wYear, st.wMonth, st.wDay, st.wHour,
                                 st.wMinute, st.wSecond);

    return dir + L"\\" + g_directory + L"\\PetMod_" + g_sessionStamp + L".log";
}

}  // namespace

void SetLevel(Level level) { g_level.store(static_cast<int>(level), std::memory_order_relaxed); }
Level GetLevel() { return static_cast<Level>(g_level.load(std::memory_order_relaxed)); }
bool Enabled(Level level) noexcept { return static_cast<int>(level) >= g_level.load(std::memory_order_relaxed); }

void Init(std::wstring_view directoryName) {
    std::scoped_lock lock(g_mutex);
    if (!g_logPath.empty()) return;

    g_directory.assign(directoryName);
    g_startTick.store(::GetTickCount64(), std::memory_order_relaxed);

    const std::wstring path = BuildLogPath();
    const auto slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        ::CreateDirectoryW(path.substr(0, slash).c_str(), nullptr);
    }

    g_logPath = path;
    FILE* file = nullptr;
    if (_wfopen_s(&file, g_logPath.c_str(), L"wb") == 0 && file != nullptr) {
        std::fclose(file);  // truncate for this session, then release it
    } else {
        g_logPath.clear();
    }

    WriteLocked(Level::Info, std::format("=== SCUM Pet Mod {} session start ===", PET_MOD_VERSION));
    WriteLocked(Level::Info, std::format("log file: {}", WideToUtf8(path)));
}

void Shutdown() {
    std::scoped_lock lock(g_mutex);
    if (!g_logPath.empty()) {
        WriteLocked(Level::Info, "=== session end ===");
        g_logPath.clear();
    }
}

void Write(Level level, std::string_view message) {
    std::scoped_lock lock(g_mutex);
    WriteLocked(level, message);
}

bool ShouldLogThrottled(const char* tag, int seconds) {
    if (tag == nullptr || seconds <= 0) return true;

    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lock(g_throttleMutex);
    auto it = g_throttleMap.find(tag);
    if (it == g_throttleMap.end() || now - it->second >= std::chrono::seconds(seconds)) {
        g_throttleMap[tag] = now;
        return true;
    }
    return false;
}

}  // namespace pet::log
