#include "pet/pet.h"

#include <windows.h>

// <windows.h> 把 SendMessage 定义成 SendMessageW/SendMessageA 的宏，而 game::SendMessage 是
// 我们自己的"给某个玩家发一行聊天"。不 undef 的话下面每一处调用都会变成
// `game::SendMessageW(player, text)` —— 编译器报的是"SendMessageW 不是 pet::game 的成员"，
// 看起来像拼错了名字，实际上是宏替换。这一行是本文件唯一需要它的地方（窗口消息在这里
// 一个都用不到）。
#undef SendMessage

#include <array>
#include <atomic>
#include <thread>

#include <algorithm>

#include "core/config.h"
#include "core/log.h"
#include "core/state_store.h"
#include "game/actor.h"
#include "game/hooks.h"
#include "game/item_rules.h"    // game::LabelOfPath（类路径 -> 短名）
#include "game/melee_template.h"
#include "game/player_item.h"   // 复活的取针：HandHoldsItemMatching / ConsumeHeldItem
#include "pet/battle_pass.h"
#include "pet/revive_exec.h"
#include "ue4/fname_pool.h"
#include "ue4/object_array.h"
#include "ue4/reflection.h"

namespace pet::pet {
namespace {

uint64_t NowMs() { return ::GetTickCount64(); }

// 复活那条路要的是**墙钟秒**（延迟、每日额度都按它算），不是 tick 计数：额度要跨重启
// 有效，而 GetTickCount64 重启就归零。与 state_store / bag_manager 各自的 NowUnixSeconds
// 同一个实现 —— 三处都是同一个 ::time(nullptr)，没有第二套"现在几点"的定义。
int64_t NowUnixSeconds() { return static_cast<int64_t>(::time(nullptr)); }

// The game ships one Guard blueprint per tier; using them gives real per-level
// damage/speed differences without touching engine internals.
constexpr int kMaxGuardTier = 6;
int GuardTierForLevel(int level) { return std::clamp(level, 1, kMaxGuardTier); }

std::string LeafName(std::string_view blueprintPath) {
    const size_t dot = blueprintPath.find_last_of('.');
    std::string tail = (dot == std::string_view::npos) ? std::string(blueprintPath)
                                                       : std::string(blueprintPath.substr(dot + 1));
    const size_t slash = tail.find_last_of('/');
    if (slash != std::string::npos) tail = tail.substr(slash + 1);
    return tail;
}

}  // namespace

PetManager& PetManager::Instance() {
    static PetManager instance;
    return instance;
}

bool PetManager::Initialize() {
    const auto& cfg = config::Get();
    ready_ = false;
    petClassesByTier_.clear();

    if (!cfg.pet.enable) {
        log::Info("Pet system disabled by configuration");
        return false;
    }

    if (!ue4::IsReady()) {
        log::Error("PetManager: UE4 layer is not ready");
        return false;
    }
    if (ue4::ProcessEvent() == nullptr) {
        log::Error("PetManager: ProcessEvent is unresolved, so engine calls are impossible");
        return false;
    }
    if (!ue4::CalibrateProperties()) {
        log::Error("PetManager: property layout could not be calibrated; refusing to call engine functions");
        return false;
    }

    gameplayStaticsCdo_ = ue4::FindObject("Default__GameplayStatics", {});
    if (gameplayStaticsCdo_ == nullptr) {
        gameplayStaticsCdo_ = ue4::FindClassDefaultObject(ue4::FindClass("GameplayStatics"));
    }
    if (gameplayStaticsCdo_ == nullptr) {
        log::Warn("PetManager: UGameplayStatics CDO not found; falling back to per-actor spawn functions");
    }

    for (int tier = 1; tier <= kMaxGuardTier; ++tier) {
        // No on-demand load here: the engine is still coming up (see the header note).
        // RebuildClassTable is what arms it, and that runs once the world is populated.
        if (void* petClass = ResolvePetClassForTier(tier, false)) petClassesByTier_[tier] = petClass;
    }

    if (petClassesByTier_.empty()) {
        log::Error("PetManager: none of the Guard blueprints could be located. Checked tiers 1..{}", kMaxGuardTier);
        log::Error("PetManager: make sure the server has the SCUM content mounted and a map loaded.");
        return false;
    }

    log::Info("PetManager: resolved {} Guard tier blueprint(s)", petClassesByTier_.size());
    for (const auto& [tier, cls] : petClassesByTier_) {
        log::Info("  tier {} -> {}", tier, ue4::FullNameOf(cls));
    }

    // Pet.AnimClassOverride is resolved here so a configured value takes effect from
    // the very first pet. Initialize runs on the worker thread, so the object-array
    // walk it performs is allowed. It is a best-effort attempt: at this point the
    // world may not have loaded the animation blueprint yet, and a miss is
    // deliberately not latched, so #重载宠物配置 retries it later.
    ResolveAnimOverride();
    ResolveMeshOverride();
    // Pet.SkinMesh needs the same kind of walk (first the mesh asset, then a class that
    // can carry it), so it is resolved here too -- worker thread, by construction.
    ResolveSkinMesh();

    ready_ = true;
    return true;
}

void PetManager::Shutdown() {
    for (auto& [steamId, instance] : pets_) {
        if (instance.actor != nullptr) Despawn(instance, "shutdown");
    }
    pets_.clear();
    petClassesByTier_.clear();
    ready_ = false;
}

namespace {

// Bumped by ResetPetClassCache() so that #重载宠物配置 re-runs the class scan
// instead of reusing the table built at startup. Changing PetClassPath then takes
// effect without restarting the server.
std::atomic<uint64_t> g_classCacheEpoch{0};

}  // namespace

void ResetPetClassCache() { g_classCacheEpoch.fetch_add(1, std::memory_order_relaxed); }

namespace {

// Classes confirmed to be loaded and renderable on this server, in preference
// order. Used only when the configured PetClassPath cannot be resolved: falling
// back to the Guard-name heuristic instead would hand back a bare C++ base such
// as /Script/SCUM.NPCGuard, which spawns an actor that exists but is invisible.
// Radiation-class names come first on purpose. This list is only reached when the
// configured PetClassPath cannot be resolved at all, and the generic zombies that
// used to head it are what made a fresh server hand out an ordinary zombie. Both
// spellings of the nuclear zombie are listed because the class name in the object
// array carries a trailing underscore on this build.
constexpr std::array<std::string_view, 4> kFallbackPetClasses = {
    "BP_Zombie_Nuclear_", "BP_Zombie_Nuclear_C", "BP_Zombie2_C", "BP_Zombie_Military_Armored_C"};

// The command SCUM's own zombie spawner understands. The mod issues it once per
// server session, on the logging-in player's channel, purely to make the engine
// load the configured class -- which is what the operator otherwise had to type
// by hand after every restart.
// The loader command, issued at a FIXED FAR-AWAY LOCATION.
//
// SCUM's spawner puts the zombie right in front of whoever issues the command, and on
// this server that meant the player shot it before the mod's object-array scan (about
// eight seconds) could reach it -- so the class lost its only reference, was collected
// by the GC, and the next summon failed again. SpawnZombie takes a Location argument,
// so the zombie is placed far outside the play area instead: it cannot be killed, the
// scan always wins, and the class is held permanently.
// The command name is LOWERCASE. SCUM's admin parser rejected "SpawnZombie" and answered
// "Unrecognized command" in the player's chat every time the mod issued it -- which is why
// the class was never actually loaded: the zombie the mod kept adopting was a leftover from
// an earlier session, and the moment it disappeared the class went with it. The spelling
// below is the one the operator confirmed working by hand.
//
// The CLASS NAME is no longer baked in. It used to be, and while the configured class and
// the loader's class happened to be the same zombie that looked harmless -- but it froze the
// two together, so pointing PetClassPath at anything else left the loader spawning that same
// zombie forever. The name now comes from the config, so the two can never disagree.
constexpr std::string_view kPetLoaderCommandFormat =
    "spawnzombie {} 1 Location \"X=-409423.062 Y=-8356.846 Z=35453.410\"";

// The same thing for a non-zombie pet class.
//
// SCUM's spawner commands are per-creature-type and each has its own whitelist:
// 'spawnzombie BP_Guard_Lvl_5_Radiation' answers "'BP_Guard_Lvl_5_Radiation' is not
// allowed to be spawned", so a guard class cannot be loaded through the zombie command.
// The armed-NPC pair accepts it:
//
//   #SpawnArmedNPC BP_Guard_Lvl_5 1 Location "X=... Y=... Z=..."
//   #DestroyArmedNPCsWithinRadius 10 "X=... Y=... Z=..."
//
// Verified by the operator on this server, same location format as the zombie loader,
// which is why the rest of the machinery -- the tail-of-object-array scan, the keeper
// that adopts whatever appears, the cleanup -- needed no change at all.
constexpr std::string_view kPetLoaderNpcCommandFormat =
    "SpawnArmedNPC {} 1 Location \"X=-409423.062 Y=-8356.846 Z=35453.410\"";

// Where the loader zombie will appear. The watch that adopts it searches here, not
// around the player.
constexpr double kPetLoaderX = -409423.062;
constexpr double kPetLoaderY = -8356.846;
constexpr double kPetLoaderZ = 35453.410;

// Removes the loader zombie once the class no longer needs it.
//
// The zombie exists only to make the engine load the pet class. Destroying it also
// destroys the class's only live reference, so the mod spawns its own inert holder
// (parked far off the map, out of every search radius) BEFORE issuing this -- otherwise
// the GC collects the class again and the next summon fails, which is exactly the trap
// this whole area is made of.
constexpr std::string_view kPetCleanupCommand =
    "DestroyZombiesWithinRadius 10 \"X=-409423.062 Y=-8356.846 Z=35453.410\"";

// The armed-NPC counterpart, for a non-zombie pet class. Same radius, same location --
// only the creature family differs.
constexpr std::string_view kPetCleanupNpcCommand =
    "DestroyArmedNPCsWithinRadius 10 \"X=-409423.062 Y=-8356.846 Z=35453.410\"";

// How long the pet's cosmetic weapon must read as "not with the pet" BEFORE the orphan
// sweep believes it. See PetInstance::weaponDriftSinceMs: a single reading is not evidence.
//
// 2 s is ~6-7 pet ticks at the driver's interval -- comfortably longer than a swing, a mesh
// or asset reload, or the hiccup that follows an AI-disabled stretch, and short enough that
// a copy genuinely left on the ground is still reclaimed before anyone can farm it up.
constexpr uint64_t kWeaponDriftGraceMs = 2000;

// "自开接口"复活那条路的异步宽限。
//
// 一条管理指令要走：我们的 ProcessEvent 调用 → SCUM 的指令处理器 → 它去改那个囚犯的身体
// 效果 → 复制回客户端。这不是同步的，所以发出指令的**同一个 tick** 里观测必然还看到"死着"。
// 4 秒是给这段链路留的余量（管理指令通常一两帧内处理）。超时即按失败收场，**有界**。
constexpr uint64_t kRescueAdminGraceMs = 4000;

// 上面那条自开接口的宽限，与 kWeaponDriftGraceMs 同一条规矩：**一次读数不算证据**。
// 挥砍、换手、引擎的某一帧都可能让 `_itemInHands` 短暂为空，只有它持续为空才算真的被摘掉。
constexpr uint64_t kOwnWeaponGraceMs = 2000;

// Strips the NUL the FString reader used to leave behind, plus surrounding
// whitespace.
std::string TrimWhitespace(std::string text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        if (c != '\0') out.push_back(c);
    }
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.front())) != 0) out.erase(out.begin());
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back())) != 0) out.pop_back();
    return out;
}

// PetClassPath is written as /Game/.../BP_X.BP_X_C while the object system only
// knows the trailing BP_X_C, so the package prefix is stripped here.
std::string ShortClassName(const std::string& text) {
    std::string out = TrimWhitespace(text);
    const size_t dot = out.rfind('.');
    if (dot != std::string::npos) out = out.substr(dot + 1);
    return out;
}

// Class-name equality the way ClassIsA does it, i.e. with the generated '_C'
// suffix normalised away.
//
// The generated class of BP_Zombie_Nuclear is literally named
// 'BP_Zombie_Nuclear__C' while PetClassPath names 'BP_Zombie_Nuclear_'. Every
// place that compared the two with a bare == therefore concluded the configured
// class was missing -- including the guard that refuses to summon a substitute,
// which is why the pet stopped being summonable at all.
bool SameClassName(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return false;
    return a == b || ue4::NormalizeObjectName(a) == ue4::NormalizeObjectName(b);
}

}  // namespace

namespace {

// Loads the configured pet class through the game-thread class loader, and SAYS which
// path served it and how long it took.
//
// Every version of this feature so far was silent about itself. The live log for the
// 77-second summon (2026-09-20) shows what that costs: "Summon refused -> self-load of
// '...' failed as well" is the only line the loader produced, and it is identical
// whether the switch was off, the asset was missing, or the call was reached and
// returned null. Reconstructing which of the three had happened took a log dig through
// two sessions. The elapsed figure is the other half: a load that SUCCEEDS after 40 s
// is not the same event as one that succeeds in 200 ms, and only the number tells them
// apart.
//
// `context` names the call site, because this is reached from the worker thread (the
// class-table rebuild) and from the game thread (the summon itself), and the two have
// very different costs when the load is slow.
void* LoadPetClassOnDemand(const std::string& configuredPath, const char* context) {
    const uint64_t startedMs = NowMs();
    void* loaded = game::LoadClassByPath(configuredPath);
    const uint64_t elapsedMs = NowMs() - startedMs;

    // Said once when the class lands, then throttled: the point of the line is to record
    // which path served the FIRST summon after a restart, not to narrate every reload.
    //
    // Atomic because the two legitimate callers are on different threads -- the
    // class-table rebuild (worker) and the summon itself (game thread) -- and a plain
    // bool read and written from both is a data race whether or not it happens to be
    // benign on this build.
    static std::atomic<bool> reportedArmed{false};

    if (loaded != nullptr && ue4::IsValidObject(loaded) && ue4::ObjectIsA(loaded, "Class")) {
        if (!reportedArmed.exchange(true)) {
            log::Info("PET-CLASS PATH: '{}' loaded on demand by the class loader ({} ms, {}); "
                      "every summon from here is served from memory",
                      ShortClassName(configuredPath), elapsedMs, context);
        } else if (log::ShouldLogThrottled("pet.classpath.reload", 30)) {
            log::Info("PET-CLASS PATH: '{}' loaded on demand again ({} ms, {})",
                      ShortClassName(configuredPath), elapsedMs, context);
        }
        return loaded;
    }

    log::Warn("PET-CLASS PATH: on-demand load of '{}' returned nothing after {} ms ({}); "
              "switches: OnDemandClassLoad={} OnDemandPetClassLoad={} -- when both are false this "
              "is the switch refusing, and the 'LoadClass ... refused' line above says so",
              ShortClassName(configuredPath), elapsedMs, context,
              config::Get().pet.onDemandClassLoad, config::Get().pet.onDemandPetClassLoad);
    return nullptr;
}

// True when the configured class may be pulled in by the loader at all.
bool PetClassLoadArmed() {
    return config::Get().pet.onDemandClassLoad || config::Get().pet.onDemandPetClassLoad;
}

// When the pet class was first needed and could not be found. Set by the refusing
// Summon, cleared once a summon has actually been served. It is what turns "summoning
// felt slow" into a number in the log: the wait spans the loader command, SCUM's own
// spawner, the keeper adoption and one or more ~15 s object-array scans, across three
// threads -- and the player experiences the whole of it as one pause.
uint64_t s_petClassNeededAtMs = 0;

}  // namespace

// True when the configured pet class is loaded through SCUM's ZOMBIE spawner. The two
// families are kept apart by the engine -- 'spawnzombie BP_Guard_Lvl_5_Radiation' is
// answered with "'BP_Guard_Lvl_5_Radiation' is not allowed to be spawned" -- so the
// command and its cleanup counterpart both have to be chosen, never blended.
//
// Defined here rather than beside the command templates because it needs ShortClassName,
// which lives in the anonymous namespace above.
bool ConfiguredClassIsZombie() {
    return ShortClassName(config::Get().pet.petClassPath).find("Zombie") != std::string::npos;
}

std::string PetCleanupCommand() {
    return std::string(ConfiguredClassIsZombie() ? kPetCleanupCommand : kPetCleanupNpcCommand);
}

std::string PetLoaderCommand() {
    // The name SCUM's own spawner accepts is NEITHER of the two spellings the rest of the
    // mod uses, and that difference cost a real failure:
    //
    //   the hand-verified working command was  'spawnzombie BP_Zombie_Nuclear ...'
    //   deriving it from PetClassPath produced 'spawnzombie BP_Zombie_Nuclear_ ...'
    //   and SCUM answered:  'BP_Zombie_Nuclear_' is not allowed to be spawned.
    //
    // So the generated-class suffix (_C) comes off, and so does the trailing underscore
    // that PetClassPath carries for the blueprint class. Measured from the rejection, not
    // guessed from the documentation.
    std::string name = ShortClassName(config::Get().pet.petClassPath);
    if (name.size() > 2 && name.compare(name.size() - 2, 2, "_C") == 0) {
        name.erase(name.size() - 2);
    }
    while (!name.empty() && name.back() == '_') {
        name.pop_back();
    }
    // std::format needs its format string at compile time, so the choice is a branch
    // around two literal calls rather than one call on a selected constant.
    return ConfiguredClassIsZombie() ? std::format(kPetLoaderCommandFormat, name)
                                     : std::format(kPetLoaderNpcCommandFormat, name);
}
// The class object we last resolved successfully, kept for the lifetime of the
// process.
//
// Every rebuild used to throw the working class away and go looking for it again by
// name -- and the name scan is unreliable here, so a class that had just been in use
// would "not be loaded" a moment later, which is what made #宠物 fail after a relog
// until SCUM's spawner ran again. There is no reason to re-derive something we already
// hold: this is the "cache the model" the resolution path was missing.
static void* g_lastGoodPetClass = nullptr;
void* PetManager::ResolvePetClassForTier(int tier, bool allowOnDemandLoad) const {
    // Build a Guard class table with one pass over the object array.
    //
    // Matching is SCORED, not first-match. First-match produced
    // /Script/SCUM.EncounterCargoDropEventFlyingGuardian on this server, because
    // "Guardian" contains "Guard" and that object happened to sit early in the
    // array: a substring test is not a name test. Candidates now have to look
    // like a spawnable Guard blueprint to win.
    static std::unordered_map<int, void*> table;
    static std::unordered_map<int, int>  tierScore;
    static void* best = nullptr;
    static int   bestScore = -1;
    static bool  built = false;
    static uint64_t builtEpoch = 0;

    if (!built || builtEpoch != g_classCacheEpoch.load(std::memory_order_relaxed)) {
        table.clear();
        tierScore.clear();
        best = nullptr;
        bestScore = -1;

        const int32_t count = ue4::ObjectCount();
        const std::string configuredPath = TrimWhitespace(config::Get().pet.petClassPath);
        const std::string configuredName = ShortClassName(configuredPath);
        void* configuredMatch = nullptr;
        void* fallbackMatch = nullptr;
        int guardish = 0;
        std::vector<std::pair<int, std::string>> ranked;

        for (int32_t index = 0; index < count; ++index) {
            void* object = ue4::ObjectAt(index);
            if (object == nullptr) continue;

            const std::string name = ue4::NameToString(ue4::NameOf(object));
            if (name.empty()) continue;

            // Checked before the Guard filters, because the pet class does not
            // have to be a guard: a bare C++ base like /Script/SCUM.NPCGuard has
            // no mesh, while a real Blueprint pawn in the world does.
            //
            // The comparison has to apply the same normalisation ClassIsA does.
            // The generated class of BP_Zombie_Nuclear is literally named
            // 'BP_Zombie_Nuclear__C', and the configured PetClassPath names
            // 'BP_Zombie_Nuclear_'; a raw string compare never matched it, so the
            // only time the configured class was ever found was when some
            // unrelated object happened to carry the bare name. That is why the
            // pet sometimes resolved perfectly and sometimes fell back to a
            // generic zombie on the very same build.
            const bool nameMatches =
                name == configuredName || ue4::NormalizeObjectName(name) == configuredName;
            if (configuredMatch == nullptr && !configuredName.empty() && nameMatches &&
                ue4::IsValidObject(object) && ue4::ObjectIsA(object, "Class")) {
                configuredMatch = object;
            }

            if (fallbackMatch == nullptr && ue4::IsValidObject(object) && ue4::ObjectIsA(object, "Class")) {
                for (std::string_view candidate : kFallbackPetClasses) {
                    if (name == candidate) {
                        fallbackMatch = object;
                        break;
                    }
                }
            }

            // Recognise the loader zombie during this SAME traversal.
            //
            // The rebuild already walks every object (~8 s) and the loader watch used to run a
            // second full walk of its own (another ~8 s). Folding the detection in here removes
            // one of the two scans, which is the only real lever on the long first summon: the
            // spawned pawn's name begins with the class name ("BP_Zombie_Nuclear__2147334803"),
            // so a prefix test is enough and costs nothing.
            if (loaderWatchPasses > 0 && !configuredName.empty() && name.rfind(configuredName, 0) == 0 &&
                ue4::IsValidObject(object) && !ue4::ObjectIsA(object, "Class")) {
                std::scoped_lock lock(livePetsMutex_);
                bool known = false;
                for (void* existing : pendingKeeperCandidates_) {
                    if (existing == object) {
                        known = true;
                        break;
                    }
                }
                if (!known) {
                    pendingKeeperCandidates_.push_back(object);
                    log::Info("Loader zombie spotted inside the class-table scan: '{}'", name);
                }
            }

            if (name.find("Guard") == std::string::npos) continue;
            ++guardish;

            // "Guardian" and "Guarded" both contain "Guard" without being a
            // guard. The substring test alone selected
            // EncounterCargoDropEventFlyingGuardian and then
            // BP_GlobalGuardedZoneManager_C -- a manager, not a pawn.
            if (name.find("Guardian") != std::string::npos) continue;
            if (name.find("Guarded") != std::string::npos) continue;
            if (name.rfind("Default__", 0) == 0) continue;  // CDO, not spawnable

            if (!ue4::IsValidObject(object) || !ue4::ObjectIsA(object, "Class")) continue;  // must be spawnable

            int score = 40;  // being a spawnable class at all
            if (name.find("NPCGuard") != std::string::npos) score += 100;
            if (name.rfind("Guard", 0) == 0) score += 60;  // the name ITSELF is Guard...
            if (name.find("NPC") != std::string::npos) score += 20;
            if (name.find("BP_") != std::string::npos) score += 10;
            if (name.size() > 2 && name.compare(name.size() - 2, 2, "_C") == 0) score += 10;
            if (name.find("Radiation") != std::string::npos) score += 5;

            // Names that describe a manager or a state machine rather than a
            // pawn. Semantic terms have to outweigh the "looks like a blueprint"
            // bonuses, which is the mistake the previous scoring made.
            if (name.find("Manager") != std::string::npos) score -= 200;
            if (name.find("Zone") != std::string::npos) score -= 200;
            if (name.find("Controller") != std::string::npos) score -= 150;
            if (name.find("State") != std::string::npos) score -= 150;
            if (name.find("Component") != std::string::npos) score -= 150;

            int detected = 0;
            for (int t = 1; t <= kMaxGuardTier; ++t) {
                if (name.find(std::format("Lvl_{}", t)) != std::string::npos) {
                    detected = t;
                    break;
                }
            }
            if (detected != 0) score += 30;

            ranked.emplace_back(score, name);
            if (score > bestScore) {
                bestScore = score;
                best = object;
            }

            if (detected != 0 && (tierScore.find(detected) == tierScore.end() || score > tierScore[detected])) {
                tierScore[detected] = score;
                table[detected] = object;
            }
        }

        // Reuse the class resolved earlier in this process -- with NO name comparison.
        //
        // This is the cache the operator asked for, and it never worked. The reuse was gated
        // behind SameClassName(), and reading names out of the pool is unreliable on this
        // server ("..._C" comes back as "..._Cdb"), so the comparison always failed and every
        // relog fell through to a full re-resolution. There is nothing to verify: a class the
        // mod resolved once in this process is the class it should keep using.
        if (configuredMatch == nullptr && g_lastGoodPetClass != nullptr &&
            ue4::IsValidObject(g_lastGoodPetClass)) {
            configuredMatch = g_lastGoodPetClass;
            log::Info("Pet class reused from cache (no re-resolution, no name check)");
        }
        if (configuredMatch == nullptr && !configuredPath.empty() && allowOnDemandLoad &&
            PetClassLoadArmed() && onDemandLoadTriedFor_ != configuredPath) {
            // Not streamed in, and the pet-class loader is armed. Ask the engine to load
            // it directly instead of making the operator run SCUM's admin spawner after
            // every restart.
            //
            // Reached only while armed: this is the call that crashed the server four times
            // in its earlier revisions, so it ships disabled and is enabled as a deliberate
            // step. Tried once per distinct path per process --
            // ResolvePetClassForTier runs for every tier of every rebuild, and six
            // attempts at a failing load is a loop, not a retry.
            //
            // The latch is written only when a load is actually ATTEMPTED. Writing it on
            // entry instead -- where it used to sit -- spends the one shot on the
            // Initialize pass, which is disarmed on purpose (see the header): the latch
            // would then be set with no load made, and the worker's later rebuild would
            // skip the load because the path "had already been tried". That is a silence
            // indistinguishable from a failed load.
            onDemandLoadTriedFor_ = configuredPath;
            if (void* loaded = LoadPetClassOnDemand(configuredPath, "class-table rebuild")) {
                configuredMatch = loaded;
                log::Info("Pet class loaded on demand from '{}'", configuredPath);
            } else {
                log::Warn("On-demand load of '{}' failed; falling back to an already-loaded class", configuredPath);
            }
        }

        if (configuredMatch == nullptr && !configuredName.empty()) {
            // Last resort that does not depend on the class's own name at all:
            // ask for a live instance and take its class.
            //
            // FindAllOfClass matches through ClassIsA, which normalises the '_C'
            // suffix -- so it succeeds where a raw UClass name scan does not. The
            // loader command spawns one such pawn, and from that moment the pet
            // class is reachable even if the asset was never explicitly loaded.
            const std::vector<void*> instances = ue4::FindAllOfClass(configuredName, 4);
            for (void* instance : instances) {
                void* cls = ue4::ClassOf(instance);
                if (cls != nullptr && ue4::IsValidObject(cls) && ue4::ObjectIsA(cls, "Class")) {
                    configuredMatch = cls;
                    log::Info("Pet class recovered from a live instance: '{}' -> class '{}'",
                              ue4::NameToString(ue4::NameOf(instance)), ue4::NameToString(ue4::NameOf(cls)));
                    break;
                }
            }
            if (configuredMatch == nullptr) {
                log::Warn("No loaded instance of '{}' either ({} object(s) matched the class chain)",
                          configuredName, instances.size());
            }
        }

        if (configuredMatch == nullptr && fallbackMatch != nullptr) {
            // A visible, movable zombie beats an invisible bare C++ base.
            table.clear();
            for (int t = 1; t <= kMaxGuardTier; ++t) table[t] = fallbackMatch;
            best = fallbackMatch;
            bestScore = 9999;
            log::Warn("Configured pet class could not be resolved; falling back to '{}'",
                      ue4::NameToString(ue4::NameOf(fallbackMatch)));
        }

        if (configuredMatch != nullptr) {
            g_lastGoodPetClass = configuredMatch;
            // Exact match on PetClassPath: use it for every tier and ignore the
            // heuristics entirely.
            table.clear();
            for (int t = 1; t <= kMaxGuardTier; ++t) table[t] = configuredMatch;
            best = configuredMatch;
            bestScore = 10000;
        }

        if (!table.empty() || best != nullptr) built = true;
        builtEpoch = g_classCacheEpoch.load(std::memory_order_relaxed);

        std::sort(ranked.begin(), ranked.end(),
                  [](const std::pair<int, std::string>& a, const std::pair<int, std::string>& b) {
                      if (a.first != b.first) return a.first > b.first;
                      return a.second < b.second;
                  });
        std::string listing;
        for (size_t i = 0; i < ranked.size() && i < 40; ++i) {
            if (!listing.empty()) listing += ", ";
            listing += std::format("{}:{}", ranked[i].first, ranked[i].second);
        }

        if (configuredMatch != nullptr) {
            g_lastGoodPetClass = configuredMatch;
            log::Info("Pet class from PetMod.json PetClassPath: '{}' (exact match, applied to every tier)",
                      configuredName);
        } else if (!configuredName.empty()) {
            log::Warn("PetMod.json PetClassPath '{}' does not exist on this server; falling back to the Guard scan",
                      configuredName);
        }

        log::Info("Guard table: {} tier entr(ies) from {} name(s) containing 'Guard'; best '{}' (score {})",
                  table.size(), guardish,
                  best != nullptr ? ue4::NameToString(ue4::NameOf(best)) : std::string("<none>"), bestScore);
        log::Info("Guard candidates by score (top 40 of {}): [{}]", ranked.size(),
                  listing.empty() ? "<none>" : listing);
    }

    const auto it = table.find(tier);
    if (it != table.end()) return it->second;

    // This server may only ship one Guard blueprint; using it for every tier
    // beats refusing to summon at all.
    if (best != nullptr) return best;
    return nullptr;
}

