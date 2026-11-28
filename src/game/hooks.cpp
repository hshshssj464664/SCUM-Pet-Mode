#include "game/hooks.h"

#include <atomic>
#include <string>
#include <vector>

#include "commands/command_router.h"
#include "core/hook.h"
#include "game/melee_play_rate.h"
#include "game/melee_template.h"
#include "game/actor.h"
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <windows.h>
#include "core/log.h"
#include "core/memory.h"
#include "ue4/object_array.h"
#include "pet/pet.h"
#include "ue4/offsets.h"
#include "ue4/reflection.h"

namespace pet::game::hooks {
namespace {

std::atomic<uint64_t>   g_eventCount{0};
// Sampling counters that answer "is the second argument really a UFunction?".
// UObject::ProcessEvent always receives one; if the hooked vtable slot is some
// other virtual, it does not -- which is exactly how a wrong guess shows up.
std::atomic<uint64_t>   g_sampledCalls{0};
std::atomic<uint64_t>   g_arg2IsFunction{0};
std::atomic<bool>       g_installed{false};
ue4::ProcessEventFn     g_original = nullptr;

// Structural ProcessEvent candidates, best first. The vtable-ranking approach
// behind the first shipped build selected rva +0x90AA40, and live traffic proved
// that was not ProcessEvent (0 of 933 sampled calls carried a UFunction), so a
// discovered address is now a hypothesis to be tested rather than a fact.
std::vector<void*> g_candidates;
int                g_candidateIndex = -1;

// Re-entrancy guard. The pet logic calls back into ProcessEvent, so the detour
// must not run the gameplay pass again from inside its own invocation.
thread_local bool t_insideDetour = false;

// --- catching a real melee action -------------------------------------------
//
// `MeleeCombatComponent::Server_StartMeleeAttack(action)` takes a 32-byte STRUCT -- a melee
// action value -- and this mod cannot construct one: the struct's type is not reachable
// through reflection (every attempt to read it came back "<not a struct>"), and writing
// guessed fields into a 32-byte block is how memory gets silently corrupted.
//
// It does not have to be constructed. The hook below already sits on EVERY UFunction call in
// the process, so a real action only has to be CAUGHT: every armed NPC on the map calls this
// whenever it swings, and so does the player's own prisoner. Whatever arrives in the parameter
// block is, by definition, a value the engine itself produced and will accept.
//
// The per-event cost is one integer compare -- the FName's comparison index -- which is
// nothing at the observed event rate.
struct MeleeWatch {
    const char* name;
    int32_t     index = -1;
    int         logged = 0;
};

MeleeWatch g_meleeWatch[] = {
    {"Server_StartMeleeAttack", -1, 0},
    {"NetMulticast_ExecuteMeleeAction", -1, 0},
    {"Server_HandleMeleeAttackCapsuleHit", -1, 0},
    {"NetMulticast_HandleMeleeAttackCapsuleHit", -1, 0},
};

// The one melee action this mod will ever have, kept byte for byte.
//
// Server_StartMeleeAttack's only parameter is a 32-byte struct, so the first 32 bytes of the
// argument block ARE that struct -- no interpretation, no guessed fields, no type name needed.
// The value is a good one by construction: the engine produced it, the engine accepted it, and
// the same call with the same shape was seen three times in a row.
uint8_t g_meleeAction[32] = {};
bool    g_meleeActionCaptured = false;
bool    g_meleeActionIsBlade = false;
uint64_t g_meleeActionTickMs = 0;
bool     g_meleeActionLogged = false;
bool     g_meleeIdsLogged = false;
bool     g_meleeActionFromExecution = false;

// Where the template came from, in words.
//
// "the pet swung a katana" and "the pet swung a katana it remembered from the previous
// server run" look identical on screen and are completely different pieces of evidence, so
// every line about the template carries its origin.
std::string g_meleeActionSource = "nothing yet -- waiting for a swing";
bool        g_meleeActionFromCache = false;
int64_t     g_meleeActionCapturedUnixSec = 0;
int32_t     g_meleeActionLastVolatile4 = 0;
int32_t     g_meleeActionLastVolatile8 = 0;
int         g_meleeVolatileSamples = 0;
uint64_t    g_meleeCacheSavedMs = 0;
uint64_t    g_meleePrevSampleMs = 0;
int32_t     g_meleePrevVolatile4 = 0;
int32_t     g_meleePrevVolatile8 = 0;

int32_t ReadI32(const uint8_t* bytes, size_t at) {
    int32_t value = 0;
    std::memcpy(&value, bytes + at, sizeof(value));
    return value;
}

float ReadF32(const uint8_t* bytes, size_t at) {
    float value = 0.0f;
    std::memcpy(&value, bytes + at, sizeof(value));
    return value;
}

// --- the weak pointer inside the action --------------------------------------
//
// The live field dump (20:30:48) finally named the thing this file had been guessing about:
//
//     actionType                    +0  1B EnumProperty
//     Montage                       +4  8B WeakObjectProperty     <-- TWeakObjectPtr<UAnimMontage>
//     StartDelay                    +12 4B FloatProperty
//     PlayRate                      +16 4B FloatProperty
//     BlockDuration                 +20 4B FloatProperty
//     OrientToTargetSpeedFactor     +24 4B FloatProperty
//     RegainControlDurationModifier +28 4B FloatProperty
//
// So the two numbers that changed on every swing and resolved to no name are not two fields:
// they are ONE weak pointer -- {ObjectIndex, ObjectSerialNumber} -- and both halves describe
// THIS process's object array.
//
// That is the danger the cache walked into, and the server paid for it. The build that
// replayed a template saved by the previous run died at exactly that call: the PetMod log
// ends on the field dump above, the process state flips to "stopped", and the operator's
// report is "还是没打" -- because the server was gone. Replaying a stale weak pointer is not
// merely useless: the engine resolves it against whatever object now occupies that index, and
// when the serial happens to agree it plays that object as an animation montage.
//
// The rule this file now follows: the Montage field is only ever written with a pointer that
// was resolved IN THIS PROCESS. A template from disk gets its montage re-resolved by name, and
// when that cannot be done the field is ZEROED rather than trusted.
int32_t     g_serialWordIndex = -1;      // which word of the FUObjectItem is the SerialNumber
std::string g_meleeMontageName;          // full name of the montage the template carries
bool        g_meleeMontageLive = false;  // are those 8 bytes valid in this process?
bool        g_meleeUnsafeLogged = false; // one line per session, not one per attempt

// A montage name the saved template wants but which was not loaded yet.
//
// The live capture at 21:35 named it exactly:
//
//     /Game/ConZ_Files/Characters/Prisoner/Animations3/Melee/2_Handed/2H_Sword_MeleeSwing3_Montage
//
// and that asset is loaded when a PRISONER's animations load -- which, on a server that has just
// booted with nobody connected, has not happened yet. Resolving once at startup would therefore
// throw the cached template away on every restart that happens before the first player joins, so
// the resolution is retried on demand instead, and until it succeeds the template simply is not
// used.
std::string g_pendingMontageName;
uint64_t    g_lastMontageRetryMs = 0;

void ReadWeakPointer(const uint8_t* action, int32_t& index, int32_t& serial) {
    index = ReadI32(action, 4);
    serial = ReadI32(action, 8);
}

void WriteWeakPointer(uint8_t* action, int32_t index, int32_t serial) {
    std::memcpy(action + 4, &index, sizeof(index));
    std::memcpy(action + 8, &serial, sizeof(serial));
}

// A weak pointer is live when the slot it names still holds an object whose serial matches.
bool WeakPointerLive(int32_t index, int32_t serial, void** objectOut) {
    if (objectOut != nullptr) *objectOut = nullptr;
    if (index <= 0 || index >= ue4::ObjectCount()) return false;

    void* object = ue4::ObjectAt(index);
    if (object == nullptr || !ue4::IsValidObject(object)) return false;

    if (g_serialWordIndex >= 0) {
        int32_t words[6] = {0, 0, 0, 0, 0, 0};
        if (!ue4::ObjectItemWords(index, words, 6)) return false;
        if (words[g_serialWordIndex] != serial) return false;
    }
    if (objectOut != nullptr) *objectOut = object;
    return true;
}

// Rebuilds the template's Montage field for THIS process, from the stored name.
//
// Called at startup and then retried on demand (the montage lives under the prisoner's
// animations, which are only loaded once a player is in the world). Returns true once the
// pointer in the action is known to name a live AnimMontage here.
std::string ObjectNameFromFullName(const std::string& fullName);   // defined below

bool TryResolveMontageForTemplate() {
    if (g_meleeMontageLive) return true;
    if (g_pendingMontageName.empty() || g_serialWordIndex < 0) return false;

    const std::string objectName = ObjectNameFromFullName(g_pendingMontageName);
    void* montage = ue4::FindObject(objectName, "AnimMontage");
    if (montage == nullptr || !ue4::IsValidObject(montage)) return false;

    const int32_t index = ue4::IndexOf(montage);
    if (index <= 0) return false;

    int32_t words[6] = {0, 0, 0, 0, 0, 0};
    if (!ue4::ObjectItemWords(index, words, 6)) return false;

    int32_t staleIndex = 0;
    int32_t staleSerial = 0;
    ReadWeakPointer(g_meleeAction, staleIndex, staleSerial);

    WriteWeakPointer(g_meleeAction, index, words[g_serialWordIndex]);
    g_meleeMontageName = g_pendingMontageName;
    g_meleeMontageLive = true;
    log::Info("MELEE-CACHE: montage '{}' re-resolved for THIS process -- index {}, serial {} (the saved "
              "pointer named index {}, serial {}, which belonged to the previous run)",
              g_meleeMontageName, index, words[g_serialWordIndex], staleIndex, staleSerial);
    return true;
}

// Learns which word of the item is the serial number.
// It is not written down anywhere the mod can read, so it is measured: a live capture hands
// over a weak pointer the ENGINE produced, and the item it points at must contain that serial
// number in one of its words. That is the definition, so the match identifies the offset.
void LearnSerialWord(int32_t index, int32_t serial) {
    if (g_serialWordIndex >= 0 || serial == 0) return;
    int32_t words[6] = {0, 0, 0, 0, 0, 0};
    if (!ue4::ObjectItemWords(index, words, 6)) return;

    int found = -1;
    for (int i = 0; i < 6; ++i) {
        if (words[i] != serial) continue;
        if (found >= 0) return;   // ambiguous: do not guess
        found = i;
    }
    if (found < 0) return;

    g_serialWordIndex = found;
    log::Info("MELEE-WATCH: the object array's SerialNumber is word {} of the FUObjectItem "
              "(learned from the live weak pointer at index {} -> serial {})",
              found, index, serial);
}

// (ClearMontage is gone with the "adopt it but null the montage" idea: a null montage is a null
// dereference inside the engine, not a swing without animation. See CapturedMeleeAction.)

// --- the template on disk ----------------------------------------------------
//
// SWITCHED OFF, ON EVIDENCE, AFTER THREE CRASHES.
//
// The operator asked for this twice and was right to: a pet that needs somebody to swing first
// after every restart is a poor pet. It was built, it works, and it cannot be made SAFE -- and
// the reason is now in the log rather than in a guess:
//
//     21:39:30  montage '.../2H_Sword_MeleeSwing2_Montage' re-resolved for THIS process
//               -- index 1631586, serial 0
//     21:39:30  MELEE     Montage +4 8B WeakObjectProperty 0x18E562     <- {index, serial 0}
//     21:39:30  MELEE '...': swing #1 replayed ... invoke ok
//     21:39:32  SCUM.log: Fatal error, EXCEPTION_ACCESS_VIOLATION reading 0x94
//
// Montage is a TWeakObjectPtr: {object index, serial number}, and BOTH halves must agree with
// what the engine holds. The index can be read back and the name resolves, but the serial number
// cannot be rebuilt -- the very word a live pointer had identified as the serial was 0 on the
// object this code found by name, and a weak pointer whose serial does not match resolves to
// null, which the engine's melee path then dereferences (address 0x94, the identical crash a
// deliberately nulled montage produced).
//
// Three attempts to hand the engine a montage it did not itself produce -- stale pointer, nulled
// pointer, wrong serial -- ended in three crashes. A server that stays up is worth more than an
// animation, so the file cache is off, and the rule is the strict one:
//
//     THE TEMPLATE MUST COME FROM A LIVE SWING IN THIS PROCESS.
//
// That path is proven: the pet replayed live captures through many sessions tonight without a
// crash, and it is what the reference mod relies on as well (its DLL never fabricates an action
// either -- it only hooks the multicast). One swing by anyone restores the katana animation for
// the rest of the session. The code below is kept, disabled, because the day the serial number
// can be read reliably it becomes correct rather than merely optimistic.
constexpr bool kFileCacheEnabled = false;

// The operator asked this twice, and the second time he was right to push:
//
//     "每次重启都需要挥刀吗？"                 (line 90604)
//     "不能将挥刀的动作保存到mod文件内吗为什么要现取呢"   (line 91371)
//
// ...which is why this exists at all; see above for why it is disabled.
struct MeleeActionCache {
    char     magic[8];         // "PETMEL03"
    uint32_t payloadSize;
    uint32_t flags;            // bit0 = bladed, bit1 = engine-executed
    int64_t  capturedUnixSec;
    int64_t  capturedTickMs;
    int32_t  volatile4;
    int32_t  volatile8;
    int32_t  serialWordIndex;  // -1 when unknown
    char     source[96];
    char     montageName[160]; // full name of the montage, resolved in the session that saved it
    uint8_t  payload[32];
};

constexpr uint32_t kCacheFlagBlade = 1u << 0;
constexpr uint32_t kCacheFlagExecuted = 1u << 1;

std::string MeleeActionCachePath() {
    wchar_t buffer[MAX_PATH]{};
    if (::GetModuleFileNameW(nullptr, buffer, MAX_PATH) == 0) return std::string();
    std::filesystem::path path(buffer);
    // <root>\SCUM\Binaries\Win64\SCUMServer.exe -> <root>\SCUM\Saved\Config\WindowsServer
    std::filesystem::path dir =
        path.parent_path().parent_path().parent_path() / "Saved" / "Config" / "WindowsServer";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / "PetMeleeAction2.bin").string();
}

// A payload is only adopted from disk if it still looks like a melee action.
//
// This is the guard that a plain "copy 32 bytes from a file into the engine" call cannot
// have: a truncated write, a half-finished update or a file from another build would
// otherwise be handed straight to the engine. The fields that are known are checked --
// the action type is a small number, and the three trailing fields behave like angles and
// rates, so they must be ordinary finite floats.
bool PayloadLooksSane(const uint8_t* bytes, std::string& why) {
    const int32_t type = ReadI32(bytes, 0);
    if (type < 0 || type > 64) {
        why = std::format("first field is {}, not a small action type", type);
        return false;
    }
    const float rate = ReadF32(bytes, 16);
    const float reach = ReadF32(bytes, 24);
    const float weight = ReadF32(bytes, 28);
    const auto ordinary = [](float value) {
        return value == value && value > -1.0e6f && value < 1.0e6f;
    };
    if (!ordinary(rate) || !ordinary(reach) || !ordinary(weight)) {
        why = std::format("trailing fields are not ordinary floats ({}, {}, {})", rate, reach, weight);
        return false;
    }
    return true;
}

void SaveMeleeAction() {
    if (!kFileCacheEnabled) return;   // see the note above the cache record
    const std::string file = MeleeActionCachePath();
    if (file.empty() || !g_meleeActionCaptured) return;

    MeleeActionCache record{};
    std::memcpy(record.magic, "PETMEL03", 8);
    record.payloadSize = sizeof(record.payload);
    record.flags = (g_meleeActionIsBlade ? kCacheFlagBlade : 0u) |
                   (g_meleeActionFromExecution ? kCacheFlagExecuted : 0u);
    record.capturedUnixSec = g_meleeActionCapturedUnixSec;
    record.capturedTickMs = static_cast<int64_t>(g_meleeActionTickMs);
    record.volatile4 = g_meleeActionLastVolatile4;
    record.volatile8 = g_meleeActionLastVolatile8;
    record.serialWordIndex = g_serialWordIndex;
    std::snprintf(record.source, sizeof(record.source), "%s", g_meleeActionSource.c_str());
    std::snprintf(record.montageName, sizeof(record.montageName), "%s", g_meleeMontageName.c_str());
    std::memcpy(record.payload, g_meleeAction, sizeof(record.payload));

    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    if (!out) {
        log::Warn("MELEE-CACHE: could not write '{}'", file);
        return;
    }
    out.write(reinterpret_cast<const char*>(&record), sizeof(record));
    log::Info("MELEE-CACHE: saved the template to '{}' -- blade={} executed={}, montage '{}', "
              "serial word {}, source '{}'",
              file, g_meleeActionIsBlade ? "yes" : "no", g_meleeActionFromExecution ? "yes" : "no",
              g_meleeMontageName.empty() ? std::string("<none>") : g_meleeMontageName,
              g_serialWordIndex, g_meleeActionSource);
}

// Turns a FullName such as
// "/Game/ConZ_Files/.../AM_2H_Katana1_Attack.AM_2H_Katana1_Attack" into the object name the
// engine can look up ("AM_2H_Katana1_Attack"), which is what the name-based re-resolution needs.
std::string ObjectNameFromFullName(const std::string& fullName) {
    const size_t slash = fullName.rfind('/');
    const std::string tail = slash == std::string::npos ? fullName : fullName.substr(slash + 1);
    const size_t dot = tail.rfind('.');
    return dot == std::string::npos ? tail : tail.substr(dot + 1);
}

// (The "are those two numbers an FName?" probe that used to live here is gone: they are the
// index and serial number of a TWeakObjectPtr, answered by the live field dump.)

void LoadMeleeAction() {
    const std::string file = MeleeActionCachePath();

    if (!kFileCacheEnabled) {
        // Remove whatever an earlier build left behind, so nothing stale can be picked up by a
        // future run and no operator has to wonder which file is in play.
        if (!file.empty()) {
            std::error_code ec;
            std::filesystem::remove(file, ec);
        }
        log::Info("MELEE-CACHE: the saved-template cache is DISABLED. A melee action's Montage is a weak "
                  "pointer whose serial number cannot be rebuilt outside the process that produced it, "
                  "and replaying one that the engine did not create crashed this server three times. The "
                  "pet uses a live swing instead: one swing by anyone turns its katana animation on for "
                  "the rest of the session.");
        return;
    }

    if (file.empty()) return;

    std::ifstream in(file, std::ios::binary);
    if (!in) {
        log::Info("MELEE-CACHE: no saved template at '{}' -- the pet has no attack action until "
                  "something swings nearby", file);
        return;
    }

    MeleeActionCache record{};
    in.read(reinterpret_cast<char*>(&record), sizeof(record));

    // Two on-disk formats are recognised:
    //   PETMEL03 -- current: the payload plus the montage's NAME and the serial-word offset.
    //   PETMEL02 -- the format whose payload crash-killed the server. It is still accepted,
    //               because its 32 bytes are a perfectly good blade action apart from the
    //               montage, and that one field is stripped below.
    const bool current = in.gcount() == static_cast<std::streamsize>(sizeof(record)) &&
                         std::memcmp(record.magic, "PETMEL03", 8) == 0 && record.payloadSize == 32;
    if (!current) {
        struct LegacyRecord {
            char     magic[8];
            uint32_t payloadSize;
            uint32_t flags;
            int64_t  capturedUnixSec;
            int64_t  capturedTickMs;
            int32_t  volatile4;
            int32_t  volatile8;
            char     source[96];
            uint8_t  payload[32];
        };
        static_assert(sizeof(LegacyRecord) < sizeof(MeleeActionCache));

        LegacyRecord legacy{};
        in.clear();
        in.seekg(0);
        in.read(reinterpret_cast<char*>(&legacy), sizeof(legacy));
        if (in.gcount() != static_cast<std::streamsize>(sizeof(legacy)) ||
            std::memcmp(legacy.magic, "PETMEL02", 8) != 0 || legacy.payloadSize != 32) {
            log::Warn("MELEE-CACHE: '{}' is not a template this build wrote ({} bytes read); ignoring it",
                      file, static_cast<long long>(in.gcount()));
            return;
        }
        std::memcpy(record.payload, legacy.payload, sizeof(record.payload));
        std::memcpy(record.source, legacy.source, sizeof(record.source));
        record.flags = legacy.flags;
        record.capturedUnixSec = legacy.capturedUnixSec;
        record.capturedTickMs = legacy.capturedTickMs;
        record.volatile4 = legacy.volatile4;
        record.volatile8 = legacy.volatile8;
        record.serialWordIndex = -1;
        record.montageName[0] = '\0';
        log::Warn("MELEE-CACHE: '{}' was written by the build that CRASHED the server -- it carries a "
                  "weak pointer into a process that no longer exists. Its action is adopted, its "
                  "montage is dropped, and the next live swing records a template that can be "
                  "rebuilt properly.", file);
    }

    std::string why;
    if (!PayloadLooksSane(record.payload, why)) {
        log::Warn("MELEE-CACHE: the saved template was rejected -- {}", why);
        return;
    }

    std::memcpy(g_meleeAction, record.payload, sizeof(g_meleeAction));
    g_meleeActionCaptured = true;
    g_meleeActionIsBlade = (record.flags & kCacheFlagBlade) != 0;
    g_meleeActionFromExecution = (record.flags & kCacheFlagExecuted) != 0;
    g_meleeActionFromCache = true;
    g_meleeActionTickMs = ::GetTickCount64();
    g_meleeActionCapturedUnixSec = record.capturedUnixSec;
    g_meleeActionLastVolatile4 = record.volatile4;
    g_meleeActionLastVolatile8 = record.volatile8;
    g_serialWordIndex = record.serialWordIndex;
    g_meleeActionSource = std::format("saved template from {} (blade={}, executed={})",
                                      record.source[0] != '\0' ? record.source : "an earlier run",
                                      g_meleeActionIsBlade ? "yes" : "no",
                                      g_meleeActionFromExecution ? "yes" : "no");

    // --- the montage: re-resolve it, or refuse the whole template -------------
    //
    // This is the step whose absence crashed the server, twice, in two different ways (see
    // CapturedMeleeAction). The saved 8 bytes are a weak pointer into the PREVIOUS process's
    // object array, so what is stored durably is the montage's NAME, and the pointer is rebuilt
    // here from the object that name resolves to in THIS process -- index and serial number both
    // read live.
    //
    // If that cannot be done, the template is NOT adopted. The tempting middle option -- adopt
    // it and clear the montage -- is what produced the second crash: the engine's melee path
    // dereferences the montage it is handed, so a null there is a null dereference
    // (EXCEPTION_ACCESS_VIOLATION reading 0x94) rather than a quiet swing without animation.
    g_meleeMontageLive = false;
    int32_t montageIndex = 0;
    int32_t montageSerial = 0;
    ReadWeakPointer(g_meleeAction, montageIndex, montageSerial);

    if (record.montageName[0] == '\0') {
        log::Warn("MELEE-CACHE: the saved template carries no montage name (it was written before the "
                  "Montage field was understood), so it cannot be made valid in this process and is NOT "
                  "adopted. Waiting for a live swing instead.");
        std::memset(g_meleeAction, 0, sizeof(g_meleeAction));
        g_meleeActionCaptured = false;
        g_meleeActionFromCache = false;
        return;
    }

    // The name is kept even when the asset is not loaded yet: the montage lives under the
    // prisoner's animations, so on a server that has just booted with nobody in the world it is
    // genuinely absent, and the resolution is retried from CapturedMeleeAction() until it lands.
    g_pendingMontageName = record.montageName;

    if (!TryResolveMontageForTemplate()) {
        log::Info("MELEE-CACHE: the saved montage '{}' is not loaded in this process yet{}; the template "
                  "is held back and retried (a replay without a valid montage crashes the engine, so it "
                  "will NOT be used until the name resolves).",
                  record.montageName,
                  g_serialWordIndex < 0 ? " (and the serial-number word is still unknown)" : "");
        // The payload stays in memory, deliberately: the moment the montage appears -- which is
        // when the first player's pawn is created -- the retry below can finish the job without a
        // restart, and the pet gets its swing straight away.
        g_meleeMontageLive = false;
    }

    const int64_t ageSeconds =
        g_meleeActionCapturedUnixSec > 0
            ? static_cast<int64_t>(std::time(nullptr)) - g_meleeActionCapturedUnixSec
            : -1;
    log::Info("MELEE-CACHE: loaded a template from '{}' -- blade={}, executed={}, montage={}, captured "
              "{} ago. A live swing replaces it if it is at least as good.",
              file, g_meleeActionIsBlade ? "yes" : "no", g_meleeActionFromExecution ? "yes" : "no",
              g_meleeMontageLive ? std::format("'{}' (rebuilt for this process)", g_meleeMontageName)
                                 : std::format("'{}' (NOT resolved yet)", g_pendingMontageName),
              ageSeconds >= 0 ? std::format("{} s", ageSeconds) : std::string("an unknown time"));
}

// --- what is the swinging pawn holding? --------------------------------------
//
// The pet used to kick while holding a katana, because the template it replayed came from
// whatever swung last and that was usually a zombie. Telling the two apart is the whole of
// the fix, and it has to be done from the game's own state rather than from a name: the
// guard's katana is NOT in `_itemInHands` (that property is null on the guard -- measured),
// it is a mesh component the game attaches to its skeleton, named 'ItemMesh0', whose asset
// is /Game/.../Melee_Weapons/Blades/Katana/SM_KatanaSpecial. So both places are checked.
enum class WeaponKind { Unknown, Other, Blade };

std::string ToLower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    }
    return text;
}

