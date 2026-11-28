// Module enumeration + IDA-style signature scanning + safe memory probing.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pet::mem {

struct Module {
    uintptr_t    base = 0;
    size_t       size = 0;
    std::wstring path;
    std::string  name;

    [[nodiscard]] bool valid() const noexcept { return base != 0 && size != 0; }
};

std::optional<Module> GetModule(std::wstring_view moduleName);
std::optional<Module> GetMainModule();
std::optional<Module> GetModuleContaining(uintptr_t address);

// "48 8B 05 ?? ?? ?? ?? 48 85 C0" -> {0x48,0x8B,0x05,-1,-1,-1,-1,0x48,0x85,0xC0}
// '?' and '??' are wildcards (-1). Returns empty on malformed input.
std::vector<int> ParsePattern(std::string_view text);

struct PatternHit {
    uintptr_t address = 0;  // absolute address of the pattern's first byte
};

std::optional<PatternHit> Scan(const Module& mod, std::span<const int> pattern, size_t startRva = 0);
std::optional<PatternHit> Scan(const Module& mod, std::string_view pattern, size_t startRva = 0);
std::vector<PatternHit>   ScanAll(const Module& mod, std::span<const int> pattern, size_t maxHits = 16);
std::vector<PatternHit>   ScanAll(const Module& mod, std::string_view pattern, size_t maxHits = 16);

// Resolves the target of a RIP-relative operand.
//   instructionAddress : address of the instruction's first byte
//   dispOffset         : byte offset of the rel32 inside the instruction
//   instructionLength  : total instruction length
// result = instructionAddress + instructionLength + *(int32*)(instructionAddress + dispOffset)
uintptr_t ResolveRip32(uintptr_t instructionAddress, size_t dispOffset, size_t instructionLength);

// Follows a chain of pointers: read u64 at `address + offset` repeatedly.
uintptr_t ReadPointerChain(uintptr_t address, std::span<const size_t> offsets);

bool IsReadable(uintptr_t address, size_t length);
bool IsExecutable(uintptr_t address);
bool IsInModule(const Module& mod, uintptr_t address);

// Calls the module's entry point once, if it has one.
std::string Hex(uintptr_t value);
std::string HexSigned(int64_t value);

}  // namespace pet::mem
