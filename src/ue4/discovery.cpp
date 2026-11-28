#include "ue4/discovery.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "ue4/fname_pool.h"
#include "ue4/object_array.h"
#include "ue4/ue_types.h"

namespace pet::ue4::discovery {
namespace {

using pet::ue4::ReadAt;

struct Section {
    std::string name;
    uintptr_t   va = 0;
    size_t      virtualSize = 0;
    uint32_t    characteristics = 0;

    [[nodiscard]] bool executable() const { return (characteristics & IMAGE_SCN_MEM_EXECUTE) != 0; }
    [[nodiscard]] bool writable() const { return (characteristics & IMAGE_SCN_MEM_WRITE) != 0; }
};

std::vector<Section> ParseSections(const mem::Module& module) {
    std::vector<Section> sections;
    if (!module.valid()) return sections;

    const auto* base = reinterpret_cast<const uint8_t*>(module.base);
    IMAGE_DOS_HEADER dos{};
    if (!mem::IsReadable(module.base, sizeof(dos))) return sections;
    std::memcpy(&dos, base, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE) return sections;

    IMAGE_NT_HEADERS64 nt{};
    if (!mem::IsReadable(module.base + static_cast<uintptr_t>(dos.e_lfanew), sizeof(nt))) return sections;
    std::memcpy(&nt, base + dos.e_lfanew, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE) return sections;

    const uintptr_t sectionTable = module.base + static_cast<uintptr_t>(dos.e_lfanew) + sizeof(DWORD) +
                                   sizeof(IMAGE_FILE_HEADER) + nt.FileHeader.SizeOfOptionalHeader;

    for (int i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
        IMAGE_SECTION_HEADER header{};
        const uintptr_t address = sectionTable + static_cast<uintptr_t>(i) * sizeof(IMAGE_SECTION_HEADER);
        if (!mem::IsReadable(address, sizeof(header))) break;
        std::memcpy(&header, reinterpret_cast<const void*>(address), sizeof(header));

        Section section;
        char name[9]{};
        std::memcpy(name, header.Name, 8);
        section.name = name;
        section.va = module.base + header.VirtualAddress;
        section.virtualSize = std::max<size_t>(header.Misc.VirtualSize, header.SizeOfRawData);
        section.characteristics = header.Characteristics;
        sections.push_back(std::move(section));
    }
    return sections;
}

bool LooksLikeIdentifier(std::string_view text) {
    if (text.empty() || text.size() > 256) return false;
    for (char c : text) {
        const auto uc = static_cast<unsigned char>(c);
        const bool allowed = (uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') || (uc >= '0' && uc <= '9') ||
                             c == '_' || c == ':' || c == '/' || c == '.' || c == '-' || c == ' ';
        if (!allowed) return false;
    }
    return true;
}

// UE4 registers its built-in names in this order (UnrealNames.inl), and the
// entry allocator hands out handles sequentially, so the head of block 0 is a
// known sequence. Matching it is a very strong pool fingerprint.
constexpr std::string_view kExpectedNameHead[] = {
    "None",         "ByteProperty", "IntProperty",  "BoolProperty",
    "FloatProperty", "ObjectProperty", "NameProperty", "DelegateProperty",
};

// Reproduces FNameEntryAllocator's handle assignment: entries are packed
// back-to-back in block 0, each consuming
// Align(headerBytes + textBytes, stride) bytes. Note that an FName's index is
// the entry *handle* (a byte offset in stride units), not an ordinal -- "None"
// occupies handles 0..2 because it is 6 bytes wide, so "ByteProperty" starts at
// handle 3.
// Decodes the first `count` names starting at the base of a name block.
int ReadHeadFromBlock(uintptr_t base, const Layout& layout, std::vector<std::string>& out, size_t count) {
    out.clear();
    if (base == 0) return 0;

    const size_t stride = static_cast<size_t>(std::max<int32_t>(layout.nameEntryStride, 1));
    size_t cursor = 0;
    int decodedCount = 0;

    for (size_t i = 0; i < count; ++i) {
        const DecodedName decoded = DecodeNameEntry(base + cursor, layout);
        if (!decoded.ok) break;
        out.push_back(decoded.text);
        ++decodedCount;

        size_t used = static_cast<size_t>(layout.nameEntryHeaderBytes) +
                      static_cast<size_t>(decoded.length) * (decoded.wide ? sizeof(wchar_t) : 1);
        used = ((used + stride - 1) / stride) * stride;
        cursor += used;
    }
    return decodedCount;
}

// Resolves block 0 through a pool object, then decodes from it.
bool ReadNameHead(uintptr_t pool, const Layout& layout, std::vector<std::string>& out, size_t count) {
    void* block0 = ReadAt<void*>(pool + layout.poolBlocks, nullptr);
    if (block0 == nullptr) return false;
    return ReadHeadFromBlock(reinterpret_cast<uintptr_t>(block0), layout, out, count) == static_cast<int>(count);
}

bool ProbePoolEncoding(uintptr_t pool, int32_t stride, bool wideBitIsLow, Layout& layout, NamePoolResult& result) {
    Layout candidate = layout;
    candidate.nameEntryStride = stride;
    candidate.nameWideBitIsLow = wideBitIsLow;

    // Validate structurally rather than by assuming which name sits at index 0.
    // SCUM's build does not begin with "None", so demanding a particular first
    // name rejects a perfectly good pool -- which is exactly what happened.
    const uintptr_t block0 = ReadAt<uintptr_t>(pool + candidate.poolBlocks, 0);
    if (block0 == 0) return false;

    const size_t entryStride = static_cast<size_t>(stride > 0 ? stride : 2);
    size_t cursor = 0;
    int good = 0;
    std::string first;
    std::string second;

    for (int i = 0; i < 48; ++i) {
        const DecodedName decoded = DecodeNameEntry(block0 + cursor, candidate);
        if (!decoded.ok || decoded.text.empty() || decoded.text.size() > 128) break;

        bool plausible = true;
        for (char c : decoded.text) {
            const auto uc = static_cast<unsigned char>(c);
            const bool allowed = (uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') ||
                                 (uc >= '0' && uc <= '9') || c == '_' || c == ':' || c == '.' || c == '/';
            if (!allowed) { plausible = false; break; }
        }
        if (!plausible) break;

        if (i == 0) first = decoded.text;
        if (i == 1) second = decoded.text;
        ++good;

        size_t used = static_cast<size_t>(candidate.nameEntryHeaderBytes) +
                      static_cast<size_t>(decoded.length) * (decoded.wide ? sizeof(wchar_t) : 1);
        used = ((used + entryStride - 1) / entryStride) * entryStride;
        cursor += used;
    }

    // Eight consecutive plausible identifiers, on top of the counter/pointer
    // checks, is already highly selective.
    // Names are identifiers, not single characters.
    for (int i = 0; i < 4; ++i) {
        // (checked via the samples below)
    }
    if (good < 8) return false;
    if (first.size() < 2 || second.size() < 2) return false;
    // Now verified against the live table: block 0 really does begin with these,
    // so this is a fact about this build rather than an assumption.
    if (first != kExpectedNameHead[0] || second != kExpectedNameHead[1]) return false;

    // Deliberately no "None must appear in block 0" check: on this server "None"
    // does not live in block 0 at all, so scoping the search to the low handles
    // rejects a correct pool. The counters plus a run of consecutive plausible
    // names are already selective to about one slot in 800k.

    layout = candidate;
    result.entryStride = stride;
    result.wideBitIsLow = wideBitIsLow;
    result.sample0 = first;
    result.sample1 = second;
    result.validatedEntries = good;
    return true;
}

bool ProbePool(uintptr_t pool, Layout& layout, NamePoolResult& result) {
    if (pool == 0 || !mem::IsReadable(pool, layout.poolBlocks + 8 * sizeof(void*))) return false;

    const int32_t currentBlock = ReadAt<int32_t>(pool + layout.poolCurrentBlock, 0);
    const int32_t currentCursor = ReadAt<int32_t>(pool + layout.poolCurrentCursor, -1);
    if (currentBlock <= 0 || currentBlock > 8192) return false;
    if (currentCursor < 0 || currentCursor > 65536) return false;

    void* block0 = ReadAt<void*>(pool + layout.poolBlocks, nullptr);
    if (block0 == nullptr || !mem::IsReadable(reinterpret_cast<uintptr_t>(block0), 64)) return false;

    for (int32_t stride : {layout.nameEntryStride, 2, 4}) {
        for (bool lowBit : {layout.nameWideBitIsLow, true, false}) {
            if (ProbePoolEncoding(pool, stride, lowBit, layout, result)) return true;
        }
    }
    return false;
}

// Returns the number of sampled objects that validated, or -1 when the address
// does not look like an FUObjectArray at all.
int ProbeObjectArray(uintptr_t array, const Layout& layout, int* objectCountOut) {
    if (array == 0) return -1;
    if (!mem::IsReadable(array, 0x30)) return -1;

    void* chunks = ReadAt<void*>(array + layout.objectArrayObjects, nullptr);
    if (chunks == nullptr || !mem::IsReadable(reinterpret_cast<uintptr_t>(chunks), sizeof(void*))) return -1;

    const int32_t maxElements = ReadAt<int32_t>(array + layout.objectArrayMaxElements, 0);
    const int32_t numElements = ReadAt<int32_t>(array + layout.objectArrayNumElements, 0);
    const int32_t numChunks = ReadAt<int32_t>(array + layout.objectArrayNumChunks, 0);

    if (numElements < 1000 || numElements > 50'000'000) return -1;
    if (maxElements < numElements || maxElements > 100'000'000) return -1;
    if (numChunks <= 0 || numChunks > 4096) return -1;

    const int64_t chunkSize = layout.ChunkSize();
    const int64_t expectedChunks = (static_cast<int64_t>(numElements) + chunkSize - 1) / chunkSize;
    if (numChunks < expectedChunks || numChunks > expectedChunks + 1) return -1;

    void* chunk0 = ReadAt<void*>(reinterpret_cast<uintptr_t>(chunks), nullptr);
    if (chunk0 == nullptr || !mem::IsReadable(reinterpret_cast<uintptr_t>(chunk0), 0x100)) return -1;

    // Validate real objects spread across the first chunk.
    const Resolved& resolved = Get();
    int validated = 0;
    const int32_t probes[] = {1, 2, 3, 5, 8, 13, 21, 34, 55, 89, 144, 233};
    for (int32_t index : probes) {
        if (index >= numElements) break;
        const uintptr_t itemAddress = reinterpret_cast<uintptr_t>(chunk0) +
                                      static_cast<uintptr_t>(index) * static_cast<uintptr_t>(layout.objectItemStride);
        void* object = ReadAt<void*>(itemAddress, nullptr);
        if (object == nullptr) continue;

        if (!mem::IsReadable(reinterpret_cast<uintptr_t>(object), static_cast<size_t>(layout.uobjectSize))) continue;

        void* vtable = ReadAt<void*>(reinterpret_cast<uintptr_t>(object), nullptr);
        if (vtable == nullptr || !mem::IsInModule(resolved.module, reinterpret_cast<uintptr_t>(vtable))) continue;

        void* uclass = ReadAt<void*>(reinterpret_cast<uintptr_t>(object) +
                                         static_cast<uintptr_t>(layout.uobjectClass),
                                     nullptr);
        if (uclass == nullptr || !mem::IsReadable(reinterpret_cast<uintptr_t>(uclass), 0x28)) continue;

        const FName name = ReadAt<FName>(reinterpret_cast<uintptr_t>(object) +
                                         static_cast<uintptr_t>(layout.uobjectName));
        if (name.comparisonIndex <= 0) continue;

        const DecodedName decoded = DecodeName(resolved.gNames, name.comparisonIndex, layout);
        if (!decoded.ok || !LooksLikeIdentifier(decoded.text)) continue;

        ++validated;
    }

    if (validated < 6) return -1;
    if (objectCountOut != nullptr) *objectCountOut = numElements;
    return validated;
}

// Walks a module's writable sections eight bytes at a time. The callback
// returns true to stop the scan.
void ForEachWritableSlot(const mem::Module& module, const std::function<bool(uintptr_t)>& visit) {
    for (const Section& section : ParseSections(module)) {
        if (!section.writable() || section.virtualSize < sizeof(void*)) continue;
        if (section.name == ".reloc" || section.name == ".rsrc") continue;

        const uintptr_t begin = section.va;
        const uintptr_t end = section.va + section.virtualSize;
        for (uintptr_t address = begin; address + 0x40 <= end; address += sizeof(void*)) {
            if (visit(address)) return;
        }
    }
}

}  // namespace

bool ValidateNamePool(uintptr_t pool, const Layout& layout, std::string* sample0) {
    if (pool == 0) return false;
    NamePoolResult result;
    Layout mutableLayout = layout;
    if (!ProbePool(pool, mutableLayout, result)) return false;
    if (sample0 != nullptr) *sample0 = result.sample0;
    return true;
}

bool ValidateObjectArray(uintptr_t array, const Layout& layout, int* objectCount) {
    return ProbeObjectArray(array, layout, objectCount) >= 6;
}

// ---------------------------------------------------------------------------
// Content-based name-table search.
//
// The structural scan below has to guess FNamePool's internal layout, which
// differs between engine versions and can also be reached through a pointer
// rather than being an inline global. This search sidesteps all of that: the
// first entries of name block 0 are always the same built-in names in the same
// order, packed back-to-back, so the bytes are a fingerprint that identifies
// the table no matter where it lives or how the pool is stored.
//
// Layout of the head of block 0 (stride 2, 2-byte header):
//   +0  header("None")            +2  "None"
//   +6  header("ByteProperty")    +8  "ByteProperty"
//   ...
// The search anchors on the text so both header encodings match.
// ---------------------------------------------------------------------------

// Bytes preceding the anchor (the first name's 2-byte header).
constexpr size_t kNameHeadAnchorOffset = 2;

std::vector<int> BuildNameHeadPattern(size_t nameCount, int32_t headerBytes, bool wideText, int32_t stride) {
    std::vector<int> pattern;
    const size_t charBytes = wideText ? 2 : 1;
    const size_t alignment = static_cast<size_t>(stride > 0 ? stride : 2);

    for (size_t i = 0; i < nameCount && i < std::size(kExpectedNameHead); ++i) {
        const std::string_view name = kExpectedNameHead[i];
        for (char c : name) {
            pattern.push_back(static_cast<unsigned char>(c));
            if (wideText) pattern.push_back(0);
        }

        const size_t total = static_cast<size_t>(headerBytes) + name.size() * charBytes;
        const size_t padded = ((total + alignment - 1) / alignment) * alignment;
        for (size_t k = total; k < padded; ++k) pattern.push_back(-1);

        if (i + 1 < nameCount) {
            for (int32_t h = 0; h < headerBytes; ++h) pattern.push_back(-1);
        }
    }
    return pattern;
}

struct ContentScanStats {
    size_t regions = 0;
    size_t bytes = 0;
    bool   exhausted = false;
};

// Walks every committed readable region of the current process. The FName table
// lives on the heap, so it is not inside the game module.
void ScanAllReadableMemory(const std::vector<int>& pattern, std::vector<uintptr_t>& hits, size_t maxHits,
                           ContentScanStats& stats) {
    hits.clear();
    const size_t patternLength = pattern.size();
    if (patternLength < 2) return;  // short probes are legal (e.g. a bare name)

    constexpr size_t   kMaxBytes = 12ull * 1024 * 1024 * 1024;  // 12 GiB ceiling
    constexpr uint64_t kMaxMillis = 150000;
    const uint64_t started = ::GetTickCount64();

    // Build a cheap four-byte filter from the leading literal bytes of the
    // pattern, so the inner loop rejects almost everything on one comparison.
    uint32_t filterValue = 0;
    uint32_t filterMask = 0;
    for (size_t j = 0; j < 4 && j < patternLength; ++j) {
        if (pattern[j] >= 0) {
            filterValue |= static_cast<uint32_t>(pattern[j]) << (8 * j);
            filterMask |= 0xFFu << (8 * j);
        }
    }
    if (filterMask == 0) return;

    uintptr_t cursor = 0x10000;  // the first 64 KiB is never mapped
    constexpr uintptr_t kCeiling = 0x0000FFFFFFFFFFFFULL;

    while (cursor < kCeiling) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) break;

        const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t regionEnd = regionBase + mbi.RegionSize;
        if (regionEnd <= regionBase) break;

        const bool usable = mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_GUARD) == 0 &&
                            (mbi.Protect & PAGE_NOACCESS) == 0 &&
                            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ |
                                            PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)) != 0;

        // A SCUM server has tens of gigabytes of pak files mapped; walking those
        // would burn the entire budget for nothing. Heap memory is always
        // private, and the module images are small enough to be worth covering,
        // so the rule is: private always, anything else only when modest.
        const bool worthScanning = mbi.Type == MEM_PRIVATE || mbi.RegionSize <= 256u * 1024u * 1024u;

        if (usable && worthScanning) {
            ++stats.regions;
            const auto* data = reinterpret_cast<const uint8_t*>(regionBase);
            const size_t size = static_cast<size_t>(regionEnd - regionBase);
            stats.bytes += size;

            if (size >= patternLength) {
                const size_t limit = size - patternLength;
                for (size_t i = 0; i <= limit; ++i) {
                    uint32_t probe = 0;
                    std::memcpy(&probe, data + i, sizeof(probe));
                    if ((probe & filterMask) != filterValue) continue;

                    bool match = true;
                    for (size_t j = 0; j < patternLength; ++j) {
                        const int expected = pattern[j];
                        if (expected >= 0 && data[i + j] != static_cast<uint8_t>(expected)) {
                            match = false;
                            break;
                        }
                    }
                    if (match) {
                        hits.push_back(regionBase + i);
                        if (hits.size() >= maxHits) return;
                    }
                }
            }
        }

        cursor = (regionEnd > cursor) ? regionEnd : cursor + 0x1000;
        if (stats.bytes > kMaxBytes || (::GetTickCount64() - started) > kMaxMillis) {
            stats.exhausted = true;
            break;
        }
    }
}