// The blade test itself lives in game/melee_template.cpp, so that the swing rule, the
// guard-gun suppression exemption in pet_manager.cpp and the own-weapon watcher all answer
// "is this a blade?" the same way. This used to be a private copy here; the risk of a second
// copy is that one of them drifts and the mod hides the katana.
bool LooksLikeBlade(const std::string& path) { return LooksLikeBladeAsset(path); }

WeaponKind ClassifyHolderWeapon(void* holder, std::string& evidence) {
    if (holder == nullptr || !ue4::IsValidObject(holder)) return WeaponKind::Unknown;

    // 1. The item in hands: the prisoner's path, and what the operator's own swings look like.
    void* held = ::pet::game::ReadObjectProperty(holder, "_itemInHands");
    if (held != nullptr && ue4::IsValidObject(held)) {
        const std::string type = ue4::FullNameOf(ue4::ClassOf(held));
        const std::string name = ue4::NameToString(ue4::NameOf(held));
        evidence = type.empty() ? name : type;
        if (LooksLikeBlade(type + " " + name)) return WeaponKind::Blade;
        return WeaponKind::Other;
    }

    // 2. The mesh the game attached for the equipped item -- the guard's katana lives here.
    void* mesh = ::pet::game::ReadObjectProperty(holder, "Mesh");
    if (mesh != nullptr && ue4::IsValidObject(mesh)) {
        for (void* child : ::pet::game::CollectAttachChildren(mesh, 2)) {
            if (child == nullptr || !ue4::IsValidObject(child)) continue;
            for (const char* property : {"StaticMesh", "SkeletalMesh"}) {
                void* asset = ::pet::game::ReadObjectProperty(child, property);
                if (asset == nullptr || !ue4::IsValidObject(asset)) continue;
                const std::string path = ue4::FullNameOf(asset);
                if (path.find("/Weapons/") == std::string::npos) break;   // smoke, cloth, gear
                evidence = path;
                return LooksLikeBlade(path) ? WeaponKind::Blade : WeaponKind::Other;
            }
        }
    }

    return WeaponKind::Unknown;
}

