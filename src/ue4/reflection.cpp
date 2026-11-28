#include "ue4/reflection.h"

#include <malloc.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "core/log.h"
#include "ue4/fname_pool.h"
#include "ue4/object_array.h"

namespace pet::ue4 {
namespace {

PropertyLayout g_properties;

// Candidate offsets for the FField / FProperty members we depend on. The
// calibration picks the combination that satisfies the params-size invariant
// across the most functions.
constexpr std::array<int32_t, 6> kFieldNextCandidates = {0x18, 0x20, 0x28, 0x30, 0x38, 0x40};
constexpr std::array<int32_t, 6> kFieldNameCandidates = {0x20, 0x28, 0x30, 0x38, 0x40, 0x48};
constexpr std::array<int32_t, 6> kElementSizeCandidates = {0x34, 0x30, 0x38, 0x3C, 0x40, 0x48};
constexpr std::array<int32_t, 6> kPropertyOffsetCandidates = {0x44, 0x40, 0x48, 0x4C, 0x50, 0x58};

int32_t ParmsSize(void* function) {
    if (function == nullptr) return 0;
    return ReadAt<uint16_t>(reinterpret_cast<uintptr_t>(function) +
                                static_cast<uintptr_t>(Get().layout.ufunctionParmsSize),
                            0);
}

void* ChildProperties(void* function) {
    if (function == nullptr) return nullptr;
    return ReadAt<void*>(reinterpret_cast<uintptr_t>(function) +
                             static_cast<uintptr_t>(Get().layout.ustructChildProperties),
                         nullptr);
}

struct RawProperty {
    std::string name;
    int32_t     size = 0;
    int32_t     offset = 0;
};

// Walks the property chain using the supplied offsets. Returns false when the
// chain does not look like real FProperty objects.
bool WalkProperties(void* function, const PropertyLayout& layout, std::vector<RawProperty>& out) {
    out.clear();
    const int32_t parmsSize = ParmsSize(function);
    if (parmsSize <= 0 || parmsSize > 0x4000) return false;

    void* property = ChildProperties(function);
    if (property == nullptr) return false;

    std::unordered_set<void*> seen;
    for (int guard = 0; guard < 64; ++guard) {
        const auto address = reinterpret_cast<uintptr_t>(property);
        if (property == nullptr) break;
        if (!seen.insert(property).second) return false;  // cycle
        if (!mem::IsReadable(address, 0x60)) return false;
        const uintptr_t vtable = ReadAt<uintptr_t>(address, 0);
        if (!mem::IsInModule(Get().module, vtable)) {
            // FProperty instances live in module .data; a foreign vtable means
            // we are following the wrong pointer.
            return false;
        }

        RawProperty raw;
        raw.name = NameToString(ReadAt<FName>(address + static_cast<uintptr_t>(layout.fieldName)));
        if (raw.name.empty()) return false;
        for (char c : raw.name) {
            const auto uc = static_cast<unsigned char>(c);
            if (uc < 0x20 || uc == 0x7F) return false;
        }

        raw.size = ReadAt<int32_t>(address + static_cast<uintptr_t>(layout.propertyElementSize), 0);
        raw.offset = ReadAt<int32_t>(address + static_cast<uintptr_t>(layout.propertyOffset), 0);

        if (raw.size <= 0 || raw.size > 0x4000) return false;
        if (raw.offset < 0 || raw.offset > parmsSize) return false;
        if (raw.offset + raw.size > parmsSize) return false;

        out.push_back(std::move(raw));
        property = ReadAt<void*>(address + static_cast<uintptr_t>(layout.fieldNext));
    }

    if (out.empty()) return false;

    int32_t highest = 0;
    for (const auto& raw : out) highest = std::max(highest, raw.offset + raw.size);

    // ParmsSize is the aligned struct size, so the last parameter must end
    // within one 8-byte slot of it.
    if (highest > parmsSize || highest < parmsSize - 8) return false;
    return true;
}

void* FindFunctionRecursive(void* uclass, std::string_view name) {
    int guard = 0;
    for (void* cursor = uclass; cursor != nullptr && guard < 64; ++guard) {
        // UStruct::Children is a linked list of UField; only UFunction entries
        // are of interest.
        void* child = ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) +
                                        static_cast<uintptr_t>(Get().layout.ustructChildren),
                                    nullptr);
        std::unordered_set<void*> seen;
        for (int step = 0; child != nullptr && step < 4096; ++step) {
            const auto address = reinterpret_cast<uintptr_t>(child);
            if (!seen.insert(child).second) break;
            if (!mem::IsReadable(address, Get().layout.uobjectSize)) break;

            const std::string childName = NameToString(NameOf(child));
            if (childName == name && ObjectIsA(child, "Function")) return child;

            child = ReadAt<void*>(address + static_cast<uintptr_t>(Get().layout.ufieldNext), nullptr);
            if (child == nullptr) break;
        }
        cursor = SuperOf(cursor);
    }
    return nullptr;
}

}  // namespace