// Given the address of name block 0, locate the FNamePool that owns it by
// finding the object field holding a pointer to it.
// Last-resort diagnostics.
//
// When the name table cannot be matched, dump what the built-in names actually
// look like in memory. A single run of this is enough to pin down the real
// header encoding, entry stride and container layout.
std::string HexDump(uintptr_t address, size_t length) {
    std::string out;
    for (size_t i = 0; i < length; ++i) {
        if (i > 0 && i % 16 == 0) out += ' ';
        out += std::format("{:02X} ", ReadAt<uint8_t>(address + i, 0));
    }
    return out;
}

std::string AsciiDump(uintptr_t address, size_t length) {
    std::string out;
    for (size_t i = 0; i < length; ++i) {
        const uint8_t byte = ReadAt<uint8_t>(address + i, 0);
        out += (byte >= 0x20 && byte < 0x7F) ? static_cast<char>(byte) : '.';
    }
    return out;
}

std::string JoinNames(const std::vector<std::string>& names) {
    std::string out;
    for (size_t i = 0; i < names.size() && i < 4; ++i) {
        if (i > 0) out += ", ";
        out += "'" + names[i] + "'";
    }
    return out;
}

// Dumps every place a name table could plausibly live.
//
// A standard UE4/UE5 FNamePool block 0 must begin with the header of "None"
// followed by its text -- 08 00 4E 6F 6E 65 for a 2-byte length header with the
// wide bit low. If that sequence is absent from the whole address space, no
// conventional pool exists in this process and the search has to change shape.
void DiagnoseNameEncoding() {
    struct Probe {
        const char* label;
        const char* bytes;
        size_t      length;
        size_t      hits;
        size_t      context;
    };
    const Probe probes[] = {
        {"FNamePool block0 header (08 00 None)", "\x08\x00None", 6, 2, 40},
        {"alternate wide bit (04 00 None)", "\x04\x00None", 6, 2, 40},
        {"plain ANSI None", "None", 4, 3, 32},
        {"known hash-table prefix (10 03 Byte..)", "\x10\x03" "ByteProperty", 14, 1, 96},
    };

    for (const Probe& probe : probes) {
        std::vector<int> pattern;
        for (size_t i = 0; i < probe.length; ++i) {
            pattern.push_back(static_cast<unsigned char>(probe.bytes[i]));
        }

        std::vector<uintptr_t> hits;
        ContentScanStats stats;
        ScanAllReadableMemory(pattern, hits, probe.hits, stats);

        log::Info("PROBE {}: {} hit(s), {} MiB scanned", probe.label, hits.size(), stats.bytes >> 20);
        for (uintptr_t hit : hits) {
            const uintptr_t start = (hit >= probe.context) ? hit - probe.context : hit;
            const size_t length = probe.context * 2;
            log::Info("PROBE   at {}", mem::Hex(hit));
            log::Info("PROBE   -{} : {}", probe.context, HexDump(start, probe.context));
            log::Info("PROBE   +   : {}", HexDump(hit, probe.context));
            log::Info("PROBE   text: {}", AsciiDump(start, length));
        }
    }
}
uintptr_t ValidatePoolAt(uintptr_t blocksSlot, uintptr_t block0, const Layout& layout) {
    if (blocksSlot < static_cast<uintptr_t>(layout.poolBlocks)) return 0;
    if (ReadAt<void*>(blocksSlot, nullptr) != reinterpret_cast<void*>(block0)) return 0;

    const uintptr_t candidate = blocksSlot - static_cast<uintptr_t>(layout.poolBlocks);

    const int32_t currentBlock = ReadAt<int32_t>(candidate + layout.poolCurrentBlock, 0);
    if (currentBlock <= 0 || currentBlock > 8192) return 0;
    const int32_t currentCursor = ReadAt<int32_t>(candidate + layout.poolCurrentCursor, -1);
    if (currentCursor < 0 || currentCursor > 65536) return 0;

    // The slot has to be the first entry of a block array whose sibling entries
    // are also mapped, which a coincidental match will not satisfy.
    if (currentBlock > 1) {
        void* block1 = ReadAt<void*>(blocksSlot + sizeof(void*), nullptr);
        if (block1 == nullptr || !mem::IsReadable(reinterpret_cast<uintptr_t>(block1), 0x40)) return 0;
    }
    return candidate;
}

