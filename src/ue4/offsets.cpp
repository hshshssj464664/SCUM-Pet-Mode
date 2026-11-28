#include "ue4/offsets.h"

#include <windows.h>  // EXCEPTION_EXECUTE_HANDLER for the discovery guard

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "json.hpp"
#include "ue4/discovery.h"
#include "ue4/fname_pool.h"
#include "ue4/object_array.h"
#include "ue4/ue_types.h"

#if defined(SCUM_SHOP_GNU_GUARD)
extern "C" bool ShopGuard(void (*body)(void*), void* context);
#endif

namespace pet::ue4 {
namespace {

using pet::ue4::ReadAt;

Resolved g_resolved;

// ---------------------------------------------------------------------------
// Structured-exception guard around pointer archaeology.
//
// Discovery walks pointer-shaped data out of the game's own sections, so an
// unexpected value can always lead somewhere unmapped. A fault during this
// one-shot phase must leave the mod dormant, never take the server down.
//
// RunGuarded is deliberately a plain function owning no objects that need
// unwinding -- that is what lets MSVC accept __try here under /EHsc. Objects the
// guarded body owned when it faulted are not reclaimed, which is an acceptable
// price for a fail-safe path that should never be reached.
// ---------------------------------------------------------------------------
bool        g_guardTripped = false;
const char* g_guardWhere = nullptr;

int GuardFilter(const char* where) {
    g_guardTripped = true;
    g_guardWhere = where;
    return EXCEPTION_EXECUTE_HANDLER;
}

bool RunGuarded(const char* where, void (*body)(void*), void* context) {
#if defined(SCUM_SHOP_GNU_GUARD)
    if (!ShopGuard(body, context)) { GuardFilter(where); return false; }
#else
    __try {
        body(context);
    } __except (GuardFilter(where)) {
        return false;
    }
#endif
    return true;
}

struct NamePoolJob {
    const mem::Module*         module;
    Layout*                    layout;
    discovery::NamePoolResult* result;
};

void RunNamePoolJob(void* context) {
    auto* job = static_cast<NamePoolJob*>(context);
    *job->result = discovery::FindNamePool(*job->module, *job->layout);
}

struct ObjectArrayJob {
    const mem::Module*           module;
    Layout*                      layout;
    discovery::ObjectArrayResult* result;
};

void RunObjectArrayJob(void* context) {
    auto* job = static_cast<ObjectArrayJob*>(context);
    *job->result = discovery::FindObjectArray(*job->module, *job->layout);
}

struct ProcessEventJob {
    const mem::Module*            module;
    Layout*                       layout;
    discovery::ProcessEventResult* result;
};

void RunProcessEventJob(void* context) {
    auto* job = static_cast<ProcessEventJob*>(context);
    *job->result = discovery::FindProcessEvent(*job->module, *job->layout);
}

std::filesystem::path OffsetsFilePath() { return config::DefaultConfigDirectory() / "PetOffsets.json"; }

uintptr_t ParseHex(const nlohmann::json& node, uintptr_t fallback) {
    if (node.is_number_unsigned()) return static_cast<uintptr_t>(node.get<uint64_t>());
    if (node.is_number_integer()) return static_cast<uintptr_t>(node.get<int64_t>());
    if (!node.is_string()) return fallback;

    const std::string text = node.get<std::string>();
    if (text.empty()) return fallback;
    return static_cast<uintptr_t>(std::strtoull(text.c_str(), nullptr, 0));
}

void ApplyLayoutFromJson(const nlohmann::json& node, Layout& layout) {
    if (!node.is_object()) return;

    const auto take = [&](const char* key, int32_t& field) {
        if (node.contains(key) && node[key].is_number_integer()) field = node[key].get<int32_t>();
    };
    const auto takeBool = [&](const char* key, bool& field) {
        if (node.contains(key) && node[key].is_boolean()) field = node[key].get<bool>();
    };

    take("poolCurrentBlock", layout.poolCurrentBlock);
    take("poolCurrentCursor", layout.poolCurrentCursor);
    take("poolBlocks", layout.poolBlocks);
    take("nameEntryStride", layout.nameEntryStride);
    take("nameBlockOffsetBits", layout.nameBlockOffsetBits);
    take("nameEntryHeaderBytes", layout.nameEntryHeaderBytes);
    takeBool("nameWideBitIsLow", layout.nameWideBitIsLow);

    take("objectArrayObjects", layout.objectArrayObjects);
    take("objectArrayMaxElements", layout.objectArrayMaxElements);
    take("objectArrayNumElements", layout.objectArrayNumElements);
    take("objectArrayMaxChunks", layout.objectArrayMaxChunks);
    take("objectArrayNumChunks", layout.objectArrayNumChunks);
    take("objectChunkBits", layout.objectChunkBits);
    take("objectItemStride", layout.objectItemStride);

    take("uobjectFlags", layout.uobjectFlags);
    take("uobjectIndex", layout.uobjectIndex);
    take("uobjectClass", layout.uobjectClass);
    take("uobjectName", layout.uobjectName);
    take("uobjectOuter", layout.uobjectOuter);
    take("uobjectSize", layout.uobjectSize);

    take("ustructSuper", layout.ustructSuper);
    take("ustructChildren", layout.ustructChildren);
    take("ustructChildProperties", layout.ustructChildProperties);
    take("ustructPropertiesSize", layout.ustructPropertiesSize);
    take("ufieldNext", layout.ufieldNext);

    take("ufunctionFlags", layout.ufunctionFlags);
    take("ufunctionParmsSize", layout.ufunctionParmsSize);
    take("ufunctionNativeFunc", layout.ufunctionNativeFunc);

    takeBool("largeWorldCoordinates", layout.largeWorldCoordinates);
}

struct FileOverrides {
    bool      present = false;
    uintptr_t gNames = 0;
    bool      gNamesIsPointer = false;
    uintptr_t gObjects = 0;
    uintptr_t processEvent = 0;
    uintptr_t worldTick = 0;
};

FileOverrides LoadOverrides(const std::filesystem::path& path, const mem::Module& module) {
    FileOverrides overrides;

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return overrides;

    std::ifstream file(path);
    if (!file) {
        log::Warn("PetOffsets.json exists but cannot be read; using discovery only");
        return overrides;
    }

    nlohmann::json root = nlohmann::json::parse(file, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        log::Error("PetOffsets.json is not valid JSON; ignoring it");
        return overrides;
    }

    overrides.present = true;
    // Values are stored as RVAs relative to the game module's base.
    const auto rva = [&](const char* key) -> uintptr_t {
        const uintptr_t value = ParseHex(root.value(key, nlohmann::json{}), 0);
        return (value == 0) ? 0 : module.base + value;
    };

    overrides.gNames = rva("GNames");
    overrides.gObjects = rva("GObjects");
    overrides.processEvent = rva("ProcessEvent");
    overrides.worldTick = rva("WorldTick");
    overrides.gNamesIsPointer = root.value("GNamesIsPointer", false);

    if (root.contains("Layout")) {
        log::Info("PetOffsets.json supplies explicit layout overrides");
    }
    return overrides;
}

void LoadLayoutFromJson(const std::filesystem::path& path, Layout& layout) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return;
    std::ifstream file(path);
    if (!file) return;
    nlohmann::json root = nlohmann::json::parse(file, nullptr, false);
    if (root.is_discarded() || !root.is_object()) return;
    if (root.contains("Layout")) ApplyLayoutFromJson(root["Layout"], layout);
}

}  // namespace

