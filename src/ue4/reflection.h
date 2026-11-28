// UE4 reflection: find UFunction objects, build parameter blocks, and call
// engine functionality through UObject::ProcessEvent.
//
// Parameter offsets are *calibrated at runtime* from the UFunction's own
// ChildProperties chain rather than hardcoded, so a layout change in a game
// patch is detected and reported instead of silently corrupting memory.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ue4/offsets.h"
#include "ue4/ue_types.h"

namespace pet::ue4 {

using ProcessEventFn = void (*)(void* object, void* function, void* parameters);

// The live ProcessEvent entry point (nullptr when unresolved).
ProcessEventFn ProcessEvent();

// ---------------------------------------------------------------------------
// FField / FProperty offsets, calibrated empirically.
// ---------------------------------------------------------------------------
struct PropertyLayout {
    int32_t fieldNext = 0x18;           // FField::Next
    int32_t fieldName = 0x20;           // FField::NamePrivate
    int32_t propertyElementSize = 0x34; // FProperty::ElementSize
    int32_t propertyOffset = 0x44;      // FProperty::Offset_Internal
    int32_t parmsSizeOffset = 0x8E;     // UFunction::ParmsSize (brute-forced)

    bool calibrated = false;
    int  functionsProbed = 0;
    int  functionsAccepted = 0;
};

const PropertyLayout& Properties();

// Tries every plausible offset combination and keeps the one that satisfies the
// "offset + size <= ParmsSize for every property" invariant across the most
// distinct functions. Returns false when nothing validates, in which case the
// reflection layer refuses to build parameter blocks.
bool CalibrateProperties();

// ---------------------------------------------------------------------------
// UFunction lookup (walks the SuperStruct chain).
// ---------------------------------------------------------------------------
void* FindFunction(void* uclass, std::string_view name);
void* FindFunctionOnObject(void* object, std::string_view name);

// Drops the memoised (class, name) -> UFunction table. Call once the engine has
// finished loading: a lookup that legitimately failed early would otherwise stay
// cached as "missing" forever.
void ClearFunctionCache();

// ---------------------------------------------------------------------------
// Parameter block. Owns a zeroed, 16-byte-aligned buffer sized to the
// function's ParmsSize and addressed by parameter *name*.
// ---------------------------------------------------------------------------
class Params {
public:
    // Owning: allocates and zeroes a fresh parameter block.
    explicit Params(void* function);
    // Non-owning view over a block the engine already filled in (used from
    // inside the ProcessEvent detour to inspect/modify live parameters).
    Params(void* function, void* existingBuffer);
    ~Params();

    Params(const Params&) = delete;
    Params& operator=(const Params&) = delete;
    Params(Params&&) = delete;
    Params& operator=(Params&&) = delete;

    [[nodiscard]] bool    Valid() const { return data_ != nullptr; }
    [[nodiscard]] void*   Data() const { return data_; }
    [[nodiscard]] void*   Function() const { return function_; }
    [[nodiscard]] int32_t Size() const { return size_; }
    [[nodiscard]] const std::vector<std::string>& ParameterNames() const { return names_; }

    bool SetBool(std::string_view name, bool value);
    bool SetInt32(std::string_view name, int32_t value);
    bool SetInt64(std::string_view name, int64_t value);
    bool SetUInt8(std::string_view name, uint8_t value);
    bool SetFloat(std::string_view name, float value);
    bool SetObject(std::string_view name, void* object);
    bool SetVector(std::string_view name, const FVectorD& value);
    bool SetRotator(std::string_view name, double pitch, double yaw, double roll);
    // Writes an FTransform (FQuat rotation, FVector translation, FVector scale),
    // honouring the build's single/double precision.
    bool SetTransform(std::string_view name, const FVectorD& location, double uniformScale = 1.0);
    bool SetName(std::string_view name, FName value);
    // Writes an FString (allocates into the game's allocator through the
    // FString's own TArray fields; see reflection.cpp for the allocator lookup).
    bool SetString(std::string_view name, const std::string& utf8);

    // Reads an FString parameter that currently lives in the block.
    [[nodiscard]] std::string GetString(std::string_view name) const;
    // True when the function declares a parameter with this exact name.
    [[nodiscard]] bool HasParameter(std::string_view name) const { return Lookup(name) != nullptr; }