void* PetManager::SpawnPetActor(void* worldContext, void* actorClass, const FVectorD& location,
                                double scale) const {
    if (actorClass == nullptr || worldContext == nullptr) return nullptr;

    if (gameplayStaticsCdo_ != nullptr) {
        if (void* begin = ue4::FindFunctionOnObject(gameplayStaticsCdo_, "BeginDeferredActorSpawnFromClass")) {
            ue4::Params params(begin);
            if (params.Valid()) {
                params.SetObject("WorldContextObject", worldContext);
                params.SetObject("ActorClass", actorClass);
                params.SetTransform("SpawnTransform", location, scale);
                params.SetUInt8("CollisionHandlingOverride", 2);  // AlwaysSpawn
                params.SetObject("Owner", nullptr);
                if (ue4::Invoke(gameplayStaticsCdo_, begin, params)) {
                    void* actor = params.GetObjectPtr("ReturnValue");
                    if (actor != nullptr) {
                        if (void* finish = ue4::FindFunctionOnObject(gameplayStaticsCdo_, "FinishSpawningActor")) {
                            ue4::Params finishParams(finish);
                            if (finishParams.Valid()) {
                                finishParams.SetObject("Actor", actor);
                                finishParams.SetTransform("SpawnTransform", location, scale);
                                ue4::Invoke(gameplayStaticsCdo_, finish, finishParams);
                                if (void* finished = finishParams.GetObjectPtr("ReturnValue")) return finished;
                            }
                        }
                        return actor;
                    }
                }
            }
        }
    }

    // Fallback: dynamic actor spawn directly on the world context.
    if (void* spawn = ue4::FindFunctionOnObject(worldContext, "SpawnActorFromClass")) {
        ue4::Params params(spawn);
        if (params.Valid()) {
            params.SetObject("ActorClass", actorClass);
            params.SetVector("SpawnLocation", location);
            if (ue4::Invoke(worldContext, spawn, params)) return params.GetObjectPtr("ReturnValue");
        }
    }
    return nullptr;
}

namespace {
// Defined further down in this file's anonymous namespace; declared here because
// ApplyLevel needs it and the definition sits below it. Declaration and definition are
// both inside anonymous-namespace blocks, so they are the same entity -- putting only one
// of them there is what produced an unresolved external earlier tonight.
int32_t FindPropertyOffsetOn(void* object, std::string_view name);
void*   ReadObjectProperty(void* object, std::string_view name);

// Lower case, so asset paths can be compared without caring how the build spells them
// ("/Weapons/" vs "/weapons/", "SM_KatanaSpecial" vs "SM_katanaSpecial").
std::string u4Lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    }
    return text;
}
}  // namespace

void PetManager::SuppressNativeCombat(PetInstance& instance) {
    // OBSERVES the pawn's combat flag; it does not force it.
    //
    // The real property name came out of the property dump: '_isInCombatMode' at offset
    // 0x921. Two earlier guesses failed because a notify function named OnRep_IsInCombatMode
    // does NOT imply a property of that name -- the property carries a leading underscore.
    // That is the second time an OnRep_ name was the wrong shape (MeleeTarget is not a
    // property either), so names now come from the dump and never from the notifies.
    //
    // It is deliberately not cleared. Forcing it false every tick would stop the pet
    // entering combat at all, which is the "does not acquire targets and does not attack"
    // complaint that the senses fix has just addressed. Holding a weapon is what an armed
    // NPC does in combat, so the first question is whether the gun appearing lines up with
    // this flag -- and that is a log line, not a write.
    if (instance.actor == nullptr || !ue4::IsValidObject(instance.actor)) return;

    static int32_t combatOffset = -2;   // -2 = not looked up yet
    if (combatOffset == -2) {
        combatOffset = FindPropertyOffsetOn(instance.actor, "_isInCombatMode");
        log::Info("Pet {}: '_isInCombatMode' property offset = {} ({})", instance.steamId, combatOffset,
                  combatOffset >= 0 ? "found" : "NOT FOUND");
    }
    if (combatOffset < 0) return;

    const auto address = reinterpret_cast<uintptr_t>(instance.actor) + static_cast<uintptr_t>(combatOffset);
    const uint8_t value = ue4::ReadAt<uint8_t>(address, uint8_t{0});

    if (value != instance.lastCombatFlag) {
        instance.lastCombatFlag = value;
        // The transition, with a timestamp, is the evidence for whether the gun and this
        // flag move together.
        log::Info("Pet {}: _isInCombatMode -> {} (offset 0x{:X})", instance.steamId, value != 0 ? 1 : 0,
                  combatOffset);
    }
}

void PetManager::WatchOwnWeapon(PetInstance& instance, void* mesh) {
    // 只读。绝不碰这个组件：它可能正是 pak 给宠物握着的那把刀，而"猜着调用引擎接口"
    // 已经让这台服务器崩过三次。这一趟只回答一个问题：它还在不在。
    if (mesh == nullptr || !ue4::IsValidObject(mesh)) return;

    void* blade = nullptr;
    std::string bladeAsset;
    std::string bladeName;
    std::string inventory;   // 出事时写进日志：网格上到底还剩什么
    int attached = 0;

    for (void* child : game::CollectAttachChildren(mesh, 2)) {
        if (child == nullptr || !ue4::IsValidObject(child)) continue;
        ++attached;

        const std::string childName = ue4::NameToString(ue4::NameOf(child));
        std::string assetPath;
        for (const char* property : {"StaticMesh", "SkeletalMesh", "StaticMeshAsset"}) {
            void* asset = game::ReadObjectProperty(child, property);
            if (asset == nullptr || !ue4::IsValidObject(asset)) continue;
            assetPath = ue4::FullNameOf(asset);
            break;
        }

        if (!inventory.empty()) inventory += ", ";
        inventory += childName + "=" + (assetPath.empty() ? std::string("<no asset>") : assetPath);

        // 判据用**唯一**那一个定义（见 game/melee_template.h），这样"是不是砍刀"在
        // 挥砍取舍、枪械豁免、这里三处不可能漂移。
        if (!assetPath.empty() && game::hooks::LooksLikeBladeAsset(assetPath)) {
            blade = child;
            bladeAsset = assetPath;
            bladeName = childName;
        }
    }

    const uint64_t now = NowMs();

    // --- 这把刀的另一半：`_itemInHands` -----------------------------------------
    //
    // 放在 `if (blade != nullptr)` **之前**，因为那段末尾会 return —— 而这一半正是"网格还在、
    // 字段却已经空了"那种情形里唯一的信号（也就是最像 2026-09-21 那次的样子）。
    //
    // 只读，只在变化时记一行（与 `_isInCombatMode` 同一套做法）。空字段也记：从
    // `2H_Katana1_CP` 变成 `<none>` 的那一刻，就是引擎开始按空手构造出招的时刻。
    {
        void* heldItem = game::ReadObjectProperty(instance.actor, "_itemInHands");
        std::string heldNow = "<none>";
        if (heldItem != nullptr && ue4::IsValidObject(heldItem)) {
            heldNow = ue4::NameToString(ue4::NameOf(heldItem));
            const std::string heldClass = game::ClassNameOf(heldItem);
            if (!heldClass.empty()) heldNow += " (" + heldClass + ")";
        }
        if (!instance.ownHeldItemEverSeen || heldNow != instance.ownHeldItemSeen) {
            const bool first = !instance.ownHeldItemEverSeen;
            instance.ownHeldItemEverSeen = true;
            instance.ownHeldItemSeen = heldNow;
            log::Info("Pet {}: _itemInHands {} '{}'{}", instance.steamId, first ? "is" : "changed to", heldNow,
                      first ? " (baseline; this is the field the engine builds its melee action from)"
                            : "  <== the engine's melee montage follows this field");
        }

        if (ue4::IsValidObject(heldItem)) {
            instance.ownHeldItemPtr = heldItem;
            instance.ownHeldItemMissingSinceMs = 0;
        } else if (instance.ownHeldItemPtr != nullptr && !instance.ownHeldRestoreTried) {
            // --- 自开接口：字段被清空了，把这**一件**放回去 ---------------------------
            //
            // 宽限是与本项目别处同一条规矩：**一次读数不算证据**（见 kWeaponDriftGraceMs）。
            // 挥砍、换手、引擎的某一帧都可能让这一格短暂为空，只有它**持续**为空才算数。
            if (instance.ownHeldItemMissingSinceMs == 0) {
                instance.ownHeldItemMissingSinceMs = now;
            } else if (now - instance.ownHeldItemMissingSinceMs >= kOwnWeaponGraceMs) {
                instance.ownHeldRestoreTried = true;   // 硬上限：每个宠物只试一次

                if (!ue4::IsValidObject(instance.ownHeldItemPtr)) {
                    log::Warn("Pet {}: the engine cleared _itemInHands and the item itself is gone too "
                              "(actor no longer valid) -- there is nothing to put back; the mod will NOT "
                              "spawn a replacement (a mod-spawned mesh actor does not replicate to clients, "
                              "measured). Watch the montage: if it still swings a katana, the weapon was "
                              "never actually lost.",
                              instance.steamId);
                } else {
                    int32_t fieldSize = -1;
                    const bool wrote = game::SetObjectProperty(instance.actor, "_itemInHands",
                                                               instance.ownHeldItemPtr, &fieldSize);
                    void* verify = game::ReadObjectProperty(instance.actor, "_itemInHands");
                    log::Warn("Pet {}: the engine cleared _itemInHands for {} ms while the item was still alive "
                              "('{}'); own interface: wrote it back (property size {}, write {}, read back {}). "
                              "This is done ONCE -- if the engine clears it again the mod will not fight it, it "
                              "will report instead.",
                              instance.steamId, kOwnWeaponGraceMs,
                              ue4::NameToString(ue4::NameOf(instance.ownHeldItemPtr)), fieldSize,
                              wrote ? "done" : "refused -- size is not a pointer, so nothing was written",
                              ue4::IsValidObject(verify) ? "set" : "still empty");
                }
            }
        }
    }

    if (blade != nullptr) {
        if (!instance.ownWeaponSeen) {
            // 一行，一次：它长什么样、挂在哪个组件上。下次它没了，这一行就是比对基准。
            log::Info("Pet {}: the pet's OWN weapon is attached -- component '{}' asset '{}' "
                      "(the pak gives the guard this; the mod does not create it and will not touch it)",
                      instance.steamId, bladeName, bladeAsset);
        }
        instance.ownWeaponSeen = true;
        instance.ownWeaponComponent = blade;
        instance.ownWeaponComponentName = bladeName;
        instance.ownWeaponAsset = bladeAsset;
        instance.ownWeaponLastSeenMs = now;
        instance.ownWeaponLostLogged = false;
        return;
    }

    if (!instance.ownWeaponSeen || instance.ownWeaponLostLogged) return;
    instance.ownWeaponLostLogged = true;

    // 这是操作者那句"武士刀砍一会还是消失"在服务端唯一能留下的证据。写全，因为下一次
    // 要回答的是"到底谁拿走的"：
    //   * 上一次看见它是什么时候、长什么样；
    //   * 网格上现在还剩什么（不是"没了"，而是"剩这几个"）；
    //   * 模组自己有没有碰过武器（`hiddenWeaponComponents` 是它唯一会动的那些组件）；
    //   * **`_itemInHands` 现在是什么** —— 那是这把刀的另一半，也是引擎据以构造出招 montage
    //     的输入（0 命中回放日志之后，它是剩下最可能的解释，见 pet.h 的字段注释）。
    const uint64_t ago = instance.ownWeaponLastSeenMs != 0 ? (now - instance.ownWeaponLastSeenMs) / 1000 : 0;
    log::Warn("Pet {}: the pet's OWN weapon is GONE -- last seen {} s ago as component '{}' asset '{}'; "
              "the mesh now has {} attached child(ren) [{}]; components this mod has hidden/destroyed for "
              "this pet: {}; the pet's _itemInHands is now '{}'. Nothing in this mod touches the pak's weapon, "
              "so this line distinguishes 'the engine removed it' from 'the mod did' -- keep it for the next "
              "report.",
              instance.steamId, ago, instance.ownWeaponComponentName, instance.ownWeaponAsset, attached,
              inventory.empty() ? "<none>" : inventory, instance.hiddenWeaponComponents.size(),
              instance.ownHeldItemSeen.empty() ? std::string("<never read / none>") : instance.ownHeldItemSeen);
}

void PetManager::ProbeZeroArgumentCallPath(void* pawn, const char* source) {
    if (pawn == nullptr || !ue4::IsValidObject(pawn)) return;

    // 三个名字，覆盖两种形状，这样"修好了"和"没修好"在日志里长得不一样：
    //   * K2_DestroyActor / Destroy —— 无参无返回值，ParmsSize 应当是 0，
    //     正是 2026-09-22 那次缺陷里被静默跳过的那一类；
    //   * IsDead —— 有返回值（ParmsSize ≥ 1），走的一直是正常那一支，作为对照。
    //
    // **只解析、只建参数块，绝不 ue4::Invoke。** 这一趟的目的是回答"参数块建得起来吗"，
    // 而不是"这个函数干了什么" —— 对着一个 pawn 调用 Destroy 显然是灾难。
    static constexpr const char* kNames[] = {"K2_DestroyActor", "Destroy", "IsDead"};

    const std::string pawnClass = game::ClassNameOf(pawn);
    for (const char* name : kNames) {
        void* function = ue4::FindFunctionOnObject(pawn, name);
        if (function == nullptr) {
            log::Info("ZEROARG-PROBE [{}]: pawn='{}' fn='{}' resolved=no (this build does not declare it)",
                      source, pawnClass, name);
            continue;
        }

        ue4::Params params(function);
        log::Info("ZEROARG-PROBE [{}]: pawn='{}' fn='{}' resolved=yes parmsSize={} declaredParams={} "
                  "paramsValid={} blockBytes={} -- NOT invoked",
                  source, pawnClass, name, ue4::ParmsSizeOf(function), params.ParameterNames().size(),
                  params.Valid() ? "yes" : "no", params.RawBlockSize());
    }

    log::Info("ZEROARG-PROBE [{}]: done for pawn='{}'. A 'paramsValid=yes' on a parmsSize=0 entry is the "
              "live proof that the zero-argument defect (which silently disabled "
              "Server_DropItemFromHands and Prisoner::Revive) is fixed on this server.",
              source, pawnClass);
}

void PetManager::SuppressAttachedWeapon(PetInstance& instance) {
    // The guard dresses itself into a rifle a few seconds after it spawns.
    //
    // MEASURED, not guessed. The appearance audit on the live pet found, as the ONLY
    // children of its Mesh:
    //
    //   'SkeletalMesh'        class='SkeletalMeshComponent'    asset='.../M1_Garand/Animations/SK_M1_Garand'
    //   'SmokeAfterShotFired' class='ParticleSystemComponent'  asset='<none>'
    //
    // and NOTHING AT ALL at the instant of the summon -- the rifle is attached
    // afterwards. That timing is exactly the operator's report: "a gun suddenly appears
    // in its hands a little while after summoning it". None of the pawn's own item
    // properties admit to it (_itemInHands, _itemInHandsIndex, _mountedWeaponStation,
    // RightHandAttachmentSocket and LeftHandAttachmentSocket are ALL null), which is why
    // every earlier search in those places came up empty and the gun was written off as
    // pak-only. It is not: it is an ordinary child component, and a child component can
    // be hidden.
    //
    // This is the guard's OWN rifle. The owner's katana, handed over by GiveWeapon, is a
    // separate actor held in instance.weapon and is deliberately left alone.
    if (instance.actor == nullptr || !ue4::IsValidObject(instance.actor)) return;

    // The rifle arrives late, so this runs on a timer rather than once at spawn.
    const uint64_t now = NowMs();
    if (now - instance.lastWeaponHideMs < 1000) return;
    instance.lastWeaponHideMs = now;

    void* mesh = game::ReadObjectProperty(instance.actor, "Mesh");
    if (mesh == nullptr || !ue4::IsValidObject(mesh)) return;

    // Watch the pet's OWN weapon on the same 1 Hz pass, before anything is hidden. It is a
    // separate walk over at most a handful of children, and keeping it out of the loop below
    // means the loop's early `continue`s can never skip the one component the operator is
    // actually looking at.
    WatchOwnWeapon(instance, mesh);

    // Same pass: prove (once per pet) that a zero-argument UFunction now builds a usable
    // parameter block on this server. Read-only; see the comment on the declaration.
    if (!instance.zeroArgProbeDone) {
        instance.zeroArgProbeDone = true;
        ProbeZeroArgumentCallPath(instance.actor, "pet");
    }

    for (void* child : game::CollectAttachChildren(mesh, 2)) {
        if (child == nullptr || !ue4::IsValidObject(child)) continue;
        if (child == instance.weapon) continue;   // the owner's katana stays visible

        const std::string className = ue4::NameToString(ue4::NameOf(ue4::ClassOf(child)));
        const std::string childName = ue4::NameToString(ue4::NameOf(child));

        // What counts as "the guard's own gun": a mesh component whose ASSET lives under
        // a Weapons folder, or the muzzle-smoke particle that belongs to the same rig.
        // The asset path is the only reliable signal -- the component's own name is just
        // 'SkeletalMesh' and its class is the generic SkeletalMeshComponent.
        //
        // MELEE WEAPONS ARE EXEMPT, and that exemption is the operator's own decision:
        //
        //     "正常了那如果要带刀的情况下那就把攻击动画换成砍僵尸"      (line 88317)
        //
        // He accepted the katana the pak puts in the pet's hand and asked for the slash to go
        // with it. Hiding every mesh under /Weapons/ therefore hid the katana as well -- the
        // live log shows 'ItemMesh0' -> SM_KatanaSpecial being blanked -- so the pet swung an
        // invisible blade. A gun has no melee animation to belong to; a blade does.
        //
        // The exemption is now asked as a question with ONE answer, shared with the swing rule
        // and the own-weapon watcher (game/melee_template.h). It used to be written out here as
        // a blocklist of melee words, which fails OPEN: a blade whose asset path uses a word
        // nobody listed would be hidden, and the operator's katana is precisely the object this
        // pass is capable of destroying.
        bool isWeapon = false;
        std::string evidence;
        if (className.find("MeshComponent") != std::string::npos) {
            for (const char* property : {"SkeletalMesh", "StaticMesh", "StaticMeshAsset"}) {
                void* asset = game::ReadObjectProperty(child, property);
                if (asset == nullptr || !ue4::IsValidObject(asset)) continue;
                const std::string path = u4Lower(ue4::FullNameOf(asset));
                if (path.find("/weapons/") != std::string::npos && !game::hooks::LooksLikeBladeAsset(path)) {
                    isWeapon = true;
                    evidence = path;
                }
                break;
            }
        }
        if (!isWeapon && childName.find("SmokeAfterShot") != std::string::npos) {
            isWeapon = true;
            evidence = childName + " (muzzle-smoke particle)";
        }
        if (!isWeapon) continue;

        instance.petCarriesOwnWeapon = true;

        // Hide it. The two functions disagree about the polarity of their first argument,
        // which is worth being explicit about: SetVisibility(false, ...) hides, while
        // SetHiddenInGame(true, ...) hides. Getting that backwards would make the gun
        // MORE visible, and the second boolean must agree with the first or descendants
        // keep rendering.
        const std::pair<const char*, bool> calls[] = {
            {"SetVisibility", false},     // bNewVisibility = false
            {"SetHiddenInGame", true},    // NewHidden = true
        };
        bool hid = false;
        std::string how;
        for (const auto& [functionName, wanted] : calls) {
            void* function = FindFunctionAnyWay(child, functionName);
            if (function == nullptr) continue;

            ue4::Params params(function);
            if (!params.Valid()) continue;

            bool wrote = false;
            for (const std::string& name : params.ParameterNames()) {
                if (name == "ReturnValue") continue;
                if (params.SetBool(name, wanted)) wrote = true;
            }
            if (wrote && ue4::Invoke(child, function, params)) {
                hid = true;
                if (!how.empty()) how += "+";
                how += functionName;
            }
        }

        // One line per component, ever. "Still holding the gun" and "the gun could not be
        // hidden" are otherwise the same empty log, and they are not the same problem.
        if (instance.hiddenWeaponComponents.insert(child).second) {
            log::Info("Pet {}: guard's own weapon '{}' ({} component) -- {}", instance.steamId, evidence,
                      className, hid ? std::format("hidden via {}", how) : "COULD NOT HIDE: no usable function");
        }

        // Hiding is not enough, and the operator's own eyes are the proof: after
        // SetVisibility and SetHiddenInGame both reported success, the player still saw the
        // rifle. The honest reading is that the client draws its own copy, so the next
        // escalation is to remove the component rather than blank it. Destroying a component
        // is a structural change rather than a property one, and it is the only remaining
        // server-side lever that could reach a client which is not listening to visibility.
        //
        // Done once per component, and reported either way: if this does not remove it
        // either, then no server-side change can, and the rifle needs a pak that overrides
        // the blueprint's own default components.
        void* destroy = FindFunctionAnyWay(child, "DestroyComponent");
        if (destroy != nullptr) {
            ue4::Params destroyParams(destroy);
            if (destroyParams.Valid()) {
                const bool destroyed = ue4::Invoke(child, destroy, destroyParams);
                log::Info("Pet {}: destroy attempt on the weapon component '{}' -- {}", instance.steamId,
                          evidence, destroyed ? "invoked" : "FAILED");
            }
        } else {
            log::Info("Pet {}: no DestroyComponent on the weapon component '{}' -- hide is all this mod can do",
                      instance.steamId, evidence);
            break;   // nothing more to try for this child
        }
    }
}