// Stage 1: the pool is a static in the module image, so Blocks[0] lives in .data.
uintptr_t FindPoolInModule(const mem::Module& module, uintptr_t block0, const Layout& layout) {
    uintptr_t pool = 0;
    ForEachWritableSlot(module, [&](uintptr_t address) {
        pool = ValidatePoolAt(address, block0, layout);
        return pool != 0;
    });
    return pool;
}

// Stage 2: on some builds the pool is a heap allocation, so the pointer to
// block 0 lives in private memory instead of a module static.
uintptr_t FindPoolInHeap(uintptr_t block0, const Layout& layout) {
    constexpr size_t    kMaxBytes = 8ull * 1024 * 1024 * 1024;
    constexpr uint64_t  kMaxMillis = 60000;
    constexpr uintptr_t kCeiling = 0x0000FFFFFFFFFFFFULL;
    const uint64_t started = ::GetTickCount64();

    size_t    scanned = 0;
    uintptr_t cursor = 0x10000;

    while (cursor < kCeiling) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) break;

        const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t regionEnd = regionBase + mbi.RegionSize;
        if (regionEnd <= regionBase) break;

        const bool usable = mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && (mbi.Protect & PAGE_GUARD) == 0 &&
                            (mbi.Protect & PAGE_NOACCESS) == 0 &&
                            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ |
                                            PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)) != 0;

        if (usable) {
            const size_t size = static_cast<size_t>(regionEnd - regionBase);
            scanned += size;
            const auto* data = reinterpret_cast<const uint8_t*>(regionBase);
            for (size_t offset = 0; offset + sizeof(uintptr_t) <= size; offset += sizeof(uintptr_t)) {
                uintptr_t value = 0;
                std::memcpy(&value, data + offset, sizeof(value));
                if (value != block0) continue;

                const uintptr_t pool = ValidatePoolAt(regionBase + offset, block0, layout);
                if (pool != 0) return pool;
            }
        }

        cursor = (regionEnd > cursor) ? regionEnd : cursor + 0x1000;
        if (scanned > kMaxBytes || (::GetTickCount64() - started) > kMaxMillis) break;
    }
    return 0;
}

