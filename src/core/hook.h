// Thin RAII-ish wrapper around MinHook with a named registry so failures are
// diagnosable from the log.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace pet::hook {

struct Entry {
    std::string name;
    void*       target = nullptr;
    void*       original = nullptr;
    bool        enabled = false;
};

// Initialises MinHook. Safe to call once.
bool Initialize();

// Creates a detour. `original` (optional) receives the trampoline used to call
// the un-hooked function.
bool Attach(const char* name, void* target, void* detour, void** original);

// Enables every attached hook. MinHook handles cross-thread safety internally.
bool EnableAll();

// Disables every hook, leaving the trampolines intact.
void DisableAll();

// Disables + removes every hook and uninitialises MinHook.
void Shutdown();

const std::vector<Entry>& Registry();

// Walks the vtable of `object` and returns the entry index whose function
// performs a `call` into `callee` — used to find UObject::ProcessEvent without
// hardcoding a vtable slot. Returns -1 when not found.
int FindVtableIndexCallingVoid(void* object, const void* callee, int scanEntries = 0x80);

}  // namespace pet::hook