void PetManager::DriveGuardAiState(PetInstance& instance) {
    // Put the guard's brain INTO its combat state.
    //
    // This is the missing half of the pet. Everything the mod has done so far -- driving
    // MoveToActor, applying damage -- asks the pawn to cooperate and then kills things from
    // the sidelines. The pet therefore kills without ever appearing to attack, which is
    // exactly the operator's complaint. The reference mod solves it the other way round:
    // its hook list contains
    //
    //     NPCControllerStateGuardCombat
    //     NPCControllerStateGuardInvestigateLocation
    //
    // i.e. it takes the guard's AI STATE MACHINE over, and its string table contains
    //
    //     AIControl:%llx -> statesByEnum:%llx
    //
    // so the state machine lives on the controller as a table named `statesByEnum`, keyed
    // by a state enum and holding state objects. The state classes are visible in this
    // server's own class scan -- NPCControllerStateGuardCombat, ...GuardIdle,
    // ...GuardReturnToPost, ...GuardAlertedByDamage and so on.
    //
    // Selecting a state is a property write, not a code patch, so it goes through the same
    // ProcessEvent ownership the mod already has instead of adding three more inline hooks
    // into game code. Everything is logged the first time: the property names, their types,
    // and every state object found, because the exact shape of the table is the one thing
    // that cannot be assumed.
    if (!instance.nativeAi) return;
    if (instance.actor == nullptr || !ue4::IsValidObject(instance.actor)) return;
    if (instance.aiController == nullptr || !ue4::IsValidObject(instance.aiController)) return;

    // ...AND NOW THE MOD LETS GO OF THE STATE MACHINE TOO.
    //
    // Forcing the state was the right move while the pet was BLIND: with _genericTeamId = 255
    // (NoTeam) its brain could not classify anybody as hostile, so it did nothing and the mod had
    // to push it into GuardCombat by hand. That is over: the team id is now the owner's, the
    // guard's own AI acquires, approaches and attacks by itself, and the operator sees it fight
    // with the katana animation and no swing required.
    //
    // What pushing a state on top of a working brain costs is visible in his next report:
    //
    //     "他会对着死掉的僵尸尸体做出攻击姿势然后一前一后的行走"
    //
    // -- attack poses at corpses, and pacing back and forth. The mod re-forced Idle/Combat every
    // two seconds based on ITS OWN idea of whether there was a target, while the brain was trying
    // to run its own states (return-to-post, investigate). Two state machines, one controller.
    //
    // So in native mode the mod now touches neither movement, nor rotation, nor the state machine.
    // What it still does is what the game will not: keep the pet off players, and provide the
    // damage channel as a fallback.
    if (log::ShouldLogThrottled("pet.state_released", 300)) {
        log::Info("Pet {}: the guard's own AI is in charge -- the mod no longer forces its state, "
                  "movement or rotation (corpse-poking and pacing came from doing so)",
                  instance.steamId);
    }
    return;

    const uint64_t now = NowMs();
    if (now - instance.lastStateDriveMs < 2000) return;
    instance.lastStateDriveMs = now;

    void* controller = instance.aiController;
    void* cls = ue4::ClassOf(controller);
    if (cls == nullptr) return;

    const ue4::Layout& layout = ue4::Get().layout;
    const ue4::PropertyLayout& props = ue4::Properties();

    const auto childProperties = [&](void* structure) {
        return ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(structure) + layout.ustructChildProperties,
                                   nullptr);
    };
    const auto propertyName = [&](void* property) {
        return ue4::NameToString(
            ue4::ReadAt<ue4::FName>(reinterpret_cast<uintptr_t>(property) +
                                        static_cast<uintptr_t>(props.fieldName)));
    };
    const auto propertyType = [&](void* property) {
        void* propertyClass = ue4::ClassOf(property);
        return propertyClass != nullptr ? ue4::NameToString(ue4::NameOf(propertyClass)) : std::string{"?"};
    };

    // --- one-shot: what does this controller call its state machine? --------
    if (!instance.stateSurfaceLogged) {
        instance.stateSurfaceLogged = true;
        log::Info("AI-STATE controller '{}' class='{}' -- properties mentioning 'state':",
                  ue4::NameToString(ue4::NameOf(controller)),
                  ue4::NameToString(ue4::NameOf(cls)));

        int depth = 0;
        for (void* cursor = cls; cursor != nullptr && depth < 12; ++depth) {
            for (void* property = childProperties(cursor); property != nullptr;) {
                const std::string name = propertyName(property);
                if (!name.empty()) {
                    std::string lower;
                    lower.reserve(name.size());
                    for (char c : name) lower.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c));
                    if (lower.find("state") != std::string::npos) {
                        const auto offset = ue4::ReadAt<int32_t>(
                            reinterpret_cast<uintptr_t>(property) +
                                static_cast<uintptr_t>(props.propertyOffset), -1);
                        const auto size = ue4::ReadAt<int32_t>(
                            reinterpret_cast<uintptr_t>(property) +
                                static_cast<uintptr_t>(props.propertyElementSize), -1);
                        log::Info("AI-STATE   '{}' type={} offset=0x{:X} size={} (on '{}')", name,
                                  propertyType(property), offset, size,
                                  ue4::NameToString(ue4::NameOf(cursor)));
                    }
                }
                property = ue4::ReadAt<void*>(
                    reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
            }
            void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper,
                                            nullptr);
            if (next == cursor) break;
            cursor = next;
        }
    }

    // --- resolve the two properties once ------------------------------------
    if (instance.statesName.empty() || instance.currentStateAddress == nullptr) {
        int depth = 0;
        for (void* cursor = cls; cursor != nullptr && depth < 12; ++depth) {
            for (void* property = childProperties(cursor); property != nullptr;) {
                const std::string name = propertyName(property);
                if (!name.empty()) {
                    std::string lower;
                    lower.reserve(name.size());
                    for (char c : name) lower.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c));

                    const auto offset = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) +
                            static_cast<uintptr_t>(props.propertyOffset), -1);
                    const auto size = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) +
                            static_cast<uintptr_t>(props.propertyElementSize), -1);

                    // The table of states. The reference's own format string names it.
                    if (instance.statesName.empty() && offset >= 0 && lower.find("states") != std::string::npos) {
                        instance.statesName = name;
                        instance.combatStateIndex = offset;   // reuse until the array is read
                    }

                    // "which state am I in" -- only names that can mean nothing else.
                    if (instance.currentStateAddress == nullptr && offset >= 0 &&
                        (lower.find("currentstate") != std::string::npos ||
                         lower.find("activestate") != std::string::npos ||
                         lower == "stateindex" || lower == "_stateindex" || lower == "stateid" ||
                         lower == "stateenum" || lower == "_stateenum")) {
                        instance.currentStateAddress =
                            reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(controller) +
                                                    static_cast<uintptr_t>(offset));
                        instance.currentStateName = name;
                        instance.currentStateSize = size;
                        log::Info("AI-STATE '{}': current-state field is '{}' (type={} offset=0x{:X} size={})",
                                  instance.steamId, name, propertyType(property), offset, size);
                    }
                }
                property = ue4::ReadAt<void*>(
                    reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
            }
            void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper,
                                            nullptr);
            if (next == cursor) break;
            cursor = next;
        }
    }

    if (instance.statesName.empty()) {
        if (!instance.stateDriveReported) {
            instance.stateDriveReported = true;
            log::Info("AI-STATE '{}': this controller has no property whose name contains 'states' -- the "
                      "state machine cannot be driven from a property, and taking it over needs an "
                      "inline hook on the state class instead",
                      instance.steamId);
        }
        return;
    }

    // --- the state machine's home -------------------------------------------
    //
    // The property dump says `_statesByEnum` is 8 BYTES wide. A UE4 TMap is at least 0x50
    // bytes and a TArray at least 0x10, so an 8-byte field can only be a POINTER: the field
    // holds ONE object. Reading the seven qwords that follow it as if they were the table's
    // contents produced three rounds of nonsense for exactly that reason -- those qwords are
    // simply the controller's next fields.
    //
    // The reference mod's own format string agrees: `AIControl:%llx -> statesByEnum:%llx`
    // prints a single hexadecimal value, i.e. the pointer in that field.
    //
    // So follow the pointer and let the object behind it say what it holds.
    if (instance.statesHolder == nullptr) {
        const uintptr_t slot =
            reinterpret_cast<uintptr_t>(controller) + static_cast<uintptr_t>(instance.combatStateIndex);
        void* holder = ue4::ReadAt<void*>(slot, nullptr);
        if (holder == nullptr || !ue4::IsValidObject(holder)) {
            if (!instance.stateDriveReported) {
                instance.stateDriveReported = true;
                log::Info("AI-STATE '{}': '{}' at 0x{:X} holds {}, which is not a UObject -- the state "
                          "machine is not reachable through this field",
                          instance.steamId, instance.statesName, instance.combatStateIndex,
                          ue4::HexPointer(holder));
            }
            return;
        }

        instance.statesHolder = holder;
        log::Info("AI-STATE '{}': '{}' points at '{}' class='{}'", instance.steamId, instance.statesName,
                  ue4::NameToString(ue4::NameOf(holder)),
                  ue4::NameToString(ue4::NameOf(ue4::ClassOf(holder))));

        const auto alreadyKnown = [&instance](void* candidate) {
            for (void* known : instance.stateObjects) {
                if (known == candidate) return true;
            }
            return false;
        };

        // What does the holder carry? A TArray and a TMap are laid out differently, so both
        // layouts are probed and the one that actually yields NPCControllerState objects is
        // the one that counts. Everything found is remembered, because the next question --
        // which field on the controller currently points at a state -- is answered by
        // comparing against this exact list.
        int depth = 0;
        for (void* cursor = ue4::ClassOf(holder); cursor != nullptr && depth < 10; ++depth) {
            for (void* property = ue4::ReadAt<void*>(
                     reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildProperties, nullptr);
                 property != nullptr;) {
                const std::string name = propertyName(property);
                const auto offset = ue4::ReadAt<int32_t>(
                    reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyOffset),
                    -1);
                if (!name.empty() && offset >= 0) {
                    const uintptr_t base =
                        reinterpret_cast<uintptr_t>(holder) + static_cast<uintptr_t>(offset);
                    const std::pair<int32_t, int32_t> layouts[] = {{0, 8}, {0x10, 0x18}};
                    for (const auto& [dataAt, countAt] : layouts) {
                        void* data = ue4::ReadAt<void*>(base + static_cast<uintptr_t>(dataAt), nullptr);
                        const int32_t count =
                            ue4::ReadAt<int32_t>(base + static_cast<uintptr_t>(countAt), 0);
                        if (data == nullptr || count <= 0 || count > 64) continue;

                        for (int32_t i = 0; i < count; ++i) {
                            for (int32_t stride : {8, 16}) {
                                void* candidate = ue4::ReadAt<void*>(
                                    reinterpret_cast<uintptr_t>(data) +
                                        static_cast<uintptr_t>(i) * static_cast<uintptr_t>(stride),
                                    nullptr);
                                if (candidate == nullptr || !ue4::IsValidObject(candidate)) continue;

                                const std::string className = ue4::NameToString(
                                    ue4::NameOf(ue4::ClassOf(candidate)));
                                if (className.find("NPCControllerState") == std::string::npos) continue;
                                if (alreadyKnown(candidate)) continue;

                                instance.stateObjects.push_back(candidate);
                                log::Info("AI-STATE   state[{}] '{}' class='{}' (prop '{}' +0x{:X} "
                                          "stride {})",
                                          instance.stateObjects.size() - 1,
                                          ue4::NameToString(ue4::NameOf(candidate)), className, name,
                                          dataAt, stride);
                                if (instance.combatStateObject == nullptr &&
                                    className.find("Combat") != std::string::npos) {
                                    instance.combatStateObject = candidate;
                                }
                            }
                        }
                    }
                }
                property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) + props.fieldNext,
                                              nullptr);
            }
            void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper,
                                            nullptr);
            if (next == cursor) break;
            cursor = next;
        }

        log::Info("AI-STATE '{}': {} state object(s) collected; combat state {}", instance.steamId,
                  instance.stateObjects.size(),
                  instance.combatStateObject != nullptr
                      ? ue4::NameToString(ue4::NameOf(ue4::ClassOf(instance.combatStateObject)))
                      : std::string("<none found>"));

        // WHICH field selects the state? Not a name guess: whichever 8-byte object property on
        // the controller ALREADY points at one of the states just collected. A wrong candidate
        // cannot match, so the answer validates itself.
        if (!instance.stateObjects.empty() && instance.currentStateAddress == nullptr) {
            int scan = 0;
            for (void* cursor = cls; cursor != nullptr && scan < 12 && instance.currentStateAddress == nullptr;
                 ++scan) {
                for (void* property = ue4::ReadAt<void*>(
                         reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildProperties, nullptr);
                     property != nullptr;) {
                    const std::string name = propertyName(property);
                    const auto offset = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) +
                            static_cast<uintptr_t>(props.propertyOffset), -1);
                    const auto size = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) +
                            static_cast<uintptr_t>(props.propertyElementSize), -1);
                    if (!name.empty() && offset >= 0 && size == 8) {
                        void* value = game::ReadObjectProperty(controller, name);
                        if (value != nullptr && alreadyKnown(value)) {
                            instance.currentStateAddress = reinterpret_cast<void*>(
                                reinterpret_cast<uintptr_t>(controller) + static_cast<uintptr_t>(offset));
                            instance.currentStateName = name;
                            instance.currentStateSize = size;
                            log::Info("AI-STATE '{}': the CURRENT STATE lives in property '{}' "
                                      "(offset 0x{:X}); it points at '{}'",
                                      instance.steamId, name, offset,
                                      ue4::NameToString(ue4::NameOf(ue4::ClassOf(value))));
                            break;
                        }
                    }
                    property = ue4::ReadAt<void*>(
                        reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
                }
                void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper,
                                                nullptr);
                if (next == cursor) break;
                cursor = next;
            }
        }
    }

    // Held only while there is something to hit.
    //
    // Forcing GuardCombat permanently fixed the attack and broke the walk: a guard in its
    // combat state uses combat locomotion, and the operator sees that as sliding -- the body
    // travelling without a walk cycle. The state is therefore forced only when a target is
    // inside reach, and the controller's OWN state is put back the moment the target is out
    // of it, so travelling to the next zombie uses the normal walk and run animations.
    if (instance.target == nullptr || !ue4::IsValidObject(instance.target)) {
        // Stand. Never fidget.
        //
        // Handing the state machine back looked harmless and was not: the guard's own idle
        // action is `NPCControllerStateGuardPlayIdleAction`, a state that plays a fidgeting
        // pose. That pose overrides locomotion, which is the "sliding" the operator kept
        // reporting -- a body moving while its legs play an idle animation. Holding
        // `GuardIdle` instead leaves the pet standing still between fights, and leaves walk,
        // run and attack untouched.
        void* standing = instance.idleStateObject;
        if (standing != nullptr && ue4::IsValidObject(standing)) {
            void* current = ue4::ReadAt<void*>(
                reinterpret_cast<uintptr_t>(controller) +
                    static_cast<uintptr_t>(instance.combatStateIndex),
                nullptr);
            if (current != standing) {
                std::memcpy(reinterpret_cast<void*>(
                                reinterpret_cast<uintptr_t>(controller) +
                                static_cast<uintptr_t>(instance.combatStateIndex)),
                            &standing, sizeof(void*));
                if (log::ShouldLogThrottled("pet.state_standing", 60)) {
                    log::Debug("AI-STATE '{}': no target -- holding '{}' (was '{}')", instance.steamId,
                               ue4::NameToString(ue4::NameOf(ue4::ClassOf(standing))),
                               current != nullptr && ue4::IsValidObject(current)
                                   ? ue4::NameToString(ue4::NameOf(ue4::ClassOf(current)))
                                   : std::string("<null>"));
                }
            }
        }
        instance.forcedCombatState = false;
        return;
    }

    const double distanceToTarget = game::Distance(game::GetActorLocation(instance.actor),
                                                   game::GetActorLocation(instance.target));
    const double combatStateRange = config::Get().tuning.attackRange * 3.0;

    if (distanceToTarget > combatStateRange) {
        // Travelling: give it a state that WALKS.
        //
        // The operator diagnosed this one exactly: "the sliding comes from the NPC's idle
        // animation -- the pet plays its idle pose while it moves, so the walk animation is
        // cancelled out. It is not a speed problem." That is right, and it also shows why the
        // previous attempt made things worse: handing the state back put the controller into
        // `NPCControllerStateArmedNPCBaseNone`, which is a state of doing nothing -- an idle
        // pose, on a body that is being moved.
        //
        // So while the pet has somewhere to be it is put into a state that involves moving.
        // ReturnToPost is the guard's own travelling state and InvestigateLocation is its
        // other one; whichever was found is used.
        void* travel = instance.travelStateObject != nullptr ? instance.travelStateObject : nullptr;
        if (travel != nullptr && ue4::IsValidObject(travel)) {
            void* current = ue4::ReadAt<void*>(
                reinterpret_cast<uintptr_t>(controller) +
                    static_cast<uintptr_t>(instance.combatStateIndex),
                nullptr);
            if (current != travel) {
                std::memcpy(reinterpret_cast<void*>(
                                reinterpret_cast<uintptr_t>(controller) +
                                static_cast<uintptr_t>(instance.combatStateIndex)),
                            &travel, sizeof(void*));
                instance.forcedCombatState = false;
                if (log::ShouldLogThrottled("pet.state_travel", 30)) {
                    log::Debug("AI-STATE '{}': target is {:.0f} cm away (beyond {:.0f} cm) -- travelling "
                               "in '{}' so the walk animation plays",
                               instance.steamId, distanceToTarget, combatStateRange,
                               ue4::NameToString(ue4::NameOf(ue4::ClassOf(travel))));
                }
            }
        }
        return;
    }

    // --- the current state is a POINTER, and switching it is a pointer write -----
    //
    // The dump settles what `_statesByEnum` is: it is 8 bytes wide, and it points straight at
    // 'NPCControllerStateArmedNPCBaseNone_1' -- a STATE OBJECT, not a table. So this field is
    // the controller's "which state am I in" slot, and the reference mod's format string
    // `AIControl:%llx -> statesByEnum:%llx` is exactly what it looks like: a debug print of a
    // controller and the state it is currently in. That also explains why there is no
    // separate "current state" property -- this IS it.
    //
    // So selecting the combat state is ONE POINTER WRITE. What has to be found first is the
    // combat state object belonging to THIS controller. State objects are constructed one per
    // controller, in a run, so they sit next to each other in the global object array -- and
    // the current state's own object index is the anchor. A window of a few hundred objects
    // around it is a few hundred reads, cheap enough for the game thread, unlike the full
    // object-array walk the mod never does there.
    if (instance.combatStateObject == nullptr) {
        void* current = ue4::ReadAt<void*>(
            reinterpret_cast<uintptr_t>(controller) + static_cast<uintptr_t>(instance.combatStateIndex),
            nullptr);
        if (current != nullptr && ue4::IsValidObject(current)) {
            // Remember the state the guard was in, so it can be handed back when the pet is
            // only travelling. Without this the forcing would be a one-way door.
            if (instance.originalStateObject == nullptr) instance.originalStateObject = current;
            // UObject::InternalIndex -- the object's slot in the global array. Standard UE4
            // layout: vtable 0x00, ObjectFlags 0x08, InternalIndex 0x0C, Class 0x10.
            const int32_t index =
                ue4::ReadAt<int32_t>(reinterpret_cast<uintptr_t>(current) + 0x0C, -1);
            log::Info("AI-STATE '{}': current state is '{}' at object index {}; scanning around it for "
                      "this controller's combat state",
                      instance.steamId, ue4::NameToString(ue4::NameOf(current)), index);

            if (index >= 0) {
                const int32_t total = ue4::ObjectCount();
                int32_t from = index - 160;
                int32_t to = index + 160;
                if (from < 0) from = 0;
                if (to > total - 1) to = total - 1;

                int found = 0;
                for (int32_t i = from; i <= to; ++i) {
                    void* object = ue4::ObjectAt(i);
                    if (object == nullptr || !ue4::IsValidObject(object)) continue;

                    void* objectClass = ue4::ClassOf(object);
                    if (objectClass == nullptr) continue;
                    const std::string className = ue4::NameToString(ue4::NameOf(objectClass));
                    if (className.find("NPCControllerState") == std::string::npos) continue;

                    ++found;
                    log::Info("AI-STATE   [{}] '{}' class='{}' (outer='{}')", i,
                              ue4::NameToString(ue4::NameOf(object)), className,
                              ue4::NameToString(ue4::NameOf(
                                  ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(object) + 0x20, nullptr))));

                    if (instance.combatStateObject == nullptr &&
                        className.find("Combat") != std::string::npos) {
                        instance.combatStateObject = object;
                    }
                    // A state whose animation is locomotion, for the walk back to the target.
                    // The fidget state: the operator wants it gone, because a body playing an
                    // idle pose while it is being moved is exactly the "sliding" he reported.
                    if (instance.playIdleStateObject == nullptr &&
                        className.find("PlayIdleAction") != std::string::npos) {
                        instance.playIdleStateObject = object;
                    }
                    // The plain standing state, which is what an idle pet should hold instead.
                    if (instance.idleStateObject == nullptr &&
                        className.find("GuardIdle") != std::string::npos) {
                        instance.idleStateObject = object;
                    }
                    if (instance.travelStateObject == nullptr &&
                        (className.find("ReturnToPost") != std::string::npos ||
                         className.find("InvestigateLocation") != std::string::npos)) {
                        instance.travelStateObject = object;
                    }
                }
                log::Info("AI-STATE '{}': {} NPCControllerState object(s) in the window around index {}",
                          instance.steamId, found, index);
            }
        }
    }

    // --- read the table and find the combat state ---------------------------
    //
    // `_statesByEnum` is a UE4 TMap, NOT a TArray, and reading it as an array is what the
    // first attempt did: it produced data=0x2595F8F77B0 count=1498703712, i.e. a pointer
    // and a count that are both nonsense, and then reported "no state object names a combat
    // state" -- a true statement about garbage. A TMap wraps a TSet<TPair>, whose element
    // array is the SECOND TArray inside the sparse array, so the pairs live at map+0x10 and
    // their count at map+0x18.
    //
    // The pair stride is not assumed either. It depends on the key and value types, and the
    // type name this dump printed for the property is not trustworthy, so every plausible
    // stride is probed and the one that actually yields state objects wins. A probe that
    // validates its own result is worth more than a stride read off a struct that may not
    // be the struct in this build.
    // One pass only. This is the superseded attempt -- it treated `_statesByEnum` as a TMap
    // and read the fields after it as table contents -- and it is kept solely because if the
    // neighbour scan above ever fails, its output is still the evidence for why. Running it
    // every tick is what turned the log into 1769 lines of repeating qwords.
    if (instance.combatStateObject == nullptr && !instance.legacyTableReadDone) {
        instance.legacyTableReadDone = true;
        const int32_t statesOffset = instance.combatStateIndex;   // offset of `_statesByEnum`
        const uintptr_t map = reinterpret_cast<uintptr_t>(controller) + static_cast<uintptr_t>(statesOffset);

        std::string raw;
        for (int i = 0; i < 8; ++i) {
            raw += std::format("{:016X} ", ue4::ReadAt<uint64_t>(map + static_cast<uintptr_t>(i) * 8, 0));
        }
        log::Info("AI-STATE '{}': '{}' raw qwords: {}", instance.steamId, instance.statesName, raw);

        void* pairs = ue4::ReadAt<void*>(map + 0x10, nullptr);
        const int32_t pairCount = ue4::ReadAt<int32_t>(map + 0x18, 0);
        log::Info("AI-STATE '{}': TSet element array at {} with {} entr(ies)", instance.steamId,
                  ue4::HexPointer(pairs), pairCount);

        if (pairs != nullptr && pairCount > 0 && pairCount <= 64) {
            for (int32_t stride : {16, 12, 24, 8, 32}) {
                int hits = 0;
                for (int32_t i = 0; i < pairCount; ++i) {
                    const uintptr_t pair = reinterpret_cast<uintptr_t>(pairs) +
                                           static_cast<uintptr_t>(i) * static_cast<uintptr_t>(stride);
                    for (int32_t field = 0; field + 8 <= stride; field += 8) {
                        void* value = ue4::ReadAt<void*>(pair + static_cast<uintptr_t>(field), nullptr);
                        if (value == nullptr || !ue4::IsValidObject(value)) continue;

                        void* valueClass = ue4::ClassOf(value);
                        if (valueClass == nullptr) continue;
                        const std::string className = ue4::NameToString(ue4::NameOf(valueClass));
                        if (className.find("NPCControllerState") == std::string::npos) continue;

                        ++hits;
                        log::Info("AI-STATE   stride={} pair[{}]+{} -> class='{}'", stride, i, field,
                                  className);
                        if (instance.combatStateObject == nullptr &&
                            className.find("Combat") != std::string::npos) {
                            instance.combatStateObject = value;
                        }
                    }
                }
                if (hits > 0) {
                    log::Info("AI-STATE '{}': stride {} is the TMap pair size ({} state object(s) found)",
                              instance.steamId, stride, hits);
                    break;
                }
            }
        }

        // No state object found in the table -- so the lever is probably a FUNCTION on the
        // controller, not a field. This is the list that decides it: the same class-chain
        // walk, but over functions, with each one's parameters, because a state change needs
        // a state to change TO.
        if (instance.combatStateObject == nullptr && !instance.stateFunctionsLogged) {
            instance.stateFunctionsLogged = true;
            log::Info("AI-STATE '{}': no state object in the table -- controller functions mentioning "
                      "'state':",
                      instance.steamId);
            int depth = 0;
            for (void* cursor = cls; cursor != nullptr && depth < 12; ++depth) {
                void* child = ue4::ReadAt<void*>(
                    reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildren, nullptr);
                for (int guard = 0; child != nullptr && guard < 8192; ++guard) {
                    const std::string name = ue4::NameToString(ue4::NameOf(child));
                    if (!name.empty()) {
                        std::string lower;
                        lower.reserve(name.size());
                        for (char c : name) {
                            lower.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c));
                        }
                        if (lower.find("state") != std::string::npos &&
                            ue4::ObjectIsA(child, "Function")) {
                            std::string signature;
                            ue4::Params probe(child);
                            if (probe.Valid()) {
                                for (const std::string& parameter : probe.ParameterNames()) {
                                    if (parameter == "ReturnValue") continue;
                                    if (!signature.empty()) signature += ", ";
                                    signature += std::format("{}({}B)", parameter,
                                                             probe.ParameterSize(parameter));
                                }
                            }
                            log::Info("AI-STATE   fn '{}' (on '{}') params: {}", name,
                                      ue4::NameToString(ue4::NameOf(cursor)),
                                      signature.empty() ? "<none>" : signature);
                        }
                    }
                    child = ue4::ReadAt<void*>(
                        reinterpret_cast<uintptr_t>(child) + props.fieldNext, nullptr);
                }
                void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper,
                                                nullptr);
                if (next == cursor) break;
                cursor = next;
            }
        }
    }

    // --- select it ----------------------------------------------------------
    //
    // The slot is known without any name discovery: `instance.combatStateIndex` holds the
    // offset of `_statesByEnum` itself (stashed when the property was found), because that
    // field turned out to BE the current state rather than a table of them.
    const uintptr_t stateSlot =
        reinterpret_cast<uintptr_t>(controller) + static_cast<uintptr_t>(instance.combatStateIndex);

    if (instance.combatStateObject == nullptr) {
        if (!instance.stateDriveReported) {
            instance.stateDriveReported = true;
            log::Info("AI-STATE '{}': no combat state object was found for this controller -- nothing to "
                      "select",
                      instance.steamId);
        }
        return;
    }

    // Re-applied on every pass, not once.
    //
    // The guard's own brain is still running underneath and will switch the state back the
    // moment it wants to return to its post -- that is precisely the behaviour being
    // overridden. A one-shot write would be undone within a tick and look exactly like
    // "nothing happened".
    void* existing = ue4::ReadAt<void*>(stateSlot, nullptr);
    if (existing == instance.combatStateObject) {
        if (!instance.stateDriveReported) {
            instance.stateDriveReported = true;
            log::Info("AI-STATE '{}': the pet is ALREADY in '{}'", instance.steamId,
                      ue4::NameToString(ue4::NameOf(ue4::ClassOf(instance.combatStateObject))));
        }
        return;
    }

    std::memcpy(reinterpret_cast<void*>(stateSlot), &instance.combatStateObject, sizeof(void*));
    instance.forcedCombatState = true;

    if (!instance.stateDriveReported) {
        instance.stateDriveReported = true;
        log::Info("AI-STATE '{}': FORCED the controller into '{}' (was '{}')", instance.steamId,
                  ue4::NameToString(ue4::NameOf(ue4::ClassOf(instance.combatStateObject))),
                  existing != nullptr && ue4::IsValidObject(existing)
                      ? ue4::NameToString(ue4::NameOf(ue4::ClassOf(existing)))
                      : std::string("<null>"));
    } else if (log::ShouldLogThrottled("pet.state_refresh", 30)) {
        log::Debug("AI-STATE '{}': re-forced the combat state (the guard brain had switched back to '{}')",
                   instance.steamId,
                   existing != nullptr && ue4::IsValidObject(existing)
                       ? ue4::NameToString(ue4::NameOf(ue4::ClassOf(existing)))
                       : std::string("<null>"));
    }
}