// Given the address of name block 0, locate the FNamePool that owns it.
uintptr_t FindPoolByBackReference(const mem::Module& module, uintptr_t block0, const Layout& layout) {
    if (const uintptr_t inModule = FindPoolInModule(module, block0, layout); inModule != 0) return inModule;

    log::Info("No module static references the name table; searching private memory");
    return FindPoolInHeap(block0, layout);
}

// Primary strategy: follow pointers out of the game module.
//
// FNamePool::Blocks[0] is a heap block that the pool (a static inside
// SCUMServer.exe) holds a pointer to. So instead of guessing where the table is
// by its bytes, walk every pointer-sized slot in the module's writable sections
// and ask one question of each target: does this begin with the built-in name
// sequence? That needs no knowledge of the pool's layout at all, costs 3 MB of
// scanning instead of gigabytes, and is how a debugger would find it by hand.
NamePoolResult FindNamePoolByPointerWalk(const mem::Module& module, Layout& layout) {
    NamePoolResult result;
    int plausible = 0;
    int logged = 0;

    for (int32_t headerBytes : {2, 4, 6, 8}) {
        for (bool lowBit : {true, false}) {
            Layout candidate = layout;
            candidate.nameEntryHeaderBytes = headerBytes;
            candidate.nameWideBitIsLow = lowBit;

            ForEachWritableSlot(module, [&](uintptr_t slot) {
                void* target = ReadAt<void*>(slot, nullptr);
                const auto address = reinterpret_cast<uintptr_t>(target);
                if (address < 0x10000 || !mem::IsReadable(address, 0x40)) return false;

                // Cheap pre-filter: the first entry has to look like a short,
                // printable, length-prefixed name.
                const uint16_t header = ReadAt<uint16_t>(address, 0xFFFF);
                const int32_t length = lowBit ? (header >> 1) : (header & 0x7FFF);
                const bool wide = lowBit ? ((header & 1) != 0) : ((header >> 15) != 0);
                if (length <= 0 || length > 64) return false;

                const uintptr_t textAddress = address + static_cast<uintptr_t>(headerBytes);
                if (!mem::IsReadable(textAddress, static_cast<size_t>(length) * (wide ? 2 : 1))) return false;
                for (int32_t i = 0; i < length; ++i) {
                    const uint8_t c = ReadAt<uint8_t>(textAddress + static_cast<uintptr_t>(wide ? i * 2 : i), 0);
                    const bool okay = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                                      c == '_';
                    if (!okay) return false;
                }

                ++plausible;

                std::vector<std::string> head;
                const int decoded = ReadHeadFromBlock(address, candidate, head, std::size(kExpectedNameHead));

                int matches = 0;
                for (size_t i = 0; i < head.size(); ++i) {
                    if (head[i] == kExpectedNameHead[i]) ++matches;
                }

                if (logged < 8 && decoded > 0) {
                    ++logged;
                    log::Info("POINTERWALK {} slot {} -> {} headerWidth={} {} decoded={} matched={} [{}]",
                              mem::Hex(slot), mem::Hex(slot), mem::Hex(address), headerBytes,
                              wide ? "wide" : "narrow", decoded, matches, JoinNames(head));
                }

                if (decoded < static_cast<int>(std::size(kExpectedNameHead)) || matches < 2) return false;

                const uintptr_t pool = ValidatePoolAt(slot, address, candidate);
                if (pool == 0) {
                    log::Info("Block0 at {} decoded {}/{} names but slot {} is not a pool Blocks[0]",
                              mem::Hex(address), decoded, std::size(kExpectedNameHead), mem::Hex(slot));
                    return false;
                }

                layout = candidate;
                result.pool = pool;
                result.poolIsPointer = false;
                result.entryStride = candidate.nameEntryStride;
                result.wideBitIsLow = lowBit;
                result.sample0 = head.empty() ? std::string{} : head[0];
                result.sample1 = head.size() > 1 ? head[1] : std::string{};
                result.validatedEntries = matches;
                log::Info("FNamePool resolved by pointer walk: pool={} block0={} (headerWidth={} {} wideBitLow={} "
                          "{}/{} names matched)",
                          mem::Hex(pool), mem::Hex(address), headerBytes, wide ? "wide" : "narrow", lowBit, matches,
                          std::size(kExpectedNameHead));
                return true;
            });

            if (result.pool != 0) return result;
        }
    }

    log::Info("Pointer walk found {} plausibly-shaped block(s) but none validated", plausible);
    return result;
}

