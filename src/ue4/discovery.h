// Structural discovery of UE4 globals and entry points.
//
// Every strategy here validates its own result against engine invariants (for
// example, FName index 0 is always "None"), so a wrong guess is rejected rather
// than producing a crash later.
#pragma once

#include <cstdint>
#include <vector>

#include "ue4/offsets.h"

namespace pet::ue4::discovery {

struct NamePoolResult {
    uintptr_t pool = 0;
    bool      poolIsPointer = false;  // true when the global holds FNamePool*
    int32_t   entryStride = 2;
    bool      wideBitIsLow = true;
    std::string sample0;
    std::string sample1;
    int         validatedEntries = 0;
};

struct ObjectArrayResult {
    uintptr_t array = 0;
    int32_t   numElements = 0;
    int32_t   maxElements = 0;
    int32_t   numChunks = 0;
    int       validatedObjects = 0;
};

// One structural candidate for UObject::ProcessEvent.
//
// The decisive evidence is `parmsSizeReads`: ProcessEvent is one of the very few
// functions in a shipping build that loads UFunction::ParmsSize (a uint16 at
// +0xB6) in order to size the parameter frame. A candidate that is *also* a
// virtual shared by (nearly) every UClass vtable is almost certainly it, because
// ProcessEvent is inherited everywhere and overridden nowhere.
struct EventCandidate {
    uintptr_t address = 0;
    int       vtableSlot = -1;  // -1 when the start is not a known vtable entry
    int       classesAgreeing = 0;
    int       parmsSizeReads = 0;
    int       flagsReads = 0;  // references to FunctionFlags (+0xB0)
    int       funcReads = 0;   // references to Func (+0xD8)
    int       size = 0;
};

struct ProcessEventResult {
    void*  address = nullptr;
    int    vtableIndex = -1;
    size_t callSites = 0;
    int    classesAgreeing = 0;

    // Ranked best-first. The hook layer walks this list, validating each entry
    // against live traffic, so a wrong structural guess degrades into a retry
    // instead of a dead mod.
    std::vector<EventCandidate> candidates;
};

// Scans the module's writable data for an FNamePool whose entry 0 decodes to
// "None". Returns an empty result when nothing validates.
NamePoolResult FindNamePool(const mem::Module& module, Layout& layout);

// Scans for a FUObjectArray consistent with the resolved name pool.
ObjectArrayResult FindObjectArray(const mem::Module& module, Layout& layout);

// Builds a call-site histogram over the module's executable sections, then
// picks the heavily-referenced UObject virtual that every class shares.
ProcessEventResult FindProcessEvent(const mem::Module& module, Layout& layout);

// Verifies a caller-supplied address decodes FName index 0 as "None".
bool ValidateNamePool(uintptr_t pool, const Layout& layout, std::string* sample0 = nullptr);

// Verifies a caller-supplied address looks like an FUObjectArray backed by a
// working name pool.
bool ValidateObjectArray(uintptr_t array, const Layout& layout, int* objectCount = nullptr);

}  // namespace pet::ue4::discovery