void PetManager::ApplyLevel(PetInstance& instance) {
    if (instance.actor == nullptr) return;

    const double scale = ScaleForLevel(instance.level);
    if (!game::SetActorScale(instance.actor, scale)) {
        log::Debug("Pet {}: SetActorScale3D unavailable", instance.steamId);
    }

    // Team, which is what decides whether an armed-NPC pet treats its owner as an enemy.
    //
    // A zombie pet never needed this: SetTargetOverride kept it pointed where the mod
    // wanted. The armed NPC has no such override -- SCUM's guard AI is native, and the log
    // confirms all three BlueprintCallable levers are missing on this pawn:
    //
    //   "SetTargetOverride is not on the AI controller; the pet chooses its own targets"
    //   "no SetGenericTeamId UFunction by either lookup; team override skipped"
    //   "senses disabled on 'AIPerception Component' (invoke ok)"  <- off, and it attacks
    //                                                                 its owner anyway
    //
    // The property is the way in, and the original mod's own strings say so: it contains
    // '_genericTeamId' next to '1023Pet' -- a PROPERTY name and the value, not the setter
    // function. Writing a property needs no UFunction at all, which is why this works
    // where SetGenericTeamId could not.
    //
    // FGenericTeamId is a single byte, so this is a one-byte write; the owner's own value
    // is preferred over the configured one, because "the same team as the person it must
    // not attack" is the property that actually means that. The config value stays as the
    // fallback and is what the original used.
    {
        static constexpr std::string_view kTeamProperty = "_genericTeamId";
        const int32_t petOffset = FindPropertyOffsetOn(instance.actor, kTeamProperty);
        if (petOffset >= 0) {
            uint8_t team = static_cast<uint8_t>(config::Get().pet.teamId & 0xFF);

            void* ownerAnchor = instance.ownerPawn != nullptr ? instance.ownerPawn : instance.ownerController;
            const int32_t ownerOffset = FindPropertyOffsetOn(ownerAnchor, kTeamProperty);
            uint8_t ownerTeam = 0;
            bool haveOwnerTeam = false;
            if (ownerOffset >= 0) {
                ownerTeam = ue4::ReadAt<uint8_t>(reinterpret_cast<uintptr_t>(ownerAnchor) +
                                                     static_cast<uintptr_t>(ownerOffset),
                                                 uint8_t{0});
                haveOwnerTeam = true;
            }

            // 0 IS A TEAM, and this one line is the answer to "why does my pet need a swing when
            // the original mod's does not".
            //
            // The guard here used to be `if (ownerTeam != 0) team = ownerTeam;`, so a player whose
            // team id is 0 -- which is what the live log shows -- left the pet on the CONFIG value,
            // and that value is 255:
            //
            //     Pet ...: _genericTeamId on the pawn: 1 -> 255 (owner offset 1552, pet offset 0x610)
            //
            // 255 is FGenericTeamId::NoTeam. A pawn with NoTeam is classified NEUTRAL towards
            // everything by the team-attitude solver, so the guard's own brain -- which is
            // complete, and which the reference mod relies on entirely -- never perceives a
            // hostile, never enters a fight and never performs a melee attack. That is precisely
            // why this mod had to BORROW a melee action from somebody else's swing in the first
            // place: the pet could not produce one, because as far as its AI was concerned there
            // was nothing in the world worth attacking.
            //
            // With the owner's real team the attitude system works again: zombies are hostile to
            // that team, the owner is not, and the guard's native AI can do the attacking -- with
            // the game building the action and its montage itself, every session, no swing needed.
            if (haveOwnerTeam) team = ownerTeam;

            const auto petAddress =
                reinterpret_cast<uintptr_t>(instance.actor) + static_cast<uintptr_t>(petOffset);
            const uint8_t before = ue4::ReadAt<uint8_t>(petAddress, uint8_t{0xFF});
            if (before != team) {
                std::memcpy(reinterpret_cast<void*>(petAddress), &team, 1);
                log::Info("Pet {}: {} on the pawn: {} -> {} (owner team {}, owner offset {}, pet offset 0x{:X})",
                          instance.steamId, kTeamProperty, before, team, haveOwnerTeam ? int(ownerTeam) : -1,
                          ownerOffset, petOffset);
            } else if (log::ShouldLogThrottled("pet.team_same", 300)) {
                log::Info("Pet {}: {} already {} (pet offset 0x{:X})", instance.steamId, kTeamProperty,
                          team, petOffset);
            }
        } else if (log::ShouldLogThrottled("pet.team_missing", 120)) {
            log::Warn("Pet {}: the pawn has no '{}' property either; team override impossible",
                      instance.steamId, kTeamProperty);
        }

        // ...AND THE SAME VALUE ON THE CONTROLLER, which is the one that actually matters.
        //
        // Everything above wrote the PAWN's team id, and the operator's pet went on attacking him
        // anyway -- through every downstream fix (focus, swing, damage). The perception dump then
        // settled it:
        //
        //     SensesConfig[0] 'DetectionByAffiliation' offset=92 size=4 first byte=1
        //
        // The filter was ALREADY "enemies only", so the pet was not seeing a friendly -- the
        // attitude solver had classified the owner as an ENEMY. In Unreal that question is asked
        // of the CONTROLLER (AAIController::GetGenericTeamId / GetTeamAttitudeTowards), not of the
        // pawn, so the byte written on the pawn was never consulted.
        //
        // Writing the same team on the controller is what makes "same team as the person it must
        // not attack" actually reach the code that decides friend from enemy.
        uint8_t controllerTeam = static_cast<uint8_t>(config::Get().pet.teamId & 0xFF);
        {
            // Read back what this function just wrote on the pawn -- it is the same value the
            // controller must carry, and reading it keeps the two in step even if the branch above
            // took its fallback path.
            const int32_t pawnOffset = FindPropertyOffsetOn(instance.actor, kTeamProperty);
            if (pawnOffset >= 0) {
                controllerTeam = ue4::ReadAt<uint8_t>(
                    reinterpret_cast<uintptr_t>(instance.actor) + static_cast<uintptr_t>(pawnOffset),
                    controllerTeam);
            }
        }
        if (instance.aiController != nullptr && ue4::IsValidObject(instance.aiController)) {
            const int32_t controllerOffset = FindPropertyOffsetOn(instance.aiController, kTeamProperty);
            if (controllerOffset >= 0) {
                const auto controllerAddress = reinterpret_cast<uintptr_t>(instance.aiController) +
                                               static_cast<uintptr_t>(controllerOffset);
                const uint8_t before = ue4::ReadAt<uint8_t>(controllerAddress, 0xFF);
                if (before != controllerTeam) {
                    std::memcpy(reinterpret_cast<void*>(controllerAddress), &controllerTeam, 1);
                    log::Info("Pet {}: {} on the CONTROLLER: {} -> {} (controller offset 0x{:X}) -- this is "
                              "the value the attitude solver reads",
                              instance.steamId, kTeamProperty, before, controllerTeam, controllerOffset);
                } else {
                    log::Info("Pet {}: {} on the CONTROLLER already {} (controller offset 0x{:X})",
                              instance.steamId, kTeamProperty, controllerTeam, controllerOffset);
                }
            } else {
                log::Warn("Pet {}: the AI controller has no '{}' property; the attitude solver keeps its own "
                          "idea of the pet's team", instance.steamId, kTeamProperty);
            }
        }
    }

    // Apply the level's speed multiplier. IT NEVER WAS APPLIED BEFORE.
    //
    // SpeedMultiplierForLevel had exactly one call site in the whole mod: the log line
    // below. The value was computed, printed, and dropped -- so every level moved at the
    // same speed, which is what "the movement speed is not adapted to the pet's level"
    // was reporting. The same was true of the zombie era; nobody noticed because a
    // shambling zombie at any speed looks approximately right.
    //
    // UCharacterMovementComponent::MaxWalkSpeed is the property SCUM's own characters move
    // by, so writing it is the same opening _genericTeamId gave: no UFunction needed, and
    // the arithmetic is done here rather than asked of the engine. The base value is read
    // ONCE, from the pawn as it spawned, so repeated calls cannot compound the multiplier.
    {
        static constexpr std::string_view kMovementProperty = "CharacterMovement";
        static constexpr std::string_view kSpeedProperty = "MaxWalkSpeed";

        void* movement = ReadObjectProperty(instance.actor, kMovementProperty);
        if (movement == nullptr && instance.aiController != nullptr) {
            // ACharacter::GetCharacterMovement is BlueprintCallable; the property read
            // above is the cheap path and this is the fallback.
            movement = game::CallReturnObject(instance.actor, "GetCharacterMovement");
        }

        if (movement != nullptr && ue4::IsValidObject(movement)) {
            const int32_t speedOffset = FindPropertyOffsetOn(movement, kSpeedProperty);
            if (speedOffset >= 0) {
                const auto address = reinterpret_cast<uintptr_t>(movement) +
                                     static_cast<uintptr_t>(speedOffset);
                const float current = ue4::ReadAt<float>(address, 0.0f);

                // Remember the untouched value the first time only.
                if (instance.baseWalkSpeed <= 0.0f && current > 0.0f) {
                    instance.baseWalkSpeed = current;
                    log::Info("Pet {}: base walk speed {:.1f} cm/s (offset 0x{:X})", instance.steamId,
                              current, speedOffset);
                }
                if (instance.baseWalkSpeed > 0.0f) {
                    const float wanted =
                        instance.baseWalkSpeed * static_cast<float>(SpeedMultiplierForLevel(instance.level));
                    if (current != wanted) {
                        std::memcpy(reinterpret_cast<void*>(address), &wanted, sizeof(wanted));
                        log::Info("Pet {}: walk speed {:.1f} -> {:.1f} (level {} x{:.2f})", instance.steamId,
                                  current, wanted, instance.level, SpeedMultiplierForLevel(instance.level));
                    }
                }
            } else if (log::ShouldLogThrottled("pet.no_speed_prop", 300)) {
                log::Warn("Pet {}: movement component has no '{}' property", instance.steamId,
                          kSpeedProperty);
            }
        } else if (log::ShouldLogThrottled("pet.no_movement", 300)) {
            log::Warn("Pet {}: no character movement component; speed multiplier cannot be applied",
                      instance.steamId);
        }
    }

    log::Debug("Pet {}: level {} applied (tier {}, scale {:.2f}, damage x{:.1f}, speed x{:.2f})", instance.steamId,
               instance.level, instance.guardTier, scale, DamageMultiplierForLevel(instance.level),
               SpeedMultiplierForLevel(instance.level));

    // The values that decide whether the pet ever attacks anything.
    //
    // Three separate complaints -- "it does not acquire targets", "it gives up when the
    // zombie is a little further away", "it swings and never kills" -- are all decided by
    // these four numbers, and until now the log never said what they were. The config file
    // lives in Saved/Config/WindowsServer/PetMod.json, NOT next to the DLL, so the values
    // in force are not the ones a reader would assume; printing them removes the guesswork.
    log::Info("Pet {}: targeting values in force -- sight {:.0f} cm, attack range {:.0f} cm, "
              "drop target beyond {:.0f} cm, recall leash {:.0f} cm (config: {})",
              instance.steamId, EffectiveTuning(instance.level).sightRadius,
              config::Get().tuning.attackRange, config::Get().tuning.loseTargetDistance,
              EffectiveTuning(instance.level).maxDistance,
              config::Get().sourcePath.empty() ? "<defaults, no file read>"
                                               : config::Get().sourcePath.string());
}

void PetManager::RebuildClassTable() {
    // Worker thread only. At startup the world has not spawned its NPCs, so most
    // pawn classes are unloaded and the resolution settles on something poor; by
    // the time this is called on demand the world is populated and the real
    // blueprint is found.
    ResetPetClassCache();
    petClassesByTier_.clear();

    // Give the configured class a chance to exist before the heuristic scan runs.
    //
    // That call now lives in ResolvePetClassForTier, which RebuildClassTable calls per
    // tier -- and it is gated there by Pet.OnDemandClassLoad. Keeping a second attempt
    // here would mean the switch did not actually control the feature: the whole point
    // of shipping it off is that no path reaches the loader until it is asked for.
    for (int tier = 1; tier <= kMaxGuardTier; ++tier) {
        if (void* resolved = ResolvePetClassForTier(tier, true)) petClassesByTier_[tier] = resolved;
    }
    log::Info("Pet class table rebuilt: {} tier(s)", petClassesByTier_.size());

    // Pet.AnimClassOverride is resolved here because this is already a worker-thread
    // entry point that walks the whole object array, and the lookup does the same.
    // Doing it on the game thread would repeat the mistake that killed the server.
    ResolveAnimOverride();
    ResolveMeshOverride();
    // Pet.SkinMesh needs the same kind of walk (first the mesh asset, then a class that
    // can carry it), so it is resolved here too -- worker thread, by construction.
    ResolveSkinMesh();

    // Did the configured class actually win, or did the heuristics take over?
    const std::string wanted = ShortClassName(config::Get().pet.petClassPath);
    configuredClassResolved_ = false;
    for (const auto& [tier, cls] : petClassesByTier_) {
        if (cls != nullptr && SameClassName(ue4::NameToString(ue4::NameOf(cls)), wanted)) {
            configuredClassResolved_ = true;
            break;
        }
    }
    if (!configuredClassResolved_) {
        log::Warn("Configured pet class '{}' still not resolved; the loader command may not have taken effect", wanted);
    }
}