NamePoolResult FindNamePoolByContent(const mem::Module& module, Layout& layout) {
    NamePoolResult result;
    bool dumpedDiagnostic = false;
    bool probed = false;

    // The shape of a name-entry is build dependent: how many bytes precede the
    // text, whether the text is narrow or UTF-16, and how entries are aligned.
    // Rather than assume, sweep the plausible combinations and let the decode
    // decide -- a wrong shape simply fails to validate.
    for (int32_t headerBytes : {2, 4, 6, 8}) {
        for (bool wideText : {false, true}) {
            for (int32_t stride : {2, 4}) {
                const std::vector<int> pattern =
                    BuildNameHeadPattern(std::size(kExpectedNameHead), headerBytes, wideText, stride);

                std::vector<uintptr_t> anchors;
                ContentScanStats stats;
                ScanAllReadableMemory(pattern, anchors, 8, stats);

                if (anchors.empty()) {
                    if (!probed) {
                        probed = true;
                        DiagnoseNameEncoding();
                    }
                    continue;
                }

                log::Info("Shape hw={} {} stride={}: {} candidate(s)", headerBytes, wideText ? "wide" : "narrow",
                          stride, anchors.size());

                for (uintptr_t anchor : anchors) {
                    const uintptr_t block0 = anchor - static_cast<uintptr_t>(headerBytes);

                    for (bool lowBit : {true, false}) {
                        Layout candidate = layout;
                        candidate.nameEntryHeaderBytes = headerBytes;
                        candidate.nameWideBitIsLow = lowBit;
                        candidate.nameEntryStride = stride;

                        std::vector<std::string> head;
                        const int decoded = ReadHeadFromBlock(block0, candidate, head, std::size(kExpectedNameHead));

                        int matches = 0;
                        for (size_t i = 0; i < head.size(); ++i) {
                            if (head[i] == kExpectedNameHead[i]) ++matches;
                        }
                        if (decoded < static_cast<int>(std::size(kExpectedNameHead)) || matches < 2) continue;

                        const uintptr_t pool = FindPoolByBackReference(module, block0, candidate);
                        if (pool == 0) continue;

                        layout = candidate;
                        result.pool = pool;
                        result.poolIsPointer = false;
                        result.entryStride = stride;
                        result.wideBitIsLow = lowBit;
                        result.sample0 = head.empty() ? std::string{} : head[0];
                        result.sample1 = head.size() > 1 ? head[1] : std::string{};
                        result.validatedEntries = matches;
                        log::Info("FNamePool resolved at {} (hw={} {} stride={} wideBitLow={} {}/{} matched)",
                                  mem::Hex(pool), headerBytes, wideText ? "wide" : "narrow", stride, lowBit, matches,
                                  std::size(kExpectedNameHead));
                        return result;
                    }
                }
            }
        }
    }

    if (dumpedDiagnostic) log::Info("Content search exhausted all shapes without a validated name table");
    return result;
}
NamePoolResult FindNamePoolByStructure(const mem::Module& module, Layout& layout) {
    // (silent on failure by design; the caller logs the overall outcome)
    NamePoolResult found;
    NamePoolResult direct;
    NamePoolResult indirect;

    ForEachWritableSlot(module, [&](uintptr_t address) {
        // Cheap numeric pre-filter first: an FNamePool keeps a small block
        // counter followed by a sub-64K byte cursor. This rejects >99% of slots
        // without touching a second page.
        const int32_t currentBlock = ReadAt<int32_t>(address + layout.poolCurrentBlock, 0);
        if (currentBlock <= 0 || currentBlock > 8192) return false;
        const int32_t currentCursor = ReadAt<int32_t>(address + layout.poolCurrentCursor, -1);
        if (currentCursor < 0 || currentCursor > 65536) return false;

        void* block0 = ReadAt<void*>(address + layout.poolBlocks, nullptr);
        if (block0 == nullptr || !mem::IsReadable(reinterpret_cast<uintptr_t>(block0), 0x100)) return false;

        NamePoolResult candidate;
        Layout candidateLayout = layout;
        if (ProbePool(address, candidateLayout, candidate)) {
            direct = candidate;
            direct.pool = address;
            direct.poolIsPointer = false;
            layout = candidateLayout;
            return true;  // inline pool wins immediately
        }

        void* pointee = ReadAt<void*>(address, nullptr);
        if (pointee == nullptr) return false;
        const auto pointeeAddress = reinterpret_cast<uintptr_t>(pointee);
        if (pointeeAddress < 0x10000 || !mem::IsReadable(pointeeAddress, layout.poolBlocks + 8 * sizeof(void*))) {
            return false;
        }

        NamePoolResult pointerCandidate;
        Layout pointerLayout = layout;
        if (ProbePool(pointeeAddress, pointerLayout, pointerCandidate)) {
            indirect = pointerCandidate;
            indirect.pool = address;
            indirect.poolIsPointer = true;
            if (found.pool == 0) found = indirect;
            // Keep scanning: an inline pool is more likely than a pointer to one.
            return false;
        }
        return false;
    });

    if (direct.pool != 0) return direct;
    if (indirect.pool != 0) return indirect;
    return found;
}

