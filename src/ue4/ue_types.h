// Bare-metal UE4 (4.2x, x64) data types as they appear in a shipping build.
//
// Nothing here is game-specific: the sizes are fixed by the engine ABI, while
// anything that can drift between builds lives in `offsets.h`.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>

#include "core/memory.h"

namespace pet::ue4 {

// ---------------------------------------------------------------------------
// FName (UE4.23+): index into the global FNamePool plus an instance number.
// ---------------------------------------------------------------------------
struct FName {
    int32_t comparisonIndex = 0;
    int32_t number = 0;

    [[nodiscard]] bool IsNone() const noexcept { return comparisonIndex == 0; }
    [[nodiscard]] bool operator==(const FName& other) const noexcept {
        return comparisonIndex == other.comparisonIndex && number == other.number;
    }
};
static_assert(sizeof(FName) == 8, "FName must be 8 bytes on x64");

// ---------------------------------------------------------------------------
// TArray<T> / FString
// ---------------------------------------------------------------------------
template <class T>
struct TArray {
    T*      data = nullptr;
    int32_t num = 0;
    int32_t max = 0;
};
static_assert(sizeof(TArray<void*>) == 16, "TArray must be 16 bytes on x64");

// FString is a TArray<TCHAR>; `num` excludes the terminator.
using FString = TArray<wchar_t>;
static_assert(sizeof(FString) == 16, "FString must be 16 bytes on x64");

// ---------------------------------------------------------------------------
// Math. UE4.27 uses single-precision FVector (LWC is UE5), but some builds
// enable UE_LARGE_WORLD_COORDINATES, so both widths are modelled and chosen at
// runtime through Offsets::largeWorldCoordinates.
// ---------------------------------------------------------------------------
struct FVector {
    float x = 0.0f, y = 0.0f, z = 0.0f;
};

struct FVectorD {
    double x = 0.0, y = 0.0, z = 0.0;
};

// ---------------------------------------------------------------------------
// FUObjectItem — one slot of the global object array.
// ---------------------------------------------------------------------------
struct FUObjectItem {
    void*   object = nullptr;
    int32_t flags = 0;
    int32_t clusterRootIndex = 0;
    int32_t serialNumber = 0;
    int32_t padding = 0;
};
static_assert(sizeof(FUObjectItem) == 24, "FUObjectItem is 24 bytes on UE4.x x64");

// ---------------------------------------------------------------------------
// Safe accessors. Every read probes first, so a stale object pointer degrades
// into a default value instead of taking the server down.
// ---------------------------------------------------------------------------
template <class T>
T ReadAt(uintptr_t address, T fallback = T{}) {
    if (address == 0 || !mem::IsReadable(address, sizeof(T))) return fallback;
    T value = fallback;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}

template <class T>
void* ReadPointerAt(uintptr_t address) {
    return ReadAt<void*>(address, nullptr);
}

std::string  Narrow(const wchar_t* text, size_t length);
std::string  Narrow(const std::wstring& text);
std::wstring Widen(const std::string& text);

// Reads an FString that lives at `address` (the FString *object*, not its data).
std::string ReadFString(uintptr_t address);

// Converts an FName to text through the name pool (defined in fname_pool.cpp).
std::string NameToString(FName name);

// "0x..." formatting for object pointers in log lines.
inline std::string HexPointer(const void* pointer) {
    return mem::Hex(reinterpret_cast<uintptr_t>(pointer));
}

}  // namespace pet::ue4