bool PetManager::Summon(const game::PlayerRef& player, std::string* message) {
    // Never resolve classes here: this runs on the game thread and one scan costs
    // ~8 seconds, which is why summoning used to stall. The worker thread rebuilds
    // the table (at startup, and again on request); if it is not ready yet, ask
    // for a rebuild and tell the player to retry rather than freezing the server.
    // Take the class from the keeper BEFORE the empty-table bail-out.
    //
    // This order is the bug the log showed: the keeper was adopted at 19:30:42.927 and the very
    // next line was another refusal, because Summon returns immediately when the class table is
    // empty -- and a rebuild empties it before refilling. The keeper-derived class sat BELOW this
    // check, so the one thing that could satisfy it was never reached. Fill from the keeper first;
    // only then is an empty table a reason to refuse.
    if (keeperActor_ != nullptr && ue4::IsValidObject(keeperActor_)) {
        void* keeperClass = ue4::ClassOf(keeperActor_);
        if (keeperClass != nullptr) {
            if (petClassesByTier_.empty()) {
                for (int tier = 1; tier <= kMaxGuardTier; ++tier) petClassesByTier_[tier] = keeperClass;
            }
            configuredClassResolved_ = true;
        }
    }

    if (petClassesByTier_.empty()) {
        // First summon after a restart: the configured class is not in memory and the
        // table that would name it has not been rebuilt yet.
        //
        // Previously this branch asked for a rebuild and refused, which is where the
        // measured 77 s came from: the rebuild is a ~15 s object-array walk on the worker
        // thread, and until it lands the only thing that can bring the class in is SCUM's
        // own admin spawner -- whose zombie then has to spawn and be found by another
        // walk. Load the class HERE instead, on the game thread, which is where this
        // loader belongs and works. One bounded attempt per process, same latch as
        // everywhere else: if it fails, the rebuild below still runs and the pending
        // machinery still finishes the summon.
        void* loaded = nullptr;
        const std::string& configuredPath = config::Get().pet.petClassPath;
        if (!configuredPath.empty() && PetClassLoadArmed() && onDemandLoadTriedFor_ != configuredPath) {
            onDemandLoadTriedFor_ = configuredPath;
            loaded = LoadPetClassOnDemand(configuredPath, "first summon after restart, game thread");
        }
        if (loaded != nullptr && ue4::IsValidObject(loaded) && ue4::ObjectIsA(loaded, "Class")) {
            petClassesByTier_.clear();
            for (int tier = 1; tier <= kMaxGuardTier; ++tier) petClassesByTier_[tier] = loaded;
            configuredClassResolved_ = true;
            log::Info("Pet {}: the table was empty, so the configured class '{}' was loaded on demand "
                      "and the summon continues without waiting for a rebuild",
                      player.steamId, ShortClassName(configuredPath));
        } else {
            ::pet::pet::RequestClassSearch();
            if (s_petClassNeededAtMs == 0) {
                s_petClassNeededAtMs = NowMs();
                log::Warn("SUM: the pet class table is empty (a rebuild fills it); the wait the player "
                          "is about to have starts now (loader armed: {})",
                          PetClassLoadArmed());
            }
            if (message != nullptr) *message = "宠物蓝图正在后台解析,请约 15 秒后再试一次。";
            return false;
        }
    }

    const auto fail = [&](std::string text) {
        if (message != nullptr) *message = std::move(text);
        return false;
    };

    if (!ready_) return fail("宠物系统尚未就绪,请查看服务端日志。");
    if (player.controller == nullptr || player.steamId.empty()) return fail("无法识别你的身份,请重新登录后再试。");

    store::PetRecord record;
    if (!store::Get().TryGet(player.steamId, record) || !record.owned) {
        return fail("你还没有宠物,请联系管理员使用 #赠送宠物 <steamid> 开通。");
    }

    const auto& cfg = config::Get();

    // Issue the loader command from HERE, not from the login hook.
    //
    // At login the channel is still unknown -- ResolveChannel() only guesses at
    // getter names and returns null on this server -- so the login-time attempt
    // silently did nothing and the configured class was never loaded. A chat
    // command is the one place the channel is known for certain: it is the object
    // the RPC arrived on, and HandleChatLine has just stored it.
    IssueLoaderCommandOnce(player);

    // Take the class from the keeper instance -- but only when its class really is the
    // configured one.
    //
    // The keeper is a creature SCUM's spawner produced from the mod's own loader
    // command, so at the time it was created its class WAS the configured class. That
    // equality is not a property of the keeper, it is a property of the config -- and
    // it breaks the moment PetClassPath changes. This block used to write the
    // keeper's class over EVERY tier unconditionally, with the comment "trusted, no
    // name check": switching the config to BP_Guard_Lvl_5_Radiation_C therefore still
    // produced a zombie, because the class table had just been overwritten with the
    // keeper's old class. It also set configuredClassResolved_ = true, which told the
    // loader the class was ready and stopped it from ever fetching the real one.
    //
    // The name comparison is back for that reason. The old objection was that reading
    // names out of the pool is unreliable, and it is -- but this comparison only has to
    // distinguish two different classes, and ShortClassName/SameClassName are the same
    // pair RebuildClassTable already trusts to decide configuredClassResolved_.
    if (keeperActor_ != nullptr && ue4::IsValidObject(keeperActor_)) {
        void* keeperClass = ue4::ClassOf(keeperActor_);
        if (keeperClass != nullptr) {
            const std::string keeperShort = ShortClassName(ue4::NameToString(ue4::NameOf(keeperClass)));
            const std::string configuredShort = ShortClassName(cfg.pet.petClassPath);
            const bool keeperIsConfigured = SameClassName(keeperShort, configuredShort);

            if (keeperIsConfigured || petClassesByTier_.empty()) {
                for (auto& [tier, cls] : petClassesByTier_) cls = keeperClass;
                configuredClassResolved_ = true;
                if (log::ShouldLogThrottled("pet.fromkeeper", 10)) {
                    log::Info("Pet {}: pet class taken from the keeper instance ('{}')", player.steamId, keeperShort);
                }
            } else {
                // The keeper is a leftover of a different PetClassPath. Say so once: a
                // silent skip here would look exactly like the class failing to load.
                if (log::ShouldLogThrottled("pet.keeper_mismatch", 30)) {
                    log::Warn("Pet {}: keeper holds '{}' but PetClassPath asks for '{}'; leaving the class table alone",
                              player.steamId, keeperShort, configuredShort);
                }
            }
        }
    }

    // NEVER hand back a substitute creature.
    //
    // This is the "pet turned into an ordinary zombie after a restart" bug. On a
    // freshly started server the configured blueprint is usually not streamed in
    // yet, so the class table settles on one of the generic zombie fallbacks. The
    // previous version deferred three times and then spawned that fallback anyway
    // and reset the counter -- so the fourth #宠物, or the first one issued
    // immediately after connecting, produced an ordinary zombie.
    //
    // A targeted load is cheap here: it is one asset, not an object-array scan
    // (which is what made the old synchronous resolution stall for ~8 seconds).
    // If it still fails, refuse and say so: a missing pet is debuggable, a wrong
    // one is not.
    {
        const std::string wanted = ShortClassName(cfg.pet.petClassPath);
        std::string have;
        if (!petClassesByTier_.empty() && petClassesByTier_.begin()->second != nullptr) {
            have = ue4::NameToString(ue4::NameOf(petClassesByTier_.begin()->second));
        }

        if (!wanted.empty() && !SameClassName(have, wanted)) {
            // The pet-class switch, not the general one: this call loads exactly the
            // configured pet class, which is the one asset this loader has served
            // successfully. See Pet.OnDemandPetClassLoad in config.h.
            void* loaded = nullptr;
            if (PetClassLoadArmed() && onDemandLoadTriedFor_ != cfg.pet.petClassPath) {
                onDemandLoadTriedFor_ = cfg.pet.petClassPath;
                loaded = LoadPetClassOnDemand(cfg.pet.petClassPath, "summon, game thread");
            }
            if (loaded != nullptr && ue4::IsValidObject(loaded) && ue4::ObjectIsA(loaded, "Class")) {
                for (auto& [tier, cls] : petClassesByTier_) cls = loaded;
                configuredClassResolved_ = true;
                log::Info("Pet {}: configured class '{}' loaded on demand at summon time", player.steamId,
                          wanted);
            } else {
                ++classWaitRetries_;

                // Re-arm the loader command.
                //
                // It used to fire once per process, and that is what deadlocked a
                // reconnect: the pet is despawned on logout, the configured class
                // loses its last reference, UE4's GC collects the UClass, and the
                // cached raw pointer then reads as garbage -- the log shows
                // "table has 'None_1065353216'", and 1065353216 is the bit pattern
                // of 1.0f, i.e. a stray float read out of freed memory. Nothing
                // could bring the class back, because the one command that loads
                // it had already been spent.
                loaderCommandIssued_ = false;
                // Remember the request so the mod can finish it by itself once the
                // class lands. The player types #宠物 once and gets a pet a few seconds
                // later, instead of having to guess when loading has finished -- which
                // is the part that felt like "解析时间太长".
                if (pendingSummonSteamId.empty()) {
                    pendingSummonSteamId = player.steamId;
                    pendingSummonController = player.controller;
                    pendingSummonChannel = player.channel;
                    pendingSummonAtMs = NowMs();
                }

                // Ask the worker thread to rebuild too: by now the world may have
                // streamed the class in on its own.
                // ALSO LOAD THE CLASS OURSELVES -- the chat-channel injection is not reliable.
                //
                // The live log shows the injected command going nowhere: "Loader command: issuing
                // 'SpawnArmedNPC ...'" is followed by no "Loader zombie found", while the summon is
                // refused again. That path needs a resolvable PlayerRpcChannel at that moment, and
                // the log right before it says there is none ("no PlayerRpcChannel matched this
                // login yet"). This call does not depend on any channel: it loads the asset
                // directly through the same reflection loader the rest of the mod uses.
                {
                    const std::string& configuredPath = config::Get().pet.petClassPath;
                    if (void* selfLoaded = LoadPetClassOnDemand(configuredPath, "summon, game thread")) {
                        petClassesByTier_.clear();
                        for (int tier = 1; tier <= kMaxGuardTier; ++tier) petClassesByTier_[tier] = selfLoaded;
                        log::Info("Summon refused -> the mod loaded '{}' ITSELF ({})", wanted, configuredPath);
                    } else {
                        // The class is missing and this summon is going to wait, so start
                        // the clock the player is actually experiencing. Only the FIRST
                        // refusal sets it: every later retry would otherwise restart the
                        // window and the measurement would always read near zero.
                        if (s_petClassNeededAtMs == 0) {
                            s_petClassNeededAtMs = NowMs();
                            log::Warn("SUM: the pet class '{}' is not in memory; the wait the player "
                                      "is about to have starts now (loader armed: {})",
                                      wanted, PetClassLoadArmed());
                        }
                        log::Warn("Summon refused -> self-load of '{}' failed as well", configuredPath);
                    }
                }
                ::pet::pet::RequestClassSearch();
                log::Warn("Summon refused: configured class '{}' is not loaded (table has '{}', attempt {}); "
                          "loader command re-armed",
                          wanted, have.empty() ? "<none>" : have, classWaitRetries_);
                if (message != nullptr) {
                    // Say what is actually going to happen.
                    //
                    // The old text ended with "this time it will not summon", which reads as a
                    // failure -- and the operator reported exactly that: "it cannot be summoned
                    // any more". It is not a failure. The summon is queued and completes by
                    // itself the moment the blueprint finishes loading, which the log confirms:
                    //
                    //   19:19:22  Summon refused: configured class ... is not loaded
                    //   19:19:44  Pet summoned ... tier=6 level=9
                    //   19:19:44  Pending summon finished automatically: 宠物已召唤。
                    //
                    // So the reply now says the pet is coming, and how long it usually takes.
                    *message = std::format(
                        "宠物蓝图 '{}' 正在加载(当前 '{}'),已自动排队 —— 大约 15~25 秒后宠物会自己出现,"
                        "不用再输入指令。",
                        wanted, have.empty() ? "<none>" : have);
                }
                return false;
            }
        }
        classWaitRetries_ = 0;
    }

    // The class is resolved, so the loader zombie has done its job and the keeper is
    // holding the class -- safe to delete it now.
    IssueLoaderCleanup(player);

    PetInstance& instance = pets_[player.steamId];
    instance.steamId = player.steamId;

    // The stray sweep exists only to clean up a pet inherited from a previous
    // process. From here on the owner has a pet of their own, so sweeping is
    // retired -- the record now describes a live pet, not a leftover.
    instance.ownerController = player.controller;
    instance.ownerPawn = player.pawn;
    instance.level = std::clamp(record.level, 1, MaxLevel());

    // A pet that died leaves a stale pointer behind. OnGameTick normally notices
    // and frees the slot, but the tick can itself be disabled by the slow-tick
    // breaker -- and then Summon took the "already summoned" path, tried to move a
    // corpse and reported success, so the player saw nothing happen at all.
    if (instance.actor != nullptr && !ue4::IsValidObject(instance.actor)) {
        log::Info("Pet {}: previous pet no longer exists; freeing the slot for a fresh summon", player.steamId);
        instance.actor = nullptr;
        instance.aiController = nullptr;
        instance.target = nullptr;
        instance.targetAcquiredMs = 0;
        instance.perception = nullptr;
        instance.sensesDisabled = false;
        instance.overriddenTarget = nullptr;
    }

    // An explicit summon is a fresh start: a breaker that tripped earlier must not
    // keep the pet frozen for the rest of the session.
    if (aiDisabledByWatchdog_) {
        aiDisabledByWatchdog_ = false;
        slowTickStreak_ = 0;
        log::Info("Pet {}: AI re-enabled by an explicit summon", player.steamId);
    }

    // `#宠物` always produces a fresh, live pet.
    //
    // The old code relocated whatever actor the slot held and returned success.
    // A pet that died leaves a stale pointer, and IsValidObject does not reliably
    // report a destroyed actor as gone -- so the command moved a corpse and
    // reported success while the player saw nothing. Replacing unconditionally
    // removes that whole class of failure.
    if (instance.actor != nullptr) {
        log::Info("Pet {}: replacing the existing pet on an explicit summon", player.steamId);
        Despawn(instance, "re-summoned");
    }

    const uint64_t now = NowMs();
    const uint64_t cooldownMs = static_cast<uint64_t>(cfg.pet.summonCooldownSeconds) * 1000ULL;
    if (instance.lastSummonMs != 0 && now - instance.lastSummonMs < cooldownMs) {
        const uint64_t remaining = (cooldownMs - (now - instance.lastSummonMs)) / 1000ULL;
        return fail(std::format("召唤冷却中,还需等待 {} 秒。", remaining + 1));
    }

    void* worldContext = player.pawn != nullptr ? player.pawn : player.controller;
    const FVectorD ownerLocation = game::GetActorLocation(worldContext);

    FVectorD forward = game::CallReturnVector(player.pawn != nullptr ? player.pawn : player.controller,
                                              "GetActorForwardVector");
    const double length = std::sqrt(forward.x * forward.x + forward.y * forward.y);
    if (length < 0.01) {
        forward = FVectorD{1.0, 0.0, 0.0};
    } else {
        forward.x /= length;
        forward.y /= length;
    }

    const FVectorD spawnLocation{ownerLocation.x + forward.x * cfg.tuning.spawnOffset,
                                 ownerLocation.y + forward.y * cfg.tuning.spawnOffset,
                                 ownerLocation.z + cfg.tuning.spawnZOffset};

    instance.guardTier = GuardTierForLevel(instance.level);
    void* petClass = nullptr;
    const auto tierIt = petClassesByTier_.find(instance.guardTier);
    if (tierIt != petClassesByTier_.end()) petClass = tierIt->second;

    if (petClass == nullptr) {
        ++instance.consecutiveSpawnFailures;
        return fail("找不到可用的宠物蓝图(Guard),请检查服务端是否加载了游戏内容。");
    }

    void* actor = SpawnPetActor(worldContext, petClass, spawnLocation, ScaleForLevel(instance.level));
    if (actor == nullptr) {
        ++instance.consecutiveSpawnFailures;
        log::Error("Pet {}: spawn failed (tier {}, class={})", player.steamId, instance.guardTier,
                   ue4::NameToString(ue4::NameOf(petClass)));
        return fail("宠物生成失败,请稍后再试或联系管理员。");
    }

    instance.actor = actor;
    instance.aiController = game::GetControllerOf(actor);
    instance.target = nullptr;
    instance.targetAcquiredMs = 0;
    instance.summonedAtMs = now;
    instance.lastSummonMs = now;
    instance.lastProgressMs = now;
    instance.lastPosition = spawnLocation;
    instance.consecutiveSpawnFailures = 0;

    // Close the window in which a freshly spawned wild zombie can bite its owner.
    //
    // The pet arrives as a fully functional wild radiation zombie, and the target override that
    // keeps it off its owner is only applied by the pet tick -- up to half a second later. That
    // gap is the "it attacked me right after summoning" report. Exactly what the tick would do
    // is done here instead, on the frame the actor is created, so there is never a moment when
    // the owner is a legitimate target.
    instance.overriddenTarget = nullptr;
    ApplyTargetOverride(instance, actor);
    NeutralizePerception(instance);
    game::StopMovement(instance.aiController);
    game::ClearActorFocus(instance.aiController);
    log::Info("Pet {}: safety measures applied at spawn (override=self, senses off)", player.steamId);

    // Remember what this pet is and where it was put. If the process is killed
    // without running the logout path, SCUM's own save brings the NPC back on the
    // next boot as a wild zombie; this is what lets the startup sweep find it.
    instance.petClassName = ShortClassName(ue4::NameToString(ue4::NameOf(ue4::ClassOf(actor))));
    store::Get().NotePet(player.steamId, instance.petClassName, spawnLocation.x, spawnLocation.y,
                         spawnLocation.z);
    // Hold the class alive from here on. Without this the class dies with the pet
    // and every summon after a dismiss fails until SCUM's spawner is run again.
    EnsureClassKeeper(player.pawn, ue4::ClassOf(actor));

    ApplyLevel(instance);

    // EVERY mesh component on the pawn, because the operator's "两套守卫模型" is on ONE pawn:
    //
    //     "b"  (asked whether the second model follows the pet or stands still: it FOLLOWS)
    //
    // So a second full-body mesh is being drawn by the same actor, and hiding things server-side
    // has already been proven not to reach clients. Before touching anything, this lists what the
    // actor actually carries -- class, name, and the asset behind every mesh component -- so the
    // duplicate can be named instead of guessed at.
    {
        // `K2_GetComponentsByClass` answered with ZERO, so this walks the two places the engine
        // actually keeps them: the actor's own component array, and the root component's
        // AttachChildren chain (which is where a second body mesh would hang).
        std::vector<void*> components = game::CollectActorComponents(actor);
        if (void* root = game::CallReturnObject(actor, "K2_GetRootComponent")) {
            for (void* child : game::CollectAttachChildren(root, 3)) components.push_back(child);
        }
        if (void* mesh = ReadObjectProperty(actor, "Mesh")) {
            components.push_back(mesh);
        }
        // One-shot appearance survey on its OWN THREAD.
    //
    // Two earlier homes for this walk both failed: the worker loop's head (it held the log path
    // and silenced the whole thread), and the "queue it for the worker" channel (the command was
    // accepted and routed, and the survey still never ran -- that channel has been unreliable all
    // night). The summon path, by contrast, is where every diagnostic that DID print came from.
    //
    // A detached thread solves both problems at once: the walk is read-only, it must not run on
    // the game thread (~8 s would trip UE's hang detector), and it must not depend on a worker
    // whose liveness cannot be trusted. Started once per process, and it says out loud when it
    // finishes.
    {
        static std::atomic<bool> surveyStarted{false};
        bool expected = false;
        if (surveyStarted.compare_exchange_strong(expected, true)) {
            std::thread([] {
                try {
                    pet::PetManager::Instance().SurveyAppearanceClasses();
                } catch (...) {
                    log::Warn("APPEARANCE-SURVEY: the survey thread threw");
                }
                log::Info("APPEARANCE-SURVEY: survey thread finished");
            }).detach();
            log::Info("APPEARANCE-SURVEY: started on its own thread (the class -> mesh table follows)");
        }
    }

    log::Info("PETMESH '{}': {} component(s) -- looking for a second body", 
                  ue4::NameToString(ue4::NameOf(actor)), components.size());
        for (void* component : components) {
            if (component == nullptr || !ue4::IsValidObject(component)) continue;
            std::string asset = "<none>";
            for (const char* property : {"SkeletalMesh", "StaticMesh", "StaticMeshAsset"}) {
                void* value = ReadObjectProperty(component, property);
                if (value != nullptr && ue4::IsValidObject(value)) {
                    asset = ue4::FullNameOf(value);
                    break;
                }
            }
            log::Info("PETMESH   '{}' class='{}' asset='{}'",
                      ue4::NameToString(ue4::NameOf(component)),
                      ue4::NameToString(ue4::NameOf(ue4::ClassOf(component))), asset);
        }
    }

    log::Info("Pet summoned for {} ({}): actor={} tier={} level={}", player.steamId,
              player.name.empty() ? "<unknown>" : player.name, ue4::FullNameOf(actor), instance.guardTier,
              instance.level);

    // The number the player experiences, in one line: from the moment the class was
    // first found missing to the moment a pet exists. Everything between those two
    // events -- the loader command, SCUM's spawner, the keeper adoption, the ~15 s
    // object-array scans, the 60 s pending window -- is invisible in the log otherwise,
    // and it is why "summoning took a long time" could not be answered from the log.
    // Under 1 s means the class was in memory and no waiting happened at all.
    const bool waitedForClass = (s_petClassNeededAtMs != 0);
    if (waitedForClass) {
        log::Info("SUM: pet class resolved and pet spawned {} ms after it was first found missing "
                  "(loader armed: {})",
                  NowMs() - s_petClassNeededAtMs, PetClassLoadArmed());
        s_petClassNeededAtMs = 0;
    } else {
        log::Info("SUM: served from the resolved class table -- no waiting for a load");
    }

    // Report the faction/aggro levers that exist on the freshly spawned pet, so
    // the team override can be fixed from facts instead of guesses.
    LogControlSurface(actor);
    LogAppearance(actor);
    // Every component on the pawn, so "there is a second model on it" is answered by a
    // component count rather than by squinting at the screen.
    LogComponents(actor);
    // And everything standing inside it, for the case where the count comes back singular.
    LogOverlappingPawns(actor);

    // And on the owner: "attack whatever I am attacking" needs to know where the
    // player's current combat target actually lives.
    LogControlSurface(player.pawn != nullptr ? player.pawn : player.controller);

    // Where the player's held item is stored, for "hand your weapon to the pet".
    LogItemFields(player.pawn != nullptr ? player.pawn : player.controller);

    // And where the PET's own held item is stored.
    //
    // This is what the armed-NPC pet changed. A zombie had no item interface at all, so
    // the weapon feature could only attach a mesh to a bone; an armed NPC holds its own
    // weapon correctly, so its weapon station is a live, populated structure. Dumping it
    // is the precondition for both open questions: taking the NPC's own gun away, and
    // putting the owner's katana where that gun sits so it is gripped by the handle
    // instead of the scabbard.
    LogItemFields(actor);

    // Say which path served the summon, in the reply itself.
    //
    // The operator's report is "召唤刚刚时间很长" -- a complaint about TIME, and the
    // answer to "was that the loader, or was that a scan?" belongs where they can see
    // it, next to the pet they just got. The PET-CLASS PATH and SUM lines in the log
    // carry the full detail; this is the one-line version for the player.
    if (message != nullptr) {
        *message = waitedForClass ? "宠物已召唤。" : "宠物已召唤(直接从已解析的类表,无需等待加载)。";
    }
    return true;
}

bool PetManager::Dismiss(const game::PlayerRef& player, std::string* message) {
    const auto fail = [&](std::string text) {
        if (message != nullptr) *message = std::move(text);
        return false;
    };

    if (player.steamId.empty()) return fail("无法识别你的身份。");

    const auto it = pets_.find(player.steamId);
    if (it == pets_.end() || it->second.actor == nullptr) {
        return fail("你当前没有召唤宠物。");
    }

    const bool hadWeapon = it->second.weapon != nullptr;

    // NOTHING is created here any more.
    //
    // Handing a fresh item back on dismiss was the last remaining duplication source: the
    // handover holsters the original, SCUM keeps a save record of that holster slot, and
    // creating another item on top of it produced two katanas after a relog. The pet's
    // copy is simply destroyed with the pet by Despawn below, so one weapon goes in and
    // none is ever minted from C++.
    // Despawn then destroys the pet's copy and everything else about the pet.
    Despawn(it->second, "dismissed by owner");

    if (message != nullptr) {
        if (hadWeapon) *message = "宠物已解散,武器已搬回你手上。";
        else *message = "宠物已解散。";
    }
    return true;
}

void PetManager::OnPlayerLoggedIn(const game::PlayerRef& player) {
    // Start the blueprint load here, at login, rather than waiting for the first summon.
    OnPlayerLoggedInEarly(player.controller);

    if (player.steamId.empty()) return;
    store::Get().Ensure(player.steamId);
    if (!player.name.empty()) store::Get().SetOwned(player.steamId, true, player.name);

    // 通行证对账：把"已经到过的等级里该排队却没记上"的等级补进待领取。
    //
    // 为什么必须在登录/召唤这条路上补：升级那一刻的记账只在**这个进程**里发生过。
    // 玩家在另一次运行里升的级、或者升级时 RequireClaim 还是 false（后来运营改成 true）、
    // 又或者当时那一次 GrantForLevel 因为配置为空而直接返回 —— 这三种情况下 claimed 里
    // 什么都没有，而玩家的等级是真的。不补的话，那些等级的奖励永远不会出现在待领取列表里，
    // 玩家看到的是"我 9 级了，通行证是空的"。
    //
    // 只补**待领取队列**，不补发物品：自动发放那条路上漏掉的等级没有安全的补发方式
    // （发什么、发几次都无从判断），所以那条路一个字都不动。
    {
        store::PetRecord record;
        if (store::Get().TryGet(player.steamId, record)) {
            battle_pass::ReconcileAtLogin(player.steamId, std::max(1, record.level));
        }
    }

    store::Get().MaybeAutosave(30);
}

void PetManager::OnPlayerLoggedOut(void* controller) {
    if (controller == nullptr) return;
    if (config::Get().pet.autoDismissOnLogout) ForgetFor(controller);
}

void PetManager::IssueLoaderCommandOnce(const game::PlayerRef& player) {
    // SCUM only loads an asset class when something references it, and nothing references
    // the radiation zombie until its spawner runs. Rather than duplicating that logic the
    // mod issues the very same admin command through the player's own RPC channel.
    if (loaderCommandIssued_) return;

    // Rate limited, because this command SPAWNS A ZOMBIE. The zombie is placed far outside
    // the play area so nobody can shoot it before the background scan reaches it -- that
    // was the whole reason the class kept being lost.
    if (lastLoaderCommandMs_ != 0 && NowMs() - lastLoaderCommandMs_ < 6000) {
        log::Info("Loader command: suppressed, last issued {:.0f}s ago",
                  static_cast<double>(NowMs() - lastLoaderCommandMs_) / 1000.0);
        return;
    }

    if (player.channel == nullptr) {
        if (log::ShouldLogThrottled("pet.loader_no_channel", 60)) {
            log::Warn("Loader command: no channel on this player yet");
        }
        return;
    }
    if (!petClassesByTier_.empty() && configuredClassResolved_) return;

    // Note: this used to stand down for any class whose name lacked "Zombie", on the
    // assumption that SCUM's spawnzombie only accepts zombies. It does not have to be
    // assumed -- SCUM validates the class itself and answers in chat when it refuses
    // ('<name>' is not allowed to be spawned), so the command is simply sent and the
    // verdict is read. Refusing on the mod's own guess would have blocked the one route
    // that can load a non-zombie pet class.

    // The zombie appears at a fixed far-away location; the watch that adopts it looks there.
    loaderWatchX = kPetLoaderX;
    loaderWatchY = kPetLoaderY;
    loaderWatchZ = kPetLoaderZ;
    loaderWatchPasses = 6;

    loaderCommandIssued_ = true;
    lastLoaderCommandMs_ = NowMs();

    // Remember where the object array ended, so the zombie can be found without a full sweep.
    //
    // UE4 appends new objects at the end of the global array, so anything the spawner creates
    // lands at an index >= this one. Watching just that tail is a few thousand objects -- a few
    // milliseconds -- instead of the eight-second sweep over 1.6 million objects that the wait
    // was almost entirely made of.
    loaderScanFromIndex_ = ue4::ObjectCount();

    // Hold the first follow-up scan back until the zombie actually exists.
    //
    // SCUM needs a second or two to spawn it, but a scan started immediately after the
    // command sweeps the whole object array (~8 s) and is guaranteed to find nothing --
    // then the next one does the real work. Starting the clock here means the first scan
    // runs after the spawn instead of before it, which removes a wasted eight seconds from
    // the only slow summon there is.
    lastPendingNudgeMs_ = NowMs();

    void* function = ue4::FindFunctionOnObject(player.channel, "Chat_Server_ProcessAdminCommand");
    if (function == nullptr) {
        log::Warn("Loader command: Chat_Server_ProcessAdminCommand is not on the channel");
        return;
    }

    ue4::Params params(function);
    if (!params.Valid()) return;

    std::string inputName;
    for (const std::string& name : params.ParameterNames()) {
        if (name == "ReturnValue") continue;
        inputName = name;
        break;
    }
    // Alternate between the two spellings.
    //
    // The operator's verified command carries a leading '#', because that is what they type;
    // the client is believed to strip it before the RPC, so the mod has always sent it without.
    // Nobody has confirmed which form SCUM's admin handler actually accepts, and the log cannot
    // tell them apart -- both look identical ("command issued, no zombie"). So both are tried:
    // the first attempt without the '#', every later one with it. One of them is right, and the
    // attempt that works is visible in the log.
    std::string loaderText = PetLoaderCommand();
    // Confirmed by the live log: the attempt WITHOUT the '#' is the form SCUM accepts --
    // it was issued, the zombie was spotted inside the same class-table scan, the keeper adopted
    // it, and the pet summoned 22 seconds later. The '#' variant was only ever a guess and is no
    // longer sent, so every retry now uses the spelling that works instead of every other one.
    ++loaderAttempts_;

    if (inputName.empty() || !params.SetString(inputName, loaderText)) {
        log::Warn("Loader command: could not write '{}'", loaderText);
        return;
    }

    log::Info("Loader command: issuing '{}' through SCUM's own admin channel", loaderText);
    ue4::Invoke(player.channel, function, params);
}

bool PetManager::SendAdminCommand(const game::PlayerRef& player, const std::string& text, const char* why) {
    if (text.empty()) return false;
    if (player.channel == nullptr) {
        log::Warn("Admin command ({}) not sent: this player has no RPC channel yet", why);
        return false;
    }

    void* function = ue4::FindFunctionOnObject(player.channel, "Chat_Server_ProcessAdminCommand");
    if (function == nullptr) {
        log::Warn("Admin command ({}) not sent: Chat_Server_ProcessAdminCommand is not on the channel", why);
        return false;
    }

    ue4::Params params(function);
    if (!params.Valid()) {
        log::Warn("Admin command ({}) not sent: could not build the parameter block", why);
        return false;
    }

    std::string inputName;
    for (const std::string& name : params.ParameterNames()) {
        if (name == "ReturnValue") continue;
        inputName = name;
        break;
    }
    if (inputName.empty() || !params.SetString(inputName, text)) {
        log::Warn("Admin command ({}) not sent: could not write '{}' into the parameter block", why, text);
        return false;
    }

    const bool invoked = ue4::Invoke(player.channel, function, params);
    log::Info("Admin command ({}) issued through SCUM's own admin channel: '{}' (invoke {}); the game validates "
              "it and answers in chat -- watch for a GAME-CHAT line to see whether it was accepted",
              why, text, invoked ? "ok" : "FAILED");
    return invoked;
}

bool PetManager::TeleportToOwner(const game::PlayerRef& player, std::string* message) {
    const auto fail = [&](std::string text) {
        if (message != nullptr) *message = std::move(text);
        return false;
    };

    if (player.steamId.empty()) return fail("无法识别你的身份。");

    const auto it = pets_.find(player.steamId);
    if (it == pets_.end() || it->second.actor == nullptr) return fail("你当前没有召唤宠物。");

    PetInstance& instance = it->second;
    const uint64_t now = NowMs();
    const uint64_t cooldownMs = static_cast<uint64_t>(config::Get().pet.teleportCooldownSeconds) * 1000ULL;
    if (instance.lastTeleportMs != 0 && now - instance.lastTeleportMs < cooldownMs) {
        const uint64_t remaining = (cooldownMs - (now - instance.lastTeleportMs)) / 1000ULL;
        return fail(std::format("传送冷却中,还需等待 {} 秒。", remaining + 1));
    }

    void* anchor = player.pawn != nullptr ? player.pawn : player.controller;
    instance.lastTeleportMs = now;
    RecallNearOwner(instance, game::GetActorLocation(anchor));

    log::Info("Pet {}: teleported to owner on request", player.steamId);
    if (message != nullptr) *message = "宠物已传送到你身边。";
    return true;
}

// --- 战斗模式（自动/护卫/自由）-----------------------------------------------
//
// 设置与查询都写在这里，而不是在命令层：命令层负责"这句话是什么意思"，
// 这里负责"这个设置落到哪里、对已经召唤出来的宠物意味着什么"。
//
// 持久化走的是现成的每玩家记录（PetModState.json 的 Pets.<steamid>.CombatMode），
// 所以它和等级、亲密度、背包同一份原子写入、同一次崩溃窗口 —— 不是第二份数据。