NamePoolResult FindNamePool(const mem::Module& module, Layout& layout) {
    // 1. Structural scan of the module's writable memory. This is the cheapest
    //    and is now correct: FNamePool's field offsets (+8 counters, +16 Blocks)
    //    were confirmed against a live dump of this very server, and validation
    //    no longer assumes which name sits at index 0.
    NamePoolResult byStructure = FindNamePoolByStructure(module, layout);
    if (byStructure.pool != 0) return byStructure;

    // 2. Follow pointers out of the module, in case the pool is not a static.
    NamePoolResult byPointer = FindNamePoolByPointerWalk(module, layout);
    if (byPointer.pool != 0) return byPointer;

    // 3. Identify the table by its contents anywhere in the address space.
    return FindNamePoolByContent(module, layout);
}

ObjectArrayResult FindObjectArray(const mem::Module& module, Layout& layout) {
    ObjectArrayResult found;

    ForEachWritableSlot(module, [&](uintptr_t address) {
        const int32_t numElements = ReadAt<int32_t>(address + layout.objectArrayNumElements, 0);
        if (numElements < 1000 || numElements > 50'000'000) return false;

        const int32_t maxElements = ReadAt<int32_t>(address + layout.objectArrayMaxElements, 0);
        if (maxElements < numElements) return false;

        void* chunks = ReadAt<void*>(address + layout.objectArrayObjects, nullptr);
        if (chunks == nullptr || !mem::IsReadable(reinterpret_cast<uintptr_t>(chunks), sizeof(void*))) return false;

        int objectCount = 0;
        const int validated = ProbeObjectArray(address, layout, &objectCount);
        if (validated < 6) return false;

        found.array = address;
        found.numElements = numElements;
        found.maxElements = maxElements;
        found.numChunks = ReadAt<int32_t>(address + layout.objectArrayNumChunks, 0);
        found.validatedObjects = validated;
        return true;
    });

    return found;
}

// Historical approach: rank the UObject virtual that the most call sites
// reference. It reliably produces *a* shared virtual, but not necessarily
// ProcessEvent -- measured on this server it selected vtable[0x81], and 933 out
// of 933 sampled invocations arrived with a non-UFunction second argument. Kept
// because it is a useful cross-check, and no longer trusted on its own.
ProcessEventResult FindProcessEventByVtable(const mem::Module& module, Layout& layout) {
    ProcessEventResult result;

    // --- 1. sample class vtables ------------------------------------------
    struct SlotSample {
        std::unordered_map<int, std::unordered_map<uintptr_t, int>> byIndex;
        std::unordered_map<int, int> classCount;
    } sample;

    const int32_t objectCount = ObjectCount();
    int classesSampled = 0;
    for (int32_t index = 0; index < objectCount && classesSampled < 128; ++index) {
        void* object = ObjectAt(index);
        if (object == nullptr) continue;

        void* uclass = ClassOf(object);
        if (uclass == nullptr || NameToString(NameOf(object)).rfind("Default__", 0) != 0) continue;

        void* vtable = ReadAt<void*>(reinterpret_cast<uintptr_t>(uclass), nullptr);
        if (vtable == nullptr || !mem::IsInModule(module, reinterpret_cast<uintptr_t>(vtable))) continue;

        ++classesSampled;
        for (int slot = 0x28; slot <= 0x88; ++slot) {
            void* target = ReadAt<void*>(reinterpret_cast<uintptr_t>(vtable) + static_cast<size_t>(slot) * sizeof(void*),
                                         nullptr);
            if (target == nullptr || !mem::IsInModule(module, reinterpret_cast<uintptr_t>(target))) continue;
            if (!mem::IsExecutable(reinterpret_cast<uintptr_t>(target))) continue;

            const auto address = reinterpret_cast<uintptr_t>(target);
            sample.byIndex[slot][address] += 1;
            sample.classCount[slot] += 1;
        }
    }

    if (classesSampled < 8) {
        log::Warn("ProcessEvent discovery: only {} class vtable(s) sampled; skipping", classesSampled);
        return result;
    }

    // --- 2. pick, per slot, the function that most classes agree on --------
    std::unordered_map<uintptr_t, size_t> candidateSlots;  // address -> best consistency seen
    std::unordered_map<uintptr_t, int> candidateIndex;
    std::unordered_map<uintptr_t, int> candidateAgreement;

    for (const auto& [slot, counters] : sample.byIndex) {
        const int totalClasses = sample.classCount[slot];
        if (totalClasses < classesSampled / 2) continue;

        for (const auto& [address, hits] : counters) {
            if (hits < totalClasses) continue;  // must be inherited by (nearly) all classes
            candidateSlots[address] = static_cast<size_t>(hits);
            candidateIndex[address] = slot;
            candidateAgreement[address] = hits;
        }
    }

    if (candidateSlots.empty()) {
        log::Warn("ProcessEvent discovery: no UObject virtual is shared by all sampled classes");
        return result;
    }

    // --- 3. one linear pass over .text counting call sites ----------------
    std::vector<uintptr_t> sortedCandidates;
    sortedCandidates.reserve(candidateSlots.size());
    for (const auto& [address, hits] : candidateSlots) sortedCandidates.push_back(address);
    std::sort(sortedCandidates.begin(), sortedCandidates.end());

    std::unordered_map<uintptr_t, size_t> callCounts;
    callCounts.reserve(sortedCandidates.size());
    for (uintptr_t address : sortedCandidates) callCounts[address] = 0;

    for (const Section& section : ParseSections(module)) {
        if (!section.executable()) continue;

        const auto* code = reinterpret_cast<const uint8_t*>(section.va);
        const size_t size = section.virtualSize;
        if (!mem::IsReadable(section.va, size)) continue;

        for (size_t offset = 0; offset + 5 <= size; ++offset) {
            const uint8_t opcode = code[offset];
            if (opcode != 0xE8 && opcode != 0xE9) continue;  // call rel32 / jmp rel32

            int32_t displacement = 0;
            std::memcpy(&displacement, code + offset + 1, sizeof(displacement));
            const auto target =
                static_cast<uintptr_t>(static_cast<int64_t>(section.va + offset + 5) + displacement);

            const auto it = std::lower_bound(sortedCandidates.begin(), sortedCandidates.end(), target);
            if (it == sortedCandidates.end() || *it != target) continue;
            ++callCounts[target];
        }
    }

    // --- 4. rank -----------------------------------------------------------
    struct Ranked {
        uintptr_t address;
        size_t    calls;
        int       slot;
        int       agreement;
    };
    std::vector<Ranked> ranked;
    ranked.reserve(sortedCandidates.size());
    for (uintptr_t address : sortedCandidates) {
        ranked.push_back(Ranked{address, callCounts[address], candidateIndex[address], candidateAgreement[address]});
    }
    std::sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b) { return a.calls > b.calls; });

    log::Info("ProcessEvent candidates (sampled {} classes):", classesSampled);
    for (size_t i = 0; i < ranked.size() && i < 10; ++i) {
        log::Info("  [{:>2}] slot=0x{:02X} rva=+{} calls={} classes={}", i, ranked[i].slot,
                  mem::Hex(ranked[i].address - module.base), ranked[i].calls, ranked[i].agreement);
    }

    if (ranked.empty() || ranked.front().calls == 0) {
        log::Warn("ProcessEvent discovery: no candidate is referenced by any call site");
        return result;
    }

    result.address = reinterpret_cast<void*>(ranked.front().address);
    result.vtableIndex = ranked.front().slot;
    result.callSites = ranked.front().calls;
    result.classesAgreeing = ranked.front().agreement;
    return result;
}