ProcessEventFn ProcessEvent() {
    return reinterpret_cast<ProcessEventFn>(Get().processEvent);
}

const PropertyLayout& Properties() { return g_properties; }

bool CalibrateProperties() {
    if (g_properties.calibrated) return true;

    const int32_t objectCount = ObjectCount();
    if (objectCount <= 0) return false;

    // Collect candidate UFunctions: instances whose class is "Function".
    // The two filters are counted separately so a failure says which one is
    // wrong rather than just reporting zero.
    std::vector<void*> functions;
    functions.reserve(256);
    int32_t classMatches = 0;
    int32_t parmsNonZero = 0;
    int32_t samplesLogged = 0;
    std::string sampleClasses;

    for (int32_t index = 0; index < objectCount && functions.size() < 512; ++index) {
        void* object = ObjectAt(index);
        if (object == nullptr) continue;

        void* objectClass = ClassOf(object);
        if (objectClass == nullptr) continue;

        const std::string className = NameToString(NameOf(objectClass));

        // Record what classes the engine actually contains, once, so a failed
        // run reveals whether "Function" is even the right name here.
        if (samplesLogged < 8 && className.size() > 3 &&
            (className.find("unction") != std::string::npos || className.find("Class") != std::string::npos)) {
            ++samplesLogged;
            if (!sampleClasses.empty()) sampleClasses += ", ";
            sampleClasses += className;
        }

        // Use the same predicate the diagnostic dump used, which demonstrably
        // finds real UFunction objects: ClassIsA walks the superclass chain via
        // ustructSuper (0x28), an offset that has never been validated, and it
        // matched 12882 objects that had no ParmsSize at all.
        const bool isFunction = className.find("Function") != std::string::npos;
        if (!isFunction) continue;
        ++classMatches;

        const int32_t size = ParmsSize(object);
        if (size <= 0) continue;
        ++parmsNonZero;
        functions.push_back(object);
    }

    if (classMatches > 0 && parmsNonZero == 0) {
        // Nothing had a plausible ParmsSize. Print the first match verbatim so the
        // layout can be read straight off it instead of inferred again -- which is
        // the mistake that cost this project the most time.
        for (int32_t index = 0; index < objectCount; ++index) {
            void* object = ObjectAt(index);
            if (object == nullptr) continue;
            void* objectClass = ClassOf(object);
            if (objectClass == nullptr) continue;
            const std::string cn = NameToString(NameOf(objectClass));
            if (cn.find("Function") == std::string::npos) continue;

            const auto address = reinterpret_cast<uintptr_t>(object);
            log::Error("DIAG first function-class match at {} class='{}' name='{}'", mem::Hex(address), cn,
                       NameToString(NameOf(object)));
            for (size_t row = 0xA0; row < 0xE0; row += 16) {
                std::string hex;
                for (size_t k = 0; k < 16; ++k) {
                    hex += std::format("{:02X} ", ReadAt<uint8_t>(address + row + k, 0));
                }
                log::Error("DIAG   +0x{:X}: {}", row, hex);
            }
            break;
        }
    }

    if (functions.size() < 16) {
        log::Error("Property calibration: {} objects scanned, {} matched class 'Function', {} had ParmsSize>0",
                   objectCount, classMatches, parmsNonZero);
        log::Error("Property calibration: sample class names seen: [{}]",
                   sampleClasses.empty() ? "<none>" : sampleClasses);
        return false;
    }

    struct Winner {
        int accepted = 0;
        PropertyLayout layout;
    } winner;

        for (int32_t next : kFieldNextCandidates) {
            for (int32_t name : kFieldNameCandidates) {
                for (int32_t elementSize : kElementSizeCandidates) {
                    for (int32_t offset : kPropertyOffsetCandidates) {
                    PropertyLayout candidate;
                    candidate.fieldNext = next;
                    candidate.fieldName = name;
                    candidate.propertyElementSize = elementSize;
                    candidate.propertyOffset = offset;

                    std::vector<RawProperty> scratch;
                    int accepted = 0;
                    for (void* function : functions) {
                        if (WalkProperties(function, candidate, scratch)) ++accepted;
                    }

                    if (accepted > winner.accepted) {
                        winner.accepted = accepted;
                        winner.layout = candidate;
                    }
                }
            }
        }
    }

    const double rate = static_cast<double>(winner.accepted) / static_cast<double>(functions.size());
    if (rate < 0.60) {
        log::Error("Property calibration failed: best combination matched only {}/{} functions ({:.0f}%)",
                   winner.accepted, functions.size(), rate * 100.0);
        // Nothing validated. Print the first candidate function verbatim, then
        // follow each plausible child-property slot and report what is actually
        // there. Reading the bytes is the only method that has worked on this
        // build; every inference tried so far has been wrong.
        if (!functions.empty()) {
            void* fn = functions.front();
            const auto base = reinterpret_cast<uintptr_t>(fn);
            log::Error("DIAG fn={} class='{}' name='{}' ParmsSize={}", mem::Hex(base),
                       NameToString(NameOf(ClassOf(fn))), NameToString(NameOf(fn)), ParmsSize(fn));
            for (size_t row = 0x20; row < 0x100; row += 16) {
                std::string hex;
                for (size_t k = 0; k < 16; ++k) {
                    hex += std::format("{:02X} ", ReadAt<uint8_t>(base + row + k, 0));
                }
                log::Error("DIAG   +0x{:X}: {}", row, hex);
            }
            for (int32_t offset : {0x28, 0x30, 0x38, 0x40, 0x48, 0x50, 0x58, 0x60}) {
                const auto child = ReadAt<uintptr_t>(base + offset, 0);
                if (child == 0) {
                    log::Error("DIAG   slot +0x{:X}: null", offset);
                    continue;
                }
                const auto vtable = ReadAt<uintptr_t>(child, 0);
                log::Error("DIAG   slot +0x{:X}: ptr={} vtable={} inModule={} name='{}'", offset, mem::Hex(child),
                           mem::Hex(vtable), mem::IsInModule(Get().module, vtable) ? 1 : 0,
                           NameToString(NameOf(reinterpret_cast<void*>(child))));
            }
        }
        log::Error("Reflection calls are disabled. Supply PetOffsets.json Layout overrides for this build.");
        return false;
    }

    g_properties = winner.layout;
    g_properties.calibrated = true;
    g_properties.functionsProbed = static_cast<int>(functions.size());
    g_properties.functionsAccepted = winner.accepted;

    log::Info("Property layout calibrated: fieldNext=0x{:X} fieldName=0x{:X} elementSize=0x{:X} offset=0x{:X} "
              "({}/{} functions, {:.0f}%)",
              g_properties.fieldNext, g_properties.fieldName, g_properties.propertyElementSize,
              g_properties.propertyOffset, winner.accepted, functions.size(), rate * 100.0);
    return true;
}