const Resolved& Get() { return g_resolved; }
bool            IsReady() { return g_resolved.ready; }

bool Initialize() {
    g_resolved = Resolved{};

    // --- locate the host module ------------------------------------------
    std::optional<mem::Module> module = mem::GetModule(L"SCUMServer.exe");
    if (!module.has_value()) {
        log::Warn("SCUMServer.exe not found among loaded modules; using the main module");
        module = mem::GetMainModule();
    }
    if (!module.has_value()) {
        log::Error("Cannot resolve the host module; UE4 layer disabled");
        return false;
    }
    g_resolved.module = *module;
    log::Info("Host module: {} base={} size=0x{:X}", g_resolved.module.name, mem::Hex(g_resolved.module.base),
              g_resolved.module.size);

    const std::filesystem::path offsetsPath = OffsetsFilePath();
    LoadLayoutFromJson(offsetsPath, g_resolved.layout);
    const FileOverrides overrides = LoadOverrides(offsetsPath, g_resolved.module);
    g_resolved.loadedFromFile = overrides.present;

    // --- name pool --------------------------------------------------------
    // The worker thread starts at DLL-load time, which is *before* the engine
    // builds its name pool: the pinned address is correct but its contents are
    // still empty. Falling through to discovery at that moment costs minutes of
    // private-memory scanning and leaves the mod unhooked for all of it -- which
    // is exactly what happened on the run that produced
    // "Pointer walk found 327 plausibly-shaped block(s) but none validated".
    // A failing pin now short-circuits into the caller's retry loop instead, and
    // the expensive search only runs once those retries are exhausted.
    static int pinAttempts = 0;

    if (overrides.gNames != 0) {
        uintptr_t pool = overrides.gNames;
        if (overrides.gNamesIsPointer) {
            pool = ReadAt<uintptr_t>(pool, 0);
        }
        std::string sample;
        if (discovery::ValidateNamePool(pool, g_resolved.layout, &sample)) {
            g_resolved.gNames = pool;
            g_resolved.namesReady = true;
            log::Info("Name pool from PetOffsets.json at {} (entry0='{}')", mem::Hex(pool), sample);
        } else if (++pinAttempts < 30) {
            log::Info("Name pool at {} is not populated yet (attempt {}); waiting for the engine to initialise it",
                      mem::Hex(overrides.gNames), pinAttempts);
            return false;
        } else {
            log::Error("GNames from PetOffsets.json at {} failed validation after {} attempts; falling back to discovery",
                       mem::Hex(overrides.gNames), pinAttempts);
        }
    }

    if (!g_resolved.namesReady) {
        discovery::NamePoolResult found;
        NamePoolJob job{&g_resolved.module, &g_resolved.layout, &found};
        if (!RunGuarded("name pool discovery", &RunNamePoolJob, &job)) {
            log::Error("Name pool discovery hit a memory fault ({}); the mod stays dormant.", g_guardWhere);
            return false;
        }
        if (found.pool != 0) {
            uintptr_t pool = found.pool;
            if (found.poolIsPointer) pool = ReadAt<uintptr_t>(pool, 0);
            g_resolved.gNames = pool;
            g_resolved.namesReady = true;
            log::Info("Name pool discovered: global={} pool={} stride={} wideBitLow={} entry0='{}' entry1='{}'",
                      mem::Hex(found.pool), mem::Hex(pool), found.entryStride, found.wideBitIsLow, found.sample0,
                      found.sample1);
        } else {
            log::Error("Name pool not found. FName decoding is unavailable, so the mod stays dormant.");
            return false;
        }
    }

    // --- object array -----------------------------------------------------
    if (overrides.gObjects != 0) {
        int count = 0;
        if (discovery::ValidateObjectArray(overrides.gObjects, g_resolved.layout, &count)) {
            g_resolved.gObjects = overrides.gObjects;
            g_resolved.objectsReady = true;
            log::Info("Object array from PetOffsets.json at {} ({} objects)", mem::Hex(overrides.gObjects), count);
        } else if (++pinAttempts < 30) {
            log::Info("Object array at {} is not populated yet (attempt {}); waiting for the engine",
                      mem::Hex(overrides.gObjects), pinAttempts);
            return false;
        } else {
            log::Error("GObjects from PetOffsets.json at {} failed validation after {} attempts; falling back to discovery",
                       mem::Hex(overrides.gObjects), pinAttempts);
        }
    }

    if (!g_resolved.objectsReady) {
        discovery::ObjectArrayResult found;
        ObjectArrayJob job{&g_resolved.module, &g_resolved.layout, &found};
        if (!RunGuarded("object array discovery", &RunObjectArrayJob, &job)) {
            log::Error("Object array discovery hit a memory fault ({}); the mod stays dormant.", g_guardWhere);
            return false;
        }
        if (found.array != 0) {
            g_resolved.gObjects = found.array;
            g_resolved.objectsReady = true;
            log::Info("Object array discovered at {} ({} objects, {} sampled valid)", mem::Hex(found.array),
                      found.numElements, found.validatedObjects);
        } else {
            log::Error("Object array not found; the mod cannot locate any gameplay object and stays dormant.");
            return false;
        }
    }

    g_resolved.ready = true;

    // --- ProcessEvent -----------------------------------------------------
    if (overrides.processEvent != 0) {
        g_resolved.processEvent = reinterpret_cast<void*>(overrides.processEvent);
        log::Info("ProcessEvent from PetOffsets.json at {}", mem::Hex(overrides.processEvent));
    } else {
        discovery::ProcessEventResult found;
        ProcessEventJob job{&g_resolved.module, &g_resolved.layout, &found};
        if (!RunGuarded("ProcessEvent discovery", &RunProcessEventJob, &job)) {
            log::Warn("ProcessEvent discovery hit a memory fault ({}); reflection stays disabled.", g_guardWhere);
            found.address = nullptr;
        }
        if (found.address != nullptr) {
            g_resolved.processEvent = found.address;
            g_resolved.processEventVtableIndex = found.vtableIndex;
            g_resolved.processEventCallSites = found.callSites;
            for (const auto& candidate : found.candidates) {
                // Only exact vtable entries. Everything else is a reconstructed
                // function start, and a wrong reconstruction means hooking the
                // middle of an instruction, which crashes the server.
                if (candidate.vtableSlot < 0) continue;
                g_resolved.processEventCandidates.push_back(reinterpret_cast<void*>(candidate.address));
            }
            if (g_resolved.processEventCandidates.empty()) {
                g_resolved.processEventCandidates.push_back(found.address);
            }
            log::Info("ProcessEvent hook list: {} vtable-verified candidate(s)", g_resolved.processEventCandidates.size());
            log::Info("ProcessEvent discovered: vtable[0x{:02X}] = {} ({} call sites, {} classes agree)",
                      found.vtableIndex, mem::Hex(reinterpret_cast<uintptr_t>(found.address)), found.callSites,
                      found.classesAgreeing);
        } else {
            log::Warn("ProcessEvent not resolved. Reflection calls are disabled; supply it in PetOffsets.json.");
        }
    }

    if (overrides.worldTick != 0) {
        g_resolved.worldTick = reinterpret_cast<void*>(overrides.worldTick);
        log::Info("WorldTick from PetOffsets.json at {}", mem::Hex(overrides.worldTick));
    }

    return true;
}

