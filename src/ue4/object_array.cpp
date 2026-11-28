#include "ue4/object_array.h"

#include <cstring>

#include "core/log.h"
#include "ue4/fname_pool.h"

namespace pet::ue4 {
namespace {

// Reads the chunk pointer that backs global index `index`.
void* ChunkFor(int32_t index, const Layout& layout) {
    const Resolved& resolved = Get();
    if (!resolved.objectsReady || resolved.gObjects == 0) return nullptr;
    if (index < 0) return nullptr;

    const uintptr_t objectsArray = resolved.gObjects + static_cast<uintptr_t>(layout.objectArrayObjects);
    const auto* chunks = reinterpret_cast<void* const*>(ReadAt<void*>(objectsArray, nullptr));
    if (chunks == nullptr) return nullptr;

    const int32_t chunkIndex = index >> layout.objectChunkBits;
    if (!mem::IsReadable(reinterpret_cast<uintptr_t>(chunks) + static_cast<size_t>(chunkIndex) * sizeof(void*),
                         sizeof(void*))) {
        return nullptr;
    }
    return chunks[chunkIndex];
}

}  // namespace

void* ObjectAt(int32_t index) {
    const Resolved& resolved = Get();
    const Layout& layout = resolved.layout;

    void* chunk = ChunkFor(index, layout);
    if (chunk == nullptr) return nullptr;

    const int32_t withinChunk = index & ((1 << layout.objectChunkBits) - 1);
    const uintptr_t itemAddress = reinterpret_cast<uintptr_t>(chunk) +
                                  static_cast<uintptr_t>(withinChunk) * static_cast<uintptr_t>(layout.objectItemStride);
    return ReadAt<void*>(itemAddress, nullptr);
}

int32_t ObjectCount() {
    const Resolved& resolved = Get();
    if (!resolved.objectsReady) return 0;
    return ReadAt<int32_t>(resolved.gObjects + static_cast<uintptr_t>(resolved.layout.objectArrayNumElements), 0);
}

bool ObjectItemWords(int32_t index, int32_t* words, int wordCount) {
    if (words == nullptr || wordCount <= 0) return false;

    const Resolved& resolved = Get();
    const Layout& layout = resolved.layout;

    void* chunk = ChunkFor(index, layout);
    if (chunk == nullptr) return false;

    const int32_t withinChunk = index & ((1 << layout.objectChunkBits) - 1);
    const uintptr_t itemAddress = reinterpret_cast<uintptr_t>(chunk) +
                                  static_cast<uintptr_t>(withinChunk) * static_cast<uintptr_t>(layout.objectItemStride);
    const size_t bytes = static_cast<size_t>(wordCount) * sizeof(int32_t);
    if (bytes > static_cast<size_t>(layout.objectItemStride)) return false;
    if (!mem::IsReadable(itemAddress, bytes)) return false;

    for (int i = 0; i < wordCount; ++i) {
        words[i] = ReadAt<int32_t>(itemAddress + static_cast<uintptr_t>(i) * sizeof(int32_t), 0);
    }
    return true;
}

void* ClassOf(void* object) {
    if (object == nullptr) return nullptr;
    return ReadAt<void*>(reinterpret_cast<uintptr_t>(object) + static_cast<uintptr_t>(Get().layout.uobjectClass),
                         nullptr);
}

void* OuterOf(void* object) {
    if (object == nullptr) return nullptr;
    return ReadAt<void*>(reinterpret_cast<uintptr_t>(object) + static_cast<uintptr_t>(Get().layout.uobjectOuter),
                         nullptr);
}

FName NameOf(void* object) {
    if (object == nullptr) return {};
    return ReadAt<FName>(reinterpret_cast<uintptr_t>(object) + static_cast<uintptr_t>(Get().layout.uobjectName));
}

int32_t IndexOf(void* object) {
    if (object == nullptr) return -1;
    return ReadAt<int32_t>(reinterpret_cast<uintptr_t>(object) + static_cast<uintptr_t>(Get().layout.uobjectIndex),
                           -1);
}

void* SuperOf(void* uclass) {
    if (uclass == nullptr) return nullptr;
    return ReadAt<void*>(reinterpret_cast<uintptr_t>(uclass) + static_cast<uintptr_t>(Get().layout.ustructSuper),
                         nullptr);
}

bool IsValidObject(void* object) {
    const Resolved& resolved = Get();
    if (object == nullptr || !resolved.ready) return false;

    const auto address = reinterpret_cast<uintptr_t>(object);
    if (!mem::IsReadable(address, static_cast<size_t>(resolved.layout.uobjectSize))) return false;

    void* vtable = ReadAt<void*>(address, nullptr);
    if (vtable == nullptr || !mem::IsInModule(resolved.module, reinterpret_cast<uintptr_t>(vtable))) return false;

    const FName name = NameOf(object);
    if (name.comparisonIndex <= 0) return false;

    const DecodedName decoded = DecodeName(resolved.gNames, name.comparisonIndex, resolved.layout);
    return decoded.ok;
}

std::string FullNameOf(void* object) {
    if (object == nullptr) return "<null>";

    std::vector<std::string> parts;
    void* cursor = object;
    for (int depth = 0; cursor != nullptr && depth < 16; ++depth) {
        std::string part = NameToString(NameOf(cursor));
        if (part.empty()) part = "<unnamed>";
        parts.push_back(std::move(part));
        cursor = OuterOf(cursor);
    }

    std::string out;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (!out.empty()) out += '.';
        out += *it;
    }
    return out;
}