// Function lookups are memoised.
//
// FindFunctionRecursive walks the class's entire Children list -- thousands of
// entries on a class like Pawn -- building a std::string for every single entry
// before comparing, and then repeats that for up to 64 super classes. Measured
// live that is ~0.6 ms per call. The pet AI alone issues ~200 lookups per tick
// and the 101 candidate pawns all share one class, so the walk is now done once
// per (class, name) pair instead of once per call. That single change is the
// difference between a 125 ms tick and a viable one.
namespace {

struct FunctionCacheKey {
    void*       uclass = nullptr;
    std::string name;

    bool operator==(const FunctionCacheKey& other) const {
        return uclass == other.uclass && name == other.name;
    }
};

struct FunctionCacheHash {
    size_t operator()(const FunctionCacheKey& key) const {
        return std::hash<void*>{}(key.uclass) ^ (std::hash<std::string>{}(key.name) << 1);
    }
};

std::mutex                                                 g_functionCacheMutex;
std::unordered_map<FunctionCacheKey, void*, FunctionCacheHash> g_functionCache;

}  // namespace

void ClearFunctionCache() {
    std::scoped_lock lock(g_functionCacheMutex);
    g_functionCache.clear();
}

void* FindFunction(void* uclass, std::string_view name) {
    if (uclass == nullptr || name.empty()) return nullptr;

    const FunctionCacheKey key{uclass, std::string(name)};

    {
        std::scoped_lock lock(g_functionCacheMutex);
        const auto it = g_functionCache.find(key);
        if (it != g_functionCache.end()) return it->second;
    }

    void* found = FindFunctionRecursive(uclass, name);

    {
        std::scoped_lock lock(g_functionCacheMutex);
        g_functionCache.emplace(key, found);
    }
    return found;
}

