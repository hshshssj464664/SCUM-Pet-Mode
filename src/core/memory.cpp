#include "core/memory.h"

#include <windows.h>
#include <tlhelp32.h>

#include <array>
#include <charconv>
#include <cstring>

#include "core/log.h"

namespace pet::mem {
namespace {

std::string Narrow(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0,
                                             nullptr, nullptr);
    std::string out(static_cast<size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (::towlower(a[i]) != ::towlower(b[i])) return false;
    }
    return true;
}

int HexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Manual scan without touching guarded pages beyond their committed range.
std::vector<uintptr_t> ScanRange(uintptr_t begin, uintptr_t end, std::span<const int> pattern, size_t maxHits) {
    std::vector<uintptr_t> hits;
    if (pattern.empty() || end <= begin) return hits;

    const size_t patternLength = pattern.size();
    uintptr_t cursor = begin;

    while (cursor + patternLength <= end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) break;

        const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t regionEnd = regionBase + mbi.RegionSize;
        const bool committed = (mbi.State == MEM_COMMIT);
        const bool readable = committed && (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ |
                                                           PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY |
                                                           PAGE_EXECUTE_WRITECOPY)) &&
                              (mbi.Protect & PAGE_GUARD) == 0;

        if (!readable) {
            cursor = regionEnd;
            continue;
        }

        const uintptr_t scanBegin = (cursor > regionBase) ? cursor : regionBase;
        const uintptr_t scanEnd = (regionEnd < end) ? regionEnd : end;
        if (scanEnd - scanBegin >= patternLength) {
            const auto* data = reinterpret_cast<const uint8_t*>(scanBegin);
            const size_t limit = static_cast<size_t>(scanEnd - scanBegin - patternLength);
            for (size_t i = 0; i <= limit; ++i) {
                bool match = true;
                for (size_t j = 0; j < patternLength; ++j) {
                    const int expected = pattern[j];
                    if (expected >= 0 && data[i + j] != static_cast<uint8_t>(expected)) {
                        match = false;
                        break;
                    }
                }
                if (match) {
                    hits.push_back(scanBegin + i);
                    if (hits.size() >= maxHits) return hits;
                }
            }
        }
        cursor = scanEnd;
    }
    return hits;
}

}  // namespace

std::optional<Module> GetModule(std::wstring_view moduleName) {
    const HANDLE snapshot =
        ::CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, ::GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE) return std::nullopt;

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::optional<Module> found;

    if (::Module32FirstW(snapshot, &entry)) {
        do {
            if (EqualsIgnoreCase(entry.szModule, moduleName)) {
                found = Module{reinterpret_cast<uintptr_t>(entry.modBaseAddr), entry.modBaseSize, entry.szExePath,
                               Narrow(entry.szModule)};
                break;
            }
        } while (::Module32NextW(snapshot, &entry));
    }
    ::CloseHandle(snapshot);
    return found;
}

std::optional<Module> GetMainModule() {
    const HMODULE base = ::GetModuleHandleW(nullptr);
    if (base == nullptr) return std::nullopt;

    wchar_t path[MAX_PATH]{};
    ::GetModuleFileNameW(base, path, MAX_PATH);

    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, base, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE) return std::nullopt;

    IMAGE_NT_HEADERS nt{};
    std::memcpy(&nt, reinterpret_cast<const uint8_t*>(base) + dos.e_lfanew, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE) return std::nullopt;

    Module mod;
    mod.base = reinterpret_cast<uintptr_t>(base);
    mod.size = nt.OptionalHeader.SizeOfImage;
    mod.path = path;
    const auto slash = mod.path.find_last_of(L"\\/");
    const std::wstring filename = (slash == std::wstring::npos) ? mod.path : mod.path.substr(slash + 1);
    mod.name = Narrow(filename);
    return mod;
}

std::optional<Module> GetModuleContaining(uintptr_t address) {
    const HANDLE snapshot =
        ::CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, ::GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE) return std::nullopt;

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::optional<Module> found;

    if (::Module32FirstW(snapshot, &entry)) {
        do {
            const uintptr_t base = reinterpret_cast<uintptr_t>(entry.modBaseAddr);
            if (address >= base && address < base + entry.modBaseSize) {
                found = Module{base, entry.modBaseSize, entry.szExePath, Narrow(entry.szModule)};
                break;
            }
        } while (::Module32NextW(snapshot, &entry));
    }
    ::CloseHandle(snapshot);
    return found;
}

std::vector<int> ParsePattern(std::string_view text) {
    std::vector<int> bytes;
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) ++i;
        if (i >= text.size()) break;

        const char c = text[i];
        if (c == '?' || c == '*') {
            bytes.push_back(-1);
            while (i < text.size() && (text[i] == '?' || text[i] == '*')) ++i;
            continue;
        }

        const int hi = HexNibble(c);
        if (hi < 0 || i + 1 >= text.size()) return {};  // malformed
        const int lo = HexNibble(text[i + 1]);
        if (lo < 0) return {};
        bytes.push_back(hi * 16 + lo);
        i += 2;
    }
    return bytes;
}