    // Size in bytes of a declared parameter, or 0 when there is no such parameter.
    //
    // SetObject performs no type check -- it writes eight bytes wherever the name
    // points, so naming a one-byte parameter silently corrupts the seven bytes next
    // to it. A caller that does not already know the parameter's name has to ask
    // this before writing.
    [[nodiscard]] int32_t ParameterSize(std::string_view name) const;

    // Byte offset of a declared parameter inside the block, or -1 when there is no
    // such parameter.
    //
    // Needed for STRUCT parameters. Params can write an FName or an FString, but the
    // FSoftObjectPath inside a TSoftClassPtr has to be addressed field by field, and
    // that needs the base offset -- there is no named setter for "the FName inside
    // parameter X".
    [[nodiscard]] int32_t ParameterOffset(std::string_view name) const;

    // The raw argument block itself.
    //
    // A 32-byte STRUCT parameter has no named setter and no readable type, so the only way
    // to pass one is to copy bytes into its slot -- and that needs the block's address.
    [[nodiscard]] void* RawBlock() const { return data_; }

    // How large that block actually is.
    //
    // Copying a struct into a named parameter is only safe if the copy ENDS inside the
    // block. Without this the copy can run past the allocation, and the crash that follows
    // lands inside the game's own code with no clue in the log -- which is exactly what
    // happened. The offset check alone is not enough; the offset plus the length is.
    [[nodiscard]] int32_t RawBlockSize() const { return size_; }

    [[nodiscard]] bool     GetBool(std::string_view name, bool fallback = false) const;
    [[nodiscard]] int32_t  GetInt32(std::string_view name, int32_t fallback = 0) const;
    [[nodiscard]] float    GetFloat(std::string_view name, float fallback = 0.0f) const;
    // Named GetObjectPtr because <wingdi.h> defines GetObject as a macro.
    [[nodiscard]] void*    GetObjectPtr(std::string_view name) const;
    [[nodiscard]] FVectorD GetVector(std::string_view name, const FVectorD& fallback = {}) const;
    [[nodiscard]] FVectorD GetRotator(std::string_view name, const FVectorD& fallback = {}) const;

private:
    struct Entry {
        std::string name;
        int32_t     offset = 0;
        int32_t     size = 0;
    };

    [[nodiscard]] const Entry* Lookup(std::string_view name) const;

    void*                function_ = nullptr;
    void*                data_ = nullptr;
    int32_t              size_ = 0;
    bool                 owns_ = false;
    std::vector<Entry>   entries_;
    std::vector<std::string> names_;
    // Wide-character buffers backing FString parameters; freed with the block.
    std::vector<void*>   ownedBuffers_;
};

// Calls object->ProcessEvent(function, params).
bool Invoke(void* object, void* function, Params& params);

// The rule that decides whether a UFunction takes no arguments -- and therefore needs a
// zeroed (but real) parameter block instead of being refused.
//
// **This predicate exists because getting it wrong cost two features at once.** Params
// used to treat ParmsSize <= 0 as "no block could be built" and leave itself invalid, so
// every `if (!params.Valid()) continue;` in the tree skipped the function. On this build
// that silently disabled `Prisoner::Server_DropItemFromHands` (so `#宠物上交` always
// failed with the misleading "drop fn called=no") and `Prisoner::Revive` (so `#宠物复活`
// could never wake anyone).
//
// ParmsSize alone is not enough to accept, because a misread offset also reports 0 --
// and calling a function with a block that is too small corrupts the heap. So the property
// chain is the second opinion: a function that really declares no parameters has no child
// properties, while one whose ParmsSize was misread still has its chain.
//
// Pure on purpose: the engine half (reading those two fields) needs a live process, but the
// RULE does not, so tests/test_discovery.cpp covers the whole truth table.
[[nodiscard]] bool DescribesZeroArgumentFunction(int32_t parmsSize, bool hasChildProperties,
                                                 bool isFunctionObject);

// The function's ParmsSize field: the size of its whole argument block, INCLUDING
// the return value's slot.
//
// Worth exposing because it is the number that says whether a function can be called
// at all: 0 means "no arguments and no return value" (Prisoner::Revive and
// Prisoner::Server_DropItemFromHands are both 0 on this build), and a caller that
// cannot tell 0 from "the offset was misread" will silently skip the call. Diagnostics
// print it next to the name so the log records which of the two it was.
[[nodiscard]] int32_t ParmsSizeOf(void* function);

// Convenience: looks the function up on `object`'s class and calls it with no
// arguments.
bool CallNoArgs(void* object, std::string_view functionName);

}  // namespace pet::ue4
