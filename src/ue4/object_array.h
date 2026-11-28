// Walking the global UObject array.
//
// Everything the mod does starts from an object pointer obtained here, so all
// accessors are probe-guarded and return nullptr rather than faulting.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "ue4/offsets.h"
#include "ue4/ue_types.h"

namespace pet::ue4 {

// UObjectBase* at global index `index`, or nullptr when the slot is empty.
void* ObjectAt(int32_t index);

// Number of slots currently allocated in the object array.
int32_t ObjectCount();

// The raw words of the FUObjectItem at `index` -- the object pointer, its flags and, on this
// build, the object's SerialNumber.
//
// This exists because a TWeakObjectPtr is stored as a PAIR: the object's index in this array
// and its SerialNumber, which lives in the item and NOT on the UObject. Anything that has to
// write or check a weak pointer has to be able to read that number, and it cannot be obtained
// from the object itself.
bool ObjectItemWords(int32_t index, int32_t* words, int wordCount);

// Metadata for one object, resolved lazily and cached per call site by the
// caller when needed.
struct ObjectInfo {
    void*       object = nullptr;
    void*       uclass = nullptr;
    int32_t     index = -1;
    FName       name{};
    std::string nameText;
    std::string classNameText;
    std::string fullName;
    bool        valid = false;
};

ObjectInfo Describe(void* object);

// --- field accessors -------------------------------------------------------
void*   ClassOf(void* object);
void*   OuterOf(void* object);
FName   NameOf(void* object);
int32_t IndexOf(void* object);
void*   SuperOf(void* uclass);

// True when `uclass` is, or derives from, the class named `className`
// (compared against the class's own FName, e.g. "ConZCharacter").
bool ClassIsA(void* uclass, std::string_view className);
bool ObjectIsA(void* object, std::string_view className);

// "Outer.Outer.Name" style path used for diagnostics.
std::string FullNameOf(void* object);

// --- lookup ----------------------------------------------------------------
// Finds the first loaded UClass whose name matches (ignoring a trailing "_C").
void* FindClass(std::string_view className);

// Finds the first loaded object whose name matches and (optionally) whose class
// name matches. Pass "" for className to skip that filter.
void* FindObject(std::string_view objectName, std::string_view className = {});

// Finds the class default object (CDO) of a class: the instance whose name is
// "Default__<Class>".
void* FindClassDefaultObject(void* uclass);

// Collects every object that is an instance of `className` (or a subclass).
// `max` bounds the result to keep this usable from a tick handler.
std::vector<void*> FindAllOfClass(std::string_view className, size_t max = 512);

// Iterates the whole object array. Returning false from `visitor` stops early.
void ForEachObject(const std::function<bool(void* object, const ObjectInfo& info)>& visitor);

// True when the pointer looks like a live UObject (readable, vtable in the game
// module, name resolves).
bool IsValidObject(void* object);

}  // namespace pet::ue4