bool PetManager::SetMode(const game::PlayerRef& player, const std::string& modeArgument,
                         std::string* message) {
    const auto fail = [&](std::string text) {
        if (message != nullptr) *message = std::move(text);
        return false;
    };

    if (player.steamId.empty()) return fail("无法识别你的身份。");

    mode::Mode wanted = mode::kDefaultMode;
    if (!mode::TryParse(modeArgument, wanted)) {
        // 不猜、不静默回落。写错了就看得到自己写的是什么。
        return fail(std::format("未知的战斗模式 '{}'。可用: 自动(auto) / 护卫(guard) / 自由(free)。",
                                modeArgument));
    }

    const std::string before = store::Get().GetCombatMode(player.steamId);
    const mode::Mode previous = mode::ParseOr(before, mode::kDefaultMode);
    const std::string stored = store::Get().SetCombatMode(player.steamId, mode::InternalName(wanted));
    if (stored.empty()) return fail("模式没能保存(无法识别你的身份)。");

    // 状态文件不落盘等节流：这不是会丢东西的写（丢了最坏也就是回到默认模式），
    // 但也没有理由让它等 30 秒。Flush 是显式的、原子的。
    store::Flush();

    if (previous == wanted) {
        if (message != nullptr) {
            *message = std::format("战斗模式已经是 {} ({})。", mode::DisplayName(wanted),
                                   mode::InternalName(wanted));
        }
        return true;
    }

    // 已经召唤出来的宠物立刻跟上，不等下一个 tick 的读盘：
    // 丢弃与新模式不符的目标（下一次评分会重新选），并按新模式的回召半径决定要不要收回。
    std::string extra;
    const auto it = pets_.find(player.steamId);
    if (it != pets_.end() && it->second.actor != nullptr) {
        PetInstance& instance = it->second;
        instance.currentMode = wanted;
        instance.modeDisengaged = false;

        const mode::ModePolicy policy =
            mode::ResolvePolicy(wanted, EffectiveTuning(instance.level), config::Get().modes);
        if (instance.target != nullptr) {
            void* anchor = instance.ownerPawn != nullptr ? instance.ownerPawn : instance.ownerController;
            const FVectorD ownerLocation = game::GetActorLocation(anchor);
            const double targetDistance =
                game::Distance(game::GetActorLocation(instance.target), ownerLocation);
            if (mode::EvaluateTarget(policy, targetDistance, /*targetLost=*/false) !=
                mode::DisengageReason::None) {
                // 换手要走的清理与 tick 里那条路径完全一样（DisengageForMode 做的也是这些），
                // 只是发起者是玩家而不是 tick。
                DisengageForMode(instance, ownerLocation, mode::DisengageReason::TargetTooFarFromOwner,
                                 targetDistance);
                extra = " 已放弃当前目标。";
            }
        }
        if (extra.empty() && mode::ShouldReturnToOwner(policy, instance.lastDistanceToOwner)) {
            void* anchor = instance.ownerPawn != nullptr ? instance.ownerPawn : instance.ownerController;
            RecallNearOwner(instance, game::GetActorLocation(anchor));
            extra = " 宠物已收回身边。";
        }
    }

    // 需求点名的格式：Mode: <steamid> 自动 -> 护卫。一行，切一次一条。
    log::Info("Mode: {} {} -> {} (command)", player.steamId, mode::DisplayName(previous),
              mode::DisplayName(wanted));

    if (message != nullptr) {
        *message = std::format("战斗模式已切换: {} -> {}{}。", mode::DisplayName(previous),
                               mode::DisplayName(wanted), extra);
    }
    return true;
}

bool PetManager::QueryMode(const game::PlayerRef& player, std::string* message) {
    if (player.steamId.empty()) {
        if (message != nullptr) *message = "无法识别你的身份。";
        return false;
    }

    const mode::Mode current =
        mode::ParseOr(store::Get().GetCombatMode(player.steamId), mode::kDefaultMode);
    // 回显用的是**生效值**，所以它要带上该等级的通行证加成 —— 玩家问"它现在能跑多远"，
    // 答案必须是实际跑的那个数，而不是配置里那一行。
    int ownerLevel = 1;
    {
        store::PetRecord record;
        if (store::Get().TryGet(player.steamId, record)) ownerLevel = std::max(1, record.level);
    }
    const mode::ModePolicy policy =
        mode::ResolvePolicy(current, EffectiveTuning(ownerLevel), config::Get().modes);

    // 回显里带上生效值，是因为三种模式的差别就是这几个数字；玩家问的"当前是什么模式"
    // 实际上往往是在问"它现在能跑多远"。写出来的都是换算后的值，和日志里的一致。
    if (message != nullptr) {
        *message = std::format(
            "战斗模式: {} ({})。视野 {:.0f} cm / 攻击 {:.0f} cm / 脱战 {:.0f} cm / 回召 {:.0f} cm。"
            "切换: #宠物模式 自动|护卫|自由",
            mode::DisplayName(current), mode::InternalName(current), policy.sightRadius,
            config::Get().tuning.attackRange * policy.attackRangeMultiplier, policy.disengageDistance,
            policy.recallDistance);
    }
    return true;
}

bool PetManager::Upgrade(const game::PlayerRef& player, std::string* message) {
    const auto fail = [&](std::string text) {
        if (message != nullptr) *message = std::move(text);
        return false;
    };

    if (player.steamId.empty()) return fail("无法识别你的身份。");

    store::PetRecord record;
    if (!store::Get().TryGet(player.steamId, record) || !record.owned) {
        return fail("你还没有宠物,请联系管理员使用 #赠送宠物 <steamid> 开通。");
    }

    const int current = std::clamp(record.level, 1, MaxLevel());
    if (current >= MaxLevel()) return fail(std::format("宠物已是最高等级({} 级)。", MaxLevel()));

    const int next = current + 1;

    // Currency is not actually deducted; the upgrade is free and the level table is only
    // used for the scaling it reports.
    if (!config::Get().pet.freeUpgrade) {
        log::Info("Pet {}: upgrading to level {} (currency charging is not implemented)", player.steamId,
                  next);
    }

    store::Get().SetLevel(player.steamId, next);
    store::Get().Save();

    // 通行证（BattlePass）：等级**设好之后**才发奖，一行一次日志。
    //
    // 放在 ApplyLevel **之前**是刻意的：ApplyLevel 会把体型写到 actor 上、把速度写进
    // CharacterMovement，而通行证的 StatBonus（Scale / SpeedMult / DamageMult）正是那两处
    // 取值的一部分。先发奖、再 ApplyLevel，升级后的那一帧就是加成之后的样子，不需要第二次刷新。
    //
    // 这一步失败绝不能让升级失败：GrantForLevel 内部对每一行都是"记 Warn、跳过"，
    // 它抛不出去，返回值也只有消息文本。
    const std::string battlePassMessage =
        battle_pass::GrantForLevel(player, next, config::Get().battlePass.requireClaim);

    const auto it = pets_.find(player.steamId);
    if (it != pets_.end()) {
        it->second.level = next;
        ApplyLevel(it->second);
    }

    log::Info("Pet {}: upgraded to level {}", player.steamId, next);
    if (message != nullptr) {
        *message = std::format("宠物已升级到 {} 级(伤害 x{:.1f},体型 x{:.2f})。", next,
                               DamageMultiplierForLevel(next), ScaleForLevel(next));
        if (!battlePassMessage.empty()) *message += " " + battlePassMessage;
    }
    return true;
}

// 通行证的两条指令。这一层只做转发与消息回填 —— 判定、发放、排队全在 pet/battle_pass.cpp，
// 那里是纯逻辑能进测试的一半；这里多写一行判断就会多出第二套语义。
bool PetManager::ListBattlePass(const game::PlayerRef& player, std::string* message) {
    if (message != nullptr) *message = battle_pass::DescribePending(player);
    return true;
}

bool PetManager::ClaimBattlePass(const game::PlayerRef& player, std::string* message) {
    if (message != nullptr) *message = battle_pass::ClaimPending(player);
    return true;
}

// ===========================================================================
// 复活（凤凰针）
// ===========================================================================
//
// 顺序就是 revive.h 顶部那五步，一步都不能换位置：
//
//   1. 意图（内存里记一条 Pending；**额度不记账**）
//   2. 延迟 N 秒（每个 tick 复查：他还死着吗、宠物还在吗、针还在手里吗）
//   3. 动作（revive_exec：一串候选函数）
//   4. **验证**（重新观测，"他是不是真的活了"）
//   5. 只有第 4 步为真，才 从他手里取针 + 记额度 + 落盘
//
// 为什么第 5 步必须在第 4 步之后：取针是**不可逆**的（那一个实体会被销毁），而"复活没成"
// 恰恰是这条路在这个 build 上最可能的结果。先取针、复活又没成，主人就白丢一个凤凰针。
// 所以宁可让"救成了但没取到针"（对玩家有利，可人工补）也绝不出现"拿了针却没救人"
// （不可逆）。回滚前这条纪律针对的是"口袋里的记录"，回滚后针对的是"手里的实物"，
// 方向一个字都没变。
bool PetManager::RequestRescue(const game::PlayerRef& player, std::string* message) {
    const auto fail = [&](std::string text) {
        if (message != nullptr) *message = std::move(text);
        return false;
    };
    const auto& cfg = config::Get();
    const auto& rc = cfg.revive;

    if (!rc.enable) return fail("复活功能已被管理员关闭。");
    if (player.steamId.empty()) return fail("无法识别你的身份。");
    const std::string steamId = store::NormalizeSteamId(player.steamId);
    if (steamId.empty()) return fail("无法识别你的身份。");

    // 该扣哪一种：配置给的是**子串**，要在主人**手里**找到真实的完整路径（2026-09-22 回滚之后
    // 针只能拿在手上，宠物口袋那套已经删掉了）。找不到就拒绝 —— 绝不"随便挑一种扣"，
    // 也绝不"不扣就救"（后者会把每日上限变成唯一闸门）。
    const std::string itemClass = revive::FindReviveItemClass(player, rc.itemClassHint);
    if (itemClass.empty()) {
        if (message != nullptr) {
            *message = std::format("你手里没有 {} —— 复活需要你**拿着**那根针,再敲一次。",
                                   rc.itemClassHint);
        }
        return false;
    }
    const std::string itemLabel = game::LabelOfPath(itemClass);
    // 手里那一件就是一份（下面按"有没有"判定，不再有数量账）。
    const int inHand = 1;

    // 观测一次：**这是判据的唯一来源**。读数、判据、回显三步用的是同一个 Observation，
    // 所以"回复说他已经活着"与"系统认为他活着"不可能不一致。
    std::string evidence;
    const revive::Observation observation = revive::ObserveOwner(player, &evidence);
    const revive::State state = revive::Classify(observation);

    // --- 只读回显 / 取消 -------------------------------------------------------
    const int dayKey = revive::DayKeyFromUnix(NowUnixSeconds());
    const int usedToday = store::Get().GetRescueUsedToday(steamId, dayKey);
    const bool petPresent = revive::PetPresentFor(steamId);

    // 上一次救援还在等？那条指令的含义是"查询"，所以先把"正在救援"这件事报出来 ——
    // 玩家最可能问的就是"我敲了怎么还没反应"。
    const auto pendingIt = rescuePending_.find(steamId);
    if (pendingIt != rescuePending_.end()) {
        if (message != nullptr) {
            const int64_t left = std::max<int64_t>(0, pendingIt->second.dueAtUnix - NowUnixSeconds());
            *message = std::format("救援进行中:还有 {} 秒。{} 个 {} 会在**成功之后**才扣。",
                                   left, rc.itemCount, pendingIt->second.itemLabel);
        }
        return true;
    }

    if (state == revive::State::Alive) {
        // 活着的人不该走到这里（也不需要救）。把回显给他，别扣东西、别报错。
        if (message != nullptr) {
            *message = revive::Describe(itemLabel, usedToday, rc.dailyLimit, inHand, rc.enable, petPresent);
        }
        return true;
    }
    if (state == revive::State::Unknown) {
        // 读不出死没死。**不算死**：没有证据就不扣针，把观测到的证据一并报出来，
        // 主人/管理员能凭这一行判断判据是不是没覆盖到。
        if (message != nullptr) {
            *message = std::format("读不出你现在的状态(证据: {}),所以不敢救援(没有扣任何物品)。"
                                   "\n如果宠物和手里那根针都正常,请把这个括号里的内容发给管理员。",
                                   evidence.empty() ? "无" : evidence);
        }
        return false;
    }

    // 到这里 state 一定是 Dead 或 Unconscious —— 那才是救援的目标。
    const revive::QuotaDecision quota = revive::CheckQuota(usedToday, rc.dailyLimit);
    if (!quota.ok) return fail(quota.message);
    if (inHand < rc.itemCount) {
        return fail(std::format("你手里没有 {} —— 救援要拿在手上,请先拿好再敲一次。", itemLabel));
    }
    if (rc.requirePetAlive && !petPresent) {
        return fail("宠物不在你身边(或者已经不在了),没法来救你。先让它跟上来,或者让管理员关掉 "
                    "Revive.RequirePetAlive。");
    }

    // --- 1. 意图 ---------------------------------------------------------------
    revive::Pending pending;
    pending.steamId = steamId;
    pending.startedAtUnix = static_cast<int>(NowUnixSeconds());
    pending.dueAtUnix = pending.startedAtUnix + std::max(1, rc.delaySeconds);
    pending.dayKey = dayKey;
    pending.itemClass = itemClass;
    pending.itemLabel = itemLabel;
    rescuePending_[steamId] = pending;

    log::Info("Revive: {} ({}) requested a rescue -- state={} ({}), item='{}' x{} (in the owner's HAND), "
              "delay={}s, quota {}/{} (nothing is consumed until the rescue is VERIFIED)",
              steamId, player.name, revive::StateName(state), evidence, itemClass, rc.itemCount,
              rc.delaySeconds, usedToday, rc.dailyLimit);

    if (message != nullptr) {
        *message = std::format("宠物正在赶来救你({} 秒)。成功后才会从你手里拿走那根 {};今天还能救 {} 次。",
                               std::max(1, rc.delaySeconds), itemLabel,
                               quota.remaining >= revive::kUnlimitedRemaining ? 0 : quota.remaining);
    }
    return true;
}

void PetManager::TickRescue() {
    if (rescuePending_.empty()) return;  // 空转就是一次 empty 判断

    const auto& rc = config::Get().revive;
    const int64_t now = NowUnixSeconds();

    for (auto it = rescuePending_.begin(); it != rescuePending_.end();) {
        revive::Pending& pending = it->second;
        const std::string steamId = it->first;

        // 每个 tick 都重新取一次玩家：救援的第二步（动作）必须在**有 controller 的对象**上做，
        // 而延迟期间那个玩家可能重连（于是 controller 换了）。
        const game::PlayerRef player = game::FindPlayerBySteamId(steamId);
        const bool controllerPresent = revive::OwnerPresent(player);
        const bool petPresent = revive::PetPresentFor(steamId);
        // 针还在他手里吗。**每个 tick 重新看一眼**（只读）：延迟期间他可能把针收起来、
        // 换成别的东西、或者干脆被人救了 —— 那都要在这一步取消，而不是白救一次。
        const bool stillHasItem = revive::FindReviveItemClass(player, rc.itemClassHint).size() > 0;

        // 判死判活的观测要 controller 在才做得了 —— 不在就交给 DecidePhase 的 AbortGone。
        std::string evidence;
        const revive::State state =
            controllerPresent ? revive::Classify(revive::ObserveOwner(player, &evidence))
                              : revive::State::Unknown;

        const revive::Phase phase =
            revive::DecidePhase(pending, now, state, controllerPresent, petPresent, stillHasItem);

        if (phase == revive::Phase::Wait) continue;

        if (phase != revive::Phase::Execute) {
            // 取消：**什么都没扣**（取针只发生在下面 Execute 成功之后），所以取消是免费的。
            const std::string why = revive::PhaseMessage(phase, pending, rc.itemCount);
            log::Info("Revive: {} rescue cancelled -- {} (phase={}, state={}, hand={}, pet={})",
                      steamId, why, revive::PhaseName(phase), revive::StateName(state),
                      stillHasItem ? "still holding the needle" : "no needle in hand",
                      petPresent ? "yes" : "no");
            if (controllerPresent) game::SendMessage(player, "『宠物复活』" + why);
            it = rescuePending_.erase(it);
            continue;
        }

        // --- 3. 动作 -----------------------------------------------------------
        std::string method;
        const bool acted = revive::AttemptRescue(player, &method);

        // --- 3b. 自开接口：引擎的入口不行，就走 SCUM 自己的管理指令 --------------
        //
        // 需求的原话："没有正常入口或者走正常入口效果不好直接自开接口不走官方的接口。"
        //
        // 上面那一趟试的是引擎的 UFunction（`Prisoner::Revive` 之类）。它可能不存在、
        // 也可能存在而**什么都不做** —— 后者在 `AttemptRescue` 的注释里写明了是已知行为。
        // 所以这里补一条完全不依赖那些入口的路：用 SCUM 自己的管理指令去把"昏迷"这个身体
        // 效果摘掉。这些指令是游戏自带资产（本地 pak 普查确认存在）：
        //
        //     /Game/ConZ_Files/AdminCommands/Developer/Prisoner/RemoveBodyEffect
        //     /Game/ConZ_Files/AdminCommands/Developer/Prisoner/ListBodyEffects
        //
        // 走的是和"加载宠物类别"**同一条**已验证的通道（玩家 RPC 上的
        // Chat_Server_ProcessAdminCommand），所以不需要任何引擎函数存在。
        //
        // 语法（参数顺序/写法）不猜到底：先发一条只读的 `ListBodyEffects`，把 SCUM 的用法
        // 提示或拒绝理由逼出来；再发 `RemoveBodyEffect`。游戏用聊天回答，而那条回答现在会被
        // `GAME-CHAT` 记进日志 —— 因此下一次测试的日志会直接告诉我正确的写法，而不是靠猜。
        if (controllerPresent) {
            const std::string who = !player.name.empty() ? player.name : steamId;
            auto deadline = rescueAdminDeadlineMs_.find(steamId);
            if (deadline == rescueAdminDeadlineMs_.end()) {
                // 只发一次：宽限窗口以"第一次发出"为准，避免每个 tick 重发。
                if (!rescueAdminProbeSent_) {
                    rescueAdminProbeSent_ = true;
                    SendAdminCommand(player, std::format("ListBodyEffects {}", who),
                                     "revive: find out what body effects the prisoner has");
                }
                SendAdminCommand(player, std::format("RemoveBodyEffect {} Unconsciousness", who),
                                 "revive: remove the unconsciousness body effect (own interface)");
                rescueAdminDeadlineMs_[steamId] = now + kRescueAdminGraceMs;
                log::Info("Revive: {} -- the engine entry point did not verify (method='{}'); SCUM's own admin "
                          "commands were issued instead. Verification continues for {} ms because a chat "
                          "command is handled a few frames later, not synchronously.",
                          steamId, method, kRescueAdminGraceMs);
            }
        }

        // --- 4. 验证 -----------------------------------------------------------
        // **重新观测**，而且是动作之后的那一次。判据是"状态真的从死/昏变成了活"，
        // 不是"函数返回了 true" —— 后者在这个引擎上完全可能什么都不做。
        //
        // 注意：管理指令那一条路是**异步**的（SCUM 处理它要花一帧或几帧），所以这次的观测
        // 很可能还看不到效果。因此它失败时不再立刻宣布"救援失败"，而是留给下一个 tick 再观测
        // 一次 —— 见下面的 rescueAdminGraceUntilMs_。
        std::string afterEvidence;
        const revive::Observation after = revive::ObserveOwner(player, &afterEvidence);
        const bool revived = revive::RescueSucceeded(state, after);

        if (!revived) {
            // 自开接口那条路是异步的：宽限内先不下结论。
            const auto deadline = rescueAdminDeadlineMs_.find(steamId);
            if (deadline != rescueAdminDeadlineMs_.end() && now < deadline->second) {
                log::Info("Revive: {} still reads as {} {} ms after SCUM's admin command was issued -- waiting out "
                          "the rest of the {} ms window before concluding anything (nothing consumed)",
                          steamId, revive::StateName(revive::Classify(after)),
                          deadline->second - now, kRescueAdminGraceMs);
                ++it;
                continue;
            }

            log::Error("Revive: {} rescue FAILED -- acted={} method='{}', before={}, after={} ({}); admin path "
                       "was {}; **nothing was consumed** (the needle is still in the owner's hand)",
                       steamId, acted ? "yes" : "no", method, revive::StateName(state),
                       revive::StateName(revive::Classify(after)), afterEvidence,
                       deadline != rescueAdminDeadlineMs_.end() ? "used and did not take effect" : "not used");
            rescueAdminDeadlineMs_.erase(steamId);
            // 给玩家的这句话必须和日志一致，否则又是一次"日志说是 A、屏幕上说是 B"。
            // `no-pawn` 是我方找不到可调用的角色实体（和"这个 build 没有复活函数"完全不同），
            // 说清楚，别让人以为要换入口。
            const std::string tried = method.empty() ? std::string("无可用的复活函数")
                                     : method == "no-pawn"
                                         ? std::string("你的角色实体现在取不到(可能正在重生流程里),"
                                                       "没有任何函数可以调用")
                                         : method;
            game::SendMessage(player,
                              std::format("『宠物复活』救援没能成功(试过的方法: {})。**没有扣任何物品**;"
                                          "你手里那根 {} 还在。请把这个情况告诉管理员。",
                                          tried, pending.itemLabel));
            it = rescuePending_.erase(it);
            continue;
        }

        // --- 5. 从手里取针 + 记额度（都只在验证成功之后）-------------------------
        //
        // 顺序是**先救后取**，与回滚前一致（原来是"先救后从口袋里扣"）。这个方向是刻意的：
        // 取针失败最坏是"这一次白救"（对玩家有利，而且有每日上限兜着），而先取针后救一旦
        // 救援失败就是"针没了人还躺着"（对玩家不利、而且不可逆）。
        std::string consumeError;
        const bool consumed = game::ConsumeHeldItem(player, pending.itemClass, std::max(1, rc.itemCount),
                                                    &consumeError);
        if (!consumed) {
            // 人已经活了，但针没取成（例如延迟期间他自己把针收起来了、换手了、或者掉落入口
            // 在这台 build 上没生效）。方向与上面同一条：**救人优先**，救援已经成功就不能反悔；
            // 这里如实记 Error 让运营知道这一次没取到，而不是把人再弄死一次。
            log::Error("Revive: {} WAS revived but the needle could not be taken out of the owner's hand ({}) -- "
                       "the rescue stands, nothing was consumed; check the log",
                       steamId, consumeError);
        } else {
            store::Get().SetRescueUsedToday(steamId, pending.dayKey,
                                            store::Get().GetRescueUsedToday(steamId, pending.dayKey) + 1);
            store::Flush();  // 额度必须落盘：不落盘就是"重启就能多复活一次"
        }

        const int usedAfter = store::Get().GetRescueUsedToday(steamId, pending.dayKey);
        rescueAdminDeadlineMs_.erase(steamId);
        log::Info("Revive: {} revived successfully (method='{}', before={}, after={}) -- took {} from the owner's "
                  "hand (verified BEFORE taking); today {}/{}",
                  steamId, method, revive::StateName(state), revive::StateName(revive::Classify(after)),
                  pending.itemLabel, usedAfter, rc.dailyLimit);
        game::SendMessage(player,
                          std::format("『宠物复活』宠物用你手里那根 {} 把你救了回来。今天已用 {}/{}。",
                                      pending.itemLabel, usedAfter, rc.dailyLimit));
        it = rescuePending_.erase(it);
    }
}

bool PetManager::Describe(const game::PlayerRef& player, std::string* message) {
    if (player.steamId.empty()) {
        if (message != nullptr) *message = "无法识别你的身份。";
        return false;
    }

    store::PetRecord record;
    const bool owned = store::Get().TryGet(player.steamId, record) && record.owned;
    const int level = owned ? std::clamp(record.level, 1, MaxLevel()) : 1;

    const auto it = pets_.find(player.steamId);
    const bool summoned = it != pets_.end() && it->second.actor != nullptr;

    std::string text = std::format("宠物等级 {} / {}  状态: {}{}", level, MaxLevel(),
                                   summoned ? "已召唤" : "未召唤",
                                   owned ? "" : "  (你还没有宠物权限)");
    // 战斗模式也在这一行里：玩家问"我的宠物现在什么状态"，模式是答案的一部分。
    text += std::format("  模式: {}", mode::DisplayName(mode::ParseOr(record.combatMode, mode::kDefaultMode)));
    if (summoned && it->second.weapon != nullptr) text += std::format("  手持: {}", it->second.weaponClass);

    if (message != nullptr) *message = std::move(text);
    return true;
}

bool PetManager::AuditAppearance(const game::PlayerRef& player, std::string* message) {
    if (player.steamId.empty()) {
        if (message != nullptr) *message = "无法识别你的身份。";
        return false;
    }

    const auto it = pets_.find(player.steamId);
    if (it == pets_.end() || it->second.actor == nullptr || !ue4::IsValidObject(it->second.actor)) {
        if (message != nullptr) *message = "你当前没有已召唤的宠物。先 #宠物,再执行本指令。";
        return false;
    }

    void* actor = it->second.actor;
    log::Info("=== APPEARANCE AUDIT requested by {} for pet {} ===", player.steamId,
              ue4::FullNameOf(actor));

    // The overlapping-model question, asked with numbers.
    //
    // The audit already proved the pet carries exactly ONE character mesh on the server
    // (RootMeshV3, the male prisoner body) plus the rifle component, so the second figure
    // the operator sees is not a second mesh on the pawn. SCUM's own body system has a
    // switch for which body model a character shows -- `_bodyMeshIndex` -- and the pawn dump
    // has been printing it as `<null>` all along because it is an integer, not an object, so
    // it was read by the wrong accessor. Reading it as an int, on the pet and on the owner
    // side by side, is what says whether the pet is showing a body the player's client
    // disagrees with.
    for (const auto& [label, subject] : {std::pair{"pet", actor},
                                         std::pair{"owner", player.pawn}}) {
        if (subject == nullptr || !ue4::IsValidObject(subject)) {
            log::Info("BODY-MESH {}: <none>", label);
            continue;
        }
        const int32_t offset = FindPropertyOffsetOn(subject, "_bodyMeshIndex");
        if (offset < 0) {
            log::Info("BODY-MESH {}: no '_bodyMeshIndex' property", label);
            continue;
        }
        const auto address = reinterpret_cast<uintptr_t>(subject) + static_cast<uintptr_t>(offset);
        log::Info("BODY-MESH {}: '_bodyMeshIndex' = {} (int32 at 0x{:X}); also byte={} short={}", label,
                  ue4::ReadAt<int32_t>(address, -1), offset, ue4::ReadAt<uint8_t>(address, 0),
                  ue4::ReadAt<int16_t>(address, 0));
    }

    LogAppearance(actor);
    LogComponents(actor);
    LogOverlappingPawns(actor);
    LogItemFields(actor);

    if (message != nullptr) {
        *message = "已把宠物身上的网格、组件、挂接子对象清单写入服务端日志。";
    }
    return true;
}

