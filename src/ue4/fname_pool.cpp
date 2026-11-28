#include "ue4/fname_pool.h"

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <cctype>

namespace pet::ue4 {

uintptr_t ResolveNameEntry(uintptr_t pool, int32_t index, const Layout& layout) {
    if (pool == 0 || index < 0) return 0;

    const uint32_t handle = static_cast<uint32_t>(index);
    const uint32_t blockBits = static_cast<uint32_t>(layout.nameBlockOffsetBits);
    if (blockBits == 0 || blockBits >= 32) return 0;

    const uint32_t block = handle >> blockBits;
    const uint32_t offset = handle & ((1u << blockBits) - 1u);

    constexpr uint32_t kMaxBlocks = 8192;
    if (block >= kMaxBlocks) return 0;

    const uintptr_t blocksAddress = pool + static_cast<uintptr_t>(layout.poolBlocks);
    void* blockPointer = ReadAt<void*>(blocksAddress + static_cast<uintptr_t>(block) * sizeof(void*));
    if (blockPointer == nullptr) return 0;

    const uintptr_t stride = static_cast<uintptr_t>(layout.nameEntryStride);
    return reinterpret_cast<uintptr_t>(blockPointer) + static_cast<uintptr_t>(offset) * stride;
}

DecodedName DecodeNameEntry(uintptr_t entryAddress, const Layout& layout) {
    DecodedName out;
    if (entryAddress == 0) return out;

    const size_t headerBytes = static_cast<size_t>(layout.nameEntryHeaderBytes > 0 ? layout.nameEntryHeaderBytes : 2);
    if (!mem::IsReadable(entryAddress, headerBytes + 1)) return out;

    const uintptr_t textAddress = entryAddress + headerBytes;

    // The field preceding each name is build specific, and on this SCUM build it
    // is NOT a length: "ByteProperty" and "BoolProperty" are both 12 characters
    // yet carry different values. It is therefore treated as opaque, and the text
    // length is recovered from the bytes instead.
    //
    // The rule is that the NEXT entry must start sanely: every field observed in
    // the live table is below 0x1000, and the character after it is printable.
    // Testing that boundary trims the one or two characters a greedy printable
    // run would otherwise swallow from the following entry's field -- without it
    // "BoolProperty" decodes as "BoolPropertyv".
    constexpr size_t kMaxNameLength = 255;

    size_t run = 0;
    while (run < kMaxNameLength) {
        const uintptr_t at = textAddress + run;
        if (!mem::IsReadable(at, 1)) break;
        const uint8_t c = ReadAt<uint8_t>(at, 0);
        if (c < 0x20 || c > 0x7E) break;
        ++run;
    }
    if (run == 0) return out;

    size_t length = run;
    for (size_t candidate = run; candidate > 0 && (run - candidate) <= 2; --candidate) {
        const uintptr_t next = textAddress + candidate + (candidate % 2);  // pad to stride 2
        const uint16_t nextField = ReadAt<uint16_t>(next, 0xFFFF);
        const uint8_t nextChar = ReadAt<uint8_t>(next + 2, 0);
        if (nextField < 0x1000 && nextChar >= 0x20 && nextChar <= 0x7E) {
            length = candidate;
            break;
        }
    }

    out.ok = true;
    out.wide = false;
    out.length = static_cast<int>(length);
    out.text.assign(reinterpret_cast<const char*>(textAddress), length);
    return out;
}

DecodedName DecodeName(uintptr_t pool, int32_t index, const Layout& layout) {
    return DecodeNameEntry(ResolveNameEntry(pool, index, layout), layout);
}

std::string NameToString(FName name) {
    const Resolved& resolved = Get();
    if (!resolved.namesReady || resolved.gNames == 0) return {};

    // Recovering a name is deliberately not cheap: the entry layout on this build
    // stores an opaque 16-bit field instead of a length, so the text length has
    // to be confirmed against the following entry's boundary. Class lookup walks
    // six figures of objects, so cache the result per comparison index -- the
    // number of distinct names is tiny compared to the number of lookups.
    static std::mutex                                cacheMutex;
    static std::unordered_map<int32_t, std::string>  cache;

    std::string text;
    {
        std::scoped_lock lock(cacheMutex);
        const auto it = cache.find(name.comparisonIndex);
        if (it != cache.end()) text = it->second;
        else {
            const DecodedName decoded = DecodeName(resolved.gNames, name.comparisonIndex, resolved.layout);
            text = decoded.ok ? decoded.text : std::string{};
            cache.emplace(name.comparisonIndex, text);
        }
    }

    if (name.number > 0 && !text.empty()) return text + "_" + std::to_string(name.number);
    return text;
}

std::string NormalizeObjectName(std::string_view name) {
    std::string out(name);
    // Strip a Blueprint class's generated suffix: BP_Guard_C -> BP_Guard
    if (out.size() > 2 && out.compare(out.size() - 2, 2, "_C") == 0) out.erase(out.size() - 2);
    else if (out.size() > 2 && out.compare(out.size() - 2, 2, "_N") == 0) out.erase(out.size() - 2);

    constexpr std::string_view kDefaultPrefix = "Default__";
    if (out.size() > kDefaultPrefix.size() && out.compare(0, kDefaultPrefix.size(), kDefaultPrefix) == 0) {
        out.erase(0, kDefaultPrefix.size());
    }
    return out;
}

}  // namespace pet::ue4

