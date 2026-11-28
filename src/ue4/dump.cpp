#include "ue4/dump.h"

#include <windows.h>

#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "core/log.h"
#include "ue4/fname_pool.h"
#include "ue4/object_array.h"
#include "ue4/offsets.h"
#include "ue4/ue_types.h"

namespace pet::ue4 {
namespace {

struct SectionRange {
    std::string name;
    uintptr_t   va = 0;
    size_t      size = 0;
    bool        writable = false;
};

std::vector<SectionRange> WritableSections(const mem::Module& module) {
    std::vector<SectionRange> out;
    if (!module.base) return out;

    IMAGE_DOS_HEADER dos{};
    if (!mem::IsReadable(module.base, sizeof(dos))) return out;
    std::memcpy(&dos, reinterpret_cast<const void*>(module.base), sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE) return out;

    IMAGE_NT_HEADERS64 nt{};
    if (!mem::IsReadable(module.base + static_cast<uintptr_t>(dos.e_lfanew), sizeof(nt))) return out;
    std::memcpy(&nt, reinterpret_cast<const void*>(module.base + dos.e_lfanew), sizeof(nt));

    const uintptr_t table = module.base + static_cast<uintptr_t>(dos.e_lfanew) + sizeof(DWORD) +
                            sizeof(IMAGE_FILE_HEADER) + nt.FileHeader.SizeOfOptionalHeader;

    for (int i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
        IMAGE_SECTION_HEADER header{};
        if (!mem::IsReadable(table + static_cast<uintptr_t>(i) * sizeof(header), sizeof(header))) break;
        std::memcpy(&header, reinterpret_cast<const void*>(table + static_cast<uintptr_t>(i) * sizeof(header)),
                    sizeof(header));

        SectionRange range;
        char name[9]{};
        std::memcpy(name, header.Name, 8);
        range.name = name;
        range.va = module.base + header.VirtualAddress;
        range.size = header.Misc.VirtualSize ? header.Misc.VirtualSize : header.SizeOfRawData;
        range.writable = (header.Characteristics & IMAGE_SCN_MEM_WRITE) != 0;
        out.push_back(std::move(range));
    }
    return out;
}

std::string HexBytes(uintptr_t address, size_t length) {
    std::string out;
    for (size_t i = 0; i < length; ++i) {
        out += std::format("{:02X} ", ReadAt<uint8_t>(address + i, 0));
    }
    return out;
}

std::string AsciiBytes(uintptr_t address, size_t length) {
    std::string out;
    for (size_t i = 0; i < length; ++i) {
        const uint8_t byte = ReadAt<uint8_t>(address + i, 0);
        out += (byte >= 0x20 && byte < 0x7F) ? static_cast<char>(byte) : '.';
    }
    return out;
}

// Finds every occurrence of `needle` and reports those whose preceding bytes
// look like a name-entry header: a small length with the following text being
// printable and exactly that long.
void SurveyNames(std::ofstream& out, const char* needle, size_t maxHits, size_t context) {
    const size_t needleLength = std::strlen(needle);
    constexpr uintptr_t kCeiling = 0x0000FFFFFFFFFFFFULL;

    size_t reported = 0;
    size_t total = 0;
    size_t scannedMiB = 0;
    uintptr_t cursor = 0x10000;

    while (cursor < kCeiling && reported < maxHits) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) break;

        const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t regionEnd = regionBase + mbi.RegionSize;
        if (regionEnd <= regionBase) break;

        const bool usable = mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_GUARD) == 0 &&
                            (mbi.Protect & PAGE_NOACCESS) == 0 &&
                            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ |
                                            PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)) != 0;
        const bool worthScanning = mbi.Type == MEM_PRIVATE || mbi.RegionSize <= 256u * 1024u * 1024u;

        if (usable && worthScanning) {
            const auto* data = reinterpret_cast<const uint8_t*>(regionBase);
            const size_t size = static_cast<size_t>(regionEnd - regionBase);
            scannedMiB += size >> 20;

            if (size > needleLength) {
                for (size_t i = 0; i + needleLength <= size; ++i) {
                    if (data[i] != static_cast<uint8_t>(needle[0])) continue;
                    if (std::memcmp(data + i, needle, needleLength) != 0) continue;

                    ++total;
                    if (reported >= maxHits) break;

                    // Does the pair of bytes before it look like a header whose
                    // length matches the text that follows?
                    const uintptr_t hit = regionBase + i;
                    bool plausible = false;
                    for (int32_t headerBytes : {2, 4, 6}) {
                        if (i < static_cast<size_t>(headerBytes)) continue;
                        const uint16_t header = ReadAt<uint16_t>(hit - static_cast<uintptr_t>(headerBytes), 0xFFFF);
                        const int32_t length = header >> 1;
                        const int32_t lengthAlt = header & 0x7FFF;
                        if ((length == static_cast<int32_t>(needleLength)) ||
                            (lengthAlt == static_cast<int32_t>(needleLength))) {
                            plausible = true;
                            break;
                        }
                    }
                    if (!plausible) continue;

                    ++reported;
                    const uintptr_t start = (hit >= context) ? hit - context : hit;
                    out << "hit " << reported << " at 0x" << std::hex << hit << std::dec << "\n";
                    out << "  pre  : " << HexBytes(start, context) << "\n";
                    out << "  post : " << HexBytes(hit, context) << "\n";
                    out << "  text : " << AsciiBytes(start, context * 2) << "\n\n";
                }
            }
        }

        cursor = (regionEnd > cursor) ? regionEnd : cursor + 0x1000;
    }

    out << "-- '" << needle << "': " << total << " total occurrence(s), " << reported << " with a plausible header, "
        << scannedMiB << " MiB scanned\n\n";
}

}  // namespace