// The pet's own pawn, registered by the pet manager, so this file can recognise the pet's
// melee calls among everybody else's.
std::atomic<void*> g_petPawn{nullptr};
// Set when this file decides a call must not reach the engine (a pet swinging at a person).
std::atomic<bool> g_swallowCall{false};

// 模组当前有没有在指挥这只宠物（它有没有指派目标），以及玩家是不是就站在近战范围内。
// 由 PetManager 每个 tick 发布 —— 这两个事实只有它知道（它每秒钟算一次）。
std::atomic<bool> g_petEngaged{false};
std::atomic<bool> g_playerInMeleeRange{false};

// Attack speed, in the only place the engine actually reads it.
//
// The operator's ask: "整体1-9级的攻击速度加快". A melee action carries its own PlayRate (float,
// +16), and the engine plays the montage at that rate -- so scaling the value the pet's own swing
// carries is the attack speed, and it applies to every level with one number.
//
// The arithmetic itself lives in game/melee_play_rate.cpp, so the unit test can exercise it
// without linking this file; what stays here is the reporting, because that is what tells an
// operator whether it happened.
//
// Which multiplier the last REPORTED swing was scaled by (0 = none reported yet), how many
// swings have reported themselves, and how many UNSCALED swings have been reported. The counts
// exist so the line appears on the first swings of EVERY session -- the earlier "log it once per
// process" flag is not what failed here (the pet's swings never got that far; see the budget in
// WatchMeleeCalls), but a session whose first swings are quiet is a session nobody can check.
int   g_petSwingSpeedLoggedCount = 0;
int   g_petSwingUnscaledLogged = 0;
float g_petSwingSpeedLoggedWith = 0.0f;