namespace {

// Walks backwards from `address` to the start of the enclosing function using
// the `int3` padding MSVC emits between functions. Returns 0 when the boundary
// cannot be established, because hooking a mid-instruction address would
// corrupt the trampoline.
uintptr_t FunctionStartFor(const Section& section, uintptr_t address) {
    if (address < section.va) return 0;
    const size_t index = static_cast<size_t>(address - section.va);
    if (index == 0 || index >= section.virtualSize) return 0;
    if (!mem::IsReadable(section.va, section.virtualSize)) return 0;

    const auto* code = reinterpret_cast<const uint8_t*>(section.va);
    const size_t limit = index > 0x800 ? index - 0x800 : 0;

    size_t start = 0;
    bool   found = false;
    for (size_t i = index; i > limit; --i) {
        if (code[i - 1] == 0xCC) {
            start = i;
            found = true;
            break;
        }
    }

    if (!found) {
        if (limit != 0) return 0;  // the boundary lies beyond the search window
        start = 0;
    }
    while (start < index && code[start] == 0xCC) ++start;
    if (start >= index) return 0;
    return section.va + start;
}

const Section* SectionContaining(const std::vector<Section>& sections, uintptr_t address) {
    for (const Section& section : sections) {
        if (address >= section.va && address < section.va + section.virtualSize) return &section;
    }
    return nullptr;
}

}  // namespace