void WriteReport(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        log::Warn("Cannot write offset report to {}", path.string());
        return;
    }

    const Resolved& r = g_resolved;
    const auto rva = [&](uintptr_t absolute) -> std::string {
        if (absolute == 0 || r.module.base == 0) return "-";
        return mem::Hex(absolute - r.module.base);
    };

    out << "SCUM Pet Mod - UE4 resolution report\n";
    out << "host module      : " << r.module.name << "\n";
    out << "module base      : " << mem::Hex(r.module.base) << "\n";
    out << "module size      : 0x" << std::hex << r.module.size << std::dec << "\n";
    out << "offsets from file: " << (r.loadedFromFile ? "yes" : "no") << "\n\n";

    out << "GNames (pool)    : " << mem::Hex(r.gNames) << "   rva " << rva(r.gNames) << "\n";
    out << "GObjects         : " << mem::Hex(r.gObjects) << "   rva " << rva(r.gObjects) << "\n";
    out << "ProcessEvent     : " << mem::Hex(reinterpret_cast<uintptr_t>(r.processEvent)) << "   rva "
        << rva(reinterpret_cast<uintptr_t>(r.processEvent)) << "\n";
    out << "  vtable index   : 0x" << std::hex << r.processEventVtableIndex << std::dec << "\n";
    out << "  call sites     : " << r.processEventCallSites << "\n";
    out << "WorldTick        : " << mem::Hex(reinterpret_cast<uintptr_t>(r.worldTick)) << "   rva "
        << rva(reinterpret_cast<uintptr_t>(r.worldTick)) << "\n\n";

    out << "Layout in use:\n";
    const Layout& l = r.layout;
    out << "  nameEntryStride      = " << l.nameEntryStride << "\n";
    out << "  nameWideBitIsLow     = " << (l.nameWideBitIsLow ? "true" : "false") << "\n";
    out << "  nameBlockOffsetBits  = " << l.nameBlockOffsetBits << "\n";
    out << "  objectChunkBits      = " << l.objectChunkBits << "\n";
    out << "  objectItemStride     = " << l.objectItemStride << "\n";
    out << "  uobjectClass         = 0x" << std::hex << l.uobjectClass << "\n";
    out << "  uobjectName          = 0x" << l.uobjectName << "\n";
    out << "  uobjectOuter         = 0x" << std::hex << l.uobjectOuter << std::dec << "\n";
    out << "  ustructSuper         = 0x" << std::hex << l.ustructSuper << std::dec << "\n";
    out << "  largeWorldCoordinates= " << (l.largeWorldCoordinates ? "true" : "false") << "\n\n";

    out << "Object array size: " << ObjectCount() << " slots\n";
    out << "\nTo pin these values for future runs, copy the rva columns into PetOffsets.json.\n";
    out.close();

    log::Info("Wrote offset report to {}", path.string());
}

}  // namespace pet::ue4