void WatchMeleeCalls(void* object, void* function, void* parameters) {
    if (function == nullptr || parameters == nullptr) return;
    if (!ue4::IsValidObject(function)) return;

    const ue4::FName called = ue4::NameOf(function);

    for (MeleeWatch& watch : g_meleeWatch) {
        if (watch.index < 0) {
            ue4::FName wanted;
            if (!::pet::game::StringToName(watch.name, wanted)) continue;
            watch.index = wanted.comparisonIndex;
        }
        if (called.comparisonIndex != watch.index) continue;

        // ...and this is where the attack speed used to die.
        //
        // `logged` is a BUDGET FOR LOG LINES -- three printed samples per function name is plenty
        // to identify a payload. It was also the gate on everything else in this block, so after
        // three swings by ANYBODY the whole block was skipped for the rest of the session: no
        // PlayRate scaling, no player-focus guard, no template capture, silently.
        //
        // Both live sessions prove it. In the working one (09-19 23:11) the pet's own swing was
        // among the first three 'Server_StartMeleeAttack' calls, so the boost landed and logged
        // "1.000 -> 1.600". In the 13.7 hour one (09-20 03:32) the budget was spent by THREE
        // PLAYER SWINGS (10:53:24, 14:08:29, 16:52:15) before the pet's first swing at 16:52:57,
        // and every one of the pet's six swings was dropped on the line below -- invoke "ok", no
        // boost, no line. The resident player's own prisoner attacks constantly, so this was the
        // normal case, not an unlucky one.
        //
        // The budget therefore now covers the DIAGNOSTIC dumps only. Nothing below may be gated
        // on it again: an attack-speed change that stops applying is invisible in a log that
        // still says the swing happened.
        const bool sampleDump = watch.logged < 3;
        ++watch.logged;

        std::string bytes;
        const auto base = reinterpret_cast<uintptr_t>(parameters);
        for (int i = 0; i < 48; i += 8) {
            bytes += std::format("{:016X} ", ue4::ReadAt<uint64_t>(base + static_cast<uintptr_t>(i), 0));
        }

        // And the argument list as reflection sees it, so the raw bytes can be matched to
        // named parameters instead of being a wall of hex.
        std::string signature;
        ue4::Params probe(function);
        if (probe.Valid()) {
            for (const std::string& parameter : probe.ParameterNames()) {
                if (!signature.empty()) signature += ", ";
                signature += std::format("{}({}B)", parameter, probe.ParameterSize(parameter));
            }
        }

        if (sampleDump) {
            log::Info("MELEE-WATCH '{}' on '{}' (class '{}') params[{}] -- 48 byte block: {}", watch.name,
                      ue4::NameToString(ue4::NameOf(object)),
                      ue4::NameToString(ue4::NameOf(ue4::ClassOf(object))),
                      signature.empty() ? "?" : signature, bytes);
        }

        // --- who swung, and with what ---------------------------------------
        //
        // Everything below is a question about the PREVIOUS swings as much as this one, and
        // the answer decides whether the pet kicks a zombie or cuts it. The swinging pawn is
        // the component's Outer, and its weapon is either the item in its hands or the mesh
        // the game has attached to its skeleton -- for the guard that is 'ItemMesh0', whose
        // asset is SM_KatanaSpecial, and for a prisoner swinging a blade it is `_itemInHands`.
        const bool isExecution =
            std::string_view(watch.name).find("ExecuteMeleeAction") != std::string_view::npos;
        const auto* raw = static_cast<const uint8_t*>(parameters);

        // --- is this swing the PET's? ----------------------------------------
        //
        // Two things only make sense for the pet's own attacks: speeding them up, and never
        // letting it swing at a player. Both are applied here, on the argument block the engine
        // is about to read.
        // The pet's class, straight from the operator's own configuration path
        // (PetClassPath = BP_Guard_Lvl_5_Radiation_C). Matching on it is what tells the pet's
        // swings apart from every other guard's, a zombie's or a player's on the same server.
        // The swinging pawn is the component's Outer.
        void* swingHolder = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(object) + 0x20, nullptr);
        const std::string swingHolderClass =
            swingHolder != nullptr ? ue4::NameToString(ue4::NameOf(ue4::ClassOf(swingHolder))) : std::string();
        const bool isPet =
            swingHolder != nullptr && swingHolderClass.find("Guard_Lvl_5_Radiation") != std::string::npos;

        if (isPet) {
            // (swingHolder is read above, from the component's Outer.)
            // 1. Attack speed: scale the action's own PlayRate.
            //
            // This runs on EVERY pet swing now, not on the first three calls of the session --
            // that was the bug. The rate is read, scaled through the shared rule, written back,
            // and reported with the numbers that were actually used.
            const float rate = ReadF32(raw, 16);
            const float multiplier = PetMeleePlayRateMultiplier();
            const float scaled = ScaleMeleePlayRate(rate, multiplier);
            const bool boosted = scaled != rate;

            if (boosted) {
                std::memcpy(const_cast<uint8_t*>(raw) + 16, &scaled, sizeof(scaled));
            }

            // Reported on the first swings of every session, whenever the multiplier changes
            // (#重载宠物配置), and -- with the change marked -- on the first swing that is NOT
            // boosted. That last case is the one that stayed quiet for 13.7 hours: a swing that
            // goes out unscaled should never be a silent event.
            const bool firstSight = g_petSwingSpeedLoggedCount < 3;
            const bool multiplierChanged = !boosted && g_petSwingSpeedLoggedWith == 0.0f;
            if (firstSight || (boosted && multiplierChanged) || g_petSwingUnscaledLogged < 3) {
                ++g_petSwingSpeedLoggedCount;
                if (boosted) {
                    g_petSwingSpeedLoggedWith = multiplier;
                    log::Info("MELEE-WATCH: the pet's swing PlayRate {:.3f} -> {:.3f} (attack speed x{:.2f} "
                              "for every level, from Pet.MeleePlayRateMultiplier)",
                              rate, scaled, multiplier);
                } else {
                    ++g_petSwingUnscaledLogged;
                    log::Warn("MELEE-WATCH: the pet's swing PlayRate {:.3f} was NOT scaled (multiplier {:.2f}, "
                              "rate {} a plausible PlayRate) -- attack speed is NOT applied",
                              rate, multiplier, rate > 0.01f && rate < 10.0f ? "is" : "is not");
                }
            }

            // 2. Never swing at a person.
            //
            // The damaging channel already refuses to hurt a player, and the focus guard clears a
            // player the brain has focused -- but the operator still sees the animation at his own
            // face ("还是会对着主人挥"). So the call itself is dropped: no swing, no animation.
            //
            // --- 2026-09-22：判据换了，因为旧那个是死代码 --------------------------
            //
            // 旧判据问的是 AI 控制器的 `GetFocusActor`。实测日志（那一次会话 3249 行）里，
            // 与 focus 有关的行**一条都没有**，而 CONTROL-SURFACE 的转储里也没有
            // `GetFocusActor` 这个函数 —— 这台 build 的控制器上根本没有它。所以这个"不许朝人挥"
            // 的守卫从上线起就没生效过，主人看到的正是它本该拦下的东西。
            //
            // 新判据只依赖模组**自己**知道的两件事，都由 PetManager 每秒发布一次：
            //   * `g_petEngaged`  —— 模组现在有没有给这只宠物指派目标。指派了的那一刀是模组
            //     自己要打的（打僵尸），永远不吞；
            //   * `g_playerInMeleeRange` —— 玩家是不是就站在它的近战范围内。
            //
            // 没指派 + 玩家就在近战范围内 = **引擎的守卫大脑在朝人乱挥**，吞掉。
            // 实测支撑：那一整次会话里 `Server_HandleMeleeAttackCapsuleHit`（真正结算伤害的
            // 那一次调用）一次都没有发生过 —— 这些挥砍本来就打不中，删掉它们不会让宠物变弱，
            // 只会让主人眼前不再有刀在挥。
            const bool modOwnsThisSwing = g_petEngaged.load(std::memory_order_relaxed);
            const bool playerTooClose = g_playerInMeleeRange.load(std::memory_order_relaxed);
            if (!modOwnsThisSwing && playerTooClose) {
                if (log::ShouldLogThrottled("pet.swing_at_player", 30)) {
                    log::Warn("MELEE-WATCH: dropped the pet's melee call -- the mod is NOT driving this pet and a "
                              "PLAYER is within melee range; this is the guard brain swinging at a person, and it "
                              "is dropped. (The old check asked the controller for GetFocusActor, which this build "
                              "does not have -- that guard never ran.)");
                }
                g_swallowCall.store(true, std::memory_order_relaxed);
                return;   // and ProcessEventDetour must not forward it either
            }

            // 旧判据保留着，但只在它真的能回答时才算数（换个 build 上 GetFocusActor 存在的话，
            // 这一条仍然是更精确的判据）。
            void* focus = nullptr;
            {
                void* controller = ::pet::game::GetControllerOf(swingHolder);
                if (controller != nullptr) focus = ::pet::game::CallReturnObject(controller, "GetFocusActor");
            }
            if (focus != nullptr && ue4::IsValidObject(focus) && ::pet::game::IsPlayerControlled(focus)) {
                if (log::ShouldLogThrottled("pet.swing_at_player", 30)) {
                    log::Warn("MELEE-WATCH: dropped the pet's melee call -- its focus is a PLAYER ({}); the pet "
                              "does not swing at people",
                              ue4::NameToString(ue4::NameOf(focus)));
                }
                g_swallowCall.store(true, std::memory_order_relaxed);
                return;   // and ProcessEventDetour must not forward it either
            }
        }

        std::string holderName = "<unknown holder>";
        void* holder = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(object) + 0x20, nullptr);
        if (holder != nullptr && ue4::IsValidObject(holder)) {
            holderName = std::format("{} ({})", ue4::NameToString(ue4::NameOf(holder)),
                                     ue4::NameToString(ue4::NameOf(ue4::ClassOf(holder))));
        }

        std::string weaponEvidence = "<nothing in hands>";
        const WeaponKind kind = holder != nullptr ? ClassifyHolderWeapon(holder, weaponEvidence)
                                                 : WeaponKind::Unknown;

        // --- the montage, resolved while it is still guaranteed valid --------
        //
        // A live action's weak pointer names an object in THIS process, so this is the one
        // moment where the montage can be read with certainty: the object it points at IS the
        // montage, and the item's serial number teaches the mod where the serial lives. Both
        // facts are what make a saved template usable in a later run -- see LoadMeleeAction.
        int32_t montageIndex = 0;
        int32_t montageSerial = 0;
        ReadWeakPointer(raw, montageIndex, montageSerial);

        std::string montageName;
        void* montage = nullptr;
        if (WeakPointerLive(montageIndex, montageSerial, &montage)) {
            LearnSerialWord(montageIndex, montageSerial);
            if (ue4::ObjectIsA(montage, "AnimMontage")) {
                montageName = ue4::FullNameOf(montage);
            }
        }

        // --- "is this a blade swing?" needs BOTH halves ----------------------
        //
        // `ClassifyHolderWeapon` answers "what is the holder carrying?", which is a different
        // question from "what is this swing?". Reading only the first is how the pet ended up
        // punching while holding a katana, and it is worth spelling out because the two really
        // do come apart on this server:
        //
        //   * the guard's katana is not in `_itemInHands` (measured: that property is null on
        //     the guard). It is an attached mesh component, and the asset survives whatever the
        //     engine decides to do with the animation;
        //   * the live log shows the engine switching its melee action from
        //     '2H_Sword_MeleeSwing2/3_Montage' to 'Boxing_L3_Jab/Cross_Head_Montage' at
        //     23:52:59 and never going back, while the blade mesh was still attached.
        //
        // With only the holder test, `bladed` stayed true through that whole switch, so the
        // "newest wins" clause below happily replaced the katana template with a Boxing action
        // and stored it as blade=yes -- after which the blade flag protected nothing and the
        // pet animated as if it had no weapon. A swing only counts as a blade swing when the
        // MONTAGE is a blade montage too. An unresolvable montage (empty name) is not held
        // against the swing: not knowing is not the same as knowing it is unarmed.
        const bool montageLooksLikeBlade = montageName.empty() || LooksLikeBlade(montageName);
        const bool bladed = kind == WeaponKind::Blade && montageLooksLikeBlade;

        // The one line that answers the operator's report on sight: "the katana disappeared".
        // Does it still say the holder has a blade, and what is it swinging with? The two
        // together separate "the blade mesh is really gone" from "the blade is in hand but the
        // animation went unarmed" -- which look identical to a player and need different fixes.
        if (kind == WeaponKind::Blade && !montageLooksLikeBlade && log::ShouldLogThrottled("pet.blade_mesh_but_unarmed_swing", 5)) {
            log::Warn("MELEE-WATCH: the holder still HAS a blade ('{}') but this swing's Montage is '{}' -- "
                      "the engine is playing an unarmed action; this swing will not be allowed to replace a "
                      "blade template",
                      weaponEvidence, montageName);
        }
        if (!montageName.empty() && montageName != g_meleeMontageName) {
            log::Info("MELEE-WATCH: this action's Montage is '{}' (weak pointer: object index {}, serial "
                      "{})",
                      montageName, montageIndex, montageSerial);
        }

        // --- should this capture replace what the pet is holding? ------------
        //
        // NOT "the newest swing wins", which is what the previous build did and what put a
        // boxing kick in the pet's hands -- it had a katana, and it kicked, because the last
        // thing to swing on the map was a zombie.
        //
        // The rule the operator asked for is "带刀的情况下那就把攻击动画换成砍僵尸": when a blade
        // exists, the pet swings a blade. Quality first, recency second.
        //
        // The ordering itself lives in game/melee_template.cpp, as engine-free code with its own
        // unit test, because it is the rule that once turned the pet into "a katana in hand,
        // punching animation" and a rule that fails invisibly needs a test rather than a comment.
        // Everything this call site contributes is the one judgement only it can make: whether
        // THIS swing is a blade swing, which is `bladed` -- holder evidence AND montage, folded
        // together above.
        MeleeTemplateChoice current;
        current.captured = g_meleeActionCaptured;
        current.isBlade = g_meleeActionIsBlade;
        current.fromExecution = g_meleeActionFromExecution;
        const bool quality = BetterMeleeTemplate(current, bladed, isExecution);

        if (quality) {
            const bool wasBlade = g_meleeActionIsBlade;
            const bool wasCache = g_meleeActionFromCache;

            std::memcpy(g_meleeAction, raw, sizeof(g_meleeAction));
            g_meleeActionCaptured = true;
            g_meleeActionIsBlade = bladed;
            g_meleeActionFromExecution = isExecution;
            g_meleeActionFromCache = false;
            g_meleeActionTickMs = ::GetTickCount64();
            g_meleeActionCapturedUnixSec = static_cast<int64_t>(std::time(nullptr));
            g_meleeActionLastVolatile4 = ReadI32(raw, 4);
            g_meleeActionLastVolatile8 = ReadI32(raw, 8);
            // The montage bytes came out of THIS process, so they are valid here by
            // construction -- which is exactly what makes this the moment to record the name.
            g_meleeMontageName = montageName;
            g_meleeMontageLive = true;
            g_meleeActionSource = std::format("live {} from {} with {}", isExecution ? "execution" : "request",
                                              holderName, weaponEvidence);

            // Written to disk when it is worth writing: a blade (the template the operator
            // wants kept) or at most once a minute, so a busy fight does not turn every zombie
            // swing into a file write.
            const uint64_t nowMs = ::GetTickCount64();
            if (bladed || nowMs - g_meleeCacheSavedMs > 60000) {
                g_meleeCacheSavedMs = nowMs;
                SaveMeleeAction();
            }

            if (!g_meleeActionLogged || (wasBlade != bladed) || wasCache) {
                g_meleeActionLogged = true;
                log::Info("MELEE-WATCH: template <- {}", g_meleeActionSource);
                log::Info("MELEE-WATCH: the pet will swing THIS action -- blade={}, executed={}, from {}",
                          bladed ? "yes" : "no", isExecution ? "yes" : "no", holderName);
            }
        }

        // What ARE those two numbers in the middle?
        //
        // ANSWERED, and the answer is why the cache crashed the server: they are ONE field.
        //
        //   Montage  +4  8B  WeakObjectProperty   ->  TWeakObjectPtr<UAnimMontage>
        //                                              { ObjectIndex, ObjectSerialNumber }
        //
        // Both halves describe this process's object array, which is why the FName reading came
        // back with unrelated strings and why the numbers moved between runs. They are still
        // printed with the clock beside them, because that is the evidence that settled it.
        ++g_meleeVolatileSamples;
        if (g_meleeIdsLogged == false || g_meleeVolatileSamples <= 3 ||
            (g_meleeVolatileSamples % 20) == 0) {
            const bool first = !g_meleeIdsLogged;
            g_meleeIdsLogged = true;

            if (first) {
                for (int32_t at : {0, 4, 8, 12, 16}) {
                    const int32_t value = ReadI32(raw, static_cast<size_t>(at));
                    log::Info("MELEE-WATCH action[+{}] = {} (0x{:X})", at, value, value);
                }
                log::Info("MELEE-WATCH action as bits: +16 = {:.6f} (PlayRate), +24 = {:.6f} "
                          "(OrientToTargetSpeedFactor), +28 = {:.6f} (RegainControlDurationModifier)",
                          ReadF32(raw, 16), ReadF32(raw, 24), ReadF32(raw, 28));
            }

            std::string drift;
            const uint64_t nowTick = ::GetTickCount64();
            if (g_meleePrevSampleMs != 0) {
                drift = std::format(" | drift since the previous swing: clock +{} ms, index {:+}, serial {:+}",
                                    nowTick - g_meleePrevSampleMs, montageIndex - g_meleePrevVolatile4,
                                    montageSerial - g_meleePrevVolatile8);
            }
            g_meleePrevSampleMs = nowTick;
            g_meleePrevVolatile4 = montageIndex;
            g_meleePrevVolatile8 = montageSerial;

            log::Info("MELEE-WATCH Montage weak pointer: object index {} serial {}{}", montageIndex,
                      montageSerial, drift);
        }
        return;
    }
}

