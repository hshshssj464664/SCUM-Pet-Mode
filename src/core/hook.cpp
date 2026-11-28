#include "core/hook.h"

#include <windows.h>

#include <cstring>
#include <mutex>

#include "MinHook.h"
#include "core/log.h"
#include "core/memory.h"

namespace pet::hook {
namespace {

std::mutex           g_mutex;
std::vector<Entry>   g_entries;
bool                 g_initialized = false;

const char* StatusText(MH_STATUS status) {
    switch (status) {
        case MH_OK: return "OK";
        case MH_ERROR_ALREADY_INITIALIZED: return "already initialised";
        case MH_ERROR_NOT_INITIALIZED: return "not initialised";
        case MH_ERROR_ALREADY_CREATED: return "already created";
        case MH_ERROR_NOT_CREATED: return "not created";
        case MH_ERROR_ENABLED: return "already enabled";
        case MH_ERROR_DISABLED: return "already disabled";
        case MH_ERROR_NOT_EXECUTABLE: return "target is not executable";
        case MH_ERROR_UNSUPPORTED_FUNCTION: return "unsupported function";
        case MH_ERROR_MEMORY_ALLOC: return "out of memory";
        case MH_ERROR_MEMORY_PROTECT: return "VirtualProtect failed";
        case MH_ERROR_MODULE_NOT_FOUND: return "module not found";
        case MH_ERROR_FUNCTION_NOT_FOUND: return "function not found";
        default: return "unknown";
    }
}

}  // namespace

bool Initialize() {
    std::scoped_lock lock(g_mutex);
    if (g_initialized) return true;

    const MH_STATUS status = MH_Initialize();
    if (status != MH_OK) {
        log::Error("MH_Initialize failed: {}", StatusText(status));
        return false;
    }
    g_initialized = true;
    log::Info("MinHook initialised");
    return true;
}

bool Attach(const char* name, void* target, void* detour, void** original) {
    if (target == nullptr || detour == nullptr) {
        log::Error("Hook '{}' skipped: null address", name ? name : "<unnamed>");
        return false;
    }

    std::scoped_lock lock(g_mutex);
    if (!g_initialized) {
        log::Error("Hook '{}' skipped: MinHook not initialised", name);
        return false;
    }

    void* trampoline = nullptr;
    const MH_STATUS createStatus = MH_CreateHook(target, detour, &trampoline);
    if (createStatus != MH_OK) {
        log::Error("MH_CreateHook('{}') at {} failed: {}", name, mem::Hex(reinterpret_cast<uintptr_t>(target)),
                   StatusText(createStatus));
        return false;
    }

    if (original != nullptr) *original = trampoline;

    const MH_STATUS enableStatus = MH_EnableHook(target);
    if (enableStatus != MH_OK) {
        log::Error("MH_EnableHook('{}') failed: {}", name, StatusText(enableStatus));
        MH_RemoveHook(target);
        return false;
    }

    g_entries.push_back(Entry{name, target, trampoline, true});
    log::Info("Hooked '{}' target={} trampoline={}", name, mem::Hex(reinterpret_cast<uintptr_t>(target)),
              mem::Hex(reinterpret_cast<uintptr_t>(trampoline)));
    return true;
}

bool EnableAll() {
    std::scoped_lock lock(g_mutex);
    if (!g_initialized) return false;

    bool ok = true;
    for (auto& entry : g_entries) {
        if (entry.enabled) continue;
        const MH_STATUS status = MH_EnableHook(entry.target);
        if (status != MH_OK) {
            log::Error("MH_EnableHook('{}') failed: {}", entry.name, StatusText(status));
            ok = false;
        } else {
            entry.enabled = true;
        }
    }
    return ok;
}

void DisableAll() {
    std::scoped_lock lock(g_mutex);
    if (!g_initialized) return;

    for (auto& entry : g_entries) {
        if (!entry.enabled) continue;
        const MH_STATUS status = MH_DisableHook(entry.target);
        if (status != MH_OK) {
            log::Warn("MH_DisableHook('{}') failed: {}", entry.name, StatusText(status));
        }
        entry.enabled = false;
    }
}

void Shutdown() {
    std::scoped_lock lock(g_mutex);
    if (!g_initialized) return;

    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    for (auto& entry : g_entries) entry.enabled = false;
    g_initialized = false;
    log::Info("MinHook shut down ({} hooks)", g_entries.size());
}

const std::vector<Entry>& Registry() { return g_entries; }

int FindVtableIndexCallingVoid(void* object, const void* callee, int scanEntries) {
    if (object == nullptr || callee == nullptr) return -1;
    if (!mem::IsReadable(reinterpret_cast<uintptr_t>(object), sizeof(void*))) return -1;

    void** vtable = nullptr;
    std::memcpy(&vtable, object, sizeof(vtable));
    if (vtable == nullptr) return -1;

    const auto calleeAddress = reinterpret_cast<uintptr_t>(callee);

    for (int index = 0; index < scanEntries; ++index) {
        if (!mem::IsReadable(reinterpret_cast<uintptr_t>(vtable) + index * sizeof(void*), sizeof(void*))) break;

        void* fn = nullptr;
        std::memcpy(&fn, reinterpret_cast<const uint8_t*>(vtable) + index * sizeof(void*), sizeof(fn));
        if (fn == nullptr) continue;

        const auto fnAddress = reinterpret_cast<uintptr_t>(fn);
        if (!mem::IsExecutable(fnAddress)) continue;

        // Walk the first 256 bytes looking for a rel32 call that lands on callee.
        const uint8_t* code = reinterpret_cast<const uint8_t*>(fnAddress);
        if (!mem::IsReadable(fnAddress, 256)) continue;

        for (size_t offset = 0; offset + 5 <= 256; ++offset) {
            if (code[offset] != 0xE8) continue;  // call rel32
            int32_t displacement = 0;
            std::memcpy(&displacement, code + offset + 1, sizeof(displacement));
            const auto destination =
                static_cast<uintptr_t>(static_cast<int64_t>(fnAddress + offset + 5) + displacement);
            if (destination == calleeAddress) return index;
        }
    }
    return -1;
}

}  // namespace pet::hook