ObjectInfo Describe(void* object) {
    ObjectInfo info;
    if (!IsValidObject(object)) return info;

    info.object = object;
    info.valid = true;
    info.index = IndexOf(object);
    info.name = NameOf(object);
    info.nameText = NameToString(info.name);
    info.uclass = ClassOf(object);
    if (info.uclass != nullptr) {
        info.classNameText = NameToString(NameOf(info.uclass));
    }
    info.fullName = FullNameOf(object);
    return info;
}

bool ClassIsA(void* uclass, std::string_view className) {
    int guard = 0;
    for (void* cursor = uclass; cursor != nullptr && guard < 64; ++guard) {
        const std::string name = NameToString(NameOf(cursor));
        if (name == className) return true;
        if (NormalizeObjectName(name) == className) return true;
        cursor = SuperOf(cursor);
    }
    return false;
}

bool ObjectIsA(void* object, std::string_view className) {
    return ClassIsA(ClassOf(object), className);
}

void* FindClass(std::string_view className) {
    const int32_t count = ObjectCount();
    for (int32_t index = 0; index < count; ++index) {
        void* object = ObjectAt(index);
        if (object == nullptr) continue;

        const std::string name = NameToString(NameOf(object));
        if (name.empty()) continue;

        // A UClass's own class is UClass (or a Blueprint-generated subclass).
        void* objectClass = ClassOf(object);
        if (objectClass == nullptr) continue;
        if (!ClassIsA(objectClass, "Class") && !ClassIsA(objectClass, "Blueprint")) continue;

        if (name == className || NormalizeObjectName(name) == className) {
            // Prefer the non-CDO class object.
            if (name.rfind("Default__", 0) == 0) continue;
            return object;
        }
    }
    return nullptr;
}

void* FindObject(std::string_view objectName, std::string_view className) {
    const int32_t count = ObjectCount();
    for (int32_t index = 0; index < count; ++index) {
        void* object = ObjectAt(index);
        if (object == nullptr) continue;

        const std::string name = NameToString(NameOf(object));
        if (name != objectName && NormalizeObjectName(name) != objectName) continue;

        if (!className.empty() && !ObjectIsA(object, className)) continue;
        return object;
    }
    return nullptr;
}

void* FindClassDefaultObject(void* uclass) {
    if (uclass == nullptr) return nullptr;
    const std::string className = NormalizeObjectName(NameToString(NameOf(uclass)));
    return FindObject("Default__" + className, {});
}

std::vector<void*> FindAllOfClass(std::string_view className, size_t max) {
    std::vector<void*> out;
    out.reserve(std::min<size_t>(max, 64));

    const int32_t count = ObjectCount();
    for (int32_t index = 0; index < count && out.size() < max; ++index) {
        void* object = ObjectAt(index);
        if (object == nullptr) continue;
        if (ObjectIsA(object, className)) out.push_back(object);
    }
    return out;
}

void ForEachObject(const std::function<bool(void* object, const ObjectInfo& info)>& visitor) {
    const int32_t count = ObjectCount();
    for (int32_t index = 0; index < count; ++index) {
        void* object = ObjectAt(index);
        if (object == nullptr) continue;
        const ObjectInfo info = Describe(object);
        if (!info.valid) continue;
        if (!visitor(object, info)) return;
    }
}

}  // namespace pet::ue4