void ProcessEventDetour(void* object, void* function, void* parameters) {
    g_eventCount.fetch_add(1, std::memory_order_relaxed);

    if (t_insideDetour || g_original == nullptr) {
        if (g_original != nullptr) g_original(object, function, parameters);
        return;
    }

    // Validate the hook target itself, on a sample, before trusting it.
    // One call in 64: at the observed event rate that is ~90 samples/second, so
    // a verdict arrives within a couple of seconds instead of half a minute.
    if ((g_eventCount.load(std::memory_order_relaxed) & 0x3Fu) == 0) {
        g_sampledCalls.fetch_add(1, std::memory_order_relaxed);
        if (function != nullptr && ue4::IsValidObject(function) && ue4::ObjectIsA(function, "Function")) {
            g_arg2IsFunction.fetch_add(1, std::memory_order_relaxed);
        }
    }

    t_insideDetour = true;

    // Catch a real melee action before anything else touches the call. The watcher may also
    // decide the call must be dropped (a pet swing aimed at a player).
    g_swallowCall.store(false, std::memory_order_relaxed);
    WatchMeleeCalls(object, function, parameters);
    const bool swallowed = g_swallowCall.load(std::memory_order_relaxed);

    // Inspect (and possibly consume) the event before the engine processes it.
    // A consumed pet command is deliberately NOT forwarded: forwarding it lets
    // SCUM's own admin-command parser run and answer "Unrecognized command" in
    // red on top of our reply. The RPC is void with a single input parameter, so
    // skipping the call costs the engine nothing.
    const bool consumed = swallowed || commands::HandleEngineEvent(object, function, parameters);
    if (!consumed) {
        g_original(object, function, parameters);
    }

    // Drive the pet system on the game thread, after the engine call returns.
    pet::PetManager::Instance().OnGameTick();

    t_insideDetour = false;
}

