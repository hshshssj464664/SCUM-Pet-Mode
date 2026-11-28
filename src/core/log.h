// PetMod log — thread-safe file + debugger output, modelled on the shape of a
// server-side logger (rotating files under <server>/PetModLogs).
#pragma once

#include <cstdio>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace pet::log {

enum class Level : int { Trace = 0, Debug = 1, Info = 2, Warn = 3, Error = 4, Off = 5 };

// Creates the log directory and opens today's file. Safe to call twice.
void Init(std::wstring_view directoryName = L"PetModLogs");
void Shutdown();

void SetLevel(Level level);
Level GetLevel();

// True when a record at `level` would be emitted.
bool Enabled(Level level) noexcept;

void Write(Level level, std::string_view message);

template <class... Args>
void Trace(std::format_string<Args...> fmt, Args&&... args) {
    if (Enabled(Level::Trace)) Write(Level::Trace, std::format(fmt, std::forward<Args>(args)...));
}

template <class... Args>
void Debug(std::format_string<Args...> fmt, Args&&... args) {
    if (Enabled(Level::Debug)) Write(Level::Debug, std::format(fmt, std::forward<Args>(args)...));
}

template <class... Args>
void Info(std::format_string<Args...> fmt, Args&&... args) {
    if (Enabled(Level::Info)) Write(Level::Info, std::format(fmt, std::forward<Args>(args)...));
}

template <class... Args>
void Warn(std::format_string<Args...> fmt, Args&&... args) {
    if (Enabled(Level::Warn)) Write(Level::Warn, std::format(fmt, std::forward<Args>(args)...));
}

template <class... Args>
void Error(std::format_string<Args...> fmt, Args&&... args) {
    if (Enabled(Level::Error)) Write(Level::Error, std::format(fmt, std::forward<Args>(args)...));
}

// Rate-limited variant used from hot paths (per-frame AI ticks).
bool ShouldLogThrottled(const char* tag, int seconds);

}  // namespace pet::log
