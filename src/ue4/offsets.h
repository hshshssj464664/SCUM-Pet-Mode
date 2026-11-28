// Everything that can drift between SCUM/UE4 builds is isolated here.
//
// Three tiers of knowledge:
//   1. ABI-level layout constants (Layout) — defaults target UE4.2x x64 and can
//      be overridden from PetOffsets.json.
//   2. Auto-discovered globals (GNames, GUObjectArray) — found by structural
//      validation at load time, no configuration required.
//   3. Discovered entry points (UObject::ProcessEvent, optional UWorld::Tick) —
//      found heuristically, or supplied explicitly from PetOffsets.json.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include <vector>

#include "core/memory.h"

namespace pet::ue4 {

struct Layout {
    // --- FNamePool internals (UE4.23..4.27) --------------------------------
    int32_t poolCurrentBlock = 0x08;
    int32_t poolCurrentCursor = 0x0C;
    int32_t poolBlocks = 0x10;

    // --- FNameEntry encoding ----------------------------------------------
    // Auto-detected: some builds pack bIsWide into the low bit, older ones into
    // the high bit; UE5 bumps the stride to 4.
    int32_t nameEntryStride = 2;
    int32_t nameBlockOffsetBits = 16;
    int32_t nameEntryHeaderBytes = 2;
    bool    nameWideBitIsLow = true;

    // --- FChunkedFixedUObjectArray (inside FUObjectArray) -------------------
    int32_t objectArrayObjects = 0x10;
    int32_t objectArrayMaxElements = 0x20;
    int32_t objectArrayNumElements = 0x24;
    int32_t objectArrayMaxChunks = 0x28;
    int32_t objectArrayNumChunks = 0x2C;
    int32_t objectChunkBits = 16;  // 64 * 1024 items per chunk
    int32_t objectItemStride = 24;

    // --- UObject members ----------------------------------------------------
    int32_t uobjectFlags = 0x08;
    int32_t uobjectIndex = 0x0C;
    int32_t uobjectClass = 0x10;
    int32_t uobjectName = 0x18;
    int32_t uobjectOuter = 0x20;
    int32_t uobjectSize = 0x28;

    // --- UStruct members (UE4.25+ FField refactor) --------------------------
    // Read off a real UFunction dumped from the live server. UStruct's members sit
    // 0x18 further along than the published layout suggests: PropertiesSize at +0x58
    // equals ParmsSize (16 for a two-parameter function), and MinAlignment at
    // +0x5C is 1 -- two independent values agreeing on the same shift.
    int32_t ustructSuper = 0x40;
    int32_t ustructChildren = 0x48;
    int32_t ustructChildProperties = 0x50;
    int32_t ustructPropertiesSize = 0x58;

    // UField::Next — the linked list that hangs UFunction/UClass off UStruct.
    int32_t ufieldNext = 0x28;

    // --- UFunction members --------------------------------------------------
    // Read directly off real UFunction objects dumped from the live server:
    //   +0xB0 FunctionFlags (u32)  e.g. 0x00120000
    //   +0xB4 NumParms (u8)        e.g. 2
    //   +0xB6 ParmsSize (u16)      e.g. 16, and 0xFFFF at +0xB8 is the
    //                              "no return value" marker, which confirms it.
    int32_t ufunctionFlags = 0xB0;
    int32_t ufunctionParmsSize = 0xB6;
    int32_t ufunctionNativeFunc = 0xD8;

    // UE5 / UE_LARGE_WORLD_COORDINATES builds use double-precision FVector.
    bool largeWorldCoordinates = false;

    [[nodiscard]] int64_t ChunkSize() const { return int64_t{1} << objectChunkBits; }
};

struct Resolved {
    mem::Module module;
    Layout      layout;

    uintptr_t gNames = 0;    // FNamePool*
    uintptr_t gObjects = 0;  // FUObjectArray*

    void* processEvent = nullptr;  // UObject::ProcessEvent
    int   processEventVtableIndex = -1;
    size_t processEventCallSites = 0;

    // Ranked alternatives from the structural scan. The hook layer validates the
    // first one against live traffic and walks down this list when it turns out
    // not to be ProcessEvent.
    std::vector<void*> processEventCandidates;

    void* worldTick = nullptr;  // UWorld::Tick (optional)

    bool loadedFromFile = false;
    bool namesReady = false;
    bool objectsReady = false;
    bool ready = false;
};

// Locates the game module, loads PetOffsets.json (if present) and runs
// discovery. Returns false when the object array could not be resolved, which
// means the mod must stay dormant rather than risk the server.
bool Initialize();

const Resolved& Get();
bool            IsReady();

// Writes "<config dir>\PetOffsets.report.txt" describing what was found.
void WriteReport(const std::filesystem::path& path);

}  // namespace pet::ue4