// Hooks one candidate and resets the validation counters, so the next watchdog
// tick measures *this* address rather than the previous one.
bool AttachCandidate(int index) {
    if (index < 0 || index >= static_cast<int>(g_candidates.size())) return false;

    void* target = g_candidates[static_cast<size_t>(index)];
    if (target == nullptr) return false;

    // Only ever hook a compiler-recognised function entry. An address that is
    // not 16-byte aligned is the middle of an instruction: MinHook would start
    // relocating bytes that were never an instruction boundary, and the first
    // call through the resulting trampoline corrupts the stack and takes the
    // whole server process down. That is exactly how the rva +0x2D0C1A2 build
    // killed the server, so it is now refused outright rather than merely
    // ranked lower.
    const uintptr_t address = reinterpret_cast<uintptr_t>(target);
    if ((address % 16) != 0) {
        log::Warn("Candidate #{} at rva +{} is not 16-byte aligned; refusing to hook a mid-instruction address",
                  index, mem::Hex(address - ue4::Get().module.base));
        return false;
    }

    g_original = nullptr;
    g_eventCount.store(0, std::memory_order_relaxed);
    g_sampledCalls.store(0, std::memory_order_relaxed);
    g_arg2IsFunction.store(0, std::memory_order_relaxed);

    const uintptr_t rva = reinterpret_cast<uintptr_t>(target) - ue4::Get().module.base;
    const std::string name = "UObject::ProcessEvent#" + std::to_string(index);

    if (!hook::Attach(name.c_str(), target, reinterpret_cast<void*>(&ProcessEventDetour),
                      reinterpret_cast<void**>(&g_original)) ||
        g_original == nullptr) {
        log::Warn("Candidate #{} at rva +{} could not be hooked; skipping it", index, mem::Hex(rva));
        hook::DisableAll();
        g_original = nullptr;
        return false;
    }

    g_candidateIndex = index;
    log::Info("Hook attempt #{}: rva +{} is now being validated against live traffic", index, mem::Hex(rva));
    return true;
}

}  // namespace