bool PetManager::Grant(const std::string& steamId, std::string* message) {
    if (steamId.empty()) {
        if (message != nullptr) *message = "用法: #赠送宠物 <steamid>";
        return false;
    }

    store::Get().Ensure(steamId);
    store::Get().SetOwned(steamId, true);
    store::Get().Save();

    log::Info("Pet granted to {}", steamId);
    if (message != nullptr) *message = std::format("已为 {} 开通宠物。", steamId);
    return true;
}

bool PetManager::Revoke(const std::string& steamId, std::string* message) {
    if (steamId.empty()) {
        if (message != nullptr) *message = "用法: #移除宠物 <steamid>";
        return false;
    }

    const auto it = pets_.find(steamId);
    if (it != pets_.end()) {
        Despawn(it->second, "access revoked");
        pets_.erase(it);
    }
    store::Get().SetOwned(steamId, false);
    store::Get().Save();

    log::Info("Pet revoked from {}", steamId);
    if (message != nullptr) *message = std::format("已移除 {} 的宠物。", steamId);
    return true;
}

bool PetManager::ForceLevel(const std::string& steamId, int level, std::string* message) {
    if (steamId.empty() || !IsValidLevel(level)) {
        if (message != nullptr) *message = std::format("用法: #设置宠物等级 <steamid> <1-{}>", MaxLevel());
        return false;
    }

    store::Get().Ensure(steamId);
    store::Get().SetLevel(steamId, level);
    store::Get().Save();

    const auto it = pets_.find(steamId);
    if (it != pets_.end()) {
        it->second.level = level;
        ApplyLevel(it->second);
    }

    log::Info("Pet level for {} forced to {}", steamId, level);
    if (message != nullptr) *message = std::format("已将 {} 的宠物等级设为 {}。", steamId, level);
    return true;
}

bool PetManager::Reload(std::string* message) {
    // Re-reads PetMod.json from disk and rebuilds the class table.
    if (!config::Initialize()) {
        if (message != nullptr) *message = "重新读取配置失败,请看服务端日志。";
        return false;
    }

    // Forced: #重载宠物配置 must re-resolve the class table AND Pet.AnimClassOverride
    // straight away. Going through the throttled path meant a reload issued within
    // five seconds of an automatic nudge did nothing at all, so a changed animation
    // setting appeared not to work.
    ::pet::pet::RequestClassSearch({}, /*force=*/true);
    store::Get().Save();

    log::Info("Configuration reloaded on request");
    if (message != nullptr) *message = "配置已重新读取。";
    return true;
}
void PetManager::Despawn(PetInstance& instance, const char* reason) {
    // 宠物要走了。回滚之后它身上**没有**"背着的背包/箱子"这回事了（那一整块已经删掉），
    // 所以这里不再需要"先把容器放下来"那一步 —— 剩下的两件挂件（武器副本、皮肤）各自
    // 在自己的函数里收干净。
    ReturnWeaponNearby(instance, reason);
    // The cosmetic skin goes with the pet on every path, exactly like the weapon above,
    // and it goes FIRST: the park-as-keeper branch below returns early, and a parked pet
    // must not leave a custom body standing in the world.
    DestroySkinAttachment(instance, reason != nullptr ? reason : "despawned");
    // The cosmetic skin goes with the pet on every path, exactly like the weapon above,
    // and it goes FIRST: the park-as-keeper branch below returns early, and a parked pet
    // must not leave a custom body standing in the world.
    DestroySkinAttachment(instance, reason != nullptr ? reason : "despawned");

    // The pet is PARKED, not destroyed, while there is no keeper yet.
    //
    // It is the only live instance of the pet blueprint in the world, so destroying it lets
    // the GC collect the class -- every summon after that then needs a full reload, which is
    // the "stuck parsing" that kept coming back after #解散宠物 and after a relog. This is the
    // same trick the logout path used, moved into Despawn so EVERY way a pet can go away is
    // covered: dismiss, logout, re-summon, and the tick noticing the pet died.
    //
    // Parked means perception off, tick off, invisible, and moved far outside the play area.
    // The player sees their pet disappear exactly as an auto-dismiss should look, while the
    // class keeps a live reference for as long as the server runs.
    if ((keeperActor_ == nullptr || !ue4::IsValidObject(keeperActor_)) && instance.actor != nullptr &&
        ue4::IsValidObject(instance.actor)) {
        void* parked = instance.actor;
        instance.actor = nullptr;
        instance.aiController = nullptr;
        instance.target = nullptr;
        instance.overriddenTarget = nullptr;
        ApplyInert(parked);
        keeperActor_ = parked;
        log::Info("Pet {}: parked as the class keeper ({}); the blueprint stays loaded",
                  instance.steamId, reason != nullptr ? reason : "no reason");
        PublishLivePets();
        return;
    }

    if (instance.actor != nullptr) {
        log::Info("Pet {}: despawning ({})", instance.steamId, reason != nullptr ? reason : "unspecified");

        // The pet is neutralised BEFORE the destroy attempt, and again after it if
        // the destroy did not take. A bare C++ class such as /Script/SCUM.NPCGuard
        // has no K2_DestroyActor to call, so the actor survived and kept attacking
        // its owner forever -- that is exactly how a "despawned" pet earlier in
        // this session carried on biting.
        NeutralizePerception(instance);
        ApplyTargetOverride(instance, nullptr);

        game::DestroyActor(instance.actor);

        if (ue4::IsValidObject(instance.actor)) {
            log::Error("Pet {}: actor {} survived DestroyActor and is still alive; it has been neutralised "
                       "(senses off, target cleared) but will remain in the world",
                       instance.steamId, ue4::FullNameOf(instance.actor));
            // Give up the slot so a fresh summon is not blocked by a pet that
            // cannot be removed.
            instance.actor = nullptr;
            instance.aiController = nullptr;
            instance.target = nullptr;
            instance.targetAcquiredMs = 0;
            instance.perception = nullptr;
            instance.sensesDisabled = false;
            instance.overriddenTarget = nullptr;
            return;
        }
    }

    instance.actor = nullptr;
    instance.aiController = nullptr;
    instance.target = nullptr;
    instance.targetAcquiredMs = 0;
    instance.perception = nullptr;
    instance.sensesDisabled = false;
    instance.overriddenTarget = nullptr;
}

bool PetManager::FixFollow(const game::PlayerRef& player, std::string* message) {
    const auto fail = [&](std::string text) {
        if (message != nullptr) *message = std::move(text);
        return false;
    };

    if (player.steamId.empty()) return fail("无法识别你的身份。");

    const auto it = pets_.find(player.steamId);
    if (it == pets_.end() || it->second.actor == nullptr) return fail("你当前没有召唤宠物。");

    PetInstance& instance = it->second;

    // Drop everything that could be holding it in place, then put it back on the
    // leash. Forgetting the target, releasing the AI override and cancelling the
    // movement order covers the three ways a pet ends up standing still.
    instance.target = nullptr;
    instance.targetAcquiredMs = 0;
    instance.overriddenTarget = nullptr;
    instance.lastAttackMs = 0;
    ApplyTargetOverride(instance, nullptr);
    game::ClearActorFocus(instance.aiController);
    game::StopMovement(instance.aiController);

    void* anchor = player.pawn != nullptr ? player.pawn : player.controller;
    RecallNearOwner(instance, game::GetActorLocation(anchor));

    log::Info("Pet {}: follow reset on request", player.steamId);
    if (message != nullptr) *message = "已重置宠物跟随,并把它召回你身边。";
    return true;
}

namespace {

// Name-based object-property read, walking the SuperStruct chain the same way
// the rest of the mod does. Used instead of a hardcoded offset because SCUM's
// item-in-hands field is engine-side data (Prisoner::_itemInHands) and a single
// walk is cheaper than being wrong after a game update.
void* ReadObjectProperty(void* object, std::string_view name) {
    if (object == nullptr) return nullptr;

    const ue4::Layout& layout = ue4::Get().layout;
    const ue4::PropertyLayout& props = ue4::Properties();

    int depth = 0;
    for (void* cls = ue4::ClassOf(object); cls != nullptr && depth < 32; ++depth) {
        void* property =
            ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cls) + layout.ustructChildProperties, nullptr);
        for (int guard = 0; property != nullptr && guard < 4096; ++guard) {
            const std::string text = ue4::NameToString(ue4::ReadAt<ue4::FName>(
                reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.fieldName)));
            if (text == name) {
                const int32_t offset = ue4::ReadAt<int32_t>(
                    reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyOffset), -1);
                if (offset < 0 || offset > 0x4000) return nullptr;
                return ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(object) + static_cast<uintptr_t>(offset),
                                         nullptr);
            }
            property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
        }

        void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cls) + layout.ustructSuper, nullptr);
        if (next == cls) break;
        cls = next;
    }
    return nullptr;
}

// Finds a property's byte offset on an object, walking the SuperStruct chain the same way
// ReadObjectProperty does. Returns -1 when there is no such property.
int32_t FindPropertyOffsetOn(void* object, std::string_view name) {
    if (object == nullptr) return -1;

    const ue4::Layout& layout = ue4::Get().layout;
    const ue4::PropertyLayout& props = ue4::Properties();

    int depth = 0;
    for (void* cls = ue4::ClassOf(object); cls != nullptr && depth < 32; ++depth) {
        void* property =
            ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cls) + layout.ustructChildProperties, nullptr);
        for (int guard = 0; property != nullptr && guard < 4096; ++guard) {
            const std::string text = ue4::NameToString(ue4::ReadAt<ue4::FName>(
                reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.fieldName)));
            if (text == name) {
                return ue4::ReadAt<int32_t>(
                    reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyOffset), -1);
            }
            property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
        }
        void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cls) + layout.ustructSuper, nullptr);
        if (next == cls) break;
        cls = next;
    }
    return -1;
}

std::string ShortObjectName(void* object) {
    if (object == nullptr) return "<null>";
    return ShortClassName(ue4::NameToString(ue4::ReadAt<ue4::FName>(
        reinterpret_cast<uintptr_t>(object) + ue4::Get().layout.uobjectName)));
}

}  // namespace

bool PetManager::GiveWeapon(const game::PlayerRef& player, std::string* message) {
    const auto fail = [&](std::string text) {
        if (message != nullptr) *message = std::move(text);
        return false;
    };

    if (player.steamId.empty()) return fail("无法识别你的身份。");

    const auto it = pets_.find(player.steamId);
    if (it == pets_.end() || it->second.actor == nullptr) return fail("你当前没有召唤宠物。");
    PetInstance& instance = it->second;

    if (player.pawn == nullptr) return fail("无法定位你的角色,请稍后再试。");

    void* held = game::CallReturnObject(player.pawn, "GetItemInHands");
    if (held == nullptr) held = ReadObjectProperty(player.pawn, "_itemInHands");
    if (held == nullptr) return fail("请先手持一件近战武器,再输入 #宠物武器。");

    void* itemClass = ue4::ClassOf(held);
    if (itemClass == nullptr) return fail("无法读取该武器的类型。");
    const std::string className = ShortObjectName(itemClass);

    // Replace whatever is already in the pet's hand. The old copy goes through
    // ReturnWeaponNearby so it is destroyed with verification and retried if it survives.
    if (instance.weapon != nullptr) {
        ReturnWeaponNearby(instance, "replaced");
    }

    // The pet's weapon is a COPY, and the owner's original is consumed below.
    //
    // Copying rather than re-parenting the real actor is deliberate: the item belongs to
    // the player's inventory, so the game's own weapon station snaps it straight back to
    // them -- the log once read "moved from the owner's hands to the pet" while the pet
    // visibly held nothing.
    void* weapon = SpawnPetActor(player.pawn, itemClass, game::GetActorLocation(instance.actor), 1.0);
    if (weapon == nullptr) return fail(std::format("无法生成武器 '{}'。", className));

    // Owned by the pet, so the nearby-items list leaves it alone.
    //
    // The copy is a real item actor, which is why it appeared in the player's pick-up list
    // and could be taken -- and a taken copy is a second katana on top of the owner's own.
    // Giving it an owner makes it the pet's item rather than loose loot, which is the closest
    // thing to "not pickable" that a spawned item can be. The watchdog still destroys it the
    // moment it leaves the pet's hand, so a pick-up that slips through is still reclaimed.
    if (void* setOwner = ue4::FindFunctionOnObject(weapon, "SetOwner")) {
        ue4::Params ownerParams(setOwner);
        if (ownerParams.Valid()) {
            for (const std::string& name : ownerParams.ParameterNames()) {
                if (name == "ReturnValue") continue;
                if (ownerParams.SetObject(name, instance.actor)) break;
            }
            ue4::Invoke(weapon, setOwner, ownerParams);
            log::Info("Pet {}: weapon copy given the pet as its owner so it is not loot", player.steamId);
        }
    }

    // A loose item actor would fall, collide and possibly self-destruct; collision off keeps
    // it purely cosmetic until it is attached.
    if (void* noCollision = ue4::FindFunctionOnObject(weapon, "SetActorEnableCollision")) {
        ue4::Params params(noCollision);
        if (params.Valid()) {
            for (const std::string& name : params.ParameterNames()) {
                if (name == "ReturnValue") continue;
                if (params.SetBool(name, false)) break;
            }
            ue4::Invoke(weapon, noCollision, params);
        }
    }

    void* petMesh = game::CallReturnObject(instance.actor, "GetMesh");
    if (petMesh == nullptr) petMesh = ReadObjectProperty(instance.actor, "Mesh");
    if (petMesh == nullptr) petMesh = ReadObjectProperty(instance.actor, "CharacterMesh0");
    if (petMesh == nullptr) {
        game::DestroyActor(weapon);
        return fail("无法取得宠物的骨骼网格,武器无法装备。");
    }

    if (!game::AttachToSocket(weapon, petMesh, "hand_r_Socket")) {
        game::DestroyActor(weapon);
        return fail("宠物身上没有 hand_r_Socket,装备失败。");
    }

    instance.weapon = weapon;
    instance.weaponClass = className;
    instance.weaponItemClass = itemClass;
    // Fresh copy: clear the "it is gone" bookkeeping so a previous loss cannot make the next
    // tick report a weapon that is standing in the pet's hand right now.
    instance.weaponLostMs = 0;
    instance.weaponDriftSinceMs = 0;

    // The owner's weapon is NOT touched. At all.
    //
    // Every duplication this command has ever produced traces back to touching it. Trying to
    // take it means RemoveItemFromHands, which HOLSTERS it -- and SCUM keeps a save record of
    // that holster slot. Destroying the world actor does not clear that record, so the game
    // rebuilds the katana on the next login, on top of whatever else the mod had already
    // spawned. Three katanas from one, twice.
    //
    // So the player keeps their weapon and the pet gets a purely cosmetic copy. Nothing of
    // theirs is removed, destroyed, holstered or re-created -- there is no record for the
    // game to rebuild, and therefore nothing that can multiply. The copy is destroyed on
    // every path that removes the pet, with verification and retries, and a watchdog removes
    // it if it ever leaves the pet's hand.
    // The owner's weapon is not touched in any way: not consumed, not holstered, not
    // dropped.
    //
    // Three designs were tried here and all three duplicated. Consuming it holsters the
    // weapon into a slot SCUM persists, and the game rebuilds it on the next login.
    // Dropping it avoids the holster record but the drop needs the engine to hand back the
    // fallen actor, and when it does not the mod is left guessing. Moving the real actor to
    // the pet fails too: ownership stays with the player, so the game snaps it back.
    //
    // Leaving the owner's item completely alone is the only version with nothing to go
    // wrong. The pet holds a purely cosmetic copy; that copy is destroyed on every path
    // that removes the pet, with verification and retries, and a watchdog removes it if it
    // ever leaves the pet's hand. One item exists before, one item exists after.
    //
    // 2026-09-22 回滚：这里原来还有 `pendingConsume` / `pendingConsumeTicks` 两个字段
    // （"几 tick 之后销毁主人那把原件"的遗留路），而它们在这之前就已经被显式置空、
    // 不再有任何用途了。字段随"装备交付真转移"那一整套一起删除。
    log::Info("Pet {}: '{}' copy attached to the pet (the owner's own weapon is untouched)",
              player.steamId, className);

    if (message != nullptr) *message = std::format("宠物已手持 '{}'(外观,你自己的武器保留)。", className);
    return true;
}
void* PetManager::SpawnCarriedItem(void* worldContext, void* itemClass, const FVectorD& location) const {
    // 生成尺度 1.0：这是一件物品，不是按等级缩放的宠物。走的就是宠物武器那条路径
    // （SpawnPetActor -> BeginDeferredActorSpawnFromClass + FinishSpawningActor），
    // 用的是全局碰撞覆盖 "AlwaysSpawn"，所以它一定会出现在世界坐标上而不是卡进地面。
    return SpawnPetActor(worldContext, itemClass, location, 1.0);
}

void PetManager::PublishLivePets() {
    std::vector<void*> live;
    live.reserve(pets_.size());
    for (const auto& [steamId, instance] : pets_) {
        if (instance.actor != nullptr) live.push_back(instance.actor);
    }
    // The class keeper is not a gameplay pet, but it must never be swept away as a
    // stray either -- it is the only thing keeping the pet class out of the GC.
    if (keeperActor_ != nullptr) live.push_back(keeperActor_);
    std::scoped_lock lock(livePetsMutex_);
    livePets_ = std::move(live);
}

bool PetManager::IsLivePet(void* actor) const {
    if (actor == nullptr) return false;
    std::scoped_lock lock(livePetsMutex_);
    return std::find(livePets_.begin(), livePets_.end(), actor) != livePets_.end();
}

void PetManager::PublishChatChannels() {
    // Worker thread. Collects every PlayerRpcChannel so a login can use one immediately.
    //
    // ResolveChannel() tried to reach the channel through guessed getter names and returned
    // null on this server, which is why the mod could only act after a player had spoken.
    // RCON shops manage it at login, so it is clearly possible -- the trick is not to guess
    // but to look: the channel objects are ordinary UObjects sitting in the object array.
    const std::vector<void*> found = ue4::FindAllOfClass("PlayerRpcChannel", 32);
    std::scoped_lock lock(chatChannelsMutex_);
    chatChannels_ = found;
}

void* PetManager::ChannelForController(void* controller) const {
    // Game thread. Matches a channel to its controller by the Outer chain.
    if (controller == nullptr) return nullptr;

    std::scoped_lock lock(chatChannelsMutex_);
    for (void* channel : chatChannels_) {
        if (channel == nullptr || !ue4::IsValidObject(channel)) continue;
        // A channel's Outer is the controller (or the player state hanging off it).
        for (void* cursor = ue4::OuterOf(channel); cursor != nullptr; cursor = ue4::OuterOf(cursor)) {
            if (cursor == controller) return channel;
        }
    }
    return nullptr;
}

void PetManager::OnPlayerLoggedInEarly(void* controller) {
    // The point of all of the above: start the blueprint load the moment the player is in,
    // without waiting for them to say anything. Everything the load needs -- the channel to
    // issue the admin command through -- is now available at login.
    if (controller == nullptr || configuredClassResolved_) return;

    void* channel = ChannelForController(controller);
    if (channel == nullptr) {
        log::Info("Early load: no PlayerRpcChannel matched this login yet; will start on first chat");
        return;
    }

    game::PlayerRef player;
    player.controller = controller;
    player.channel = channel;
    player.pawn = game::GetPawnOf(controller);
    game::ResolveIdentity(player);

    log::Info("Early load: channel found at login, starting the blueprint load now");
    PreludeClassLoad(player);
}
void PetManager::PreludeClassLoad(const game::PlayerRef& player) {
    // Starts loading the pet class the moment the player says ANYTHING, not when they
    // finally ask for a pet.
    //
    // It cannot start at login: the loader command is issued through the player's RPC
    // channel, and at login that object is not known yet -- the mod logged "no channel on
    // this player yet" every time. The first chat message of any kind is the earliest
    // moment the channel exists, so that is when the work begins. A player who walks
    // around for a minute before typing #宠物 then finds the class already loaded.
    if (configuredClassResolved_) return;
    IssueLoaderCommandOnce(player);
    ::pet::pet::RequestClassSearch();
}
void PetManager::IssueLoaderCleanup(const game::PlayerRef& player) {
    // Deletes the loader zombie once the class is safely held by the mod's own keeper.
    //
    // Order matters and is the whole point: the keeper is spawned first (EnsureClassKeeper
    // runs after a successful summon), so when DestroyZombiesWithinRadius removes the
    // loader zombie the class still has a live reference. Cleaning up without that would
    // free the class and break the next summon -- the exact loop this area kept falling
    // into.
    // DISABLED. Deleting the loader zombie is what broke the SECOND server start.
    //
    // That zombie is the world's only saved reference to the pet class: SCUM persists it,
    // so on the next boot an instance already exists, the class counts as loaded, and
    // summoning works immediately. Destroying it left the next process with no instance
    // at all, so the class had to be loaded from scratch through a path that is not
    // reliable -- which is exactly the "stuck parsing" the second restart showed. The
    // zombie now stays where it is: far outside the play area, invisible in practice,
    // and doing the one job that makes the next restart instant.
    (void)player;
    return;

    // Kept for reference: the cleanup was only ever cosmetic.
    if (loaderCleanupIssued_ || !loaderCommandIssued_) return;

    // The keeper must already be holding the class. Issuing this as soon as the class
    // merely RESOLVES was a mistake: resolution happens before the worker pass that
    // adopts the zombie, so the cleanup deleted the class's only reference and every
    // later summon failed forever. Deleting the zombie is only safe once something else
    // is holding on to the class.
    if (keeperActor_ == nullptr || !ue4::IsValidObject(keeperActor_)) {
        log::Info("Loader cleanup: deferred -- the class keeper is not in place yet");
        return;
    }
    if (player.channel == nullptr) return;

    void* function = ue4::FindFunctionOnObject(player.channel, "Chat_Server_ProcessAdminCommand");
    if (function == nullptr) return;

    ue4::Params params(function);
    if (!params.Valid()) return;

    std::string inputName;
    for (const std::string& name : params.ParameterNames()) {
        if (name == "ReturnValue") continue;
        inputName = name;
        break;
    }
    if (inputName.empty() || !params.SetString(inputName, std::string(kPetCleanupCommand))) return;

    loaderCleanupIssued_ = true;
    log::Info("Loader cleanup: issuing '{}' to remove the loader zombie", kPetCleanupCommand);
    ue4::Invoke(player.channel, function, params);
}
void PetManager::ScanNewObjectsForKeeper() {
    // Game thread, and cheap by construction: only the objects appended since the loader command
    // was issued are examined, so this can run every tick without touching the server's frame
    // time. This is what turns a 25-second wait into a couple of seconds -- the zombie is spotted
    // the moment it appears instead of at the end of the next full sweep.
    if (loaderScanFromIndex_ <= 0) return;
    if (keeperActor_ != nullptr && ue4::IsValidObject(keeperActor_)) return;

    const int32_t count = ue4::ObjectCount();
    if (count <= loaderScanFromIndex_) return;

    const std::string path = config::Get().pet.petClassPath;
    const size_t dot = path.rfind('.');
    const std::string wanted = dot == std::string::npos ? path : path.substr(dot + 1);
    if (wanted.empty()) return;

    const int32_t limit = std::min(count, loaderScanFromIndex_ + 20000);
    for (int32_t index = loaderScanFromIndex_; index < limit; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr) continue;
        const std::string name = ue4::NameToString(ue4::NameOf(object));
        if (name.rfind(wanted, 0) != 0) continue;
        if (ue4::ObjectIsA(object, "Class")) continue;

        log::Info("Loader zombie found in the newly created objects: '{}' (index {})", name, index);
        {
            std::scoped_lock lock(livePetsMutex_);
            pendingKeeperCandidates_.push_back(object);
        }
        loaderScanFromIndex_ = 0;
        return;
    }

    // Nothing yet; keep looking at the tail as it grows.
    if (limit == count) loaderScanFromIndex_ = count;
}
void PetManager::SettlePendingSummon() {
    // Game thread. Finishes a summon that was refused only because the pet class had
    // not finished loading, so one #宠物 is enough.
    if (pendingSummonSteamId.empty()) return;
    if (NowMs() < pendingSummonNextTryMs) return;

    const bool expired = NowMs() - pendingSummonAtMs > 60000;

    // "Ready" means the KEEPER exists -- not that the class table looks right.
    //
    // This was the gap that made the wait so long. The keeper is adopted a couple of seconds
    // after the zombie spawns, and Summon is what corrects the class table from it. But the
    // player only types #宠物 once, so Summon stops being called and nothing ever told this
    // loop that the class had arrived -- it sat waiting for a later scan to resolve the class
    // by NAME, which is precisely the lookup that is unreliable here. The keeper being present
    // is proof enough, because Summon takes the class straight from it.
    bool resolved = keeperActor_ != nullptr && ue4::IsValidObject(keeperActor_);
    if (!resolved && !petClassesByTier_.empty() && petClassesByTier_.begin()->second != nullptr) {
        resolved = SameClassName(ue4::NameToString(ue4::NameOf(petClassesByTier_.begin()->second)),
                                 ShortClassName(config::Get().pet.petClassPath));
    }
    if (!resolved && !expired) {
        // Keep the pipeline moving without the player having to type again.
        //
        // The wait is: SCUM spawns the zombie, then a worker pass scans the object array
        // (~8 s) and the class table is rebuilt. Nothing used to drive that except the
        // player pressing #宠物 again, which both felt like "stuck loading" and tripped
        // the loader rate limit. The mod now nudges it itself, every few seconds.
        if (NowMs() - lastPendingNudgeMs_ > 5000) {
            lastPendingNudgeMs_ = NowMs();
            ::pet::pet::RequestClassSearch();
            log::Info("Pending summon: still waiting for the class; asking for another scan");
        }
        return;
    }

    const std::string steamId = pendingSummonSteamId;
    void* controller = pendingSummonController;
    void* channel = pendingSummonChannel;
    pendingSummonSteamId.clear();
    pendingSummonController = nullptr;
    pendingSummonChannel = nullptr;

    if (!resolved || controller == nullptr || !ue4::IsValidObject(controller)) {
        log::Info("Pending summon for {} dropped ({})", steamId,
                  resolved ? "controller gone" : "timed out waiting for the class");
        return;
    }

    game::PlayerRef ref;
    ref.steamId = steamId;
    ref.controller = controller;
    ref.channel = channel;
    ref.pawn = game::GetPawnOf(controller);

    std::string reply;
    if (!Summon(ref, &reply)) {
        // Put the request back and retry shortly.
        //
        // This is what broke the previous build. The pending request was consumed by a single
        // Summon call, and when that call landed while a class-table rebuild had the table
        // momentarily empty, Summon refused -- and with the request already cleared nothing
        // retried. The player waited two minutes for a pet that was never coming. A refusal is
        // not a reason to forget the request.
        pendingSummonSteamId = steamId;
        pendingSummonController = controller;
        pendingSummonChannel = channel;
        pendingSummonAtMs = NowMs();  // restart the 60-second window
        // Back off, so a refusal does not turn into a half-second log flood.
        pendingSummonNextTryMs = NowMs() + 2000;
        log::Info("Pending summon for {} refused again ('{}'); keeping the request alive", steamId, reply);
        return;
    }
    log::Info("Pending summon for {} finished automatically: {}", steamId, reply);
}
void PetManager::CleanupStrayPets() {
    // Worker thread only: FindAllOfClass walks the entire object array.
    //
    // SCUM persists spawned NPCs. A pet that was never despawned -- a hard restart
    // kills the process before the logout path runs -- comes back on the next boot
    // as an ordinary hostile zombie standing where it was abandoned.
    //
    // Which records to act on is decided by the session stamp, not by flags. A
    // record written by this process describes the pet it is driving; a record
    // written by an earlier process describes a leftover. Two earlier attempts at
    // this got it wrong in both directions: a 25 m radius missed the leftover
    // entirely, and "stop sweeping once the owner summons" combined with "clear the
    // record after six passes" both left leftovers behind and, when the flags lined
    // up the other way, deleted the pet the player had just summoned.
    const std::vector<store::PetRecord> records = store::Get().Snapshot();
    if (records.empty()) return;

    const uint64_t session = store::Get().SessionId();

    int swept = 0;
    for (const store::PetRecord& record : records) {
        if (!record.petActive || record.petClass.empty()) continue;
        if (record.petSession == session) continue;  // ours, not a leftover

        const FVectorD left{record.petX, record.petY, record.petZ};
        const std::vector<void*> matches = ue4::FindAllOfClass(record.petClass, 64);

        int destroyed = 0;
        for (void* candidate : matches) {
            if (candidate == nullptr || !ue4::IsValidObject(candidate)) continue;

            // Never a class default object.
            //
            // FindAllOfClass matches on the class chain, and a CDO's class IS
            // BP_Zombie_Nuclear__C, so Default__BP_Zombie_Nuclear_C came back as a
            // "pawn" and was queued for destruction. Destroying a CDO takes the
            // server down -- that is the crash this filter exists to prevent.
            const std::string candidateName = ue4::NameToString(ue4::NameOf(candidate));
            if (candidateName.rfind("Default__", 0) == 0) {
                log::Info("Stray sweep: ignoring class default object {}", candidateName);
                continue;
            }
            // A spawnable class object is not a pawn either.
            if (ue4::ObjectIsA(candidate, "Class")) continue;

            if (IsLivePet(candidate)) continue;

            const double distance = game::Distance(game::GetActorLocation(candidate), left);
            if (distance > 15000.0) {  // 150 m
                log::Info("Stray candidate '{}' is {:.0f} cm from the recorded spot; leaving it alone",
                          record.petClass, distance);
                continue;
            }

            log::Warn("Stray pet for {}: found '{}' {:.0f} cm from where it was left; queueing it for the "
                      "game thread to destroy",
                      record.steamId, record.petClass, distance);
            {
                std::scoped_lock lock(livePetsMutex_);
                pendingStrayKills_.push_back(candidate);
            }
            ++destroyed;
        }

        log::Info("Stray sweep for {}: class '{}' matched {} pawn(s), destroyed {} near ({:.0f},{:.0f},{:.0f})",
                  record.steamId, record.petClass, matches.size(), destroyed, left.x, left.y, left.z);
        swept += destroyed;

        // Forgotten only once it has been dealt with: a miss on an early pass is
        // normal, because SCUM has not finished restoring saved NPCs yet.
        if (destroyed > 0) store::Get().ClearPet(record.steamId);
    }

    store::Get().Save();
    log::Info("Stray pet sweep pass {}/{} finished: {} leftover pawn(s) removed", straySweepAttempts_,
              kStraySweepAttempts, swept);
}