void WriteMemoryDump(const std::filesystem::path& directory) {
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);

    const Resolved& resolved = Get();
    if (!resolved.module.valid()) {
        log::Warn("WriteMemoryDump: no host module");
        return;
    }

    size_t dataBytes = 0;
    {
        std::ofstream out(directory / "module_data.bin", std::ios::binary | std::ios::trunc);
        if (out) {
            for (const SectionRange& section : WritableSections(resolved.module)) {
                if (!section.writable || section.size == 0) continue;
                if (section.name == ".reloc" || section.name == ".rsrc") continue;
                if (!mem::IsReadable(section.va, section.size)) continue;
                out.write(reinterpret_cast<const char*>(section.va), static_cast<std::streamsize>(section.size));
                dataBytes += section.size;
                log::Info("WriteMemoryDump: wrote section {} at {} ({} bytes)", section.name, mem::Hex(section.va),
                          section.size);
            }
        }
    }

    {
        std::ofstream out(directory / "namesurvey.txt", std::ios::trunc);
        if (out) {
            out << "module base 0x" << std::hex << resolved.module.base << std::dec << "\n";
            out << "module_data.bin holds the writable sections, " << dataBytes << " bytes\n\n";
            SurveyNames(out, "None", 24, 24);
            SurveyNames(out, "ByteProperty", 8, 32);
        }
    }

    // Locate the FNamePool structurally -- the same signature that was confirmed
    // offline against a live dump: a run of 64 KiB-aligned heap pointers preceded
    // by a plausible CurrentBlock / CurrentByteCursor pair. Then dump its first
    // name block, which is the one thing still unknown about this build.
    {
        size_t   bestRun = 0;
        uintptr_t bestBlocks = 0;
        int32_t  bestBlock = 0;
        int32_t  bestCursor = 0;

        for (const SectionRange& section : WritableSections(resolved.module)) {
            if (!section.writable || section.size < 0x40) continue;
            if (section.name == ".reloc" || section.name == ".rsrc") continue;
            if (!mem::IsReadable(section.va, section.size)) continue;

            for (size_t offset = 16; offset + 8 <= section.size; offset += 8) {
                const uintptr_t slot = section.va + offset;
                const int32_t currentBlock = ReadAt<int32_t>(slot - 8, 0);
                if (currentBlock < 1 || currentBlock > 8192) continue;
                const int32_t currentCursor = ReadAt<int32_t>(slot - 4, -1);
                if (currentCursor < 0 || currentCursor > 65536) continue;

                size_t run = 0;
                for (size_t k = 0; k < 512; ++k) {
                    void* value = ReadAt<void*>(slot + k * sizeof(void*), nullptr);
                    const auto address = reinterpret_cast<uintptr_t>(value);
                    if (address < 0x10000 || address > 0x00007FFFFFFFFFFFULL) break;
                    if ((address % 0x10000) != 0) break;
                    ++run;
                }
                if (run > bestRun) {
                    bestRun = run;
                    bestBlocks = slot;
                    bestBlock = currentBlock;
                    bestCursor = currentCursor;
                }
            }
        }

        if (bestRun >= 4) {
            const uintptr_t pool = bestBlocks - 0x10;
            const auto block0 = ReadAt<uintptr_t>(bestBlocks, 0);
            log::Info("WriteMemoryDump: FNamePool candidate pool={} Blocks={} run={} CurrentBlock={} CurrentCursor={}",
                      mem::Hex(pool), mem::Hex(bestBlocks), bestRun, bestBlock, bestCursor);
            log::Info("WriteMemoryDump: Blocks[0]={}", mem::Hex(block0));

            {
                std::ofstream out(directory / "pool.txt", std::ios::trunc);
                if (out) {
                    out << "pool        0x" << std::hex << pool << "\n";
                    out << "Blocks      0x" << bestBlocks << "\n";
                    out << "block count " << std::dec << bestRun << "\n";
                    out << "CurrentBlock  " << bestBlock << "\n";
                    out << "CurrentCursor " << bestCursor << "\n";
                    out << "Blocks[0]    0x" << std::hex << block0 << "\n";
                }
            }

            // Also dump the neighbourhood of every heap occurrence of a
            // length-prefixed "None": that is the strongest remaining candidate
            // for the real table, and it is not in .data so no offline dump so
            // far could see it.
            {
                std::vector<int> pattern = {0x08, 0x00, 'N', 'o', 'n', 'e'};
                std::vector<uintptr_t> hits;
                for (uintptr_t start = 0x10000; start < 0x00007FFFFFFFFFFFULL && hits.size() < 4;) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (::VirtualQuery(reinterpret_cast<LPCVOID>(start), &mbi, sizeof(mbi)) == 0) break;
                    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                    const uintptr_t end = base + mbi.RegionSize;
                    if (end <= base) break;
                    const bool usable = mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                                        (mbi.Protect & PAGE_GUARD) == 0 && (mbi.Protect & PAGE_NOACCESS) == 0;
                    if (usable) {
                        const auto* data = reinterpret_cast<const uint8_t*>(base);
                        const size_t size = static_cast<size_t>(end - base);
                        for (size_t i = 0; i + pattern.size() <= size; ++i) {
                            if (data[i] != 0x08 || data[i + 1] != 0x00 || data[i + 2] != 'N') continue;
                            if (std::memcmp(data + i, "None", 4) != 0) continue;
                            hits.push_back(base + i);
                            if (hits.size() >= 4) break;
                        }
                    }
                    start = end;
                }
                {
                    std::ofstream index(directory / "none_hits.txt", std::ios::trunc);
                    if (index) {
                        index << hits.size() << " hit(s) of 08 00 'None' in private memory\n";
                        for (uintptr_t h : hits) index << "  0x" << std::hex << h << std::dec << "\n";
                    }
                }
                int which = 0;
                for (uintptr_t h : hits) {
                    const uintptr_t from = (h > 0x1000) ? h - 0x1000 : h;
                    if (!mem::IsReadable(from, 0x20000)) continue;
                    std::ofstream out(directory / ("none_region_" + std::to_string(which++) + ".bin"),
                                      std::ios::binary | std::ios::trunc);
                    if (out) out.write(reinterpret_cast<const char*>(from), 0x20000);
                }
                log::Info("WriteMemoryDump: {} heap 'None' hit(s) captured", hits.size());
            }
            if (block0 != 0 && mem::IsReadable(block0, 0x10000)) {
                std::ofstream out(directory / "block0.bin", std::ios::binary | std::ios::trunc);
                if (out) out.write(reinterpret_cast<const char*>(block0), 0x10000);
                std::ofstream first(directory / "block0_head.txt", std::ios::trunc);
                if (first) {
                    first << "first 256 bytes of Blocks[0]:\n" << HexBytes(block0, 256) << "\n\nas text:\n"
                          << AsciiBytes(block0, 256) << "\n";
                }
                log::Info("WriteMemoryDump: wrote block0.bin (64 KiB) and block0_head.txt");
            }
        } else {
            log::Info("WriteMemoryDump: no FNamePool-shaped pointer run found (best run {})", bestRun);
        }
    }
    // Dump a handful of real UFunction objects.
    //
    // UFunction's member offsets could not be determined by reasoning about the
    // engine version (two attempts, both wrong), so read them off the actual
    // bytes instead -- the same approach that resolved the name table in one
    // round after ten rounds of guessing.
    {
        std::ofstream out(directory / "functions.txt", std::ios::trunc);
        if (out) {
            const int32_t objectCount = ObjectCount();
            out << "objects: " << std::dec << objectCount << "\n\n";

            int written = 0;
            for (int32_t index = 0; index < objectCount && written < 20; ++index) {
                void* object = ObjectAt(index);
                if (object == nullptr) continue;

                void* objectClass = ClassOf(object);
                if (objectClass == nullptr) continue;

                const std::string className = NameToString(NameOf(objectClass));
                if (className.find("Function") == std::string::npos) continue;

                const auto address = reinterpret_cast<uintptr_t>(object);
                if (!mem::IsReadable(address, 0x100)) continue;

                ++written;
                out << "object " << written << " @" << mem::Hex(address)
                    << "  class='" << className << "'  name='" << NameToString(NameOf(object)) << "'\n";
                out << "  bytes +0x00..0x100:\n";
                for (size_t row = 0; row < 0x100; row += 16) {
                    out << "    +0x" << std::hex << row << std::dec << ": " << HexBytes(address + row, 16) << "\n";
                }
                // Highlight every 16-bit value in the plausible ParmsSize range.
                out << "  u16 values in 1..0x400:";
                for (size_t at = 0; at + 2 <= 0x100; at += 2) {
                    const int32_t value = ReadAt<uint16_t>(address + at, 0);
                    if (value > 0 && value <= 0x400) out << " +0x" << std::hex << at << "=" << std::dec << value;
                }
                out << "\n\n";
            }
            out << "wrote " << written << " function objects\n";
        }
        log::Info("WriteMemoryDump: wrote functions.txt");
    }
    log::Info("WriteMemoryDump: wrote {} bytes of module data plus namesurvey.txt to {}", dataBytes,
              directory.string());
}

}  // namespace pet::ue4