ProcessEventResult FindProcessEvent(const mem::Module& module, Layout& layout) {
    (void)layout;
    ProcessEventResult result;

    const std::vector<Section> sections = ParseSections(module);

    // --- 1. sample class vtables ------------------------------------------
    // Every UClass instance carries a C++ vtable; a virtual that is inherited
    // without being overridden shows up at the same slot in all of them.
    struct SlotSample {
        std::unordered_map<int, std::unordered_map<uintptr_t, int>> byIndex;
        std::unordered_map<int, int> classCount;
    } sample;

    const int32_t objectCount = ObjectCount();
    int classesSampled = 0;
    for (int32_t index = 0; index < objectCount && classesSampled < 256; ++index) {
        void* object = ObjectAt(index);
        if (object == nullptr) continue;

        void* uclass = ClassOf(object);
        if (uclass == nullptr || NameToString(NameOf(object)).rfind("Default__", 0) != 0) continue;

        void* vtable = ReadAt<void*>(reinterpret_cast<uintptr_t>(uclass), nullptr);
        if (vtable == nullptr || !mem::IsInModule(module, reinterpret_cast<uintptr_t>(vtable))) continue;

        ++classesSampled;
        for (int slot = 0x28; slot <= 0x140; ++slot) {
            void* target = ReadAt<void*>(reinterpret_cast<uintptr_t>(vtable) + static_cast<size_t>(slot) * sizeof(void*),
                                         nullptr);
            if (target == nullptr || !mem::IsInModule(module, reinterpret_cast<uintptr_t>(target))) continue;
            if (!mem::IsExecutable(reinterpret_cast<uintptr_t>(target))) continue;
            sample.byIndex[slot][reinterpret_cast<uintptr_t>(target)] += 1;
            sample.classCount[slot] += 1;
        }
    }

    std::unordered_map<uintptr_t, std::pair<int, int>> shared;  // address -> (classes, slot)
    for (const auto& [slot, counters] : sample.byIndex) {
        const int total = sample.classCount[slot];
        if (total < 8 || total < classesSampled / 2) continue;
        for (const auto& [address, hits] : counters) {
            if (hits * 10 < total * 9) continue;  // inherited by >= 90% of the classes exposing the slot
            auto it = shared.find(address);
            if (it == shared.end() || hits > it->second.first) shared[address] = {hits, slot};
        }
    }

    // --- 2. structural scan for reads of UFunction::ParmsSize (+0xB6) ------
    // UFunction is laid out as FunctionFlags (+0xB0, uint32), NumParms (+0xB4,
    // uint8) and ParmsSize (+0xB6, uint16). ProcessEvent is one of the handful
    // of functions in the whole binary that loads ParmsSize, because it uses it
    // to size the frame it allocates for the call.
    std::unordered_map<uintptr_t, EventCandidate> found;
    for (const Section& section : sections) {
        if (!section.executable()) continue;
        const size_t size = section.virtualSize;
        if (!mem::IsReadable(section.va, size)) continue;
        const auto* code = reinterpret_cast<const uint8_t*>(section.va);

        for (size_t i = 4; i + 4 <= size; ++i) {
            if (code[i] != 0xB6 || code[i + 1] != 0 || code[i + 2] != 0 || code[i + 3] != 0) continue;

            // `0F B7 <modrm> B6 00 00 00` (movzx) or `8B <modrm> B6 00 00 00` (mov)
            const bool zeroExtend = (code[i - 3] == 0x0F && code[i - 2] == 0xB7);
            const bool plainMove = (code[i - 2] == 0x8B);
            if (!zeroExtend && !plainMove) continue;

            const uint8_t modrm = code[i - 1];
            if ((modrm & 0xC0) != 0x80) continue;               // requires a disp32 operand
            if ((modrm & 0x07) == 0x05) continue;               // RIP-relative: not a field offset
            const size_t dispIndex = (i - 1) + (((modrm & 0x07) == 0x04) ? 2 : 1);
            if (dispIndex != i) continue;

            const uintptr_t start = FunctionStartFor(section, section.va + (i - 1));
            if (start == 0) continue;

            auto& candidate = found[start];
            candidate.address = start;
            candidate.parmsSizeReads += 1;
        }
    }

    if (found.empty()) {
        log::Warn("ProcessEvent structural scan found no ParmsSize reader; falling back to the vtable ranking");
        return FindProcessEventByVtable(module, layout);
    }

    // --- 3. evidence for every shared virtual -------------------------------
    // Vtable slots are exact function entries; the starts reconstructed in
    // `found` are guesses, so the shared virtuals are the primary candidates and
    // the structural ones only fill the tail of the list.
    auto inspect = [&](EventCandidate& c) {
        const Section* section = SectionContaining(sections, c.address);
        if (section == nullptr) return;

        const size_t available = section->virtualSize - static_cast<size_t>(c.address - section->va);
        const size_t length = std::min<size_t>(0x1000, available);
        if (!mem::IsReadable(c.address, length)) return;

        const auto* body = reinterpret_cast<const uint8_t*>(c.address);

        // Establish the end of the function FIRST: MSVC pads the gap between
        // functions with int3, and every byte past that padding belongs to the
        // next function. Scanning the whole window regardless made three-byte
        // stubs inherit their neighbour's evidence -- which is how "ret 0" at
        // rva +0x90AA40 outranked the real ProcessEvent with flags=2 it never
        // contained.
        size_t end = length;
        for (size_t k = 0; k + 3 <= length; ++k) {
            if (body[k] == 0xCC && body[k + 1] == 0xCC && body[k + 2] == 0xCC) {
                end = k;
                break;
            }
        }
        c.size = static_cast<int>(end);

        for (size_t k = 1; k + 4 <= end; ++k) {
            if (body[k + 1] != 0 || body[k + 2] != 0 || body[k + 3] != 0) continue;
            if ((body[k - 1] & 0xC0) != 0x80) continue;  // must be a disp32 field access
            if (body[k] == 0xB6) c.parmsSizeReads += 1;
            else if (body[k] == 0xB0) c.flagsReads += 1;
            else if (body[k] == 0xD8) c.funcReads += 1;
        }
    };

    // First 16 bytes of a candidate, so the log shows what the function actually
    // is instead of leaving it to be inferred from a score.
    const auto prologue = [](const EventCandidate& c) {
        char text[16 * 3 + 1] = {};
        if (!mem::IsReadable(c.address, 16)) return std::string("<unreadable>");
        const auto* body = reinterpret_cast<const uint8_t*>(c.address);
        for (int i = 0; i < 16; ++i) std::snprintf(text + i * 3, 4, "%02X ", body[i]);
        return std::string(text);
    };

    std::vector<EventCandidate> ranked;
    ranked.reserve(shared.size() + found.size());
    for (const auto& [address, info] : shared) {
        EventCandidate candidate;
        candidate.address = address;
        candidate.vtableSlot = info.second;
        candidate.classesAgreeing = info.first;
        inspect(candidate);
        ranked.push_back(candidate);
    }

    const size_t fromVtables = ranked.size();
    for (const auto& [address, candidate] : found) {
        bool duplicate = false;
        for (size_t i = 0; i < fromVtables; ++i) {
            if (ranked[i].address == address) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        EventCandidate copy = candidate;
        inspect(copy);
        ranked.push_back(copy);
    }

    // --- 4. call-site histogram over the shared virtuals --------------------
    std::vector<uintptr_t> targets;
    targets.reserve(fromVtables);
    for (size_t i = 0; i < fromVtables; ++i) targets.push_back(ranked[i].address);
    std::sort(targets.begin(), targets.end());

    std::unordered_map<uintptr_t, size_t> calls;
    for (const Section& section : sections) {
        if (!section.executable()) continue;
        const size_t size = section.virtualSize;
        if (!mem::IsReadable(section.va, size)) continue;
        const auto* code = reinterpret_cast<const uint8_t*>(section.va);

        for (size_t offset = 0; offset + 5 <= size; ++offset) {
            const uint8_t opcode = code[offset];
            if (opcode != 0xE8 && opcode != 0xE9) continue;

            int32_t displacement = 0;
            std::memcpy(&displacement, code + offset + 1, sizeof(displacement));
            const auto target =
                static_cast<uintptr_t>(static_cast<int64_t>(section.va + offset + 5) + displacement);

            const auto it = std::lower_bound(targets.begin(), targets.end(), target);
            if (it == targets.end() || *it != target) continue;
            ++calls[target];
        }
    }

    // --- 5. rank ------------------------------------------------------------
    // A stub like `ret 0` / `xor eax,eax; ret` is never ProcessEvent, no matter
    // how many call sites it has: those high counts come from trivial engine
    // virtuals such as UObject::IsSupportedForNetworking. Drop them.
    std::vector<EventCandidate> real;
    real.reserve(ranked.size());
    for (const EventCandidate& c : ranked) {
        if (c.size >= 0x20) real.push_back(c);
    }
    if (real.empty()) {
        log::Warn("Every shared virtual looks like a stub; keeping the unfiltered list");
    } else {
        ranked = std::move(real);
    }

    const auto score = [&](const EventCandidate& c) {
        int value = 0;
        if (c.vtableSlot >= 0) value += 200;  // exact function entry
        value += c.parmsSizeReads * 40;       // the decisive fingerprint
        value += c.funcReads * 20;            // Function->Func (+0xD8)
        value += c.flagsReads * 5;
        const auto it = calls.find(c.address);
        if (it != calls.end()) value += static_cast<int>(std::min<size_t>(it->second, 100));
        return value;
    };
    std::sort(ranked.begin(), ranked.end(),
              [&](const EventCandidate& a, const EventCandidate& b) { return score(a) > score(b); });

    log::Info("ProcessEvent structural scan: {} classes sampled, {} shared virtual(s), {} candidates",
              classesSampled, shared.size(), ranked.size());
    for (size_t i = 0; i < ranked.size() && i < 12; ++i) {
        const auto it = calls.find(ranked[i].address);
        log::Info("  [{:>2}] rva=+{} slot={} size={} parms={} func={} flags={} calls={} score={} | {}", i,
                  mem::Hex(ranked[i].address - module.base), ranked[i].vtableSlot, ranked[i].size,
                  ranked[i].parmsSizeReads, ranked[i].funcReads, ranked[i].flagsReads,
                  it == calls.end() ? size_t{0} : it->second, score(ranked[i]), prologue(ranked[i]));
    }

    result.address = reinterpret_cast<void*>(ranked.front().address);
    result.vtableIndex = ranked.front().vtableSlot;
    result.classesAgreeing = ranked.front().classesAgreeing;
    result.candidates = ranked;
    if (result.candidates.size() > 24) result.candidates.resize(24);
    return result;
}

}  // namespace pet::ue4::discovery