void PetManager::DrainStrayKills() {
    // Game thread only. This is the half of the sweep that touches the engine.
    std::vector<void*> queued;
    {
        std::scoped_lock lock(livePetsMutex_);
        if (pendingStrayKills_.empty()) return;
        queued.swap(pendingStrayKills_);
    }

    for (void* actor : queued) {
        if (actor == nullptr || !ue4::IsValidObject(actor)) continue;
        // Guard again here: the queue may have been filled before the owner
        // summoned, and the tick that drains it runs afterwards.
        if (IsLivePet(actor)) continue;

        // Re-check the two filters that keep this off class default objects and
        // class objects. Destroying either takes the server down, so the check is
        // repeated at the point of use rather than trusted from the queue.
        const std::string name = ue4::NameToString(ue4::NameOf(actor));
        if (name.rfind("Default__", 0) == 0 || ue4::ObjectIsA(actor, "Class")) {
            log::Warn("Stray pet: refusing to destroy non-instance '{}'", name);
            continue;
        }

        log::Warn("Stray pet: destroying leftover pawn {}", ue4::FullNameOf(actor));
        game::DestroyActor(actor);
    }
}

bool PetManager::RemoveWeapon(const game::PlayerRef& player, std::string* message) {
    const auto fail = [&](std::string text) {
        if (message != nullptr) *message = std::move(text);
        return false;
    };

    if (player.steamId.empty()) return fail("无法识别你的身份。");

    const auto it = pets_.find(player.steamId);
    if (it == pets_.end() || it->second.actor == nullptr) return fail("你当前没有召唤宠物。");
    if (it->second.weapon == nullptr) return fail("宠物手上没有武器。");

    // Destroyed with verification and retried until it is really gone -- the copy is
    // cosmetic, so nothing is handed back and nothing is created.
    ReturnWeaponNearby(it->second, "unequipped by owner");

    if (message != nullptr) *message = "已卸下宠物手中的武器。";
    log::Info("Pet {}: weapon removed on request", player.steamId);
    return true;
}

void PetManager::ReturnWeaponNearby(PetInstance& instance, const char* why) {
    // The pet only ever holds a cosmetic copy, so there is nothing to hand back and
    // nothing to create: the copy is simply destroyed.
    //
    // This is also the anti-farm guard. The copy is destroyed on every path that
    // removes the pet, and DestroyOrphanedWeapons covers the case where a player picks
    // it out of the pet's hand while the pet is alive. With the owner's own weapon
    // untouched and no item ever re-created from C++, a pick-up cannot multiply
    // anything -- at worst the player retrieves the copy and still has their own.
    if (instance.weapon == nullptr) return;

    void* doomed = instance.weapon;

    // Verified, with a retry queue, and ONE attributed line naming the caller.
    //
    // DestroyActor on this engine has a documented history of reporting success without
    // destroying anything -- the pet itself once survived it and kept biting. The weapon
    // path used the same single call, so a copy that did not die stayed in the world while
    // the mod forgot about it: that is the katana that reappeared where the pet was
    // dismissed after a relog. Anything that survives is queued and retried every tick.
    //
    // This is also the line that was missing. See DestroyOrphanedWeapon: every destroy
    // funnels through it, so "the weapon vanished" can never again be an empty log.
    DestroyOrphanedWeapon(instance, doomed, why, "ReturnWeaponNearby");
}

void PetManager::DestroyOrphanedWeapon(PetInstance& owner, void* actor, const char* why,
                                       const char* caller) {
    // Game thread, from the pet tick. THE single exit for the pet's weapon actor.
    //
    // Every destroy used to be either unlogged (the ReturnWeaponNearby path logged nothing
    // when the destroy worked) or un-attributed (the orphan sweep printed a warning that
    // named no cause), and "宠物的武士刀砍一会儿会消失" -- the pet's katana vanishes after
    // swinging for a while -- arrived with no line anywhere saying who removed it. A weapon
    // can only be destroyed from four places; all four now come through here and all four
    // leave a line with the caller, the reason, and the state the actor was in.
    const std::string className = owner.weaponClass.empty() ? ue4::FullNameOf(owner.weapon) : owner.weaponClass;
    owner.weapon = nullptr;
    owner.weaponClass.clear();
    owner.weaponItemClass = nullptr;
    owner.weaponDriftSinceMs = 0;

    // Where the actor says it was when it was removed. An attached weapon sits AT a socket on
    // the pet's mesh, so a socket name here plus a destroy is a genuine bug rather than a
    // picked-up copy, and that distinction is the whole diagnosis. (An empty name means it is
    // not attached at a socket -- either loose in the world, or attached with no socket named.)
    const std::string attachSocket = game::RootSocketOf(actor);
    const double distance = game::Distance(game::GetActorLocation(actor),
                                          game::GetActorLocation(owner.actor));
    log::Warn("WEAPON-DESTROY {}: '{}' ({}) -- owner={} distance={:.0f} cm attach-socket='{}'", caller,
              className, why, owner.steamId, distance,
              attachSocket.empty() ? "<none: not held at a socket>" : attachSocket);

    game::DestroyActor(actor);
    if (ue4::IsValidObject(actor)) {
        log::Warn("WEAPON-DESTROY {}: the copy survived DestroyActor; queueing it for retries (it will "
                  "be verified again on the next pet tick)",
                  caller);
        std::scoped_lock lock(livePetsMutex_);
        pendingWeaponPurge_.push_back(actor);
        owner.weaponLostMs = NowMs();
        return;
    }
    log::Warn("WEAPON-DESTROY {}: the copy is gone (verified), the pet's hand is empty again", caller);
    owner.weaponLostMs = NowMs();
}

bool PetManager::IsLivePetActor(const std::string& steamId, void** out) const {
    // Steady-state read of one row, with no walk of the world: the caller (投喂的表现层)
    // asks this from the tick, and it must not cost what a full live-pet refresh costs.
    //
    // It deliberately answers "is there a pet for this player", NOT "is this actor one of
    // the live pets" -- IsLivePet above is the latter and needs PublishLivePets to have run.
    if (out != nullptr) *out = nullptr;
    const PetInstance* found = FindPetBySteamId(steamId);
    if (found == nullptr) return false;
    if (found->actor == nullptr || !ue4::IsValidObject(found->actor)) return false;
    if (out != nullptr) *out = found->actor;
    return true;
}

const PetInstance* PetManager::FindPetBySteamId(const std::string& steamId) const {
    // pets_ 的键是**召唤那一刻**那个 steamId 的原文。FString 转出来的字符串可能带着尾随 NUL
    // （command_router.cpp 的 Trim 注释记录了同一个现象，线上状态文件里也因此真的存在一条
    // NUL 结尾的脏 key）。而调用方 —— 背包、投喂 —— 拿的常常是**归一化之后**的 id。
    //
    // 所以这里先按原文找；找不到再按归一化后的 id 扫一遍。方向是刻意选的：只影响"本来找
    // 不到"的那一侧，原本能命中的调用一个字都没变。
    if (steamId.empty()) return nullptr;
    const auto exact = pets_.find(steamId);
    if (exact != pets_.end()) return &exact->second;

    const std::string query = store::NormalizeSteamId(steamId);
    if (query.empty()) return nullptr;
    for (const auto& [key, instance] : pets_) {
        if (store::NormalizeSteamId(key) == query) return &instance;
    }
    return nullptr;
}

void* PetManager::PetWeaponOf(const std::string& steamId, std::string* classOut) const {
    // 只读：把当前挂件指针交出去，不碰武器字段、不碰看门狗。
    if (classOut != nullptr) classOut->clear();
    const auto it = pets_.find(steamId);
    if (it == pets_.end()) return nullptr;
    if (it->second.weapon == nullptr || !ue4::IsValidObject(it->second.weapon)) return nullptr;
    if (classOut != nullptr) *classOut = it->second.weaponClass;
    return it->second.weapon;
}

void PetManager::DestroyOrphanedWeapons() {
    // Retry anything that refused to die. Game thread.
    {
        std::vector<void*> doomed;
        {
            std::scoped_lock lock(livePetsMutex_);
            if (!pendingWeaponPurge_.empty()) doomed.swap(pendingWeaponPurge_);
        }
        for (void* actor : doomed) {
            if (actor == nullptr || !ue4::IsValidObject(actor)) continue;
            log::Warn("WEAPON-DESTROY DestroyOrphanedWeapons/retry: '{}' was queued after a failed "
                      "DestroyActor and is being destroyed again now",
                      ue4::FullNameOf(actor));
            game::DestroyActor(actor);
            if (ue4::IsValidObject(actor)) {
                std::scoped_lock lock(livePetsMutex_);
                pendingWeaponPurge_.push_back(actor);  // still alive: try again next tick
            } else {
                log::Info("WEAPON-DESTROY: the queued copy finally went away");
            }
        }
    }

    // Game thread. A copy that is no longer in the pet's hand has been picked up,
    // knocked off, or left behind -- destroy it so it can never be farmed.
    for (auto& [steamId, instance] : pets_) {
        if (instance.weapon == nullptr) continue;

        // GONE, and this is where it used to be swallowed. The engine collecting the actor,
        // an item transfer, or the game destroying a held item all leave a dangling pointer
        // here, and the old code cleared the state and said NOTHING -- so the copy the
        // operator watched leave the pet's hand left no trace in the log at all. That is
        // exactly the shape of "宠物的武士刀砍一会儿会消失", so it is reported now, with the
        // two facts that separate "the game took it" from "we deleted it": the handle, and
        // whether the pet's own _itemInHands still pointed at it.
        if (!ue4::IsValidObject(instance.weapon)) {
            void* stillHeld = game::CallReturnObject(instance.actor, "GetItemInHands");
            if (stillHeld == nullptr) stillHeld = ReadObjectProperty(instance.actor, "_itemInHands");
            const bool wasOurs = stillHeld == instance.weapon;
            log::Warn("WEAPON-LOST: the pet's cosmetic '{}' ({}) is no longer a live object and the mod is "
                      "NOT the one who removed it; the engine collected it or the game removed it. "
                      "GetItemInHands {}",
                      instance.weaponClass, ue4::FullNameOf(instance.weapon),
                      wasOurs ? "still points at it" : "has already let it go");
            instance.weaponLostMs = NowMs();
            instance.weapon = nullptr;
            instance.weaponClass.clear();
            instance.weaponItemClass = nullptr;
            instance.weaponDriftSinceMs = 0;
            continue;
        }

        // Still the pet's: attached to the pet and standing at its hand.
        //
        // The distance is not treated as proof on ONE reading any more. A weapon that is
        // attached sits at the hand socket, so a reading past 400 cm says "not in the hand"
        // -- but a single reading is not evidence: a swing, a mesh or asset reload, an
        // AI-disabled hitch or a teleport can all produce one, and destroying on it is how a
        // weapon that had survived the whole fight died to the watchdog instead. The weapon
        // must be seen beyond the threshold CONTINUOUSLY for kWeaponDriftGraceMs before the
        // sweep acts, and every sighting is logged so the drift is visible while it happens.
        const double distance = game::Distance(game::GetActorLocation(instance.weapon),
                                               game::GetActorLocation(instance.actor));
        if (distance <= 400.0) {
            instance.weaponDriftSinceMs = 0;
            continue;
        }

        const uint64_t now = NowMs();
        if (instance.weaponDriftSinceMs == 0) {
            instance.weaponDriftSinceMs = now;
            log::Warn("Pet {}: the cosmetic '{}' reads {:.0f} cm from the pet (>400); watching it for "
                      "{} ms before deciding -- one bad reading is not proof it left the hand",
                      steamId, instance.weaponClass, distance, kWeaponDriftGraceMs);
            continue;
        }

        const uint64_t driftingFor = now - instance.weaponDriftSinceMs;
        if (driftingFor < kWeaponDriftGraceMs) continue;

        log::Warn("Pet {}: the cosmetic '{}' has been {:.0f} cm from the pet for {} ms; it is no longer "
                  "in the hand",
                  steamId, instance.weaponClass, distance, driftingFor);
        DestroyOrphanedWeapon(instance, instance.weapon, "left the pet's hand (distance held past 400 cm)",
                              "DestroyOrphanedWeapons/distance");
    }
}
void PetManager::AdoptKeeperCandidates() {
    // Game thread. Turns the spawner's leftover zombie into the class keeper.
    //
    // It must never take a pet: a live pet IS the class reference, so no keeper is
    // needed while one exists, and adopting one would hide it and banish it off the
    // map -- which is exactly what made a summoned pet vanish with only its katana
    // left hanging in the air. This check runs on the game thread, where pets_ is
    // authoritative, which is what makes it race-free; the IsLivePet guard below reads
    // a list published from this same thread, and a candidate queued by the worker
    // before that publish slipped straight past it.
    for (const auto& [steamId, instance] : pets_) {
        if (instance.actor != nullptr && ue4::IsValidObject(instance.actor)) {
            std::scoped_lock lock(livePetsMutex_);
            pendingKeeperCandidates_.clear();
            return;
        }
    }

    std::vector<void*> queued;
    {
        std::scoped_lock lock(livePetsMutex_);
        if (pendingKeeperCandidates_.empty()) return;
        queued.swap(pendingKeeperCandidates_);
    }

    for (void* actor : queued) {
        if (actor == nullptr || !ue4::IsValidObject(actor)) continue;
        if (keeperActor_ != nullptr && ue4::IsValidObject(keeperActor_)) break;
        if (ue4::NameToString(ue4::NameOf(actor)).rfind("Default__", 0) == 0) continue;
        if (ue4::ObjectIsA(actor, "Class")) continue;
        if (IsLivePet(actor)) continue;

        ApplyInert(actor);
        keeperActor_ = actor;
        log::Info("Class keeper: adopted '{}' as the permanent holder of the pet class", ue4::FullNameOf(actor));
        if (!zeroArgProbeOnKeeperDone_) {
            zeroArgProbeOnKeeperDone_ = true;
            ProbeZeroArgumentCallPath(keeperActor_, "class keeper");
        }
        break;
    }
}
void PetManager::ApplyInert(void* actor) {
    // No collision, no tick (so it does not fall forever), invisible, and parked far
    // outside the map so nobody ever meets it.
    if (actor == nullptr) return;

    // Parked at the loader spot, on real terrain -- NOT off the map.
    //
    // z = -500000 kept it invisible, but SCUM does not persist an NPC outside the world,
    // so the next server start had no instance of the pet class at all and the class had
    // to be loaded from scratch -- which is why the second restart was slow again while
    // the first was instant. A location that is simply far away is saved normally, and a
    // saved instance means the class counts as loaded from the moment the world loads.
    game::SetActorLocation(actor, FVectorD{kPetLoaderX, kPetLoaderY, kPetLoaderZ}, true);

    const auto setBool = [&](const char* functionName, bool value) {
        void* function = ue4::FindFunctionOnObject(actor, functionName);
        if (function == nullptr) return;
        ue4::Params params(function);
        if (!params.Valid()) return;
        for (const std::string& name : params.ParameterNames()) {
            if (name == "ReturnValue") continue;
            if (params.SetBool(name, value)) break;
        }
        ue4::Invoke(actor, function, params);
    };
    setBool("SetActorEnableCollision", false);
    setBool("SetActorTickEnabled", false);
    setBool("SetActorHiddenInGame", true);
}
void PetManager::EnsureClassKeeper(void* worldContext, void* petClass) {
    // A permanent instance of the pet class, parked far outside the map.
    //
    // Its only job is to hold a reference to the UClass. SCUM loads the radiation
    // zombie only when a spawner runs, and the pet is then that class's ONLY live
    // reference -- so dismissing the pet leaves the class unreferenced and UE4's GC
    // collects it. Every later summon then fails with "class not loaded", which is
    // why the mod had to keep re-issuing SCUM's spawner command, and why that command
    // kept dropping zombies in front of the player. One inert instance that is never
    // destroyed removes the whole chain.
    if (petClass == nullptr || worldContext == nullptr) return;
    if (keeperActor_ != nullptr && ue4::IsValidObject(keeperActor_)) return;

    const FVectorD parking{0.0, 0.0, -500000.0};
    keeperActor_ = SpawnPetActor(worldContext, petClass, parking, 1.0);
    if (keeperActor_ == nullptr) {
        log::Warn("Class keeper: could not spawn a holder; the pet class can still be collected by the GC");
        return;
    }

    // As inert as possible: no collision, no tick (so it does not fall forever), and
    // invisible.
    const auto setBool = [&](const char* functionName, bool value) {
        void* function = ue4::FindFunctionOnObject(keeperActor_, functionName);
        if (function == nullptr) return;
        ue4::Params params(function);
        if (!params.Valid()) return;
        for (const std::string& name : params.ParameterNames()) {
            if (name == "ReturnValue") continue;
            if (params.SetBool(name, value)) break;
        }
        ue4::Invoke(keeperActor_, function, params);
    };
    setBool("SetActorEnableCollision", false);
    setBool("SetActorTickEnabled", false);
    setBool("SetActorHiddenInGame", true);

    log::Info("Class keeper: holding '{}' alive so the GC cannot collect the pet class",
              ue4::FullNameOf(ue4::ClassOf(keeperActor_)));

    // The keeper is the one real pawn this mod has at startup, with no player anywhere in the
    // picture. That makes it the right place to answer the engine-facing half of the
    // zero-argument question (see ProbeZeroArgumentCallPath): the answer lands in the log by
    // simply restarting the server, instead of waiting for someone to log in and type a command.
    if (!zeroArgProbeOnKeeperDone_) {
        zeroArgProbeOnKeeperDone_ = true;
        ProbeZeroArgumentCallPath(keeperActor_, "class keeper");
    }
}

void PetManager::ForgetFor(void* controller) {
    for (auto it = pets_.begin(); it != pets_.end();) {
        if (it->second.ownerController == controller) {
            // 登出：宠物身上的挂件（武器副本、皮肤）各自收干净。回滚之后没有"背着的容器"
            // 这回事了 —— 那一条（OnPetGone）随背包模块一起删掉了。
            ReturnWeaponNearby(it->second, "logged out");
            // Same rule for the skin: it belongs to the pet, and the pet is about to be
            // parked or despawned.
            DestroySkinAttachment(it->second, "owner logged out");

            // The pet becomes the class keeper instead of being destroyed.
            //
            // It is the only live instance of the pet class in the world, so despawning it
            // let the GC collect the class: every relog then needed a fresh load, which is
            // exactly the "stuck parsing after a small relog" that kept coming back.
            // Parked instead (no perception, no tick, invisible, far from the play area) it
            // keeps the blueprint loaded for as long as the server runs, so logging back in
            // is instant. To the player the pet simply disappears, which is what an
            // auto-dismiss is supposed to look like anyway.
            if (keeperActor_ == nullptr || !ue4::IsValidObject(keeperActor_)) {
                if (it->second.actor != nullptr && ue4::IsValidObject(it->second.actor)) {
                    ApplyInert(it->second.actor);
                    keeperActor_ = it->second.actor;
                    it->second.actor = nullptr;
                    it->second.aiController = nullptr;
                    log::Info("Pet {}: parked as the class keeper on logout; the blueprint stays loaded",
                              it->second.steamId);
                }
            } else if (it->second.actor != nullptr) {
                Despawn(it->second, "owner logged out");
            }
            it = pets_.erase(it);
        } else {
            ++it;
        }
    }
}

void PetManager::LogStatus() {
    log::Info("PetManager status: ready={} tracked={} tiers={} autosave={}s", ready_, pets_.size(),
              petClassesByTier_.size(), 60);
    for (const auto& [steamId, instance] : pets_) {
        log::Info("  {} level={} actor={} target={} owner={}", steamId, instance.level,
                  ue4::HexPointer(instance.actor), ue4::HexPointer(instance.target),
                  ue4::HexPointer(instance.ownerController));
    }
}

}  // namespace pet::pet
