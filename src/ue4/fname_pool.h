// FNamePool decoding (UE4.23+ "FNamePool" layout).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "ue4/offsets.h"
#include "ue4/ue_types.h"

namespace pet::ue4 {

// Address of FNameEntry for a given FName index, or 0 when out of range.
uintptr_t ResolveNameEntry(uintptr_t pool, int32_t index, const Layout& layout);

struct DecodedName {
    bool        ok = false;
    bool        wide = false;
    int         length = 0;
    std::string text;
};

// Reads and decodes one FNameEntry. Probing is done through mem::IsReadable so
// a bad block pointer yields ok == false instead of an access violation.
DecodedName DecodeNameEntry(uintptr_t entryAddress, const Layout& layout);

// Decodes entry `index` of `pool`.
DecodedName DecodeName(uintptr_t pool, int32_t index, const Layout& layout);

// Convenience wrapper over the resolved global pool.
std::string NameToString(FName name);

// Strips the "_C" / "_N" suffixes and the "Default__" prefix that Blueprint
// generated classes carry, so names compare against config paths.
std::string NormalizeObjectName(std::string_view name);

}  // namespace pet::ue4