bool Install() {
    if (g_installed.load(std::memory_order_relaxed)) return true;

    const ue4::Resolved& resolved = ue4::Get();
    if (resolved.processEvent == nullptr) {
        log::Error("Cannot install hooks: ProcessEvent is unresolved");
        return false;
    }
    if (!ue4::CalibrateProperties()) {
        log::Error("Cannot install hooks: parameter layout is unknown, so engine calls would be unsafe");
        return false;
    }

    if (!hook::Initialize()) return false;

    g_candidates.clear();
    for (void* candidate : resolved.processEventCandidates) {
        if (candidate != nullptr) g_candidates.push_back(candidate);
    }
    if (g_candidates.empty()) g_candidates.push_back(resolved.processEvent);

    log::Info("ProcessEvent hook candidates: {} (best first)", g_candidates.size());

    for (int index = 0; index < static_cast<int>(g_candidates.size()); ++index) {
        if (!AttachCandidate(index)) continue;
        g_installed.store(true, std::memory_order_relaxed);
        log::Info("ProcessEvent hook active (vtable index 0x{:X}, {} call sites observed at discovery)",
                  resolved.processEventVtableIndex, resolved.processEventCallSites);

        // The melee template from the previous run, if one was saved. Done here, after the
        // hook is live, so the first line about it appears next to the other startup lines.
        LoadMeleeAction();
        return true;
    }

    log::Error("Failed to hook any ProcessEvent candidate");
    return false;
}

