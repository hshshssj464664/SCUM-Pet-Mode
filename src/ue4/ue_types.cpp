#include "ue4/ue_types.h"

#include <windows.h>

#include <vector>

namespace pet::ue4 {

std::string Narrow(const wchar_t* text, size_t length) {
    if (text == nullptr || length == 0) return {};

    // Stop at the first terminator: callers may pass a length that includes it,
    // and a stray '\0' inside a std::string silently breaks every later
    // comparison against a literal.
    size_t usable = 0;
    while (usable < length && text[usable] != L'\0') ++usable;
    if (usable == 0) return {};

    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(usable), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(usable), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string Narrow(const std::wstring& text) { return Narrow(text.data(), text.size()); }

std::wstring Widen(const std::string& text) {
    if (text.empty()) return {};
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
    return out;
}

std::string ReadFString(uintptr_t address) {
    const FString string = ReadAt<FString>(address);
    if (string.data == nullptr || string.num <= 1 || string.num > 4096) return {};
    // FString::Num() counts the terminating null, so the usable length is
    // num - 1. Converting all `num` characters is what put a trailing '\0'
    // inside every string this mod read, and that one byte broke three separate
    // things: '#宠物信息' -> '宠物信息\0' never matched its own literal,
    // '76561198000000000\0' never matched the SuperAdmins list, and the pet
    // store ended up keyed on "76561198000000000\u0000".
    const size_t length = static_cast<size_t>(string.num - 1);
    if (!mem::IsReadable(reinterpret_cast<uintptr_t>(string.data), (length + 1) * sizeof(wchar_t))) {
        return {};
    }
    return Narrow(string.data, length);
}

}  // namespace pet::ue4