void* FindFunctionOnObject(void* object, std::string_view name) {
    return FindFunction(ClassOf(object), name);
}

// ---------------------------------------------------------------------------
// Params
// ---------------------------------------------------------------------------

Params::Params(void* function) : function_(function) {
    if (function == nullptr) return;

    size_ = ParmsSize(function);

    // --- the zero-argument case -------------------------------------------------
    //
    // A UFunction that takes no arguments and returns nothing has ParmsSize == 0.
    // This project measured that directly: the REVIVE-SURVEY prints
    // `fn='Revive' owner='Prisoner' parmsSize=0 num=0`, and IsConscious on
    // ConZCharacter prints parmsSize=1 because its bool return value occupies the
    // single byte.
    //
    // The old code treated "size <= 0" as "no block could be built" and returned with
    // data_ still null, so Valid() was false. Every caller guards with
    // `if (!params.Valid()) continue;`, so ZERO-ARGUMENT FUNCTIONS WERE SILENTLY
    // SKIPPED -- never invoked, and with no log line saying why. That single defect is
    // what produced both of the operator's reports:
    //
    //   * `Server_DropItemFromHands` (owner Prisoner, proven present by this mod's own
    //     CONTROL-SURFACE dump) was found, then skipped, and the failure surfaced as the
    //     misleading line "Bag: take FAILED -- drop fn called=no";
    //   * `Prisoner::Revive` (parmsSize=0, flags 0x04020401 =
    //     BlueprintCallable|Public|Native -- exactly the server-side revive entry this
    //     mod is looking for) could never be invoked either.
    //
    // A zero-argument call still has to hand ProcessEvent a pointer, so allocate the
    // 16-byte minimum, zeroed. size_ stays 0, which is what keeps every size-dependent
    // guard honest: RawBlockSize() is 0, ParameterOffset() is -1 for every name, and the
    // entries_ list is empty, so no setter can write into the block.
    //
    // Accepting size 0 is only safe if the function genuinely declares no parameters.
    // ParmsSize alone cannot tell "no parameters" apart from "the offset was misread",
    // so it is cross-checked against the property chain -- a different field at a
    // different calibrated offset. A parameterless function has no child properties; a
    // function whose ParmsSize was misread as 0 still has its chain. When the two
    // disagree, nothing is allocated and the caller is refused, as before.
    if (size_ == 0) {
        const bool zeroArgument =
            DescribesZeroArgumentFunction(size_, ChildProperties(function) != nullptr,
                                          ObjectIsA(function, "Function"));
        if (!zeroArgument) return;  // ParmsSize and the property chain disagree: refuse
        data_ = _aligned_malloc(16, 16);
        if (data_ == nullptr) return;
        std::memset(data_, 0, 16);
        owns_ = true;
        log::Debug("Params: '{}' takes no arguments (ParmsSize 0); a zeroed 16-byte block is used",
                   NameToString(NameOf(function)));
        return;
    }

    if (size_ < 0 || size_ > 0x4000) {
        size_ = 0;
        return;
    }

    std::vector<RawProperty> raw;
    if (!WalkProperties(function, g_properties, raw)) {
        log::Warn("Params: cannot enumerate parameters of '{}'", NameToString(NameOf(function)));
        size_ = 0;
        return;
    }

    data_ = _aligned_malloc(static_cast<size_t>(size_), 16);
    if (data_ == nullptr) {
        size_ = 0;
        return;
    }
    std::memset(data_, 0, static_cast<size_t>(size_));
    owns_ = true;

    entries_.reserve(raw.size());
    names_.reserve(raw.size());
    for (const auto& entry : raw) {
        entries_.push_back(Entry{entry.name, entry.offset, entry.size});
        names_.push_back(entry.name);
    }
}