std::optional<PatternHit> Scan(const Module& mod, std::span<const int> pattern, size_t startRva) {
    if (!mod.valid()) return std::nullopt;
    const auto hits = ScanRange(mod.base + startRva, mod.base + mod.size, pattern, 1);
    if (hits.empty()) return std::nullopt;
    return PatternHit{hits.front()};
}

std::optional<PatternHit> Scan(const Module& mod, std::string_view pattern, size_t startRva) {
    const std::vector<int> parsed = ParsePattern(pattern);
    if (parsed.empty()) {
        log::Error("Scan: malformed pattern '{}'", pattern);
        return std::nullopt;
    }
    return Scan(mod, std::span<const int>(parsed), startRva);
}

std::vector<PatternHit> ScanAll(const Module& mod, std::span<const int> pattern, size_t maxHits) {
    std::vector<PatternHit> out;
    if (!mod.valid()) return out;
    for (uintptr_t address : ScanRange(mod.base, mod.base + mod.size, pattern, maxHits)) {
        out.push_back(PatternHit{address});
    }
    return out;
}

std::vector<PatternHit> ScanAll(const Module& mod, std::string_view pattern, size_t maxHits) {
    const std::vector<int> parsed = ParsePattern(pattern);
    if (parsed.empty()) return {};
    return ScanAll(mod, std::span<const int>(parsed), maxHits);
}

uintptr_t ResolveRip32(uintptr_t instructionAddress, size_t dispOffset, size_t instructionLength) {
    if (!IsReadable(instructionAddress + dispOffset, sizeof(int32_t))) return 0;
    int32_t displacement = 0;
    std::memcpy(&displacement, reinterpret_cast<const void*>(instructionAddress + dispOffset), sizeof(displacement));
    return static_cast<uintptr_t>(static_cast<int64_t>(instructionAddress + instructionLength) + displacement);
}

uintptr_t ReadPointerChain(uintptr_t address, std::span<const size_t> offsets) {
    uintptr_t current = address;
    for (size_t offset : offsets) {
        if (!IsReadable(current + offset, sizeof(uintptr_t))) return 0;
        std::memcpy(&current, reinterpret_cast<const void*>(current + offset), sizeof(current));
        if (current == 0) return 0;
    }
    return current;
}

bool IsReadable(uintptr_t address, size_t length) {
    if (address == 0 || length == 0) return false;

    // Reject anything that is not a canonical user-mode pointer, and any range
    // that would wrap the 64-bit space.
    //
    // This is not defensive padding: a garbage field read out of the game's
    // .data can hold values such as 2^64, and with `address + length` wrapping
    // to a small number the region walk below finds no page to reject, so the
    // caller memcpy's straight into an access violation.
    constexpr uintptr_t kMaxUserAddress = 0x0000FFFFFFFFFFFFULL;
    if (address > kMaxUserAddress) return false;
    if (length > kMaxUserAddress - address) return false;  // would wrap

    // Discovery probes millions of addresses, and consecutive probes almost
    // always land in the same region. Remembering the last region turns the
    // VirtualQuery traffic into a couple of comparisons.
    struct RegionCache {
        uintptr_t base = 0;
        uintptr_t end = 0;
        bool      readable = false;
    };
    static thread_local RegionCache cache;

    const uintptr_t probeEnd = address + length;  // cannot wrap, validated above

    if (cache.readable && address >= cache.base && probeEnd <= cache.end) return true;
    if (!cache.readable && address >= cache.base && probeEnd <= cache.end) return false;

    uintptr_t cursor = address;
    const uintptr_t end = probeEnd;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) {
            cache = RegionCache{cursor, cursor + 0x1000, false};
            return false;
        }

        const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t regionEnd = regionBase + mbi.RegionSize;

        // A region whose end wraps (or is empty) cannot be trusted.
        if (regionEnd <= regionBase) {
            cache = RegionCache{cursor, cursor + 0x1000, false};
            return false;
        }

        const bool usable = mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_GUARD) == 0 &&
                            (mbi.Protect & PAGE_NOACCESS) == 0 &&
                            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ |
                                            PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)) != 0;

        if (!usable) {
            cache = RegionCache{regionBase, regionEnd, false};
            return false;
        }

        cache = RegionCache{regionBase, regionEnd, true};
        cursor = (regionEnd > cursor) ? regionEnd : cursor + 0x1000;
    }
    return true;
}

bool IsExecutable(uintptr_t address) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(reinterpret_cast<LPCVOID>(address), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD executable = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & executable) != 0;
}

bool IsInModule(const Module& mod, uintptr_t address) {
    return mod.valid() && address >= mod.base && address < mod.base + mod.size;
}

std::string Hex(uintptr_t value) { return std::format("0x{:X}", value); }
std::string HexSigned(int64_t value) { return std::format("{}{:X}", value < 0 ? "-0x" : "0x", value < 0 ? -value : value); }

}  // namespace pet::mem