void Remove() {
    if (!g_installed.exchange(false, std::memory_order_relaxed)) return;
    hook::Shutdown();
    g_original = nullptr;
    log::Info("ProcessEvent hook removed");
}

uint64_t EventCount() { return g_eventCount.load(std::memory_order_relaxed); }
uint64_t SampledCalls() { return g_sampledCalls.load(std::memory_order_relaxed); }
uint64_t Arg2WasFunction() { return g_arg2IsFunction.load(std::memory_order_relaxed); }

bool IsInstalled() { return g_installed.load(std::memory_order_relaxed); }

void SetPetPawnForMeleeSpeed(void* pawn) {
    g_petPawn.store(pawn, std::memory_order_relaxed);
}

void SetPetEngaged(bool engaged) { g_petEngaged.store(engaged, std::memory_order_relaxed); }
void SetPlayerWithinMeleeRange(bool within) { g_playerInMeleeRange.store(within, std::memory_order_relaxed); }

size_t CandidateCount() { return g_candidates.size(); }

int CurrentCandidateIndex() { return g_candidateIndex; }

bool TryNextCandidate() {
    for (int index = g_candidateIndex + 1; index < static_cast<int>(g_candidates.size()); ++index) {
        hook::DisableAll();
        g_original = nullptr;
        if (AttachCandidate(index)) return true;
    }

    log::Error("All {} ProcessEvent candidates were rejected; reflection stays disabled for this session",
               g_candidates.size());
    hook::DisableAll();
    g_original = nullptr;
    return false;
}

const uint8_t* CapturedMeleeAction() {
    if (!g_meleeActionCaptured) return nullptr;

    // THE RULE THAT BOTH CRASHES TAUGHT, IN ONE PLACE.
    //
    // A melee action is not a value that can be copied between processes. Its Montage field is
    // a weak pointer and the engine's melee path dereferences whatever it names. Both ways of
    // getting that wrong have now killed this server, and each crash report says which way:
    //
    //   * a pointer from the PREVIOUS run -> the engine resolved it against a different object
    //     and treated that object as an animation montage;
    //   * a pointer CLEARED to null       -> EXCEPTION_ACCESS_VIOLATION reading address
    //     0x0000000000000094, i.e. a null base plus a field offset, from inside the engine's own
    //     melee code (callstack: SCUMPetMod.dll -> UObject::ProcessEvent -> engine frames).
    //
    // So the two cases are treated differently, and the difference is evidence rather than
    // caution:
    //
    //   A LIVE capture is safe BY CONSTRUCTION. It arrived at the ProcessEvent hook from the
    //   engine itself, on its way to a call the engine then executed -- if that action were
    //   going to fault, the pawn that swung would have taken the server down already, montage
    //   or no montage. Nothing needs to be checked here.
    //
    //   A TEMPLATE FROM DISK has proven nothing, so it is only used when its montage resolves,
    //   right now, to a live AnimMontage in this process. When it does not, the pet simply does
    //   not swing this time: no animation, and a server that is still running.
    if (!g_meleeActionFromCache) {
        // A live capture is used while it is recent.
        //
        // The window is generous on purpose. Refreshing on every swing used to be the rule, and
        // that is what handed the pet a zombie's kick; now the template is only replaced by
        // something at least as good, so it can legitimately sit unchanged for a long time. Half
        // an hour covers a whole fight plus the quiet walk home.
        constexpr uint64_t kMaxAgeMs = 1800000;
        if (::GetTickCount64() - g_meleeActionTickMs > kMaxAgeMs) return nullptr;
        return g_meleeAction;
    }

    // The montage, one more time: the asset is loaded by the GAME, not by this mod, so the retry
    // is what turns a held-back template into a usable one -- typically moments after the first
    // player's pawn is created and the prisoner's animations come with it.
    if (!g_meleeMontageLive) {
        const uint64_t nowMs = ::GetTickCount64();
        if (nowMs - g_lastMontageRetryMs > 5000) {
            g_lastMontageRetryMs = nowMs;
            TryResolveMontageForTemplate();
        }
        if (!g_meleeMontageLive) {
            if (!g_meleeUnsafeLogged) {
                g_meleeUnsafeLogged = true;
                log::Warn("MELEE: the saved template is held back -- its montage '{}' is still not loaded in "
                          "this process, and replaying an action with a stale or empty montage is what "
                          "crashed the server twice. A live swing restores the pet's attack immediately.",
                          g_pendingMontageName.empty() ? std::string("<none>") : g_pendingMontageName);
            }
            return nullptr;
        }
    }
    return g_meleeAction;
}

const char* MeleeActionOrigin() { return g_meleeActionSource.c_str(); }

bool MeleeActionIsFromCache() { return g_meleeActionFromCache; }

bool MeleeActionIsBladed() { return g_meleeActionIsBlade; }

}  // namespace pet::game::hooks