Params::Params(void* function, void* existingBuffer) : function_(function), data_(existingBuffer) {
    if (function == nullptr || existingBuffer == nullptr) {
        data_ = nullptr;
        return;
    }

    size_ = ParmsSize(function);
    if (size_ <= 0 || size_ > 0x4000) {
        size_ = 0;
        data_ = nullptr;
        return;
    }

    std::vector<RawProperty> raw;
    if (!WalkProperties(function, g_properties, raw)) {
        size_ = 0;
        data_ = nullptr;
        return;
    }

    entries_.reserve(raw.size());
    names_.reserve(raw.size());
    for (const auto& entry : raw) {
        entries_.push_back(Entry{entry.name, entry.offset, entry.size});
        names_.push_back(entry.name);
    }
}

Params::~Params() {
    for (void* buffer : ownedBuffers_) _aligned_free(buffer);
    ownedBuffers_.clear();
    if (owns_ && data_ != nullptr) {
        _aligned_free(data_);
    }
    data_ = nullptr;
}

const Params::Entry* Params::Lookup(std::string_view name) const {
    for (const auto& entry : entries_) {
        if (entry.name == name) return &entry;
    }
    return nullptr;
}

int32_t Params::ParameterSize(std::string_view name) const {
    const Entry* entry = Lookup(name);
    return entry != nullptr ? entry->size : 0;
}

int32_t Params::ParameterOffset(std::string_view name) const {
    const Entry* entry = Lookup(name);
    return entry != nullptr ? entry->offset : -1;
}

bool Params::SetBool(std::string_view name, bool value) {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return false;
    const uint8_t byte = value ? 1 : 0;
    std::memcpy(static_cast<uint8_t*>(data_) + entry->offset, &byte, 1);
    return true;
}

bool Params::SetInt32(std::string_view name, int32_t value) {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return false;
    std::memcpy(static_cast<uint8_t*>(data_) + entry->offset, &value, sizeof(value));
    return true;
}

bool Params::SetInt64(std::string_view name, int64_t value) {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return false;
    std::memcpy(static_cast<uint8_t*>(data_) + entry->offset, &value, sizeof(value));
    return true;
}

bool Params::SetUInt8(std::string_view name, uint8_t value) {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return false;
    std::memcpy(static_cast<uint8_t*>(data_) + entry->offset, &value, 1);
    return true;
}

bool Params::SetFloat(std::string_view name, float value) {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return false;
    std::memcpy(static_cast<uint8_t*>(data_) + entry->offset, &value, sizeof(value));
    return true;
}

bool Params::SetObject(std::string_view name, void* object) {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return false;
    std::memcpy(static_cast<uint8_t*>(data_) + entry->offset, &object, sizeof(object));
    return true;
}

bool Params::SetVector(std::string_view name, const FVectorD& value) {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return false;

    auto* target = static_cast<uint8_t*>(data_) + entry->offset;
    if (Get().layout.largeWorldCoordinates && entry->size >= 24) {
        const std::array<double, 3> components = {value.x, value.y, value.z};
        std::memcpy(target, components.data(), sizeof(components));
    } else if (entry->size >= 12) {
        const std::array<float, 3> components = {static_cast<float>(value.x), static_cast<float>(value.y),
                                                 static_cast<float>(value.z)};
        std::memcpy(target, components.data(), sizeof(components));
    } else {
        return false;
    }
    return true;
}

bool Params::SetRotator(std::string_view name, double pitch, double yaw, double roll) {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return false;

    auto* target = static_cast<uint8_t*>(data_) + entry->offset;
    // FRotator is three doubles in UE4.27; fall back to floats for older builds.
    if (entry->size >= 24) {
        const std::array<double, 3> components = {pitch, yaw, roll};
        std::memcpy(target, components.data(), sizeof(components));
    } else if (entry->size >= 12) {
        const std::array<float, 3> components = {static_cast<float>(pitch), static_cast<float>(yaw),
                                                 static_cast<float>(roll)};
        std::memcpy(target, components.data(), sizeof(components));
    } else {
        return false;
    }
    return true;
}

bool Params::SetTransform(std::string_view name, const FVectorD& location, double uniformScale) {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return false;

    auto* base = static_cast<uint8_t*>(data_) + entry->offset;
    const bool wide = Get().layout.largeWorldCoordinates;

    // FTransform = FQuat Rotation; FVector Translation; FVector Scale3D
    if (wide) {
        if (entry->size < 0x60) return false;
        double rotation[4] = {0.0, 0.0, 0.0, 1.0};  // identity quaternion (X,Y,Z,W)
        double translation[3] = {location.x, location.y, location.z};
        double scale[3] = {uniformScale, uniformScale, uniformScale};
        std::memcpy(base + 0x00, rotation, sizeof(rotation));
        std::memcpy(base + 0x20, translation, sizeof(translation));
        std::memcpy(base + 0x40, scale, sizeof(scale));
    } else {
        if (entry->size < 0x30) return false;
        float rotation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        float translation[3] = {static_cast<float>(location.x), static_cast<float>(location.y),
                                static_cast<float>(location.z)};
        float scale[3] = {static_cast<float>(uniformScale), static_cast<float>(uniformScale),
                          static_cast<float>(uniformScale)};
        std::memcpy(base + 0x00, rotation, sizeof(rotation));
        std::memcpy(base + 0x10, translation, sizeof(translation));
        std::memcpy(base + 0x20, scale, sizeof(scale));
    }
    return true;
}

bool Params::SetName(std::string_view name, FName value) {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return false;
    std::memcpy(static_cast<uint8_t*>(data_) + entry->offset, &value, sizeof(value));
    return true;
}

bool Params::SetString(std::string_view name, const std::string& utf8) {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return false;

    // A UFUNCTION parameter of type FString (by value) is a 16-byte TArray.
    if (entry->size < static_cast<int32_t>(sizeof(FString))) return false;

    const std::wstring wide = Widen(utf8);
    // The buffer is owned by this Params block and only has to stay alive for
    // the duration of the call, which holds for every function the mod uses.
    // If a future build retains the string, supply FMemoryMalloc in
    // PetOffsets.json and switch this allocation over.
    auto* buffer = static_cast<wchar_t*>(_aligned_malloc((wide.size() + 1) * sizeof(wchar_t), 16));
    if (buffer == nullptr) return false;
    std::memcpy(buffer, wide.c_str(), (wide.size() + 1) * sizeof(wchar_t));
    ownedBuffers_.push_back(buffer);

    FString string;
    string.data = buffer;
    string.num = static_cast<int32_t>(wide.size());
    string.max = static_cast<int32_t>(wide.size()) + 1;

    std::memcpy(static_cast<uint8_t*>(data_) + entry->offset, &string, sizeof(string));
    return true;
}

bool Params::GetBool(std::string_view name, bool fallback) const {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return fallback;
    uint8_t byte = 0;
    std::memcpy(&byte, static_cast<const uint8_t*>(data_) + entry->offset, 1);
    return byte != 0;
}

int32_t Params::GetInt32(std::string_view name, int32_t fallback) const {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return fallback;
    int32_t value = fallback;
    std::memcpy(&value, static_cast<const uint8_t*>(data_) + entry->offset, sizeof(value));
    return value;
}

float Params::GetFloat(std::string_view name, float fallback) const {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return fallback;
    float value = fallback;
    std::memcpy(&value, static_cast<const uint8_t*>(data_) + entry->offset, sizeof(value));
    return value;
}

void* Params::GetObjectPtr(std::string_view name) const {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return nullptr;
    void* value = nullptr;
    std::memcpy(&value, static_cast<const uint8_t*>(data_) + entry->offset, sizeof(value));
    return value;
}

FVectorD Params::GetVector(std::string_view name, const FVectorD& fallback) const {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return fallback;

    const auto* source = static_cast<const uint8_t*>(data_) + entry->offset;
    FVectorD out = fallback;
    if (Get().layout.largeWorldCoordinates && entry->size >= 24) {
        std::memcpy(&out, source, 24);
    } else if (entry->size >= 12) {
        float xyz[3]{};
        std::memcpy(xyz, source, sizeof(xyz));
        out.x = xyz[0];
        out.y = xyz[1];
        out.z = xyz[2];
    }
    return out;
}

FVectorD Params::GetRotator(std::string_view name, const FVectorD& fallback) const {
    const Entry* entry = Lookup(name);
    if (entry == nullptr) return fallback;

    const auto* source = static_cast<const uint8_t*>(data_) + entry->offset;
    FVectorD out = fallback;
    if (entry->size >= 24) {
        double pqr[3]{};
        std::memcpy(pqr, source, sizeof(pqr));
        out.x = pqr[0];  // pitch
        out.y = pqr[1];  // yaw
        out.z = pqr[2];  // roll
    } else if (entry->size >= 12) {
        float pqr[3]{};
        std::memcpy(pqr, source, sizeof(pqr));
        out.x = pqr[0];
        out.y = pqr[1];
        out.z = pqr[2];
    }
    return out;
}

std::string Params::GetString(std::string_view name) const {
    const Entry* entry = Lookup(name);
    if (entry == nullptr || entry->size < static_cast<int32_t>(sizeof(FString))) return {};

    FString string;
    std::memcpy(&string, static_cast<const uint8_t*>(data_) + entry->offset, sizeof(string));
    if (string.data == nullptr || string.num <= 0 || string.num > 8192) return {};
    if (!mem::IsReadable(reinterpret_cast<uintptr_t>(string.data),
                         (static_cast<size_t>(string.num) + 1) * sizeof(wchar_t))) {
        return {};
    }
    return Narrow(string.data, static_cast<size_t>(string.num));
}

bool Invoke(void* object, void* function, Params& params) {
    const ProcessEventFn processEvent = ProcessEvent();
    if (processEvent == nullptr) {
        log::Error("Invoke: ProcessEvent is unresolved");
        return false;
    }
    if (object == nullptr || function == nullptr) return false;
    if (!IsValidObject(object)) {
        log::Warn("Invoke: refusing to call '{}' on a stale object pointer", NameToString(NameOf(function)));
        return false;
    }

    processEvent(object, function, params.Data());
    return true;
}

bool CallNoArgs(void* object, std::string_view functionName) {
    void* function = FindFunctionOnObject(object, functionName);
    if (function == nullptr) return false;
    Params params(function);
    if (!params.Valid()) return false;
    return Invoke(object, function, params);
}

int32_t ParmsSizeOf(void* function) { return ParmsSize(function); }

bool DescribesZeroArgumentFunction(int32_t parmsSize, bool hasChildProperties, bool isFunctionObject) {
    return parmsSize == 0 && !hasChildProperties && isFunctionObject;
}

}  // namespace pet::ue4
