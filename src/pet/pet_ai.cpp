// Pet behaviour: target acquisition, combat, follow, and stuck recovery.
//
// The Guard NPC already ships a complete combat AI (NPCGuardAIController with
// combat/investigate states). The mod deliberately does not reimplement it:
// it only decides *who* the pet should care about and makes sure the engine's
// own controller is pointed at that target. That keeps the pet visually and
// behaviourally consistent with the game's own NPCs.
#include "pet/pet.h"
#include "game/hooks.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstring>
#include <thread>
#include <map>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "core/state_store.h"
#include "game/actor.h"
#include "game/player_item.h"   // game::TickPlayerItems()：真物品那边的销毁重试
#include "ue4/fname_pool.h"
#include "ue4/object_array.h"
#include "ue4/reflection.h"

namespace pet::pet {
namespace {

uint64_t NowMs() { return ::GetTickCount64(); }

// Case-insensitive substring test. UE4 object names are capitalised in ways nobody
// guesses -- 'ABP_Zombie_C', 'ZombieAnimInstance2' -- and the class search is typed
// by hand, so #宠物调试 abp has to find 'ABP_Zombie_C'. A case-sensitive compare
// here made a working command look broken.
bool ContainsIgnoreCase(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    if (needle.size() > haystack.size()) return false;
    const auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        size_t j = 0;
        while (j < needle.size() && lower(haystack[i + j]) == lower(needle[j])) ++j;
        if (j == needle.size()) return true;
    }
    return false;
}

// Finds a property's Offset_Internal by name, walking the whole super chain. The
// offset calibration (0x4C) is already verified, so this is the one missing piece
// for reading fields whose names are unknown ahead of time -- the skeletal mesh's
// socket array, for instance.
int32_t FindPropertyOffset(void* cls, std::string_view name) {
    if (cls == nullptr) return -1;

    const ue4::Layout& layout = ue4::Get().layout;
    const ue4::PropertyLayout& props = ue4::Properties();

    int depth = 0;
    for (void* cursor = cls; cursor != nullptr && depth < 16; ++depth) {
        void* property =
            ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildProperties, nullptr);
        for (int guard = 0; property != nullptr && guard < 4096; ++guard) {
            const std::string text = ue4::NameToString(ue4::ReadAt<ue4::FName>(
                reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.fieldName)));
            if (text == name) {
                return ue4::ReadAt<int32_t>(
                    reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyOffset), -1);
            }
            property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
        }

        void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper, nullptr);
        if (next == cursor) break;
        cursor = next;
    }
    return -1;
}


// Base damage for one landed hit, scaled by PetMod.json's Levels[].DamageMult.
// Level 1 carries DamageMult 5.0, so a level 1 pet lands 50 per hit -- comparable
// to a zombie's own melee, which is the point.
constexpr double kBaseDamage = 10.0;

// How many landed hits on the same target before the pet concludes it is swinging at a
// corpse, and how long that target is then left alone.
//
// This replaces "a corpse has no controller" as the liveness test. It needs no field name
// on an unknown class, and it is calibrated on measured behaviour rather than on a guess:
// 400 damage is lethal in one hit to the zombies on this server (six hospital zombies took
// six hits for six kills, all in one log), so three hits without the target going away
// means the target was already dead. Three rather than one keeps a genuinely tough
// creature from being written off after a single unlucky hit.
constexpr int      kFutileHitsBeforeGivingUp = 1000000;
// Long enough to outlast a corpse.
//
// The mod's damage is lethal in one hit, so a target that survives ten of them is not a live
// creature -- it is the body of one that died on the first hit. A short ignore window put the
// pet straight back onto that same body, which is what the operator describes as "it does not
// look for targets": it WAS looking, it simply kept picking the nearest thing, which was a
// corpse it had already killed. Ten minutes is longer than any corpse survives, and shorter
// than a server session, so the list cannot grow without bound.
constexpr uint64_t kFutileTargetIgnoreMs = 120000;

// How long a target may stay perfectly still while being hit before it is taken for a corpse.
// Four seconds is longer than any hit reaction or knock-back settles in, so a living creature
// cannot be mistaken for a body, and short enough that a body is dropped quickly.
constexpr uint64_t kStillTargetIsCorpseMs = 1500;

// How much further away a non-zombie (an animal, or an armed NPC) may be than a zombie and
// still be chosen. It is a SCORE handicap, so it only decides who wins between candidates --
// it must stay below SightRadius, because the scan accepts a candidate only when
// `score < bestScore` and bestScore starts at SightRadius. That is exactly what the old
// hardcoded 15000.0 got wrong: a non-zombie's score is `distanceToPet + penalty >= 15000`,
// so the comparison could NEVER be true and "dramatically closer" was really "never picked".
//
// The live log is what that costs. The operator spawned drifters and guards around the pet, the
// pet killed the one zombie in the pile, and then stood still for the rest of the session while
// eight armed NPCs crowded it at 66-384 cm and its owner fought them:
//
//   17:15:38  no target -- 227 candidate(s): 2 excluded, 0 invalid, 0 player, 136 without a
//             controller, 212 beyond sight (15000 cm), 0 beyond leash (15000 cm),
//             2 already written off as corpses; nearest controller-less pawn
//             'BP_Guard_Lvl_5_C_2147325375' at 80 cm; owner in combat=yes
//
// 13 candidates were inside the sight radius in that line and every one of them was an NPC that
// the arithmetic silently refused. The handicap now lives in PetMod.json as
// Global.NonZombieTargetPenalty; setting it back to 15000 restores the old behaviour exactly,
// with no rebuild.

// How long the pet may fail to get closer to a target before it gives up on it.
// Ten seconds is longer than any legitimate approach on this map.
constexpr uint64_t kGiveUpChaseMs = 10000;

// How long the mod waits, with a target in range, before applying its own damage to a pet
// that carries a weapon of its own. 6000 ms is far longer than any melee wind-up in the game,
// so the pet's own swings get the kill and the mod only finishes what they cannot.
constexpr uint64_t kOwnMeleeGraceMs = 1500;

// Candidate pawns, refreshed off the game thread.
//
// Scanning the object array costs ~8 seconds on this server. Running that from
// OnGameTick() -- which executes on the game thread inside the ProcessEvent
// detour -- dropped the engine from ~1800 events/second to ~33 and tripped
// UE4's "Hang detected on GameThread" watchdog, which takes the whole server
// down. The list is therefore built by the worker thread and merely read here.
std::mutex              g_candidateMutex;
std::vector<void*>      g_candidatePawns;
std::atomic<uint64_t>   g_candidatesBuiltMs{0};

std::vector<void*> SnapshotCandidates() {
    std::scoped_lock lock(g_candidateMutex);
    return g_candidatePawns;
}

// The last object-array slot the incremental scanner has looked at.
//
// The reason this exists is the operator's simplest complaint of the whole project:
//
//     "还是不会主动攻击僵尸就在我脸上"          (a zombie in his face, ignored)
//
// and the log agrees with him. Three seconds after the pet was summoned the list held 112
// pawns and NOTHING within 150 m of the owner; sixteen seconds later it held 202 and the same
// zombie was suddenly there at 229 cm, and the pet killed it immediately. The list is rebuilt
// by walking 1.6M object slots, which takes about eight seconds, so between rebuilds a pawn
// that spawns in front of the player is invisible to the pet for that whole window.
//
// The array is append-ordered, so "what is new" is a contiguous tail of indices. Walking only
// that tail costs milliseconds instead of seconds, which means it can run every second while
// the full rebuild stays on its slow schedule.
std::atomic<int32_t> g_lastScannedIndex{0};

void AppendNewPawns(std::vector<void*>& added) {
    std::scoped_lock lock(g_candidateMutex);
    // Drop anything the engine has since destroyed as well -- a pointer that stays in the list
    // forever is a list that slowly fills with ghosts.
    g_candidatePawns.erase(std::remove_if(g_candidatePawns.begin(), g_candidatePawns.end(),
                                          [](void* pawn) {
                                              return pawn == nullptr || !ue4::IsValidObject(pawn);
                                          }),
                           g_candidatePawns.end());
    for (void* pawn : added) {
        if (std::find(g_candidatePawns.begin(), g_candidatePawns.end(), pawn) == g_candidatePawns.end()) {
            g_candidatePawns.push_back(pawn);
        }
    }
}

// Set by the chat handler, consumed by the worker thread. The class scan is far
// too slow to run where the command arrives -- it is the same 8-second walk that
// once starved the game thread.
std::atomic<bool> g_classSearchRequested{false};

// Name fragments the requester asked for, e.g. "anim" from #宠物调试 anim.
// Guarded because the request is raised on the game thread and drained on the
// worker thread.
std::mutex                g_classSearchMutex;
std::vector<std::string>  g_classSearchFragments;

// Lower case, for comparing an engine-given type name ("StructProperty",
// "FloatProperty") without caring how the build happens to spell it.
std::string ToLowerCopy(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    }
    return text;
}

}  // namespace

void RequestClassSearch(std::string fragment, bool force) {
    // Two very different callers share this entry point, and conflating them cost a
    // real bug: #宠物调试 ABP was silently swallowed because an automatic nudge
    // had fired 4 seconds earlier, while the chat reply still said "searching...".
    //
    //   * automatic nudges (every refused summon, every reload) pass no keyword and
    //     are throttled -- a player mashing #宠物 must not queue a scan per press;
    //   * an operator's #宠物调试 <关键字> always goes through. The worker only
    //     drains once per 10-second pass, so that pass rate is the real bound and a
    //     separate throttle here buys nothing but lies.
    const bool explicitRequest = !fragment.empty() || force;

    if (!explicitRequest) {
        // Every request costs a full object-array scan on the worker thread -- roughly
        // eight seconds -- and the request is raised from inside Summon, so one press
        // per second queued a scan per second. The worker then spends all its time on
        // rebuilds and never gets to the pass that finds the loader zombie, which is
        // precisely the scan that resolves the class. The player sees "stuck loading"
        // and presses harder. One request per five seconds is plenty.
        static std::atomic<uint64_t> lastRequestMs{0};
        const uint64_t now = NowMs();
        const uint64_t previous = lastRequestMs.load(std::memory_order_relaxed);
        if (previous != 0 && now - previous < 5000) return;
        lastRequestMs.store(now, std::memory_order_relaxed);
    }

    if (!fragment.empty()) {
        std::scoped_lock lock(g_classSearchMutex);
        // Deduplicated: repeating the same keyword should not print the same dump
        // twice in one pass.
        if (std::find(g_classSearchFragments.begin(), g_classSearchFragments.end(), fragment) ==
            g_classSearchFragments.end()) {
            g_classSearchFragments.push_back(fragment);
        }
    }

    g_classSearchRequested.store(true, std::memory_order_relaxed);
}

bool ConsumeClassSearchRequest() { return g_classSearchRequested.exchange(false, std::memory_order_relaxed); }

std::vector<std::string> TakeClassSearchFragments() {
    std::scoped_lock lock(g_classSearchMutex);
    std::vector<std::string> out;
    out.swap(g_classSearchFragments);
    return out;
}

void PetManager::LogPawnClasses() {
    // Which classes do the pawns that are ALREADY alive in this world use? Those
    // classes are guaranteed to be complete -- mesh, animation and AI controller
    // included -- because the engine is rendering them right now. That makes them
    // the only sound basis for choosing a pet class: naming a bare C++ base such
    // as /Script/SCUM.NPCGuard spawns an actor that exists but is invisible.
    const std::vector<void*> pawns = ue4::FindAllOfClass("Pawn", 4000);

    std::map<std::string, int> counts;
    for (void* pawn : pawns) {
        if (pawn == nullptr) continue;
        const std::string className = ue4::NameToString(ue4::NameOf(ue4::ClassOf(pawn)));
        if (className.empty()) continue;
        ++counts[className];
    }

    log::Info("PAWNCLASS survey: {} live pawn(s) across {} class(es)", pawns.size(), counts.size());

    std::vector<std::pair<int, std::string>> ranked;
    ranked.reserve(counts.size());
    for (const auto& [name, count] : counts) ranked.emplace_back(count, name);
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return a.second < b.second;
    });

    for (size_t i = 0; i < ranked.size() && i < 200; ++i) {
        log::Info("  PAWNCLASS {} x{}", ranked[i].second, ranked[i].first);
    }

    // The interesting candidates, listed in full so a pet class can be chosen
    // from names rather than from the head of an alphabetically sorted list.
    log::Info("PAWNCLASS NPC-like classes:");
    for (const auto& [count, name] : ranked) {
        for (const std::string_view keyword : {"Armed", "NPC", "Guard", "Puppet", "Sentry", "Prisoner", "Human"}) {
            if (name.find(keyword) == std::string::npos) continue;
            log::Info("  PAWNCLASS-NPC {} x{}", name, count);
            break;
        }
    }
}

void PetManager::LogClassesMatching(std::string_view fragment) {
    if (fragment.empty()) return;

    const int32_t count = ue4::ObjectCount();
    int found = 0;
    int mentioned = 0;

    for (int32_t index = 0; index < count; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr) continue;

        const std::string name = ue4::NameToString(ue4::NameOf(object));
        // Case-insensitive: the operator types this by hand. 'ABP_Zombie_C' has to
        // answer to #宠物调试 abp.
        if (name.empty() || !ContainsIgnoreCase(name, fragment)) continue;

        ++mentioned;
        if (!ue4::IsValidObject(object) || !ue4::ObjectIsA(object, "Class")) continue;
        if (found >= 80) continue;

        ++found;
        log::Info("  CLASSMATCH '{}' -> {}", fragment, ue4::FullNameOf(object));
    }

    log::Info("CLASSMATCH '{}': {} object(s) mention it, {} are loaded UClass(es)", fragment, mentioned, found);
    if (found == 0) {
        // Give the operator a next step instead of an empty page. Animation
        // blueprints in particular only exist once something has loaded them.
        log::Info("CLASSMATCH '{}': 没有匹配的已加载类。动画蓝图要等引擎真正加载过才存在,"
                  "先把宠物召唤出来再试;也可以换个更短的关键字(例如 abp / anim / guard)",
                  fragment);
    }
}

void PetManager::LogControlSurface(void* actor) {
    if (actor == nullptr) return;

    const ue4::Layout& layout = ue4::Get().layout;
    void* controller = game::GetControllerOf(actor);

    // The perception component is where "stop seeing the owner" has to happen.
    // SetTargetOverride only rules while an override is set; an idle zombie falls
    // straight back to its own brain and picks its owner as a target again.
    void* perception = nullptr;
    if (controller != nullptr) perception = game::CallReturnObject(controller, "GetAIPerceptionComponent");

    static constexpr std::array<std::string_view, 22> kKeywords = {
        "Team",   "Faction", "Aggro",   "Hostile", "Enemy",    "Target",   "Percep",  "Brain",
        "Puppet", "Attitude","Relation", "Threat", "Attack",   "Combat",   "Aim",     "Damage",
        // Added for the "give the pet a weapon" feature: the player's held item
        // has to be readable through some Prisoner/controller function, and this
        // scan is what reveals its real name.
        "Item",   "Equip",   "Hand",    "Inventory", "Weapon", "Hold"};

    static constexpr std::array<std::string_view, 12> kPerceptionKeywords = {
        "Sense", "Sight", "Hear", "Ignore", "Forget", "Team", "Attitude", "Stimul", "Perceiv", "Affili",
        "Detect", "Disable"};

    for (const auto& [label, target] :
         {std::pair{"pawn", actor}, std::pair{"controller", controller}, std::pair{"perception", perception}}) {
        if (target == nullptr) {
            log::Info("CONTROL-SURFACE {}: <none>", label);
            continue;
        }

        const bool isPerception = std::string_view(label) == "perception";
        const auto matchesKeyword = [isPerception](const std::string& name) {
            if (isPerception) {
                for (std::string_view keyword : kPerceptionKeywords) {
                    if (name.find(keyword) != std::string::npos) return true;
                }
                return false;
            }
            for (std::string_view keyword : kKeywords) {
                if (name.find(keyword) != std::string::npos) return true;
            }
            return false;
        };

        void* cls = ue4::ClassOf(target);
        log::Info("CONTROL-SURFACE {} '{}' class='{}'", label, ue4::NameToString(ue4::NameOf(target)),
                  ue4::NameToString(ue4::NameOf(cls)));

        int depth = 0;
        void* cursor = cls;
        while (cursor != nullptr && depth < 16) {
            void* child = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildren, nullptr);
            for (int guard = 0; child != nullptr && guard < 8192; ++guard) {
                const std::string name = ue4::NameToString(ue4::NameOf(child));
                if (!name.empty() && matchesKeyword(name)) {
                    log::Info("  CONTROL-SURFACE {} fn '{}' (declared on '{}')", label, name,
                              ue4::NameToString(ue4::NameOf(cursor)));
                }
                child = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(child) + layout.ufieldNext, nullptr);
            }

            void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper, nullptr);
            if (next == cursor) break;
            cursor = next;
            ++depth;
        }
    }
}

void PetManager::RefreshCandidatesIncremental() {
    const int32_t count = ue4::ObjectCount();
    if (count <= 0) return;

    int32_t start = g_lastScannedIndex.load(std::memory_order_relaxed);
    if (start <= 0 || start > count) {
        // First pass of the session, or the array shrank: let the next full rebuild define the
        // baseline rather than scanning from scratch here.
        g_lastScannedIndex.store(count, std::memory_order_relaxed);
        return;
    }
    if (start == count) return;   // nothing new

    // Bounded: one pass never walks more than this many slots, so a burst of spawns cannot turn
    // this into the eight-second walk it exists to avoid.
    constexpr int32_t kBudget = 60000;
    const int32_t end = std::min(count, start + kBudget);

    std::vector<void*> added;
    for (int32_t index = start; index < end; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr || !ue4::IsValidObject(object)) continue;
        if (!ue4::ObjectIsA(object, "Pawn")) continue;
        added.push_back(object);
    }
    g_lastScannedIndex.store(end, std::memory_order_relaxed);

    if (added.empty()) return;
    AppendNewPawns(added);
    g_candidatesBuiltMs.store(NowMs(), std::memory_order_relaxed);
    if (log::ShouldLogThrottled("pet.candidates_incremental", 30)) {
        log::Debug("Pet candidate list: +{} new pawn(s) from object slots {}..{} -> {} candidate(s)",
                   added.size(), start, end, SnapshotCandidates().size());
    }
}

void PetManager::RefreshCandidates() {
    // The appearance survey rides along here -- on the WORKER thread, which this function is
    // proven to be called from ("Pet candidate list refreshed" is in every session's log), after
    // two attempts to wire it into the worker loop by regex edit both landed somewhere that never
    // ran. A diagnostic that stays silent is worse than no diagnostic.
    {
        static bool surveyed = false;
        if (!surveyed) {
            surveyed = true;
            SurveyAppearanceClasses();
        }
    }

    // Safe off the game thread: this only reads engine memory.
    //
    // The cap was 512 and that number was wrong for the same reason the whole list was: the
    // object array is in creation order, so a 512-entry cap keeps the OLDEST pawns and drops
    // the newest -- which is exactly the opposite of what a pet needs. 8192 pointers is 64 KB.
    std::vector<void*> found = ue4::FindAllOfClass("Pawn", 8192);

    {
        std::scoped_lock lock(g_candidateMutex);
        g_candidatePawns = std::move(found);
    }
    g_candidatesBuiltMs.store(NowMs(), std::memory_order_relaxed);
    // The full scan has just covered the whole array, so the incremental scanner starts from
    // the end of it.
    g_lastScannedIndex.store(ue4::ObjectCount(), std::memory_order_relaxed);

    // Channels change only when players come and go, and PublishChatChannels is ANOTHER full
    // object-array scan. Calling it on every worker pass tripled the worker cost -- rebuild plus
    // candidate refresh plus channel refresh is roughly 24 seconds of scanning per pass -- and
    // the class-table rebuild never got a turn, which is why the log showed "asking for another
    // scan" with no rebuild ever following it. Refreshed rarely now, which is all the login path
    // needs.
    if (NowMs() - lastChannelPublishMs_ > 60000) {
        lastChannelPublishMs_ = NowMs();
        PublishChatChannels();
    }

    if (log::ShouldLogThrottled("pet.candidates", 60)) {
        log::Debug("Pet candidate list refreshed: {} pawn(s)", SnapshotCandidates().size());


    // Remove the zombie the loader command spawned.
    //
    // That command recovers a class the GC collected, but it does so by running
    // SCUM's real spawner, so it leaves a zombie standing in front of the player.
    // This is the worker thread, which is where a full object-array scan is allowed;
    // the pawns found here are queued and destroyed by DrainStrayKills above.
    if (loaderWatchPasses > 0) {
        --loaderWatchPasses;

        const std::string path = config::Get().pet.petClassPath;
        const size_t dot = path.rfind('.');
        const std::string wanted = dot == std::string::npos ? path : path.substr(dot + 1);
        const FVectorD where{loaderWatchX, loaderWatchY, loaderWatchZ};

        for (void* pawn : ue4::FindAllOfClass(wanted, 8)) {
            if (pawn == nullptr || !ue4::IsValidObject(pawn)) continue;
            if (!ue4::NameToString(ue4::NameOf(pawn)).empty() &&
                ue4::NameToString(ue4::NameOf(pawn)).rfind("Default__", 0) == 0) {
                continue;
            }
            // No distance filter.
            //
            // The loader command names a Location, but SCUM snaps the spawn to the ground
            // there, so the zombie can land far from the requested Z. A 20 m radius missed
            // it every time and the class was never picked up -- the log showed the command
            // issued twice with no "adopting it" line at all. Matching by class alone is
            // safe here: the command was issued moments ago, the species is rare, and the
            // one instance that exists is the one we asked for. The distance is still
            // reported for the log.

            const double distance = game::Distance(game::GetActorLocation(pawn), where);

            log::Warn("Loader command left a zombie {:.0f} cm from where it was issued; adopting it as the class keeper",
                      distance);
            {
                std::scoped_lock lock(livePetsMutex_);
                pendingKeeperCandidates_.push_back(pawn);
            }
        }
    }

    // Several passes per boot: the first one runs before SCUM has finished
    // restoring the saved NPCs, so a single attempt can legitimately find nothing.
    // Once the owner has summoned anything the sweep is retired for good.
    }
    if (straySweepAttempts_ < kStraySweepAttempts &&
        NowMs() - lastStraySweepMs_ > 45000) {
        ++straySweepAttempts_;
        lastStraySweepMs_ = NowMs();
        CleanupStrayPets();
    }
}

void PetManager::OnGameTick() {
    if (!ready_) return;
    if (aiDisabledByWatchdog_) return;

    // Fast path: one clock read and a compare. It must not take a lock and must
    // not touch the disk -- it runs several thousand times per second.
    const uint64_t now = NowMs();
    const uint64_t interval = static_cast<uint64_t>(config::Get().tuning.tickIntervalMs);
    if (lastTickMs_ != 0 && now - lastTickMs_ < interval) return;

    const double deltaSeconds = (lastTickMs_ == 0) ? 0.0 : static_cast<double>(now - lastTickMs_) / 1000.0;
    lastTickMs_ = now;

    PublishLivePets();
    // Game thread half of the stray sweep: the worker only finds strays, this
    // destroys them. Doing the destroy on the worker thread crashed the server.
    DrainStrayKills();
    AdoptKeeperCandidates();
    DestroyOrphanedWeapons();
    // Follow-up on a weapon the previous tick lost. The line above names WHO removed it and
    // WHY; this one says what the pet is holding (or not holding) now, so a reader can tell
    // "the mod removed the copy" from "the copy was already gone when we looked" without
    // having to guess. One line per loss, and it starts with the same tag so the two are
    // found together.
    for (auto& [steamId, instance] : pets_) {
        if (instance.weaponLostMs == 0) continue;
        instance.weaponLostMs = 0;
        const bool armed = instance.weapon != nullptr;
        log::Warn("WEAPON-LOST follow-up for {}: the pet is now {} (GetItemInHands {})",
                  steamId, armed ? "holding a replacement" : "EMPTY-HANDED",
                  game::CallReturnObject(instance.actor, "GetItemInHands") != nullptr ? "occupied"
                                                                                     : "empty");
    }
    // The same job for the cosmetic skin actor: a body whose pet has gone must not be
    // left standing in the world.
    DestroyOrphanedSkins();
    // 真物品那边的收尾：复活取针时"已经离开手、销毁还没确认"的那几件在这里重试。
    // 放在这里是因为销毁 actor 只能在游戏线程上做，而且它必须和上面两条挂件清理同频。
    // 没有待确认的记录时是一次 empty 判断。
    game::TickPlayerItems();
    // 复活（凤凰针）的推进：到点的救援在这里执行，情况变了（他已经活了/宠物走了/针不在手里了）
    // 也在这里取消。没有进行中的救援时是一次 empty 判断。**顺序有讲究**：放在物品 tick
    // 之后，因为救援成功之后要调 game::ConsumeHeldItem 从手里取针，而那一步会用到同一个
    // 重试队列 —— 让它们在同一 tick 里前脚后脚发生。
    TickRescue();
    // Keep the target candidate list fresh while a pet exists.
    //
    // It is only rebuilt when a class search is requested, and since that request is throttled
    // and otherwise raised only during summoning, a pet standing in the world was working from a
    // list that could be minutes old -- or empty. That is the real reason it locked on slowly,
    // did not attack on its own, and never hit back when something attacked it: it had nothing
    // to choose from. Refreshed on a timer now, on the worker thread as always.
    if (!pets_.empty() && NowMs() - lastCandidateRefreshMs_ > 15000) {
        lastCandidateRefreshMs_ = NowMs();
        ::pet::pet::RequestClassSearch();
    }

    SettlePendingSummon();
    ScanNewObjectsForKeeper();

    for (auto& [steamId, instance] : pets_) {
        if (instance.actor == nullptr) continue;

        if (!ue4::IsValidObject(instance.actor)) {
            log::Warn("Pet {}: actor vanished, releasing slot", steamId);
            instance.actor = nullptr;
            instance.aiController = nullptr;
            instance.target = nullptr;
            continue;
        }

        // The owner leaving must take the pet with it.
        //
        // Re-resolving the owner every tick was removed as an optimisation, and
        // that broke this: on disconnect the owner's pawn stays valid, so nothing
        // noticed and the pet was left behind as an ordinary wild zombie. The
        // controller itself does go away, so that is what gets checked.
        if (instance.ownerController == nullptr || !ue4::IsValidObject(instance.ownerController)) {
            log::Info("Pet {}: owner has left the server; despawning", steamId);
            Despawn(instance, "owner disconnected");
            continue;
        }

        // The owner's pawn changes on death/respawn. Re-resolving identity every
        // tick cost ~18 engine calls that the lookup cache makes merely
        // affordable, not free; only redo it when the cached pawn has gone away.
        if (instance.ownerPawn == nullptr || !ue4::IsValidObject(instance.ownerPawn)) {
            const game::PlayerRef owner = game::FindPlayerByController(instance.ownerController);
            if (!owner.valid()) {
                Despawn(instance, "owner no longer present");
                continue;
            }
            instance.ownerPawn = owner.pawn;
        }

        UpdatePet(instance, deltaSeconds);
    }

    // Measure the cost: this runs on the game thread, so anything slow here
    // starves the engine and eventually kills the server. 80 ms is still 27% of
    // a 300 ms tick, so it stays a hard limit rather than a warning.
    const uint64_t costMs = NowMs() - now;
    if (costMs > 80) {
        if (log::ShouldLogThrottled("pet.slow_tick", 5)) {
            log::Warn("Pet tick cost {} ms on the game thread; {} pet(s) tracked", costMs, pets_.size());
        }
        if (++slowTickStreak_ >= 5) {
            aiDisabledByWatchdog_ = true;
            log::Error("Pet AI disabled after {} slow ticks ({} ms): the server is protected. "
                       "Raise TickIntervalMs or reduce the candidate list",
                       slowTickStreak_, costMs);
        }
    } else {
        slowTickStreak_ = 0;
    }

    store::Get().MaybeAutosave(60);
}

void PetManager::NeutralizePerception(PetInstance& instance) {
    // A zombie left to its own senses picks its owner as a target -- that is the
    // "attacks its owner when idle" complaint. Its target is already driven
    // explicitly through SetTargetOverride, so its senses are redundant: switch
    // them off and it can only act on what the mod points it at.
    //
    // THAT REASONING DOES NOT HOLD FOR AN ARMED NPC, and applying it there is what made
    // the pet blind and passive. The criterion is not the creature's name, it is whether
    // the mod can actually point it at anything: if the controller has no
    // SetTargetOverride, then switching the senses off leaves the pet with no target at
    // all -- it cannot see, and nobody tells it where to look. The operator's report was
    // exactly that: "it does not acquire targets and does not attack".
    //
    // So the senses stay ON for a controller the mod cannot drive. The guard's own AI is
    // complete -- it finds, approaches and attacks hostiles by itself -- and the thing that
    // stopped it attacking its OWNER was never the senses; it was _genericTeamId, which is
    // now set to the owner's. Keeping the senses is what makes "attacks enemies on its own"
    // work at all.
    if (instance.aiController == nullptr || !ue4::IsValidObject(instance.aiController)) return;
    if (FindFunctionAnyWay(instance.aiController, "SetTargetOverride") == nullptr) {
        instance.nativeAi = true;
        if (!instance.nativeAiReported) {
            instance.nativeAiReported = true;
            log::Info("Pet {}: controller has no SetTargetOverride -- leaving its senses ON so its "
                      "own AI can find and attack enemies; the mod will not touch its movement",
                      instance.steamId);
        }
        instance.sensesDisabled = true;   // do not re-check every tick
        return;
    }
    instance.nativeAi = false;

    if (instance.sensesDisabled) return;

    if (instance.perception == nullptr || !ue4::IsValidObject(instance.perception)) {
        if (instance.aiController == nullptr || !ue4::IsValidObject(instance.aiController)) return;
        instance.perception = game::CallReturnObject(instance.aiController, "GetAIPerceptionComponent");
        if (instance.perception == nullptr) return;
    }

    void* function = FindFunctionAnyWay(instance.perception, "SetSenseEnabled");
    if (function == nullptr) {
        if (log::ShouldLogThrottled("pet.no_setsense", 120)) {
            log::Warn("Pet {}: SetSenseEnabled is not on the perception component; the pet keeps its own senses",
                      instance.steamId);
        }
        instance.sensesDisabled = true;  // do not retry every tick
        return;
    }

    // SetSenseEnabled(SenseClass, bEnable) needs the sense's UClass. Find it by
    // name rather than guessing an address.
    void* senseClass = nullptr;
    const int32_t count = ue4::ObjectCount();   // 这个函数自己的计数（上一轮全局替换误删了它）
    for (int32_t index = 0; index < count; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr) continue;
        const std::string name = ue4::NameToString(ue4::NameOf(object));
        if (name != "AISense_Sight" && name != "AISense_Hearing") continue;
        if (!ue4::IsValidObject(object) || !ue4::ObjectIsA(object, "Class")) continue;
        senseClass = object;
        if (name == "AISense_Sight") break;
    }

    if (senseClass == nullptr) {
        if (log::ShouldLogThrottled("pet.no_senseclass", 120)) {
            log::Warn("Pet {}: no AISense_Sight/AISense_Hearing class loaded; senses stay on", instance.steamId);
        }
        instance.sensesDisabled = true;
        return;
    }

    ue4::Params params(function);
    if (!params.Valid()) return;

    bool wroteSense = false;
    bool wroteEnable = false;
    for (const std::string& name : params.ParameterNames()) {
        if (name == "ReturnValue") continue;
        if (!wroteSense) {
            wroteSense = params.SetObject(name, senseClass);
            continue;
        }
        wroteEnable = params.SetBool(name, false);
        break;
    }
    if (!wroteSense || !wroteEnable) {
        log::Warn("Pet {}: could not fill SetSenseEnabled parameters", instance.steamId);
        instance.sensesDisabled = true;
        return;
    }

    const bool ok = ue4::Invoke(instance.perception, function, params);
    instance.sensesDisabled = true;
    log::Info("Pet {}: senses disabled on '{}' (invoke {})", instance.steamId,
              ue4::NameToString(ue4::NameOf(instance.perception)), ok ? "ok" : "failed");
}

void* FindFunctionAnyWay(void* object, std::string_view name) {
    if (object == nullptr) return nullptr;
    if (void* strict = ue4::FindFunctionOnObject(object, name)) return strict;
    return game::FindFunctionByChain(object, std::string(name), nullptr);
}

// --- the target filter's one log line ---------------------------------------------------------
//
// Declared here because AcquireTarget (far above the definition) reports every refused player
// through it; the definition, with the reasoning, sits next to the containment functions.
//
// "TargetFilter: rejected player pawn BP_Prisoner_C_2147337038 (BP_Prisoner_C) -- candidate
//  scan -- never a target; it is a player (driven by a player controller); test #1 says
//  'controller=BP_ConZPlayerController_C'; re-acquiring a creature"
//
// Everything in that line is evidence rather than assertion: the pawn, its class, WHICH check
// refused it and why, and which of the three player tests answered. On a build where the
// controller test cannot fire, the line says so -- test #2 or #3 would appear instead, which
// is the whole reason the chain reports itself.
void LogPlayerRejected(PetInstance& instance, void* pawn, const game::rules::PawnClass& classification,
                       const char* what);

void PetManager::ApplyTargetOverride(PetInstance& instance, void* target) {
    // ZombieAIController2::SetTargetOverride is what SCUM itself uses to point a
    // zombie at something. Driving it does two jobs at once: the pet attacks the
    // owner's target, and while the override is set the zombie is not free to
    // pick its owner through perception.
    if (instance.aiController == nullptr || !ue4::IsValidObject(instance.aiController)) return;
    if (target == instance.overriddenTarget) return;  // already applied

    void* function = FindFunctionAnyWay(instance.aiController, "SetTargetOverride");
    if (function == nullptr) {
        if (log::ShouldLogThrottled("pet.no_override_fn", 120)) {
            log::Warn("Pet {}: SetTargetOverride is not on the AI controller; the pet chooses its own targets",
                      instance.steamId);
        }
        return;
    }

    ue4::Params params(function);
    if (!params.Valid()) return;

    // Never guess the parameter name: take the first one that is not the return
    // value. (The chat RPC's commandText and Conv_StringToName's inString were
    // both missed by guessing.)
    std::string name;
    for (const std::string& candidate : params.ParameterNames()) {
        if (candidate == "ReturnValue") continue;
        name = candidate;
        break;
    }
    if (name.empty() || !params.SetObject(name, target)) {
        if (log::ShouldLogThrottled("pet.override_set_failed", 120)) {
            log::Warn("Pet {}: could not set '{}' on SetTargetOverride", instance.steamId, name);
        }
        return;
    }

    if (!ue4::Invoke(instance.aiController, function, params)) {
        if (log::ShouldLogThrottled("pet.override_invoke_failed", 120)) {
            log::Warn("Pet {}: SetTargetOverride invoke failed", instance.steamId);
        }
        return;
    }

    instance.overriddenTarget = target;
    log::Debug("Pet {}: target override -> {}", instance.steamId,
               target != nullptr ? ue4::FullNameOf(target) : std::string("<cleared>"));
}

void PetManager::UpdatePet(PetInstance& instance, double deltaSeconds) {
    void* anchor = instance.ownerPawn != nullptr ? instance.ownerPawn : instance.ownerController;
    if (anchor == nullptr) return;

    // Re-applies Pet.AnimClassOverride to a pet whose mesh has not been switched
    // yet. Cheap: it returns immediately once this actor carries the class, and it
    // also returns immediately when the feature is off.
    ApplyAnimOverride(instance);
    // Same shape, for Pet.MeshOverride.
    ApplyMeshOverride(instance);
    // And again for Pet.SkinMesh -- except that this one never touches the pet: it
    // spawns its own actor, hangs it on the pet's mesh and poses it from there.
    ApplySkinAttachment(instance);

    // Keep the armed-NPC AI out of its combat state. Its own brain decided to draw a
    // weapon and fight, and nothing in the BlueprintCallable surface can tell it not to;
    // the replicated properties can, and this is what makes it walk instead of sliding in
    // a combat stance.
    SuppressNativeCombat(instance);

    // Hide the rifle the guard dresses itself with. It is attached a few seconds AFTER
    // the spawn, so this has to run every tick, not once at summon time.
    SuppressAttachedWeapon(instance);

    // And make sure there is only ONE of it. A duplicate standing next to the pet is the
    // overlapping model the operator kept reporting.
    SweepDuplicatePets(instance);

    const FVectorD ownerLocation = game::GetActorLocation(anchor);
    const FVectorD petLocation = game::GetActorLocation(instance.actor);
    const double distanceToOwner = game::Distance(petLocation, ownerLocation);
    instance.lastDistanceToOwner = distanceToOwner;

    if (instance.aiController == nullptr || !ue4::IsValidObject(instance.aiController)) {
        instance.aiController = game::GetControllerOf(instance.actor);
    }

    // --- 战斗模式（自动/护卫/自由）------------------------------------------
    //
    // 每个 tick 读一次玩家设置，再换算成这个 tick 的生效值。两件事都发生在这里、
    // 只发生一次：模式切换那一行日志需要"上一次是什么"，而生效值必须整只宠物同一次
    // 计算共用（见 pet.h 里 AcquireTarget 的注释）。
    //
    // 这一句不改变任何原有行为：Auto 的所有倍率都是 1.0 / 0，换算出来的值就是
    // Global 段的值本身。没有设置过模式的玩家（状态文件里没有 CombatMode）走的就是它。
    const mode::Mode activeMode = ResolveMode(instance);
    // 生效的 Global 值 = 配置里的 Global 段 + 该等级的通行证加成（MaxDistance / SightRadius）。
    // 换乘这一句是一行改动，两个厘米量级的奖励从此对所有模式一起生效，而不是只在某个分支里。
    const mode::ModePolicy policy =
        mode::ResolvePolicy(activeMode, EffectiveTuning(instance.level), config::Get().modes);

    const bool hasTarget = AcquireTarget(instance, ownerLocation, policy);

    // Once the controller exists, take its senses away: an idle pet must not be
    // able to choose anyone -- least of all its owner -- by itself.
    NeutralizePerception(instance);

    // AND IT MUST RUN FROM HERE, NOT FROM RunCombat.
    //
    // The first version of this call sat inside the "the pet has a target" branch. The pet now
    // fights with its OWN brain, so the mod's own scan can legitimately report "no target" while
    // the guard is busy chasing the owner -- and the perception filter then never ran at all,
    // silently. That is why the diagnostics printed nothing: the function was never called.
    MakeBlindToOwner(instance);
    // ...and if it is still aiming at a person, the aim goes.
    ContainPlayerTargets(instance);

    // --- who is standing on top of the pet? ------------------------------------------------
    //
    // The component list already ruled out "two meshes on one pawn" (the pet carries exactly
    // three components and one body). So the second model the operator sees is either another
    // PAWN at the same spot, or the game's own body+outfit composition. This is the cheap test
    // that tells the two apart: everything the mod knows about within five metres, by name,
    // class and location.
    if (NowMs() - instance.lastNearbyDumpMs > 5000) {
        instance.lastNearbyDumpMs = NowMs();
        const FVectorD here = game::GetActorLocation(instance.actor);
        int listed = 0;
        for (void* candidate : SnapshotCandidates()) {
            if (candidate == nullptr || candidate == instance.actor || !ue4::IsValidObject(candidate)) continue;
            const std::string name = ue4::NameToString(ue4::NameOf(candidate));
            if (name.rfind("Default__", 0) == 0) continue;
            const FVectorD where = game::GetActorLocation(candidate);
            const double distance = game::Distance(here, where);
            if (distance > 500.0) continue;
            ++listed;
            log::Warn("NEARBY '{}' class='{}' at ({:.0f},{:.0f},{:.0f}) -- {:.0f} cm from the pet{}",
                      name, ue4::NameToString(ue4::NameOf(ue4::ClassOf(candidate))), where.x, where.y, where.z,
                      distance, candidate == keeperActor_ ? "  <-- THE CLASS KEEPER" : "");
        }
        if (listed > 0) {
            log::Warn("NEARBY: {} pawn(s) within 500 cm of the pet (see above)", listed);
        }
    }

    // Recall only when idle: a pet that is actively fighting is allowed to be
    // further away than the follow leash.
    //
    // 回召半径由模式换算而来：护卫模式把它收紧到 0.6 倍（"回来得利索"），
    // 自由模式放宽到 2.0 倍（"允许走远，但最终还是要回来"）。Auto 就是 Global 原值。
    if (!hasTarget && distanceToOwner > policy.recallDistance) {
        if (log::ShouldLogThrottled("pet.mode_recall", 5) && policy.mode != mode::Mode::Auto) {
            log::Info("Mode {}: recalling, owner-distance={:.0f} cm (leash {:.0f} cm)",
                      mode::InternalName(policy.mode), distanceToOwner, policy.recallDistance);
        }
        RecallNearOwner(instance, ownerLocation);
        return;
    }

    if (hasTarget) {
        RunCombat(instance, deltaSeconds, policy);
        // And put its own brain into its combat state, which is what makes it actually
        // fight instead of standing there while the mod kills things from the sidelines.
        DriveGuardAiState(instance);
    } else {
        RunFollow(instance, ownerLocation, distanceToOwner, policy);
        // Stuck detection only while following: a pet standing still to fight is
        // not stuck, and treating it as stuck teleported it around mid-combat --
        // another source of the twitching.
        DetectStuck(instance, ownerLocation, policy);
    }
}

// --- 战斗模式：解析、按键切换、脱战执行 --------------------------------------
//
// 三件事都在这里，因为它们互为上下文：读设置 -> 算生效值 -> 按生效值松手。
// 只有 ResolveMode 碰状态文件（一次 map 查找 + 一把锁，和 Tick 里已有的 NotePet 同级）。

mode::Mode PetManager::ResolveMode(PetInstance& instance) {
    const mode::Mode stored =
        mode::ParseOr(store::Get().GetCombatMode(instance.steamId), instance.currentMode);

    if (stored != instance.currentMode) {
        // 模式真的变了才打日志。这一行是这次功能的验收凭据：
        // "Mode: <steamid> 自动 -> 护卫" —— 需求点名要的格式。
        log::Info("Mode: {} {} -> {}", instance.steamId, mode::DisplayName(instance.currentMode),
                  mode::DisplayName(stored));

        // 换了模式就允许脱战日志再打一次：上一个模式已经抱怨过这件事了。
        instance.modeDisengaged = false;
        instance.currentMode = stored;

        // 立刻按新模式重判一次，不拖到下一个 tick：切到护卫时宠物可能正追着一个
        // 800 cm 外的目标，等一个 tick 也会让它多走两步。
        const mode::ModePolicy policy =
            mode::ResolvePolicy(stored, EffectiveTuning(instance.level), config::Get().modes);
        if (instance.target != nullptr && instance.lastDistanceToOwner > 0.0) {
            // 这里没有目标到主人的距离（那要一次引擎调用），所以只判"宠物自己被带远了"
            // 这一半；目标那一半由下一次 AcquireTarget 的评分循环接管，最多 300 ms。
            if (mode::ShouldReturnToOwner(policy, instance.lastDistanceToOwner)) {
                const FVectorD ownerLocation = game::GetActorLocation(
                    instance.ownerPawn != nullptr ? instance.ownerPawn : instance.ownerController);
                DisengageForMode(instance, ownerLocation, mode::DisengageReason::TargetTooFarFromOwner,
                                 instance.lastDistanceToOwner);
            }
        }
    }

    instance.currentMode = stored;
    return stored;
}

void PetManager::DisengageForMode(PetInstance& instance, const FVectorD& ownerLocation,
                                  mode::DisengageReason reason, double metric) {
    if (!mode::IsValid(instance.currentMode)) instance.currentMode = mode::kDefaultMode;
    const mode::ModePolicy policy =
        mode::ResolvePolicy(instance.currentMode, config::Get().tuning, config::Get().modes);

    const uint64_t now = NowMs();

    // 一行日志，每个脱战事件一次。
    //
    // 这个判断是"持续状态"（目标还在圈外时每个 tick 都会被判一次），所以用锁存 + 冷却，
    // 不是每 tick 一行。锁存由两件事解除：重新选到目标（AcquireTarget 里清），
    // 或者玩家换了模式（ResolveMode 里清）。
    if (!instance.modeDisengaged ||
        now - instance.modeDisengagedAtMs >= static_cast<uint64_t>(policy.disengageCooldownMs)) {
        log::Info("Mode {}: disengaging, {}={:.0f} cm (limit {:.0f} cm) -- dropping {} and "
                  "returning to the owner",
                  mode::InternalName(policy.mode), mode::DisengageReasonTag(reason), metric,
                  policy.disengageDistance, instance.target != nullptr
                                                ? ue4::NameToString(ue4::NameOf(instance.target))
                                                : std::string("<none>"));
    }
    instance.modeDisengaged = true;
    instance.modeDisengagedAtMs = now;

    // 与原有清目标路径完全一样的三步：清覆盖、丢引用、给大脑一个"没有敌人"的状态。
    // 这不是新的机制，只是同一件事在模式要求下提前发生。
    instance.target = nullptr;
    instance.hitsOnTarget = 0;
    instance.targetAcquiredMs = 0;
    instance.targetStillSinceMs = 0;
    instance.bestChaseDistance = 1.0e9;
    instance.chaseStartedMs = 0;
    ApplyTargetOverride(instance, nullptr);
    game::ClearActorFocus(instance.aiController);

    // 收回身边。只在这两种情况下做：宠物自己已经被带远（超过本模式的回召半径），
    // 或者目标是"离主人太远"这一类。否则一个刚好在圈外一点点的目标就会让宠物
    // 每 30 秒被瞬移一次，那正是需求里说的"不要追远"被实现成了"来回弹"。
    const double petToOwner = game::Distance(game::GetActorLocation(instance.actor), ownerLocation);
    if (mode::ShouldReturnToOwner(policy, petToOwner)) {
        log::Info("Mode {}: returning to owner, owner-distance={:.0f} cm (leash {:.0f} cm)",
                  mode::InternalName(policy.mode), petToOwner, policy.recallDistance);
        RecallNearOwner(instance, ownerLocation);
    }
}

bool PetManager::AcquireTarget(PetInstance& instance, const FVectorD& ownerLocation,
                               const mode::ModePolicy& policy) {
    const auto& tuning = config::Get().tuning;

    // Everything this pet must never attack: itself, its own owner, its own
    // controller and cosmetic weapon, and every other pet this mod owns.
    //
    // Built HERE, before the owner-target shortcut below, because that shortcut
    // returns without ever consulting it. The owner punching the pet makes
    // GetMeleeTarget() return the PET, and the only filter on that path was
    // "is it a player" -- so the pet was ordered to attack itself with its own
    // level-scaled damage (400 at level 9) and died to a single punch.
    std::unordered_set<void*> excluded;
    excluded.insert(instance.actor);
    if (instance.ownerPawn != nullptr) excluded.insert(instance.ownerPawn);
    if (instance.aiController != nullptr) excluded.insert(instance.aiController);
    if (instance.weapon != nullptr) excluded.insert(instance.weapon);
    // The skin is a SkeletalMeshActor rather than a pawn, so it cannot pass the candidate
    // filter below today. It is listed anyway: the pet must never be able to attack its
    // own custom body, and that must not depend on the filter staying as it is.
    if (instance.skinActor != nullptr) excluded.insert(instance.skinActor);
    for (const auto& [steamId, other] : pets_) {
        if (other.actor != nullptr) excluded.insert(other.actor);
        if (other.ownerPawn != nullptr) excluded.insert(other.ownerPawn);
        if (other.weapon != nullptr) excluded.insert(other.weapon);
    }

    // The owner's own melee target is a PREFERENCE, not an order.
    //
    // "Attack whatever I attack" was the whole of the rule, and it is the reason the operator
    // reports the pet as dependent on him:
    //
    //     "主人不攻击他似乎不会锁敌"          (line 93431)
    //     "还是依赖主人攻击"                  (now)
    //
    // The live log shows exactly what that rule does. Every single engagement in the session
    // reads
    //
    //     Pet ...: taking the owner's target ...BP_Zombie_Hospital_Normal_C_2147333825
    //     Pet ...: taking the owner's target ...BP_Zombie_Hospital_Normal_C_2147333845
    //
    // -- the pet never chose anything itself, because GetMeleeTarget on the owner answered
    // and the function returned on the spot, before its own candidate scan ever ran. And the
    // owner's melee target is not a combat indicator: SCUM keeps answering with the last
    // zombie the player aimed at, long after he has stopped fighting. So the pet stood there
    // with live zombies around it, holding a target its owner had already forgotten.
    //
    // The rule is therefore split in two:
    //   * while the owner IS fighting, his target still wins outright -- assistance first;
    //   * when he is not, the pet runs its own scan and defends the area, and the owner's
    //     stale target is only used if that scan finds nothing at all.
    void* ownerTarget = nullptr;
    bool  ownerIsFighting = false;
    if (instance.ownerPawn != nullptr) {
        ownerTarget = game::CallReturnObject(instance.ownerPawn, "GetMeleeTarget");
        // The owner's own combat flag, asked of the owner's own class (IsInCombatMode is
        // declared on Prisoner). When the engine cannot answer, the presence of a target is
        // the fallback answer, so the old behaviour is the worst case rather than the default.
        ownerIsFighting = game::CallReturnBool(instance.ownerPawn, "IsInCombatMode", ownerTarget != nullptr);
        // NEVER a player -- not the owner, not anyone else.
        //
        // The candidate loop below already skips player-controlled pawns, but this path did
        // not: it took whatever the owner was fighting, so if the owner was fighting another
        // player the pet joined in. PvP is not this pet's job; it only ever attacks NPCs, and a
        // player who is attacked by it is a bug report waiting to happen.
        //
        // And never the pet itself, or another pet: those are not players, so the
        // player test alone let them through.
        //
        // The test is now the mod's CLASSIFIER, not a bare "is it player-controlled" call, so
        // this path and the candidate scan below cannot drift apart. `excluded` is passed in
        // (rather than the raw pointer test it used to do here) because it also carries every
        // other pet and every other pet's owner.
        if (ownerTarget != nullptr) {
            const game::rules::PawnClass ownerTargetClass =
                game::ClassifyPawn(ownerTarget, instance.ownerPawn == ownerTarget, instance.actor == ownerTarget,
                                   excluded, instance.petClassName);
            if (ownerTargetClass.kind != game::rules::PawnKind::Creature) {
                if (ownerTargetClass.kind == game::rules::PawnKind::Player) {
                    // The operator is allowed to fight whoever he likes. The pet is not.
                    LogPlayerRejected(instance, ownerTarget, ownerTargetClass,
                                      config::Get().pet.neverTargetPlayers ? "owner's target -- not engaging a player"
                                                                           : "owner's target -- Pet.NeverTargetPlayers is off");
                }
                ownerTarget = nullptr;
            }
        }
    }
    if (ownerTarget != nullptr && ownerIsFighting) {
        // 主人正在打的那个目标优先权最高 —— 但模式仍然可以否决它。
        //
        // 护卫模式的含义就是"不追远"：主人在 60 米外打一个僵尸时，宠物跟过去就不再是
        // 护卫了。否决只是不走这条快捷路径，下面的评分循环照常跑 —— 主人身边如果真有
        // 威胁，宠物仍然会打它，只是不会为了主人记得的那个目标跑出圈。
        const double ownerTargetDistance =
            game::Distance(game::GetActorLocation(ownerTarget), ownerLocation);
        if (mode::EvaluateTarget(policy, ownerTargetDistance, /*targetLost=*/false) !=
            mode::DisengageReason::None) {
            if (log::ShouldLogThrottled("pet.mode_owner_target_refused", 10)) {
                log::Info("Mode {}: the owner is fighting {} at {:.0f} cm from him "
                          "(guard range {:.0f} cm) -- staying with the owner instead",
                          mode::InternalName(policy.mode), ue4::NameToString(ue4::NameOf(ownerTarget)),
                          ownerTargetDistance, policy.disengageDistance);
            }
        } else {
            if (instance.target != ownerTarget) {
                instance.target = ownerTarget;
                instance.targetAcquiredMs = NowMs();
                instance.hitsOnTarget = 0;
                log::Info("Pet {}: taking the owner's target {} (the owner is in combat)",
                          instance.steamId, ue4::FullNameOf(ownerTarget));
            }
            ApplyTargetOverride(instance, ownerTarget);
            instance.modeDisengaged = false;
            return true;
        }
    }

    // Drop a target that was destroyed, ran away, or that the pet has proved is already
    // dead by hitting it repeatedly without effect.
    //
    // The old test here was "a corpse has no controller", and on a SCUM server that is
    // simply wrong: zombies lose their controller every time they go dormant, so a healthy
    // sleeping puppet reads exactly like a body. It is the same mistake as the candidate
    // filter below, and between the two of them it produced BOTH operator complaints at
    // once -- "it hits once and then stops" (the target went dormant and was dropped) and
    // "it gives up when the zombie is a little further away" (same thing, from further
    // off, so the pet never re-acquired).
    //
    // The replacement needs no field name, which is the point: the pet's damage is lethal
    // in one hit against the zombies on this server (six hospital zombies, six hits, six
    // kills, all in the log), so a target that is still standing after several hits is
    // either already a corpse or something this pet cannot hurt. Either way it is worth
    // abandoning -- and only for a while, because a blacklist that never expires turns one
    // bad guess into a permanent blind spot.
    if (instance.target != nullptr) {
        const bool targetGone = !ue4::IsValidObject(instance.target);
        // The old "N hits and still standing" rule is OFF. It counted the mod's own hits, so it
    // fired whether the target died or not -- and at the value left over from earlier tuning
    // (one) it blacklisted every zombie after a single hit, which is why the pet stood still
    // with zombies 142 cm away saying "no target". Liveness is decided by movement now.
    const bool targetFutile = false;
        const FVectorD targetLocation = targetGone ? FVectorD{} : game::GetActorLocation(instance.target);
        const double targetDistance = targetGone ? 1.0e9 : game::Distance(targetLocation, ownerLocation);

        if (targetGone || targetFutile || targetDistance > tuning.loseTargetDistance) {
            if (log::ShouldLogThrottled("pet.target_lost", 2)) {
                log::Debug("Pet {}: dropping target {} ({})", instance.steamId,
                           targetGone ? "<gone>" : ue4::NameToString(ue4::NameOf(instance.target)),
                           targetGone     ? "destroyed"
                           : targetFutile ? std::format("{} hits and still standing -- treating it as a "
                                                        "corpse and ignoring it for {:.0f} s",
                                                        instance.hitsOnTarget,
                                                        kFutileTargetIgnoreMs / 1000.0)
                                          : "out of range");
            }
            if (targetFutile) {
                instance.ignoredTargets[instance.target] = NowMs() + kFutileTargetIgnoreMs;
            }
            instance.target = nullptr;
            instance.targetAcquiredMs = 0;
            ApplyTargetOverride(instance, nullptr);
            game::ClearActorFocus(instance.aiController);
        } else {
            // Keep it only while it is within reach; otherwise re-pick.
            //
            // This block used to keep ANY still-valid target, and that is the operator's
            // "it will not attack the zombie right in front of me". The live log shows why:
            //
            //   closing on BP_Boar__2147334396 -- 16700 cm away (attack range 400 cm)
            //   closing on BP_Boar__2147334396 -- 16366 cm away
            //   ... thirty seconds later, the same boar, no closer
            //
            // -- the pet had picked something 167 m away, could not reach it, stood still, and
            // ignored every zombie at its feet because the retention check returned before the
            // candidate scan ever ran. Re-deciding whenever the target is out of reach costs
            // nothing and always converges on whatever is actually nearest.
            const FVectorD here = game::GetActorLocation(instance.actor);
            const FVectorD there = game::GetActorLocation(instance.target);
            const double currentDistance = game::Distance(here, there);
            // Re-deciding costs a full candidate scan, so it happens at most every 2 s.
            if (currentDistance <= tuning.attackRange * 2.0) return true;
            if (NowMs() - instance.lastRetargetMs < 2000) return true;
            instance.lastRetargetMs = NowMs();
            // Otherwise fall through: the scan below re-picks, and may well choose this same
            // target again if it is still the nearest one worth attacking.
        }
    }

    const FVectorD petLocation = game::GetActorLocation(instance.actor);

    // Candidates: any pawn the engine knows about. Player-driven pawns are
    // excluded, as are the owner and every pet this mod owns -- excluded was
    // built at the top of this function precisely so the owner-target shortcut
    // above could not bypass it.

    // Read the worker thread's snapshot -- never scan here. This function runs
    // on the game thread, and one object-array walk costs ~8 seconds.
    const std::vector<void*> candidates = SnapshotCandidates();
    if (candidates.empty()) {
        // Silence here was a lie by omission: "the pet never attacks" and "the pet
        // attacks but the mod never damages anything" produce the same empty log
        // otherwise, and they have completely different causes.
        if (log::ShouldLogThrottled("pet.no_candidates", 30)) {
            log::Warn("Pet {}: the worker's pawn snapshot is still empty -- the mod cannot pick a "
                      "target yet (it is rebuilt off the game thread; the next pass will fill it)",
                      instance.steamId);
        }
        return false;
    }
    void* best = nullptr;
    // 评分的上限就是模式给出的搜索半径：它同时也是"多远的候选还值得看一眼"。
    double bestScore = policy.sightRadius;
    double bestDistance = policy.sightRadius;

    // Why the pet is not attacking, in numbers.
    //
    // "It never attacks" has five different causes in this loop and every one of them
    // used to look identical in the log: a silent continue. Counting each rejection
    // turns the question into a single readable line, and the nearest-rejected name is
    // what tells an armed NPC apart from a zombie (a guard candidate that has no
    // controller is a completely different story from a zombie that is simply far away).
    int rejectedExcluded = 0;
    int rejectedInvalid = 0;
    int rejectedPlayer = 0;
    // Classified as something other than a creature: a corpse, the mod's own duplicate guard
    // pawn, scenery. Counted separately from `rejectedPlayer` because the two demand opposite
    // fixes -- "players are in the way" is the target filter working, "everything here is a
    // corpse" means the pet has nothing to fight.
    int rejectedNotCreature = 0;
    int rejectedNoController = 0;
    int rejectedBeyondSight = 0;
    int rejectedBeyondLeash = 0;
    // 模式自己拒绝了它：目标在搜索半径内、也合法，但离主人超出了本模式的护卫范围
    // （护卫模式 2 秒前还在打的僵尸走出去几步就会落到这一档）。单独计数，是因为
    // 这是这次改动唯一会**新增**的"宠物不去打"的原因，运营的疑问会是"为什么不打"，
    // 而答案就在这个数字里。
    int rejectedByMode = 0;
    int rejectedBlacklisted = 0;
    // In sight, legal, and simply not worth as much as something else -- or, with the old
    // hardcoded penalty, not worth as much as nothing at all.
    int rejectedLowPriority = 0;
    double nearestNoControllerDistance = 1.0e9;
    std::string nearestNoControllerName;

    for (void* candidate : candidates) {
        if (candidate == nullptr || excluded.count(candidate) != 0) {
            ++rejectedExcluded;
            continue;
        }
        if (!ue4::IsValidObject(candidate)) {
            ++rejectedInvalid;
            continue;
        }
        // --- CLASSIFICATION, not a name guess ---------------------------------------------
        //
        // This used to be "(is it player-controlled) -> skip", and everything else was let
        // through: corpses, the mod's own duplicate guard pawns, scenery. It is now one
        // decision with a reason attached (game/target_rules.h), so the same rule that keeps
        // the pet off the owner in SELECTION is the rule that reports WHY a pawn was dropped.
        //
        // The counting matters as much as the filter. The operator's question is always "why
        // is it not attacking", and "there was nothing here", "everything here was a player"
        // and "the nearest thing was a corpse" are three different answers that used to print
        // as the same silent continue.
        const game::rules::PawnClass classification =
            game::ClassifyPawn(candidate, instance.ownerPawn == candidate, instance.actor == candidate, excluded,
                               instance.petClassName);
        if (classification.kind != game::rules::PawnKind::Creature) {
            if (classification.kind == game::rules::PawnKind::Player) {
                ++rejectedPlayer;
                // One line per player pawn, then throttled -- a pet following its owner
                // would otherwise print this every tick for the whole session.
                LogPlayerRejected(instance, candidate, classification, "candidate scan -- never a target");
            } else {
                ++rejectedNotCreature;
            }
            continue;
        }

        const FVectorD location = game::GetActorLocation(candidate);
        const double distanceToPet = game::Distance(petLocation, location);

        // A candidate without a controller is NOT a corpse here.
        //
        // That test came from the zombie era and it is simply false on a SCUM server:
        // zombies are unpossessed whenever they go dormant, so "no controller" describes
        // a perfectly healthy sleeping puppet. The live log is unambiguous about the cost
        // of getting this wrong --
        //
        //   no target -- 184 candidate(s): ... 118 without a controller ...
        //   nearest controller-less pawn 'BP_Zombie_Hospital_Normal_C_2147334199' at 264 cm
        //
        // -- a live zombie standing 2.6 m away, thrown away 118 candidates deep. It is the
        // reason the pet "attacks once and then stops", and the reason it "gives up as soon
        // as the zombie is a little further away": the target went dormant, lost the
        // controller, and was written off as dead.
        //
        // Possession is still worth knowing, so it is kept as a PREFERENCE rather than a
        // filter: an active zombie is a better target than a dormant one at the same
        // distance, and preferring it costs nothing. The real liveness test is the futile
        // -hit counter in RunCombat, which needs no field name at all.
        const bool possessed = game::GetControllerOf(candidate) != nullptr;
        if (!possessed) {
            ++rejectedNoController;
            if (distanceToPet < nearestNoControllerDistance) {
                nearestNoControllerDistance = distanceToPet;
                nearestNoControllerName = ue4::NameToString(ue4::NameOf(candidate));
            }
        }

        // The search radius is measured from the OWNER, not from the pet.
        //
        // This is the operator's own suggestion and it is the right shape for a pet: its job is
        // to defend the person it belongs to, so what decides whether a target is worth having
        // is how close that target is to the OWNER. Centring the scan on the pet produced all
        // three of his complaints at once -- it picked a boar 167 m away because the boar was
        // near enough to the PET, it then walked out of the owner's reach to reach it, and
        // while it was away it was guarding nobody.
        //
        // Among the targets close to the owner, the pet still engages whichever is nearest to
        // itself, so it never walks past a threat to reach a further one. SightRadius in
        // PetMod.json is now the radius around the owner, so the range is configurable.
        //
        // 这个半径再乘上模式的倍率：护卫模式 0.5（只看主人身边），自由模式 1.6（更主动地
        // 出击），自动模式 1.0 —— 也就是完全等于 SightRadius，行为与这次改动之前一致。
        const double distanceToOwner = game::Distance(location, ownerLocation);
        if (distanceToOwner > policy.sightRadius) {
            ++rejectedBeyondSight;
            continue;
        }
        (void)rejectedBeyondLeash;

        // 模式要求松手的那条线，在选目标时也要算。
        //
        // 不这么做的话护卫模式会自相矛盾：搜索半径 6000 cm 内的目标都能被选中，
        // 选中后下一 tick 又被"离主人太远"丢掉，宠物就会在"选它 -> 丢它"之间来回，
        // 表现为站在原地看着目标（而日志里全是脱战行）。在这里拦掉，评分循环就只会
        // 挑到真正守得住的目标。
        if (mode::EvaluateTarget(policy, distanceToOwner, /*targetLost=*/false) !=
            mode::DisengageReason::None) {
            ++rejectedByMode;
            continue;
        }

        // Something the mod already proved to be a corpse (or unkillable) stays out of the
        // running until its blacklist entry expires.
        //
        // Counted, because this rejection used to be silent: "no target -- 204 candidate(s),
        // 192 beyond sight" with a corpse at 106 cm is a completely different situation from
        // "there is genuinely nothing here", and only the counter tells them apart.
        const auto ignored = instance.ignoredTargets.find(candidate);
        if (ignored != instance.ignoredTargets.end()) {
            if (NowMs() < ignored->second) {
                ++rejectedBlacklisted;
                continue;
            }
            instance.ignoredTargets.erase(ignored);
        }

        // Nearest wins, but an active (possessed) creature beats a dormant one that is
        // closer: a dormant puppet may not react at all, so waking it is worth a detour.
        //
        // The penalty is a SCORE, and it must never be reported as a distance. Folding it
        // into bestDistance printed "engaging ... at 2279 cm" for a zombie standing 279 cm
        // away, which read as the pet sniping from 22 metres and sent the operator looking
        // for a range bug that did not exist. Score and distance are now separate numbers.
        // A zombie always beats an animal.
        //
        // The operator: "it does not lock onto what is near, it locks onto an animal far away".
        // The scan treated every pawn alike, so a boar 167 metres off could outscore a zombie
        // standing at the pet's feet as soon as the zombie went dormant (dormant pawns carry a
        // 2000 penalty, and 16700 + 0 still loses to nothing else when the near ones are on the
        // corpse blacklist). A pet is there to fight what threatens its owner, so a creature
        // that is not a zombie has to be dramatically closer to be worth walking to.
        const std::string candidateClass =
            ue4::NameToString(ue4::NameOf(ue4::ClassOf(candidate)));
        const bool isZombie = candidateClass.find("Zombie") != std::string::npos ||
                              candidateClass.find("Puppet") != std::string::npos;
        const double score = (possessed ? distanceToPet : distanceToPet + 2000.0) +
                             (isZombie ? 0.0 : tuning.nonZombieTargetPenalty);
        if (score < bestScore) {
            bestScore = score;
            bestDistance = distanceToPet;
            best = candidate;
        } else {
            // Counted, not silent. The frozen pet in the log above was this branch firing on
            // every candidate in the pile, and nothing in the summary line said so.
            ++rejectedLowPriority;
        }
    }

    if (best == nullptr && log::ShouldLogThrottled("pet.no_target", 10)) {
        // 这一行是"宠物为什么不打"的答案，模式也在里面：refused-by-mode 那一档是这次
        // 新增的唯一一个否决理由，数字非零就说明模式正在拦下眼前的目标。
        log::Info("Pet {} [mode {}]: no target -- {} candidate(s): {} excluded, {} invalid, "
                  "{} player, {} not a creature (corpse/pet/scenery), {} without a controller, "
                  "{} beyond sight ({:.0f} cm), {} beyond leash ({:.0f} cm), "
                  "{} refused by the mode (guard range {:.0f} cm), "
                  "{} already written off as corpses, {} outscored; nearest controller-less "
                  "pawn '{}' at {:.0f} cm; owner in combat={}, owner's own melee target {}",
                  instance.steamId, mode::InternalName(policy.mode), candidates.size(),
                  rejectedExcluded, rejectedInvalid, rejectedPlayer, rejectedNotCreature,
                  rejectedNoController, rejectedBeyondSight, policy.sightRadius,
                  rejectedBeyondLeash, tuning.loseTargetDistance, rejectedByMode,
                  policy.disengageDistance, rejectedBlacklisted, rejectedLowPriority,
                  nearestNoControllerName.empty() ? "<none>" : nearestNoControllerName,
                  nearestNoControllerDistance > 1.0e8 ? 0.0 : nearestNoControllerDistance,
                  ownerIsFighting ? "yes" : "no",
                  ownerTarget != nullptr ? ue4::NameToString(ue4::NameOf(ownerTarget))
                                         : std::string("<none>"));
    }

    if (best == nullptr && ownerTarget != nullptr) {
        // Nothing of its own to fight, but the owner left a target standing.
        //
        // This is the old behaviour kept as the LAST resort instead of the first rule: the
        // owner is not in combat, his remembered target is still alive and still legal, so the
        // pet finishes that job rather than standing down with a zombie in front of it.
        //
        // 但模式仍然说话：护卫模式下主人记得的那个目标可能远在天边，接手它就等于
        // 又追出去一次 —— 那正是这个模式不允许的事。所以同一条"离主人太远"的判定
        // 在这里也走一遍。
        const double leftoverDistance = game::Distance(game::GetActorLocation(ownerTarget), ownerLocation);
        if (mode::EvaluateTarget(policy, leftoverDistance, /*targetLost=*/false) !=
            mode::DisengageReason::None) {
            if (log::ShouldLogThrottled("pet.mode_leftover_refused", 10)) {
                log::Info("Mode {}: the owner's leftover target {} is {:.0f} cm from him "
                          "(guard range {:.0f} cm) -- not taking it up",
                          mode::InternalName(policy.mode), ue4::NameToString(ue4::NameOf(ownerTarget)),
                          leftoverDistance, policy.disengageDistance);
            }
            ownerTarget = nullptr;
        } else if (instance.target != ownerTarget) {
            instance.target = ownerTarget;
            instance.targetAcquiredMs = NowMs();
            instance.hitsOnTarget = 0;
            log::Info("Pet {}: nothing of its own within {:.0f} cm of the owner -- taking over the "
                      "owner's leftover target {}",
                      instance.steamId, policy.sightRadius, ue4::FullNameOf(ownerTarget));
        }
        if (ownerTarget != nullptr) {
            ApplyTargetOverride(instance, ownerTarget);
            // 又打起来了：脱战日志的锁存解除，下一次脱战会再报一行。
            instance.modeDisengaged = false;
            return true;
        }
    }

    if (best == nullptr) {
        // Idle: keep the override occupied -- with the pet itself.
        //
        // Clearing the override hands the zombie back to its own brain, and that
        // brain immediately free-searches: it picks its owner ("attacks me when
        // idle") or swings at something it cannot reach ("attacks the air"). Aiming
        // the override at the pet itself keeps it busy with none of that: it cannot
        // acquire the owner, its target is where it already stands so it has
        // nowhere to walk, and SCUM resolves zombie melee as no damage to zombies,
        // so nothing is actually hurt.
        ApplyTargetOverride(instance, instance.actor);
        return false;
    }

    instance.target = best;
    instance.targetAcquiredMs = NowMs();
    // 又打起来了：脱战日志的锁存解除。
    instance.modeDisengaged = false;
    // The hit count follows the TARGET, not the acquisition.
    //
    // Resetting it every time the pet re-acquired made the liveness test useless and the pet
    // look unresponsive: it hit a target three times, gave up, dropped it, re-acquired the
    // same target a moment later with a fresh count of zero, and started over. From the
    // operator's seat that reads as "it does not lock on and reacts very slowly" -- 26-second
    // gaps between hits on one zombie, all in the log.
    if (best != instance.lastHitTarget) {
        instance.lastHitTarget = best;
        instance.hitsOnTarget = 0;
    }
    ApplyTargetOverride(instance, best);

    // One-shot per class: what health fields does this target actually have?
    LogVitals(best);

    if (log::ShouldLogThrottled("pet.target_acquired", 5)) {
        // "its OWN target" is the phrase that matters here: the operator's complaint is that
        // the pet only ever fights what he fights, and the two acquisition paths look identical
        // in a log that just says "engaging".
        log::Info("Pet {}: picked its OWN target {} at {:.0f} cm (scan of {} candidates)",
                  instance.steamId, ue4::NameToString(ue4::NameOf(best)), bestDistance,
                  candidates.size());
    }
    return true;
}

void PetManager::PlayMeleeAction(PetInstance& instance) {
    // Make the pet SWING.
    //
    // Everything else in this file damages the target; none of it moves the pet's body,
    // which is why the operator's report is "the pet holds a weapon and has no attack
    // pose, but a zombie dies when I punch near it". The kill is real and the pet is
    // responsible; the pet simply never performs the action, so the kill reads as the
    // owner's.
    //
    // The reference mod's answer is in its own hook list:
    //
    //     ConZCharacter::NetMulticast_HandleMeleeAttackCapsuleHit   ("2.0 修复空拳")
    //     MeleeCombatComponent::NetMulticast_ExecuteMeleeAction
    //
    // Both are UFunctions, and this mod already hooks the single choke point every
    // UFunction call goes through (UObject::ProcessEvent), so no inline hook is needed to
    // reach them -- that is exactly the trade the reference's own report recommends.
    //
    // The component itself was never in doubt: the pawn property dump has listed
    // '_meleeCombatComponent' at offset 0x8F8 since the first armed-NPC log, alongside
    // MeleeAttackCollisionCapsuleHand_R/L. What is unknown is the argument list, so this
    // dump and attempts the call with a zero-initialised argument block -- every UE4 melee
    // entry point null-checks its montage, so an empty block is the safe first probe, and
    // whatever the component refuses to do is logged rather than assumed.
    if (instance.actor == nullptr || !ue4::IsValidObject(instance.actor)) return;

    void* melee = instance.meleeComponent;
    if (melee == nullptr || !ue4::IsValidObject(melee)) {
        melee = game::ReadObjectProperty(instance.actor, "_meleeCombatComponent");
        instance.meleeComponent = melee;
    }
    if (melee == nullptr || !ue4::IsValidObject(melee)) {
        if (!instance.meleeAttemptLogged) {
            instance.meleeAttemptLogged = true;
            log::Warn("MELEE '{}': the pawn has no '_meleeCombatComponent' -- the pet cannot be made to "
                      "swing through its melee component",
                      instance.steamId);
        }
        return;
    }

    if (!instance.meleeSurfaceLogged) {
        instance.meleeSurfaceLogged = true;

        const ue4::Layout& layout = ue4::Get().layout;
        const ue4::PropertyLayout& props = ue4::Properties();
        log::Info("MELEE component class='{}' name='{}'",
                  ue4::NameToString(ue4::NameOf(ue4::ClassOf(melee))),
                  ue4::NameToString(ue4::NameOf(melee)));

        // Every function that could run a melee action, with its real parameter list.
        int depth = 0;
        for (void* cursor = ue4::ClassOf(melee); cursor != nullptr && depth < 10; ++depth) {
            void* child = ue4::ReadAt<void*>(
                reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildren, nullptr);
            for (int guard = 0; child != nullptr && guard < 4096; ++guard) {
                const std::string name = ue4::NameToString(ue4::NameOf(child));
                if (!name.empty() && ue4::ObjectIsA(child, "Function")) {
                    std::string lower;
                    lower.reserve(name.size());
                    for (char c : name) {
                        lower.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c));
                    }
                    if (lower.find("melee") != std::string::npos || lower.find("attack") != std::string::npos ||
                        lower.find("execute") != std::string::npos) {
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
                        log::Info("MELEE   fn '{}' (on '{}') params: {}", name,
                                  ue4::NameToString(ue4::NameOf(cursor)),
                                  signature.empty() ? "<none>" : signature);
                    }
                }
                child = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(child) + props.fieldNext,
                                            nullptr);
            }
            void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper,
                                            nullptr);
            if (next == cursor) break;
            cursor = next;
        }

        // EVERY property the component carries -- not only the ones whose name says Montage.
        //
        // The first attempt filtered on "Montage", found nothing, and that was the wrong
        // question. The function list says the one real entry point on this component is
        //     Server_StartMeleeAttack(action)   with action = a 32-byte STRUCT
        // so what the component needs is a melee-action value, and where it keeps its own is
        // a property whose name nobody has guessed yet. Listing all of them, with offset and
        // width and the asset behind every 8-byte field, is how that stops being a guess.
        int dataDepth = 0;
        for (void* cursor = ue4::ClassOf(melee); cursor != nullptr && dataDepth < 10; ++dataDepth) {
            for (void* property = ue4::ReadAt<void*>(
                     reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildProperties, nullptr);
                 property != nullptr;) {
                const std::string name = ue4::NameToString(
                    ue4::ReadAt<ue4::FName>(reinterpret_cast<uintptr_t>(property) +
                                            static_cast<uintptr_t>(props.fieldName)));
                if (!name.empty()) {
                    const auto offset = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) +
                            static_cast<uintptr_t>(props.propertyOffset), -1);
                    const auto size = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) +
                            static_cast<uintptr_t>(props.propertyElementSize), -1);
                    std::string value;
                    if (size == 8) {
                        void* asObject = game::ReadObjectProperty(melee, name);
                        value = std::format(" -> {}",
                                            asObject != nullptr && ue4::IsValidObject(asObject)
                                                ? ue4::FullNameOf(asObject)
                                                : std::string("<null>"));
                    }
                    log::Info("MELEE   prop '{}' offset=0x{:X} size={} (on '{}'){}", name, offset, size,
                              ue4::NameToString(ue4::NameOf(cursor)), value);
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

    // One attempt per second: the tick is 500 ms and a melee action lasts longer than that,
    // so retrying every tick would just spam the invoke.
    const uint64_t now = NowMs();
    if (now - instance.lastMeleeMs < 650) return;
    instance.lastMeleeMs = now;

    // The real entry point, taken from the component's own function list.
    //
    // The previous build asked for NetMulticast_ExecuteMeleeAction and reported
    // "invoke ok". That was a lie produced by the permissive name lookup: the function is
    // NOT on MeleeCombatComponent -- it does not appear anywhere in the class-chain dump of
    // this component -- so the permissive lookup handed back a same-named function from some
    // other class, and invoking that on our component did nothing at all while reporting
    // success. The component's actual list is short and unambiguous:
    //
    //     Server_StartMeleeAttack(action: 32 bytes)
    //     ExecuteUbergraph(EntryPoint: 4 bytes)
    //
    // So this asks for Server_StartMeleeAttack by exact name first, and only then falls back.
    void* function = FindFunctionAnyWay(melee, "Server_StartMeleeAttack");
    if (function == nullptr) function = FindFunctionAnyWay(melee, "StartMeleeAttack");
    if (function == nullptr) function = FindFunctionAnyWay(melee, "NetMulticast_ExecuteMeleeAction");
    if (function == nullptr) {
        if (!instance.meleeAttemptLogged) {
            instance.meleeAttemptLogged = true;
            log::Warn("MELEE '{}': no StartMeleeAttack on '{}' -- the swing cannot be requested through "
                      "this component",
                      instance.steamId, ue4::NameToString(ue4::NameOf(ue4::ClassOf(melee))));
        }
        return;
    }

    // What IS a melee action, as a type? The 32-byte parameter is a struct, and the struct's
    // own name -- and its field list -- is what turns "pass 32 bytes and hope" into a value
    // this mod could one day BUILD instead of borrowing.
    //
    // The earlier attempt at this printed "parameter 'action' is a Server_StartMeleeAttack of
    // type '<not a struct>'", which is nonsense twice over, and both halves of that nonsense
    // are now explained: the property's class was read with UObject::Class at +0x10, but a
    // property is an FField in this build (its class hangs off FField::ClassPrivate at +0x08,
    // as an FFieldClass whose first member is the class's FName) -- so the "class" printed was
    // whatever memory happened to hold. And the struct pointer was looked for with the name
    // "Struct", which is how a UStructProperty spells it, but is not how every property does.
    //
    // So: ask the field for its real class, then find the struct it points at by scanning the
    // property's own words for a live UObject, and print every field of that struct with its
    // offset, width and type. With the offsets in hand the captured template is decoded field
    // by field, which is how the two unexplained numbers at +4 and +8 stop being unexplained.
    if (!instance.meleeActionTypeLogged) {
        instance.meleeActionTypeLogged = true;
        const auto childProperties = [&](void* structure) {
            return ue4::ReadAt<void*>(
                reinterpret_cast<uintptr_t>(structure) + ue4::Get().layout.ustructChildProperties,
                nullptr);
        };
        const auto fieldClassName = [](void* field) {
            // NOT a UObject: a property is an FField in this build, and FFieldClass is a plain
            // C++ class with no UObject header -- so IsValidObject() says no to every one of
            // them and every type printed as "<unknown>". The class's own name is the first
            // member of the FFieldClass, and that is all this needs.
            void* fieldClass = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(field) + 0x08, nullptr);
            if (fieldClass == nullptr) return std::string("<no class>");
            const ue4::FName className =
                ue4::ReadAt<ue4::FName>(reinterpret_cast<uintptr_t>(fieldClass), ue4::FName{});
            const std::string text = ue4::NameToString(className);
            return text.empty() ? std::string("<no class name>") : text;
        };

        for (void* property = childProperties(function); property != nullptr;) {
            const std::string name = ue4::NameToString(
                ue4::ReadAt<ue4::FName>(reinterpret_cast<uintptr_t>(property) +
                                        static_cast<uintptr_t>(ue4::Properties().fieldName)));
            if (!name.empty() && name != "ReturnValue") {
                const std::string propertyClass = fieldClassName(property);
                const auto offset = ue4::ReadAt<int32_t>(
                    reinterpret_cast<uintptr_t>(property) +
                        static_cast<uintptr_t>(ue4::Properties().propertyOffset), -1);
                const auto size = ue4::ReadAt<int32_t>(
                    reinterpret_cast<uintptr_t>(property) +
                        static_cast<uintptr_t>(ue4::Properties().propertyElementSize), -1);
                log::Info("MELEE   parameter '{}' is a {} at +{} ({}B)", name, propertyClass, offset, size);

                // The struct this property describes, found by looking at the property itself
                // rather than by guessing a field name.
                void* structType = game::ReadObjectProperty(property, "Struct");
                if (structType == nullptr || !ue4::IsValidObject(structType)) {
                    structType = nullptr;
                    for (uintptr_t at = 0; at < 0x100; at += 8) {
                        void* candidate = ue4::ReadAt<void*>(
                            reinterpret_cast<uintptr_t>(property) + at, nullptr);
                        if (candidate == nullptr || !ue4::IsValidObject(candidate)) continue;
                        const std::string candidateClass =
                            ue4::NameToString(ue4::NameOf(ue4::ClassOf(candidate)));
                        log::Info("MELEE     word +0x{:X} -> '{}' (class '{}')", at,
                                  ue4::FullNameOf(candidate), candidateClass);
                        if (structType == nullptr &&
                            (candidateClass.find("ScriptStruct") != std::string::npos ||
                             candidateClass.find("Struct") != std::string::npos)) {
                            structType = candidate;
                        }
                    }
                }

                if (structType != nullptr && ue4::IsValidObject(structType)) {
                    const uint8_t* sample = ::pet::game::hooks::CapturedMeleeAction();
                    log::Info("MELEE   the parameter is of type '{}' -- its fields{}:",
                              ue4::NameToString(ue4::NameOf(structType)),
                              sample != nullptr ? ", decoded from the template in hand" : "");

                    for (void* field = childProperties(structType); field != nullptr;) {
                        const std::string fieldName = ue4::NameToString(
                            ue4::ReadAt<ue4::FName>(reinterpret_cast<uintptr_t>(field) +
                                                    static_cast<uintptr_t>(ue4::Properties().fieldName)));
                        const auto fieldOffset = ue4::ReadAt<int32_t>(
                            reinterpret_cast<uintptr_t>(field) +
                                static_cast<uintptr_t>(ue4::Properties().propertyOffset), -1);
                        const auto fieldSize = ue4::ReadAt<int32_t>(
                            reinterpret_cast<uintptr_t>(field) +
                                static_cast<uintptr_t>(ue4::Properties().propertyElementSize), -1);
                        const std::string typeName = ToLowerCopy(fieldClassName(field));

                        std::string decoded = "<no sample>";
                        if (sample != nullptr && fieldOffset >= 0 && fieldSize > 0 &&
                            fieldOffset + fieldSize <= 32) {
                            const uint8_t* at = sample + fieldOffset;
                            if (typeName.find("bool") != std::string::npos) {
                                decoded = std::format("{}", *at != 0 ? "true" : "false");
                            } else if (typeName.find("float") != std::string::npos && fieldSize == 4) {
                                float value = 0.0f;
                                std::memcpy(&value, at, sizeof(value));
                                decoded = std::format("{:.6f} (0x{:08X})", value,
                                                      *reinterpret_cast<const uint32_t*>(at));
                            } else if (typeName.find("double") != std::string::npos && fieldSize == 8) {
                                double value = 0.0;
                                std::memcpy(&value, at, sizeof(value));
                                decoded = std::format("{:.6f}", value);
                            } else if (typeName.find("name") != std::string::npos && fieldSize == 8) {
                                ue4::FName value{};
                                std::memcpy(&value, at, sizeof(value));
                                decoded = std::format("FName({}, {}) '{}'", value.comparisonIndex,
                                                      value.number, ue4::NameToString(value));
                            } else if ((typeName.find("object") != std::string::npos ||
                                        typeName.find("class") != std::string::npos) &&
                                       fieldSize == 8) {
                                void* value = nullptr;
                                std::memcpy(&value, at, sizeof(value));
                                decoded = value != nullptr && ue4::IsValidObject(value)
                                              ? ue4::FullNameOf(value)
                                              : std::format("{}", ue4::HexPointer(value));
                            } else if (fieldSize == 4) {
                                int32_t value = 0;
                                std::memcpy(&value, at, sizeof(value));
                                decoded = std::format("{} (0x{:X})", value, value);
                            } else if (fieldSize == 8) {
                                decoded = std::format("0x{:016X}",
                                                      ue4::ReadAt<uint64_t>(
                                                          reinterpret_cast<uintptr_t>(at), 0));
                            } else {
                                std::string hex;
                                for (int32_t i = 0; i < fieldSize && i < 16; ++i) {
                                    hex += std::format("{:02X}", at[i]);
                                }
                                decoded = hex;
                            }
                        }

                        log::Info("MELEE     {:<28} +{:<3} {:>3}B {:<16} {}", fieldName, fieldOffset,
                                  fieldSize, fieldClassName(field), decoded);
                        field = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(field) +
                                                       ue4::Properties().fieldNext,
                                                   nullptr);
                    }
                }
            }
            property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) +
                                              ue4::Properties().fieldNext,
                                          nullptr);
        }
    }

    ue4::Params params(function);
    if (!params.Valid()) return;

    // REPLAY a real action, caught off live traffic by the ProcessEvent hook -- or loaded
    // from the template the previous server run saved.
    //
    // The parameter is a 32-byte struct that this mod borrows rather than builds: a real one
    // arrives at the ProcessEvent hook every time anything on the map swings, and the bytes
    // are copied into this call. When nothing has swung yet in this session the cached
    // template from the previous run is used instead, which is what the operator asked for
    // ("不能将挥刀的动作保存到mod文件内吗为什么要现取呢").
    //
    // The reference mod reaches the same place with an inline hook on this same function; the
    // ProcessEvent hook the mod already owns delivers the same payload without patching any
    // game code.
    if (const uint8_t* captured = ::pet::game::hooks::CapturedMeleeAction()) {
        const int32_t offset = params.ParameterOffset("action");
        const int32_t size = params.ParameterSize("action");
        void* block = params.RawBlock();
        const int32_t blockSize = params.RawBlockSize();

        // The copy must END inside the block.
        //
        // This is the guard that was missing when the server exited with code 3 and a PetMod log
        // that stopped on the line before this call. The old guard only checked that the
        // parameter was at least 32 bytes WIDE; it never checked that 32 bytes starting at its
        // OFFSET still fit inside the block. A copy that runs past the allocation corrupts the
        // heap and the failure surfaces later, inside the game's own code, with nothing in the
        // log to point at it.
        if (offset >= 0 && size >= 32 && block != nullptr && offset + 32 <= blockSize) {
            std::memcpy(static_cast<uint8_t*>(block) + offset, captured, 32);
            const bool ok = ue4::Invoke(melee, function, params);

            // The origin is printed whenever it CHANGES, and the first few swings of a session
            // are always printed, because "the pet only swings when the owner swings" is a
            // question about how OFTEN this call happens, not about what it carries.
            const std::string origin = ::pet::game::hooks::MeleeActionOrigin();
            ++instance.meleeReplayCount;
            const uint64_t nowMs = NowMs();
            if (!instance.meleeAttemptLogged || instance.loggedMeleeOrigin != origin ||
                instance.meleeReplayCount <= 3 || nowMs - instance.lastMeleeLogMs > 60000) {
                instance.meleeAttemptLogged = true;
                instance.loggedMeleeOrigin = origin;
                instance.lastMeleeLogMs = nowMs;
                log::Info("MELEE '{}': swing #{} replayed through '{}' -- invoke {}, from {}",
                          instance.steamId, instance.meleeReplayCount,
                          ue4::NameToString(ue4::NameOf(function)), ok ? "ok" : "FAILED", origin);
            }
            return;
        }

        if (!instance.meleeAttemptLogged) {
            instance.meleeAttemptLogged = true;
            log::Warn("MELEE '{}': captured an action but cannot place it -- 'action' offset={} size={} "
                      "block={} blockSize={} (needs offset + 32 <= blockSize)",
                      instance.steamId, offset, size, ue4::HexPointer(block), blockSize);
        }
        return;
    }

    // Nothing captured yet: ask anyway with a zeroed block, so the request is on the record
    // even before any NPC has swung nearby.
    const bool ok = ue4::Invoke(melee, function, params);
    if (!instance.meleeAttemptLogged) {
        instance.meleeAttemptLogged = true;
        log::Info("MELEE '{}': called '{}' with an empty action block (no action captured yet) -- invoke {}",
                  instance.steamId, ue4::NameToString(ue4::NameOf(function)), ok ? "ok" : "FAILED");
    }
}

void PetManager::AimAtTarget(PetInstance& instance) {
    // Point the pet at what it is about to hit.
    //
    // Without this the swing lands wherever the pawn happens to be facing, which is a kick at
    // empty air with the target dying beside it -- the operator's exact words. Focus is the
    // controller's business, not the pawn's: AIController::SetFocus(AActor*) makes the brain
    // track a target, and the brain is what turns the body and drives the attack's aim.
    //
    // SetMeleeTarget is tried as well, because the guard pawn declares OnRep_MeleeTarget --
    // a notify whose existence implies a replicated MeleeTarget that something must set. Its
    // name is not assumed: it is looked up, and its absence is logged rather than silently
    // skipped, which is the mistake that cost several rounds earlier in this file.
    if (instance.aiController == nullptr || instance.target == nullptr) return;
    if (!ue4::IsValidObject(instance.aiController) || !ue4::IsValidObject(instance.target)) return;

    const auto callWithActor = [&](void* object, const char* functionName) {
        void* function = FindFunctionAnyWay(object, functionName);
        if (function == nullptr) return false;
        ue4::Params params(function);
        if (!params.Valid()) return false;

        bool wrote = false;
        for (const std::string& name : params.ParameterNames()) {
            if (name == "ReturnValue") continue;
            // Only the parameters wide enough to BE an object reference. A focus priority is a
            // one-byte enum and writing eight bytes over it is how memory gets corrupted.
            if (params.ParameterSize(name) >= 8 && params.SetObject(name, instance.target)) wrote = true;
        }
        return wrote && ue4::Invoke(object, function, params);
    };

    if (!instance.aimSurfaceLogged) {
        instance.aimSurfaceLogged = true;
        std::string controllerLevers;
        for (const char* candidate : {"SetFocus", "K2_SetFocalPoint", "SetFocalPoint", "K2_ClearFocus"}) {
            controllerLevers += std::format("{}{} ", candidate,
                                            FindFunctionAnyWay(instance.aiController, candidate) != nullptr
                                                ? "=yes"
                                                : "=no");
        }
        std::string pawnLevers;
        for (const char* candidate : {"SetMeleeTarget", "Server_SetMeleeTarget", "SetTarget"}) {
            pawnLevers += std::format("{}{} ", candidate,
                                      FindFunctionAnyWay(instance.actor, candidate) != nullptr ? "=yes"
                                                                                              : "=no");
        }
        log::Info("AIM '{}': controller [{}] pawn [{}]", instance.steamId, controllerLevers, pawnLevers);
    }

    // Turn the BODY, not the brain.
    //
    // The first attempt asked the controller for SetFocus, which does not exist on this build
    // -- the surface dump says so: controller [SetFocus=no K2_SetFocalPoint=yes ...]. The
    // reference mod's list names K2_SetFocalPoint for a reason, and the fix belongs one level
    // lower anyway: the pawn's own rotation is what the skeleton follows, so yawing the pawn
    // at the target is both the simplest lever and the one that cannot be overridden by a
    // brain that has its own opinion.
    const FVectorD petLocation = game::GetActorLocation(instance.actor);
    const FVectorD targetLocation = game::GetActorLocation(instance.target);
    constexpr double kRadiansToDegrees = 57.29577951308232;
    const double yaw = std::atan2(targetLocation.y - petLocation.y, targetLocation.x - petLocation.x) *
                       kRadiansToDegrees;

    const bool turned = game::SetActorRotation(instance.actor, yaw);

    // And ask the brain to track the same point, with the function that actually exists.
    bool focused = false;
    if (void* function = FindFunctionAnyWay(instance.aiController, "K2_SetFocalPoint")) {
        ue4::Params params(function);
        if (params.Valid()) {
            for (const std::string& name : params.ParameterNames()) {
                if (name == "ReturnValue") continue;
                if (params.SetVector(name, targetLocation)) {
                    focused = ue4::Invoke(instance.aiController, function, params);
                }
            }
        }
    }

    if (!instance.aimReported) {
        instance.aimReported = true;
        log::Info("AIM '{}': pawn yawed to {:.0f} deg ({}) and K2_SetFocalPoint {}", instance.steamId, yaw,
                  turned ? "applied" : "FAILED", focused ? "applied" : "not available");
    } else if (log::ShouldLogThrottled("pet.aim", 60)) {
        log::Debug("AIM '{}': yaw={:.0f} turned={} focalpoint={}", instance.steamId, yaw, turned, focused);
    }
}

void PetManager::SweepDuplicatePets(PetInstance& instance) {
    // A SECOND copy of the pet standing inside the pet.
    //
    // The operator's report is precise: "the pet has another radiation zombie's model
    // overlapping it, at its head". The appearance audit proved this pawn carries exactly
    // one character mesh on the server, so the second model is not a component of it -- it
    // is a second pawn. The startup stray sweep cannot see it: it looks only near the spot a
    // pet was last left at, and only for a few passes at boot.
    //
    // Candidates come from the worker's snapshot, so this costs nothing on the game thread,
    // and matching is by class name against the pet's own class -- the same comparison the
    // stray sweep uses.
    if (instance.actor == nullptr || !ue4::IsValidObject(instance.actor)) return;

    const uint64_t now = NowMs();
    if (now - instance.lastDupSweepMs < 5000) return;
    instance.lastDupSweepMs = now;

    const std::string petClass = ue4::NameToString(ue4::NameOf(ue4::ClassOf(instance.actor)));
    if (petClass.empty()) return;

    const FVectorD here = game::GetActorLocation(instance.actor);
    for (void* candidate : SnapshotCandidates()) {
        if (candidate == nullptr || candidate == instance.actor) continue;
        if (!ue4::IsValidObject(candidate)) continue;
        if (candidate == keeperActor_) continue;
        if (IsLivePet(candidate)) continue;

        const std::string candidateClass =
            ue4::NameToString(ue4::NameOf(ue4::ClassOf(candidate)));
        if (candidateClass != petClass) continue;

        const double distance = game::Distance(here, game::GetActorLocation(candidate));
        if (distance > 2000.0) continue;

        log::Warn("Pet {}: a SECOND '{}' is standing {:.0f} cm from the pet -- hiding it, this is the "
                  "overlapping model",
                  instance.steamId, petClass, distance);
        ApplyInert(candidate);
        // Hold it as the class keeper if there is none: parked and invisible it still keeps the
        // blueprint loaded, which is the only job the keeper has.
        if (keeperActor_ == nullptr || !ue4::IsValidObject(keeperActor_)) keeperActor_ = candidate;
    }
}

// --- make the pet blind to its owner, at the level where "who is an enemy" is decided -------
//
// The three levers that did NOT work, and why, so nobody walks them again:
//   * clearing the controller's focus -- the guard's attack does not go through focus, so the
//     block never armed;
//   * dropping the melee call when a player was involved -- the chase and the pose continue, only
//     the damage stops, which is exactly what the operator saw ("一直砍但不掉血");
//   * the damage guard -- protects the health bar, not the eyes.
//
// What is left, and what the reference mod's own string table points at
// (GetAIPerceptionComponent / RequestStimuliListenerUpdate / ForgetAll), is the PERCEPTION
// FILTER: every sense config carries DetectionByAffiliation
// (FAISenseAffiliationFilter: bDetectEnemies / bDetectNeutrals / bDetectFriendlies, one bit
// each in a single byte). Turning off neutrals and friendlies means the owner is not merely
// ignored after the fact -- he is never perceived at all, so the brain cannot choose him, while
// zombies (enemies) stay fully visible and the pet keeps fighting on its own.
void PetManager::MakeBlindToOwner(PetInstance& instance) {
    const uint64_t now = NowMs();
    if (now - instance.lastAffiliationFixMs < 30000) return;
    instance.lastAffiliationFixMs = now;

    if (instance.aiController == nullptr || !ue4::IsValidObject(instance.aiController)) return;
    if (instance.perception == nullptr || !ue4::IsValidObject(instance.perception)) {
        instance.perception = game::CallReturnObject(instance.aiController, "GetAIPerceptionComponent");
        if (instance.perception == nullptr || !ue4::IsValidObject(instance.perception)) return;
    }

    // EVERY BRANCH SPEAKS. The first version of this function returned silently when a property
    // was missing, so the log showed no line at all and the change looked applied when nothing
    // had happened -- the exact failure mode this project keeps punishing.
    const auto dumpPropertiesMatching = [&](void* object, const char* label,
                                            std::initializer_list<std::string_view> keywords) {
        int printed = 0;
        int depth = 0;
        for (void* cursor = ue4::ClassOf(object); cursor != nullptr && depth < 8; ++depth) {
            for (void* property = ue4::ReadAt<void*>(
                     reinterpret_cast<uintptr_t>(cursor) + ue4::Get().layout.ustructChildProperties, nullptr);
                 property != nullptr;) {
                const std::string name = ue4::NameToString(
                    ue4::ReadAt<ue4::FName>(reinterpret_cast<uintptr_t>(property) +
                                            static_cast<uintptr_t>(ue4::Properties().fieldName)));
                const bool interesting = [&] {
                    for (std::string_view keyword : keywords) {
                        if (name.find(keyword) != std::string::npos) return true;
                    }
                    return false;
                }();
                if (interesting) {
                    const int32_t offset = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) +
                            static_cast<uintptr_t>(ue4::Properties().propertyOffset), -1);
                    const int32_t size = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) +
                            static_cast<uintptr_t>(ue4::Properties().propertyElementSize), -1);
                    const uint8_t value = offset >= 0
                                              ? ue4::ReadAt<uint8_t>(
                                                    reinterpret_cast<uintptr_t>(object) +
                                                        static_cast<uintptr_t>(offset), 0)
                                              : 0;
                    log::Info("Pet {}: PERCEPTION {} '{}' offset={} size={} first byte={}", instance.steamId,
                              label, name, offset, size, value);
                    ++printed;
                }
                property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) +
                                                  ue4::Properties().fieldNext, nullptr);
            }
            void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) +
                                                ue4::Get().layout.ustructSuper, nullptr);
            if (next == cursor) break;
            cursor = next;
        }
        if (printed == 0) {
            log::Warn("Pet {}: PERCEPTION {}: no property matched -- the field this mod is looking for has a "
                      "different name on this build", instance.steamId, label);
        }
    };

    dumpPropertiesMatching(instance.perception, "component", {"Config", "Sense", "Sight", "Hear", "Detect",
                                                              "Affili", "Team"});

    for (const char* senseProperty : {"SightConfig", "HearingConfig", "DamageConfig"}) {
        void* sense = game::ReadObjectProperty(instance.perception, senseProperty);
        if (sense == nullptr || !ue4::IsValidObject(sense)) {
            log::Info("Pet {}: PERCEPTION '{}' is not an object property on this component", instance.steamId,
                      senseProperty);
            continue;
        }
        dumpPropertiesMatching(sense, senseProperty, {"Affili", "Detect"});
    }

    // THE ARRAY, NOT A NAME. This is what the dump finally said:
    //
    //     PERCEPTION component 'SensesConfig' offset=176 size=16      <- TArray<UAISenseConfig*>
    //     PERCEPTION 'SightConfig' is not an object property ...
    //     PERCEPTION 'HearingConfig' is not an object property ...
    //
    // SightConfig / HearingConfig / DamageConfig are C++ accessors on AIPerceptionComponent, not
    // UPROPERTYs, so looking them up by name could never find them -- and because the first
    // version returned silently, the whole filter looked applied while nothing at all happened.
    // The configs live in one array, and each element is walked here.
    const int32_t sensesOffset = FindPropertyOffset(ue4::ClassOf(instance.perception), "SensesConfig");
    if (sensesOffset < 0) {
        log::Warn("Pet {}: the perception component has no 'SensesConfig' property; the affiliation filter "
                  "cannot be applied on this build", instance.steamId);
        return;
    }

    const auto arrayAddress = reinterpret_cast<uintptr_t>(instance.perception) + static_cast<uintptr_t>(sensesOffset);
    void* senseData = ue4::ReadAt<void*>(arrayAddress, nullptr);
    const int32_t senseCount = ue4::ReadAt<int32_t>(arrayAddress + 8, 0);
    if (senseData == nullptr || senseCount <= 0) {
        log::Warn("Pet {}: SensesConfig is empty (data={} count={}); nothing to filter", instance.steamId,
                  ue4::HexPointer(senseData), senseCount);
        return;
    }

    bool wroteAny = false;
    for (int32_t index = 0; index < senseCount && index < 8; ++index) {
        void* sense = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(senseData) +
                                             static_cast<uintptr_t>(index) * sizeof(void*), nullptr);
        if (sense == nullptr || !ue4::IsValidObject(sense)) continue;

        const std::string senseClass = ue4::NameToString(ue4::NameOf(ue4::ClassOf(sense)));
        dumpPropertiesMatching(sense, "SensesConfig[]", {"Affili", "Detect"});

        const int32_t offset = FindPropertyOffset(ue4::ClassOf(sense), "DetectionByAffiliation");
        if (offset < 0) {
            log::Info("Pet {}: SensesConfig[{}] '{}' has no 'DetectionByAffiliation' property", instance.steamId,
                      index, senseClass);
            continue;
        }

        const auto address = reinterpret_cast<uintptr_t>(sense) + static_cast<uintptr_t>(offset);
        const uint8_t before = ue4::ReadAt<uint8_t>(address, 0xFF);
        const uint8_t wanted = 0x01;   // bDetectEnemies only
        if (before == wanted) continue;

        std::memcpy(reinterpret_cast<void*>(address), &wanted, 1);
        wroteAny = true;
        log::Info("Pet {}: SensesConfig[{}] '{}'.DetectionByAffiliation {} -> {} (enemies only -- the owner "
                  "is not perceived at all, so it cannot be chosen; zombies still are)",
                  instance.steamId, index, senseClass, before, wanted);
    }

    // The senses only re-read their config when the listener is refreshed.
    if (wroteAny) {
        if (void* function = FindFunctionAnyWay(instance.perception, "RequestStimuliListenerUpdate")) {
            ue4::Params params(function);
            if (params.Valid()) ue4::Invoke(instance.perception, function, params);
        }
    }
    return;

    for (const char* senseProperty : {"SightConfig", "HearingConfig", "DamageConfig"}) {
        void* sense = game::ReadObjectProperty(instance.perception, senseProperty);
        if (sense == nullptr || !ue4::IsValidObject(sense)) continue;

        const int32_t offset = FindPropertyOffset(ue4::ClassOf(sense), "DetectionByAffiliation");
        if (offset < 0) continue;

        const auto address = reinterpret_cast<uintptr_t>(sense) + static_cast<uintptr_t>(offset);
        const uint8_t before = ue4::ReadAt<uint8_t>(address, 0xFF);
        const uint8_t wanted = 0x01;   // bDetectEnemies only
        if (before == wanted) continue;

        std::memcpy(reinterpret_cast<void*>(address), &wanted, 1);
        log::Info("Pet {}: {}.DetectionByAffiliation {} -> {} (enemies only -- the owner is no longer "
                  "perceived at all, so it cannot be chosen; zombies still are)",
                  instance.steamId, senseProperty, before, wanted);
    }

    // The senses only re-read their config when the listener is refreshed.
    if (void* function = FindFunctionAnyWay(instance.perception, "RequestStimuliListenerUpdate")) {
        ue4::Params params(function);
        if (params.Valid()) ue4::Invoke(instance.perception, function, params);
    }
}

// --- the last layer: whoever it is aiming at, if that is a person, drop it --------------------
//
// SIX LAYERS WERE TRIED BEFORE THIS ONE, AND THE LIVE LOG RULED EACH OUT IN TURN. They are
// listed here so nobody walks them again:
//
//   1. the team id on the pawn      -- set to the owner's ('_genericTeamId on the pawn: 1 -> 0',
//                                      log 21:19:59.617) and the pet still swung at him;
//   2. the team id on the controller-- the property does not exist there ('the AI controller has
//                                      no _genericTeamId property', same second);
//   3. the perception affiliation    -- already 'enemies only' (PERCEPTION SensesConfig[]
//                                      'DetectionByAffiliation' ... first byte=1), so there was
//                                      nothing left to switch off;
//   4. clearing the controller's focus-- the guard's attack does not go through focus;
//   5. dropping the melee call       -- the chase and the pose continue, only the damage stops
//                                      ("一直砍但不掉血");
//   6. the damage guard              -- protects the health bar, not the eyes.
//
// What is left, and what this function now does, is to attack the TARGET ITSELF on every
// surface it is reachable from, and to say so in the log. The reasons the two sources that
// existed before were not enough:
//
//   * GetMeleeTarget on the pawn -- a replicated property (ArmedNPCBase declares
//     OnRep_MeleeTarget), so it is only set once the game has decided to attack. A guard
//     walking towards a player it intends to hit has no melee target yet.
//   * GetFocusActor on the controller -- the guard brain does not focus its target.
//
// The source that answers the real question is the PERCEPTION COMPONENT, because that is where
// the affiliation verdict lives: whoever the pet's brain considers HOSTILE is who it is
// allowed to attack, and a player in that list is the bug, caught at the deciding step rather
// than after the swing.
//
// Clearing a player therefore means three things at once, and they are all needed:
//   ForgettAll/RequestStimuliListenerUpdate -- the brain re-perceives from scratch (and, with
//     the team id fixed, perceives the owner as a friendly);
//   ClearActorFocus                     -- the aim goes;
//   SetMeleeTarget(nullptr)             -- the replicated attack target goes, so no swing is
//     already on its way to a person.
// Then the ordinary tick re-acquires a CREATURE, so this never leaves the pet passive.
//
// WHAT THIS FUNCTION IS CAREFUL ABOUT:
//   * it runs only in native-AI mode; when the mod owns the controller, selection is already
//     the whole story and steering the navigator here would be two drivers on one wheel;
//   * `Pet.NeverTargetPlayers=false` turns it off entirely, which is the escape hatch on a
//     live server;
//   * the perception probe costs a reflected call and leaks the engine's out-array (see
//     game::ReadPerceivedHostileActors), so it only runs while a player is actually within
//     sight of the pet -- never on an empty server, and never in a loop of its own.
void PetManager::ContainPlayerTargets(PetInstance& instance) {
    if (log::ShouldLogThrottled("pet.player_target_check", 1) == false) return;  // once a second at most
    if (instance.actor == nullptr || !ue4::IsValidObject(instance.actor)) return;

    // --- 把"这一刀该不该由模组负责"告诉钩子那一侧（见 hooks.h 的说明）------------
    //
    // 这两件事只有这里知道，而拦掉"引擎朝主人乱挥"正需要它们。每秒发布一次，而且**放在
    // 下面所有早退之前** —— 中断/关闭配置这些分支不应该让钩子拿着过期的事实做判断。
    ::pet::game::hooks::SetPetEngaged(instance.target != nullptr);
    ::pet::game::hooks::SetPlayerWithinMeleeRange(
        PlayerWithinRadiusOf(instance, std::max(300.0, config::Get().tuning.attackRange)));

    if (instance.aiController == nullptr || !ue4::IsValidObject(instance.aiController)) return;

    const auto& settings = config::Get().pet;
    if (!settings.neverTargetPlayers) {
        if (log::ShouldLogThrottled("pet.player_filter_off", 300)) {
            log::Warn("Pet {}: Pet.NeverTargetPlayers is OFF -- a player the pet's own brain picks "
                      "will NOT be cleared",
                      instance.steamId);
        }
        return;
    }

    // The pet's own aim, first: it is the cheapest source and the one the mod can always clear.
    ContainIfPlayer(instance, game::CallReturnObject(instance.actor, "GetMeleeTarget"),
                    "the pet's melee target");
    ContainIfPlayer(instance, game::CallReturnObject(instance.aiController, "GetFocusActor"),
                    "the AI controller's focus");

    // ...and only then the expensive one: who does its brain think is an enemy?
    // Skipped unless a player is near enough for this to be a question worth asking.
    if (!PlayerWithinSightOf(instance)) return;

    if (instance.perception == nullptr || !ue4::IsValidObject(instance.perception)) {
        instance.perception = game::CallReturnObject(instance.aiController, "GetAIPerceptionComponent");
        if (instance.perception == nullptr || !ue4::IsValidObject(instance.perception)) return;
    }

    std::string diagnosis;
    const std::vector<void*> hostiles = game::ReadPerceivedHostileActors(instance.perception, &diagnosis);
    if (log::ShouldLogThrottled("pet.hostile_probe", 60)) {
        log::Info("Pet {}: its own brain perceives {} hostile actor(s) [{}]", instance.steamId, hostiles.size(),
                  diagnosis);
    }
    for (void* hostile : hostiles) {
        ContainIfPlayer(instance, hostile, "the pet's own hostile perception");
    }
}

bool PetManager::PlayerWithinSightOf(PetInstance& instance) {
    return PlayerWithinRadiusOf(instance, config::Get().tuning.sightRadius);
}

bool PetManager::PlayerWithinRadiusOf(PetInstance& instance, double radius) {
    // Reads the worker thread's snapshot, like every other scan in this file: one object-array
    // walk on the game thread once dropped the engine to 33 events/s and tripped UE4's
    // "Hang detected on GameThread" watchdog.
    if (instance.actor == nullptr || !ue4::IsValidObject(instance.actor)) return false;
    const FVectorD here = game::GetActorLocation(instance.actor);
    for (void* candidate : SnapshotCandidates()) {
        if (candidate == nullptr || candidate == instance.actor) continue;
        if (candidate != instance.ownerPawn && !ue4::IsValidObject(candidate)) continue;
        if (candidate != instance.ownerPawn && !game::IsPlayerControlled(candidate)) continue;
        if (game::Distance(here, game::GetActorLocation(candidate)) <= radius) return true;
    }
    return false;
}

bool PetManager::ContainIfPlayer(PetInstance& instance, void* target, const char* source) {
    if (target == nullptr || !ue4::IsValidObject(target)) return false;

    std::unordered_set<void*> excluded;
    excluded.insert(instance.actor);
    if (instance.ownerPawn != nullptr) excluded.insert(instance.ownerPawn);

    const game::rules::PawnClass classification =
        game::ClassifyPawn(target, target == instance.ownerPawn, target == instance.actor, excluded,
                           instance.petClassName);
    if (classification.kind != game::rules::PawnKind::Player) return false;

    // Everything that can hold a player as "the thing I am about to hit" is dropped, oldest
    // first: the replicated melee target, the focus, and finally the perception memory that
    // produced them.
    game::ClearActorFocus(instance.aiController);
    ClearPawnMeleeTarget(instance.actor);
    if (instance.perception != nullptr && ue4::IsValidObject(instance.perception)) {
        const bool forgotten = game::ForgetPerceivedActors(instance.perception);
        if (forgotten) {
            RequestStimuliListenerUpdate(instance.perception);
        }
        if (!forgotten && log::ShouldLogThrottled("pet.no_forgetall", 120)) {
            log::Warn("Pet {}: ForgetAll is not on its perception component -- a player it has "
                      "already perceived can only be cleared through the melee target and the focus",
                      instance.steamId);
        }
    }

    // The mod's own target, if it is the same pawn: dropping it forces the next tick's
    // AcquireTarget to run its scan and pick the nearest CREATURE, which is what keeps the
    // pet fighting instead of standing still after a player is cleared.
    if (instance.target == target) {
        instance.target = nullptr;
        instance.targetAcquiredMs = 0;
        instance.hitsOnTarget = 0;
        ApplyTargetOverride(instance, nullptr);
        log::Warn("Pet {}: cleared its own target {} and will re-acquire a creature",
                  instance.steamId, game::ShortNameOf(target));
    }

    LogPlayerRejected(instance, target, classification, source);
    return true;
}

bool PetManager::ClearPawnMeleeTarget(void* pawn) {
    // SetMeleeTarget is declared on Prisoner and on ArmedNPCBase (CONTROL-SURFACE dump, log
    // 21:19:59.75x and 03:36:08.48x), and the pet is an ArmedNPCBase -- which is why the guard
    // brain's swing goes through it. Writing nullptr is the same thing SCUM itself does when a
    // guard loses its prey.
    if (pawn == nullptr || !ue4::IsValidObject(pawn)) return false;
    void* function = FindFunctionAnyWay(pawn, "SetMeleeTarget");
    if (function == nullptr) return false;

    ue4::Params params(function);
    if (!params.Valid()) return false;
    for (const std::string& name : params.ParameterNames()) {
        if (name == "ReturnValue") continue;
        params.SetObject(name, nullptr);
        break;
    }
    return ue4::Invoke(pawn, function, params);
}

bool PetManager::RequestStimuliListenerUpdate(void* perception) {
    // The reference mod calls this after switching senses off; here it is what makes the pet
    // re-run its affiliation checks after the perception memory has been dropped, so the
    // owner comes back as a friendly rather than staying forgotten-but-hostile.
    if (perception == nullptr || !ue4::IsValidObject(perception)) return false;
    if (ue4::FindFunctionOnObject(perception, "RequestStimuliListenerUpdate") == nullptr) return false;
    return ue4::CallNoArgs(perception, "RequestStimuliListenerUpdate");
}

void LogPlayerRejected(PetInstance& instance, void* pawn, const game::rules::PawnClass& classification,
                       const char* what) {
    // NEVER HIDDEN, ONLY THROTTLED. The operator's complaint is repeated behaviour, so the log
    // has to be readable during combat -- but the FIRST time a given pawn is refused is the
    // line that proves the filter works, and that one is always printed.
    const bool firstForThisPawn = instance.lastLoggedPlayerTarget != pawn;
    if (!firstForThisPawn && !log::ShouldLogThrottled("pet.player_rejected", 10)) return;
    instance.lastLoggedPlayerTarget = pawn;

    std::string evidence;
    const game::PlayerPawnTest test = game::IsPlayerPawn(pawn, &evidence);
    log::Warn("TargetFilter: rejected player pawn {} ({}) -- {}; it is a {} ({}); test #{} says '{}'; "
              "re-acquiring creature",
              game::ShortNameOf(pawn), game::ClassNameOf(pawn), what,
              game::rules::PawnKindName(classification.kind), classification.reason,
              static_cast<int>(test), evidence);
    // The build-level question ("which of the three tests actually answers on this server") is
    // announced once per session by this call, not once per rejection.
    game::LogPlayerTestOnce(test, classification.className, evidence);
}

// --- which NPC classes could carry a UNIQUE appearance? ---------------------------------------
//
// The operator's requirement is explicit: the pet may change appearance, the wild zombies and
// guards may not, and no pak may be forced on every player. A client pak replaces an ASSET PATH,
// so "pet only" is only possible if the pet's class references a mesh that nothing else in the
// world uses -- and that is a question about the content, not about code.
//
// This answers it in one pass, on the worker thread (never the game thread: the walk costs
// seconds): every loaded Guard/Zombie/NPC class, the mesh its class default object carries, and
// how many classes share that mesh. A mesh used by exactly one class is a candidate; a mesh used
// by five is the shared radiation-guard body that must not be touched.
constexpr int32_t kAppearanceClassCap = 400;   // 普查最多检查多少个类（防止一次走到底把线程拖死）

void PetManager::SurveyAppearanceClasses() {
    // TWO PASSES OVER A BOUNDED WINDOW, WITH EVERY DECLARATION AT THE TOP.
    //
    // History: the full 1.63M-slot walk takes ~1.8 hours at the measured ~4 ms per guarded slot;
    // the CDO route returned nothing (401 CDOs, 7 Mesh components, 0 skeletal meshes -- a blueprint
    // class does not carry its mesh on the class default object); the worker-thread snapshot route
    // waited 200 s and stayed empty, because that thread's liveness has been unreliable all night.
    // What works: a bounded window that finishes in ~3.5 minutes, the cheap class test (one pointer
    // compare per slot), and reading meshes from LIVE INSTANCES -- the only read this mod has got
    // right every single time.
    {
        // Wait for the world before measuring it. The first two runs scanned a 52,090-slot array
        // (the server had only just booted) and found placeholders -- 285 "live pawns", none with a
        // mesh. Real characters exist only once the world has streamed in.
        for (int wait = 0; wait < 60 && ue4::ObjectCount() < 1000000; ++wait) {
            if (wait == 0) log::Info("APPEARANCE-LIVE: waiting for the world to stream in (array {} slots)",
                                     ue4::ObjectCount());
            std::this_thread::sleep_for(std::chrono::seconds(5));
        }
        const int32_t totalSlotsNow = ue4::ObjectCount();
        // Both passes walk the WHOLE array. The old "bounded window" was built on a cost estimate
        // (~4 ms per slot) that the 02:21 run disproved: 400,000 slots took 1.3 s, i.e. ~3 us a
        // slot, so the full 1.63M-slot array costs ~15 s -- and a window cannot be trusted anyway
        // (classes and instances are not where the head/tail guess assumed: the tail window found
        // only 149 live pawns and the 52k boot window found 285).
        const int32_t windowSlots = totalSlotsNow;
        const int32_t instanceStart = 0;
        void* uclassOfClass = ue4::FindClass("Class");
        if (uclassOfClass == nullptr) {
            log::Warn("APPEARANCE-LIVE: cannot resolve the UClass class; survey skipped");
            return;
        }
        log::Info("APPEARANCE-LIVE: two passes over the whole {} object slots", windowSlots);

        // pass 1 -- the character mesh component classes.
        //
        // The first version of this pass asked for classes whose NAME contains Pawn/Character/
        // Zombie/Guard/NPC/Prisoner and got 916 of them -- but the key was far too loose: the 03:34
        // run's 1,091 "live pawns" turned out to be instances of CharacterMovementComponent,
        // PawnActionsComponent, CharacterSoundComponent and -- the one that matters --
        // ConZCharacterSkeletalMeshComponent. Those component instances ARE the answer the survey
        // was looking for: each one belongs to one character and carries that character's
        // SkeletalMesh, so the table can be built straight off them without ever needing to name a
        // pawn class.
        std::vector<void*> meshComponentClasses;
        for (int32_t index = 0; index < windowSlots; ++index) {
            void* object = ue4::ObjectAt(index);
            if (object == nullptr) continue;
            if (ue4::ClassOf(object) != uclassOfClass) continue;
            const std::string klass = ue4::NameToString(ue4::NameOf(object));
            if (klass.empty() || klass.rfind("Default__", 0) == 0) continue;
            if (klass.find("SkeletalMeshComponent") == std::string::npos) continue;
            meshComponentClasses.push_back(object);
        }
        log::Info("APPEARANCE-LIVE: pass 1 done -- {} skeletal-mesh-component class(es)", meshComponentClasses.size());

        // pass 2 -- every live mesh component: the mesh it draws, and the class of the pawn that
        // owns it. "SkeletalMesh" is a property read this mod has proved works on a component (the
        // PETMESH dump printed asset='.../SK_M1_Garand' from exactly this read).
        std::map<std::string, std::map<std::string, int32_t>> meshToClasses;
        int32_t liveComponents = 0;
        int32_t meshlessComponents = 0;
        for (int32_t index = instanceStart; index < totalSlotsNow; ++index) {
            void* object = ue4::ObjectAt(index);
            if (object == nullptr) continue;
            // A CDO is not a live component. It shares its class with the real instances but carries
            // no mesh of its own -- which is why 1201 "live pawns" all read '<none>' in the first
            // version: pass 2 was counting class-default objects. They are named Default__<Class>.
            {
                const std::string instanceName = ue4::NameToString(ue4::NameOf(object));
                if (instanceName.rfind("Default__", 0) == 0) continue;
            }
            void* klass = ue4::ClassOf(object);
            bool isMeshComponent = false;
            for (void* candidate : meshComponentClasses) { if (candidate == klass) { isMeshComponent = true; break; } }
            if (!isMeshComponent) continue;
            ++liveComponents;
            void* asset = game::ReadObjectProperty(object, "SkeletalMesh");
            if (asset == nullptr || !ue4::IsValidObject(asset)) {
                asset = game::ReadObjectProperty(object, "StaticMesh");
            }
            const std::string assetName = asset != nullptr && ue4::IsValidObject(asset)
                                              ? ue4::NameToString(ue4::NameOf(asset))
                                              : std::string("<none>");
            if (assetName == "<none>") ++meshlessComponents;
            // The pawn that owns this component. Outer first (that is the actor for a component
            // created in a blueprint), then the Owner property as a fallback.
            void* owner = ue4::OuterOf(object);
            if (owner == nullptr || !ue4::IsValidObject(owner) ||
                ue4::ClassOf(owner) == uclassOfClass) {
                void* propertyOwner = game::ReadObjectProperty(object, "Owner");
                if (propertyOwner != nullptr && ue4::IsValidObject(propertyOwner)) owner = propertyOwner;
            }
            std::string ownerClass = "<unknown>";
            if (owner != nullptr && ue4::IsValidObject(owner)) {
                ownerClass = ue4::NameToString(ue4::NameOf(ue4::ClassOf(owner)));
                if (ownerClass.empty()) ownerClass = "<unnamed>";
            }
            ++meshToClasses[assetName][ownerClass];
        }
        log::Info("APPEARANCE-LIVE: pass 2 done -- {} live mesh component(s) ({} without a mesh), {} distinct mesh(es)",
                  liveComponents, meshlessComponents, meshToClasses.size());
        for (const auto& [meshName, classes] : meshToClasses) {
            std::string list;
            int32_t total = 0;
            for (const auto& [klass, count] : classes) {
                total += count;
                if (!list.empty()) list += ", ";
                if (list.size() < 300) list += klass + " x" + std::to_string(count);
            }
            log::Info("APPEARANCE-LIVE {} mesh='{}' <- {} instance(s) across {} class(es): {}",
                      classes.size() == 1 ? "[SINGLE-CLASS]" : "[shared]", meshName, total, classes.size(), list);
        }
        log::Info("APPEARANCE-LIVE: survey finished");
    }
    return;

    std::map<std::string, std::vector<std::string>> assetToClasses;
    std::map<std::string, std::string> classToAsset;

    // BOUNDED WINDOW, and the reason is measured: the per-slot guarded read costs ~4 ms here
    // (52,090 slots took 3 min 32 s), so a full 1.63M-slot walk would need about 1.8 HOURS --
    // which is why the last runs looked "dead" when they were merely crawling. Classes are
    // loaded early in the array, so the first window carries them; the window is capped and the
    // cap is printed so nobody mistakes a partial table for a complete one.
    const int32_t totalSlots = ue4::ObjectCount();
    const int32_t surveyCount = totalSlots > 400000 ? 400000 : totalSlots;
    log::Info("APPEARANCE-SURVEY: walking the first {} of {} object slots (bounded window; classes capped at {})", surveyCount, totalSlots,
              kAppearanceClassCap);
    int32_t surveyedClasses = 0;
    int32_t classObjectsSeen = 0;
    int32_t nameMatched = 0;
    int32_t cdoFound = 0;
    int32_t meshFound = 0;
    std::string sampleNames;
    int32_t nextProgressAt = 5000;
    void* classOfClass = ue4::FindClass("Class");
    log::Info("APPEARANCE-SURVEY: UClass-of-UClass = {}", ue4::HexPointer(classOfClass));
    if (classOfClass == nullptr) { log::Warn("APPEARANCE-SURVEY: cannot resolve the UClass class; aborting"); return; }

    for (int32_t index = 0; index < surveyCount; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr) continue;
        // CHEAP CLASS TEST FIRST: a single pointer comparison against the UClass-of-UClass,
        // instead of ObjectIsA (which resolves names and walks the super chain for EVERY one of
        // the 1.6M slots -- three runs of this walk died here). Everything expensive now happens
        // only for objects that really are classes, of which there are a few thousand.
        if (ue4::ClassOf(object) != classOfClass) continue;
        if (!ue4::ObjectIsA(object, "Class")) continue;
        ++classObjectsSeen;
        { const std::string sample = ue4::NameToString(ue4::NameOf(object));
          if (!sample.empty() && sample.rfind("Default__", 0) != 0 && sampleNames.size() < 400) {
              if (!sampleNames.empty()) sampleNames += ",";
              sampleNames += sample; } }

        const std::string klass = ue4::NameToString(ue4::NameOf(object));
        if (klass.empty() || klass.rfind("Default__", 0) == 0) continue;
        if (klass.find("Guard") == std::string::npos && klass.find("Zombie") == std::string::npos &&
            klass.find("NPC") == std::string::npos && klass.find("Prisoner") == std::string::npos) {
            continue;
        }
        ++nameMatched;

        void* cdo = ue4::FindClassDefaultObject(object);
        if (cdo == nullptr || !ue4::IsValidObject(cdo)) continue;
        ++cdoFound;
        if (++surveyedClasses > kAppearanceClassCap) break;

        void* mesh = game::ReadObjectProperty(cdo, "Mesh");
        if (mesh != nullptr && ue4::IsValidObject(mesh)) ++meshFound;
        if (mesh == nullptr || !ue4::IsValidObject(mesh)) continue;

        void* asset = game::ReadObjectProperty(mesh, "SkeletalMesh");
        if (asset == nullptr || !ue4::IsValidObject(asset)) continue;

        if (index >= nextProgressAt) {
            nextProgressAt += 5000;
            log::Info("APPEARANCE-SURVEY: progress {} / {} slots, {} class(es) examined so far", index, ue4::ObjectCount(),
                      surveyedClasses);
        }
        // LIGHTWEIGHT: the asset's own name, not a fully resolved path.
        // FullNameOf allocates and walks the name pool for EVERY object in a 1.6M-slot walk --
        // that is the call that kept taking the survey thread down. The asset name is enough to
        // count uniqueness, and it is a single FName lookup.
        const std::string assetName = ue4::NameToString(ue4::NameOf(asset));
        if (assetName.empty() || assetName == "None") continue;
        assetToClasses[assetName].push_back(klass);
        classToAsset[klass] = assetName;
    }

    log::Info("APPEARANCE-SURVEY: class objects seen={}, name-matched={}, CDO found={}, Mesh found={}",
              classObjectsSeen, nameMatched, cdoFound, meshFound);
    log::Info("APPEARANCE-SURVEY: sample class names: {}", sampleNames);
    log::Info("APPEARANCE-SURVEY: {} class(es) with a skeletal mesh, {} distinct mesh(es)",
              classToAsset.size(), assetToClasses.size());

    int uniqueCount = 0;
    for (const auto& [asset, classes] : assetToClasses) {
        std::string list;
        for (const std::string& klass : classes) {
            if (!list.empty()) list += ", ";
            if (list.size() < 300) list += klass;
        }
        const bool unique = classes.size() == 1;
        if (unique) ++uniqueCount;
        log::Info("APPEARANCE-SURVEY {} mesh='{}' <- {} class(es): {}", unique ? "[UNIQUE]" : "[shared]",
                  asset, classes.size(), list);
    }
    log::Info("APPEARANCE-SURVEY: {} mesh(es) are used by exactly one class -- those are the only ones a "
              "client-side skin pak can change without touching anything else", uniqueCount);
}

void PetManager::RunCombat(PetInstance& instance, double /*deltaSeconds*/, const mode::ModePolicy& policy) {
    if (instance.aiController == nullptr || instance.target == nullptr) return;

    const auto& tuning = config::Get().tuning;
    // 攻击距离是模式换算后的值：护卫与自动模式等于 Global.AttackRange 原值
    // （需求只要求改"打谁、走多远"，没有要求改"打得多远"），自由模式放宽到 1.5 倍。
    const double attackRange = tuning.attackRange * policy.attackRangeMultiplier;
    // 追不上多久算追不上：模式给的基准值，护卫模式另有一条"目标久未重新评分就放弃"的
    // 硬上限（见 mode::ChaseAbandonMs）—— 那条是为了不让追不上的目标把宠物一路带离主人。
    const double chaseAbandonMs = mode::ChaseAbandonMs(
        policy, instance.targetAcquiredMs == 0 ? 0.0
                                              : static_cast<double>(NowMs() - instance.targetAcquiredMs));
    const FVectorD petLocation = game::GetActorLocation(instance.actor);
    const FVectorD targetLocation = game::GetActorLocation(instance.target);
    const double distance = game::Distance(petLocation, targetLocation);

    // An armed NPC walks itself -- but it will not walk AT anything.
    //
    // Its controller has no SetTargetOverride, so the mod cannot point its brain at a
    // target; and its own brain is a GUARD brain, whose idle state is literally named
    // NPCControllerStateGuardReturnToPost. Left entirely alone it therefore holds its
    // ground and lets the zombies come to it. That is what the operator saw: the mod's
    // damage channel was firing (six hospital zombies took 400 each in one pass) while the
    // pet stood still, so from the player's seat the pet "never attacks" -- the killing was
    // invisible because the pet never moved.
    //
    // So the mod does drive the APPROACH. What it still does not do is StopMovement or
    // SetActorFocus: issuing a stop against a navigator that is already running its own
    // state machine is what produced the two-movers-fighting-over-one-pawn sliding, and
    // the hysteresis below already keeps the approach from chattering.
    // Close the dead zone.
    //
    // The old shape was "move while distance > attackRange * 1.3, damage while distance <=
    // attackRange", which leaves 300..390 cm as a band where the pet neither moves nor
    // attacks. The live log is what that looks like from the operator's seat:
    //
    //   closing on BP_Zombie_Hospital_Normal_C_... -- 359 cm
    //   closing on ... -- 315 cm
    //   closing on ... -- 315 cm      <- and it stayed there, doing nothing, for 40+ seconds
    //
    // -- a zombie parked right in front of the pet, and the pet standing still. The
    // hysteresis was there to stop MoveToActor/StopMovement chattering, but it was applied
    // on the WRONG side of the attack range: the correct way to avoid chatter is to keep
    // moving until the target is inside attack range, and to stop well inside it, never to
    // decline to act at all.
    if (instance.nativeAi) {
        // FACE the target before attacking.
        //
        // The operator's report the moment the swing started working: "it kicks the air, and
        // the zombie dies at its side". The action plays -- the captured template works -- but
        // the pet is never turned toward what it is hitting. The cause is a gap in this file:
        // every focus call the mod makes lives in the branch for controllers the mod can
        // drive, and an armed NPC is exactly the controller it cannot drive, so this pet has
        // never once been aimed at anything.
        //
        // The reference mod's reflection list contains K2_SetFocalPoint and K2_ClearFocus,
        // which is the same step from the other side.
        // The owner is filtered out at the PERCEPTION level, not after the fact.
        MakeBlindToOwner(instance);

        // DO NOT TURN THE PET, AND DO NOT WALK IT. Its own brain does both now.
        //
        // With the team id fixed the guard's native AI fights by itself -- which is exactly what
        // makes the katana animation work with nobody swinging first (the game builds the action
        // and its montage). The mod turning and moving the same pawn on top of that is two drivers
        // on one steering wheel, and the operator's report of it is precise:
        //
        //     "范围内出现多个僵尸他的行为会抽搐的打僵尸和陀螺一样"
        //
        // -- twitching, spinning like a top. The mod re-picks its own target every couple of
        // seconds and yaws the pawn at it, while the guard's brain yaws at whichever zombie IT
        // picked. With one zombie the two agree; with several they disagree on every tick.
        //
        // So in native mode the mod keeps its hands off rotation and movement, and keeps only what
        // the game will not do for it: the owner guard below, and the damage fallback.
        {
            // --- the owner is never a target, even for a brain this mod does not steer --------
            //
            // A player on the pet's own team should be friendly, and this is the belt to that
            // pair of braces: whatever the attitude solver decides, an AI that has FOCUSED a
            // player is told to let go, once a second at most.
            if (log::ShouldLogThrottled("pet.owner_focus_check", 1)) {
                void* focus = game::CallReturnObject(instance.aiController, "GetFocusActor");
                if (focus != nullptr && ue4::IsValidObject(focus) && game::IsPlayerControlled(focus)) {
                    game::ClearActorFocus(instance.aiController);
                    if (log::ShouldLogThrottled("pet.owner_focus", 30)) {
                        log::Warn("Pet {}: its own AI focused a PLAYER ({}) -- focus cleared, the pet does not "
                                  "attack people",
                                  instance.steamId, ue4::NameToString(ue4::NameOf(focus)));
                    }
                }
            }
        }

        // Close the distance.
        //
        // This was removed once, on the theory that two movers were fighting over one pawn
        // and that this was the sliding. The operator then diagnosed the sliding correctly:
        // the pet plays an IDLE animation where a travel state should play a walk. With the
        // travel state now in place, ordering the approach is safe again -- and without it
        // the pet only ever fights what walks into it, which is exactly the 'very slow to
        // attack hostile targets' being reported.
        if (false && distance > attackRange) {
            // (Removed on purpose -- see above. Two movers on one pawn is the spinning.)
            game::MoveToActor(instance.aiController, instance.target, attackRange * 0.8);
        }

        // The state machine is forced into GuardCombat, so its own AI is the one that walks,
        // runs and closes the distance. Issuing MoveToActor on top of that is two movers
        // fighting over one pawn -- the sliding the operator reported. The mod therefore
        // orders no movement at all here; it only damages, and only once the target is in
        // range.
        // A chase that never arrives is a pet that never comes back.
        //
        // The recall only ran while the pet had NO target, so a target it could not reach --
        // the boar at 167 m in the live log -- held it out in the field indefinitely. If the
        // distance to the target has not improved for this long, the target is unreachable:
        // drop it and let the recall bring the pet home.
        if (distance < instance.bestChaseDistance - 200.0) {
            instance.bestChaseDistance = distance;
            instance.chaseStartedMs = NowMs();
        } else if (instance.chaseStartedMs == 0) {
            instance.chaseStartedMs = NowMs();
            instance.bestChaseDistance = distance;
        } else if (distance > attackRange && NowMs() - instance.chaseStartedMs > chaseAbandonMs) {
            log::Warn("Pet {} [mode {}]: could not close on {} in {:.0f} s (still {:.0f} cm) -- "
                      "abandoning the chase",
                      instance.steamId, mode::InternalName(policy.mode),
                      ue4::NameToString(ue4::NameOf(instance.target)),
                      chaseAbandonMs / 1000.0, distance);
            instance.ignoredTargets[instance.target] = NowMs() + kFutileTargetIgnoreMs;
            instance.target = nullptr;
            instance.hitsOnTarget = 0;
            instance.chaseStartedMs = 0;
            instance.bestChaseDistance = 1.0e9;
            ApplyTargetOverride(instance, nullptr);
            game::ClearActorFocus(instance.aiController);
            RecallNearOwner(instance, game::GetActorLocation(instance.actor));
            return;
        }

        if (distance <= attackRange) {
            // Let the pet's OWN weapon land the hit first.
            //
            // The operator's report after the reference pak went in is "no attack animation,
            // the zombie simply dies" -- and this is why. The mod's damage is 400 a hit, which
            // kills a hospital zombie outright, and it fires the instant the target is in
            // range. The target therefore dies BEFORE the pet's own swing can play, so the
            // pet's weapon and the pak's melee fix never get a turn. Nothing is wrong with the
            // swing; it simply never happens.
            //
            // So with a weapon of its own, the mod holds its damage back. It is still applied
            // afterwards if the target is still standing, because a pet whose native melee
            // does not register must not be left harmless -- but by then the animation has had
            // its chance, which is the whole point.
            if (instance.inRangeSinceMs == 0) instance.inRangeSinceMs = NowMs();

            const bool gaveTheSwingItsChance = !instance.petCarriesOwnWeapon ||
                                               (NowMs() - instance.inRangeSinceMs) >= kOwnMeleeGraceMs;

            // Is it still ALIVE? A corpse does not move -- that is the only liveness
            // signal available without a health field, and it is a real one.
            //
            // What this replaces was counting the mod's own hits and giving up after N of
            // them. That counter says nothing about the target: it fires whether the target
            // died on the first hit or not at all. So a LIVING zombie that survived two hits
            // was blacklisted as a corpse -- which is exactly the operator's "it will not
            // attack, and it takes several hits without killing". The question that exposed
            // it was his: "a level 9 pet kills in one hit, so why does it take two or three?"
            //
            // Movement cannot be faked by a body.
            const FVectorD targetNow = game::GetActorLocation(instance.target);
            if (instance.targetStillSinceMs == 0) {
                instance.targetStillSinceMs = NowMs();
                instance.targetStillAnchor = targetNow;
            } else if (game::Distance(targetNow, instance.targetStillAnchor) > 10.0) {
                // It moved -- alive, and the clock starts again.
                instance.targetStillSinceMs = NowMs();
                instance.targetStillAnchor = targetNow;
                instance.hitsOnTarget = 0;
            }

            if (gaveTheSwingItsChance && instance.hitsOnTarget >= 2 &&
                NowMs() - instance.targetStillSinceMs > kStillTargetIsCorpseMs) {
                if (log::ShouldLogThrottled("pet.corpse_still", 5)) {
                    log::Debug("Pet {}: {} has not moved for {:.0f} s while being hit -- treating it as a "
                               "corpse and moving on",
                               instance.steamId, ue4::NameToString(ue4::NameOf(instance.target)),
                               kStillTargetIsCorpseMs / 1000.0);
                }
                instance.ignoredTargets[instance.target] = NowMs() + kFutileTargetIgnoreMs;
                instance.target = nullptr;
                instance.hitsOnTarget = 0;
                instance.targetStillSinceMs = 0;
                ApplyTargetOverride(instance, nullptr);
                game::ClearActorFocus(instance.aiController);
                return;
            }

            if (gaveTheSwingItsChance) {
                DealDamage(instance);
                ++instance.hitsOnTarget;
            } else if (log::ShouldLogThrottled("pet.own_melee_grace", 20)) {
                log::Debug("Pet {}: holding the mod's damage back for {} ms so the pet's own weapon "
                           "can land the hit on {}",
                           instance.steamId, kOwnMeleeGraceMs,
                           ue4::NameToString(ue4::NameOf(instance.target)));
            }
            PlayMeleeAction(instance);
        } else if (log::ShouldLogThrottled("pet.native_out_of_range", 10)) {
            instance.inRangeSinceMs = 0;
            // What is the navigator actually doing with the order?
            //
            // "It was told to close in and did not" and "it was never told" print the same
            // distance, and they need opposite fixes: the first means the pawn's own guard
            // brain is overriding the move order (the original mod answered that by taking
            // the guard's AI state machine over), the second means this loop never ran.
            // AIController::GetMoveStatus is the engine's own answer -- EPathFollowingStatus,
            // 0 Idle / 1 Waiting / 2 Paused / 3 Moving -- and it is one of the calls the
            // reference mod's reflection list uses for exactly this purpose.
            const char* status = "unavailable";
            if (void* function = FindFunctionAnyWay(instance.aiController, "GetMoveStatus")) {
                ue4::Params params(function);
                if (params.Valid() && ue4::Invoke(instance.aiController, function, params)) {
                    static constexpr const char* kStatus[] = {"Idle", "Waiting", "Paused", "Moving"};
                    const int32_t value = params.GetInt32("ReturnValue", -1);
                    if (value >= 0 && value < 4) status = kStatus[value];
                }
            }
            log::Debug("Pet {} [mode {}]: closing on {} -- {:.0f} cm away (attack range {:.0f} cm), "
                       "navigator says '{}'",
                       instance.steamId, mode::InternalName(policy.mode),
                       ue4::NameToString(ue4::NameOf(instance.target)), distance,
                       attackRange, status);
        }
        return;
    }

    // Same rule for a controller the mod can drive, minus the stop order: it is told to
    // stop only once it is well inside the range, so arriving never leaves it parked in a
    // band where it does nothing.
    if (distance > attackRange) {
        game::MoveToActor(instance.aiController, instance.target, attackRange * 0.8);
    } else if (distance < attackRange * 0.7) {
        game::StopMovement(instance.aiController);
    }

    if (distance <= attackRange) {
        DealDamage(instance);
        ++instance.hitsOnTarget;
        PlayMeleeAction(instance);
    }
    game::SetActorFocus(instance.aiController, instance.target);
}

void PetManager::LogVitals(void* actor) {
    // Lists the health-bearing PROPERTIES of an actor's class chain, with their
    // offsets. This is the groundwork for the mod's own attack channel: instead of
    // calling any damage function -- engine or SCUM -- the mod will read the
    // target's health field, subtract, and write it back, which no damage rule can
    // filter. Property offsets are already calibrated (Offset_Internal = 0x4C), so
    // the names are the only missing piece.
    if (actor == nullptr) return;

    static std::unordered_set<void*> done;
    void* cls = ue4::ClassOf(actor);
    if (cls == nullptr || !done.insert(cls).second) return;

    const ue4::Layout& layout = ue4::Get().layout;
    const ue4::PropertyLayout& props = ue4::Properties();

    static constexpr std::array<std::string_view, 12> kKeywords = {
        "Health", "Damage", "Vital", "Life",   "Condition", "Bleed",
        "Conscious", "Death", "HP",    "Stamina", "Pain",     "Body"};

    log::Info("VITALS class='{}' ({})", ue4::NameToString(ue4::NameOf(cls)), ue4::FullNameOf(actor));

    int depth = 0;
    for (void* cursor = cls; cursor != nullptr && depth < 16; ++depth) {
        void* property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildProperties,
                                            nullptr);
        for (int guard = 0; property != nullptr && guard < 4096; ++guard) {
            const ue4::FName name = ue4::ReadAt<ue4::FName>(
                reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.fieldName));
            const std::string text = ue4::NameToString(name);
            if (!text.empty()) {
                for (std::string_view keyword : kKeywords) {
                    if (text.find(keyword) == std::string::npos) continue;
                    const auto offset = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyOffset), -1);
                    const auto size = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyElementSize), -1);
                    log::Info("  VITALS prop '{}' offset=0x{:X} size={} (on '{}')", text, offset, size,
                              ue4::NameToString(ue4::NameOf(cursor)));
                    break;
                }
            }
            property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
        }

        void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper, nullptr);
        if (next == cursor) break;
        cursor = next;
    }
}

void PetManager::LogAppearance(void* actor) {
    // Reports the mesh and material asset paths a real zombie uses.
    //
    // This is the input the client-side retexture needs: to build a
    // MaterialInstance that reuses SCUM's own zombie mesh you must know the exact
    // asset paths, and the pak index cannot be read (it is encrypted). Reading
    // them off a live object through the calibrated property offsets needs
    // neither a decryption key nor an editor.
    if (actor == nullptr) return;

    static std::unordered_set<void*> done;
    void* cls = ue4::ClassOf(actor);
    if (cls == nullptr || !done.insert(cls).second) return;

    const ue4::Layout& layout = ue4::Get().layout;
    const ue4::PropertyLayout& props = ue4::Properties();

    log::Info("APPEARANCE class='{}'", ue4::FullNameOf(cls));

    static constexpr std::array<std::string_view, 6> kPawnKeywords = {
        "CharacterMesh", "SkeletalMesh", "Mesh", "Appearance", "Skin", "Body"};
    // "Replicat" is in this list on purpose. A dedicated server does not normally
    // replicate bone transforms -- each client runs its own animation blueprint,
    // created from the pawn's class defaults -- so a server-side AnimClass swap would
    // be invisible to the player. Whether this mesh carries any replication flag is
    // the property that settles it, and it is read here rather than assumed.
    static constexpr std::array<std::string_view, 6> kComponentKeywords = {
        "SkeletalMesh", "OverrideMaterials", "Materials", "AnimClass", "AnimToPlay", "Replicat"};

    const auto scan = [&](const char* label, void* target, void* targetClass, const std::string_view* keywords,
                          int keywordCount) {
        int depth = 0;
        for (void* cursor = targetClass; cursor != nullptr && depth < 16; ++depth) {
            void* property =
                ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildProperties, nullptr);
            for (int guard = 0; property != nullptr && guard < 4096; ++guard) {
                const std::string text = ue4::NameToString(ue4::ReadAt<ue4::FName>(
                    reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.fieldName)));
                if (!text.empty()) {
                    bool matched = false;
                    for (int i = 0; i < keywordCount; ++i) {
                        if (text.find(keywords[i]) == std::string::npos) continue;
                        matched = true;
                        break;
                    }
                    if (matched) {
                        const auto offset = ue4::ReadAt<int32_t>(
                            reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyOffset), -1);
                        void* value = nullptr;
                        if (offset >= 0 && offset < 0x4000) {
                            value = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(target) +
                                                            static_cast<uintptr_t>(offset),
                                                        nullptr);
                        }
                        log::Info("  APPEARANCE {} prop '{}' offset=0x{:X} -> {}", label, text, offset,
                                  value != nullptr && ue4::IsValidObject(value) ? ue4::FullNameOf(value)
                                                                               : std::string("<null>"));
                    }
                }
                property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
            }
            void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper, nullptr);
            if (next == cursor) break;
            cursor = next;
        }
    };

    scan("pawn", actor, cls, kPawnKeywords.data(), static_cast<int>(kPawnKeywords.size()));

    // Follow the mesh component one level down: that is where SkeletalMesh and the
    // material overrides actually live.
    void* component = nullptr;
    for (const std::string_view name : {"CharacterMesh", "Mesh", "SkeletalMeshComponent"}) {
        int depth = 0;
        for (void* cursor = cls; cursor != nullptr && depth < 16 && component == nullptr; ++depth) {
            void* property =
                ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildProperties, nullptr);
            for (int guard = 0; property != nullptr && guard < 4096; ++guard) {
                const std::string text = ue4::NameToString(ue4::ReadAt<ue4::FName>(
                    reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.fieldName)));
                if (text == name) {
                    const auto offset = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyOffset), -1);
                    if (offset >= 0 && offset < 0x4000) {
                        void* value = ue4::ReadAt<void*>(
                            reinterpret_cast<uintptr_t>(actor) + static_cast<uintptr_t>(offset), nullptr);
                        if (value != nullptr && ue4::IsValidObject(value)) {
                            component = value;
                            log::Info("  APPEARANCE mesh component: {}.{}", name, ue4::FullNameOf(value));
                        }
                    }
                    break;
                }
                property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
            }
            void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper, nullptr);
            if (next == cursor) break;
            cursor = next;
        }
        if (component != nullptr) break;
    }

    if (component != nullptr) {
        scan("mesh", component, ue4::ClassOf(component), kComponentKeywords.data(),
             static_cast<int>(kComponentKeywords.size()));
        LogSockets(component);
    } else {
        log::Warn("  APPEARANCE: no mesh component found on the pawn");
    }
}

// ---------------------------------------------------------------------------
// Pet.AnimClassOverride
//
// The pet's look and its animation are two separate properties on the skeletal
// mesh component, measured from a live pet:
//     SkeletalMesh @0x488 -> SK_Hazmat_Modern_Zombie_Fat   (the appearance)
//     AnimClass    @0x6B8 -> ABP_Zombie_C                  (the animation set)
// so the animation can be replaced without touching the mesh or its materials.
//
// That this can work at all is not luck: the hazmat zombie's mesh is drawn on the
// shared 'Prisoner3' skeleton -- the same one the prisoners and NPCs use, down to
// the hair, facial-hair and holster sockets -- so a human animation blueprint is
// bone-compatible with this model by construction.
// ---------------------------------------------------------------------------

// Case-insensitive equality, so a pasted path is not rejected over capitalisation.
static bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// Accepts any of the three forms an operator is likely to paste:
//   /Game/ConZ_Files/.../ABP_Zombie.ABP_Zombie_C   (the full name, as logged)
//   ABP_Zombie_C                                   (the class name)
//   ABP_Zombie                                     (the asset name)
static bool ClassPathMatches(const std::string& fullName, const std::string& wanted) {
    if (fullName.empty() || wanted.empty()) return false;
    if (EqualsIgnoreCase(fullName, wanted)) return true;

    const size_t dot = fullName.rfind('.');
    const std::string className = dot == std::string::npos ? fullName : fullName.substr(dot + 1);
    if (EqualsIgnoreCase(className, wanted)) return true;

    const std::string assetPath = dot == std::string::npos ? fullName : fullName.substr(0, dot);
    const size_t slash = assetPath.rfind('/');
    const std::string assetName = slash == std::string::npos ? assetPath : assetPath.substr(slash + 1);
    return EqualsIgnoreCase(assetName, wanted);
}

void PetManager::ResolveAnimOverride() {
    const std::string wanted = config::Get().pet.animClassOverride;

    // Resolved already, for this exact config value -- nothing to redo.
    if (animOverrideResolved_ && wanted == animOverrideSource_) return;

    // A FAILED lookup deliberately does not latch. At startup the world has not
    // loaded its NPCs and animation blueprints yet, so "not found" there is a
    // statement about the moment, not about the config -- latching it would leave
    // the feature permanently off until someone edited the string. The next
    // #重载宠物配置 or #宠物调试 retries for free.
    animOverrideSource_ = wanted;
    animOverrideClass_ = nullptr;
    animOverrideReported_ = false;

    // Deliberately does NOT walk pets_ to reset anything: this runs on the worker
    // thread and pets_ belongs to the game thread. ApplyAnimOverride notices a moved
    // target by comparing against the class it last pushed, all on its own.

    if (wanted.empty()) {
        animOverrideResolved_ = true;   // "off" is a settled answer
        return;
    }

    // Only classes the engine has ALREADY loaded are eligible. Loading one on
    // demand is exactly what LoadClassByPath did, and it crashed the server four
    // times; see the note on that function in actor.cpp.
    const int32_t count = ue4::ObjectCount();
    std::vector<std::string> animationBlueprints;   // every ABP_* seen, for the miss report

    for (int32_t index = 0; index < count; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr) continue;
        if (!ue4::IsValidObject(object) || !ue4::ObjectIsA(object, "Class")) continue;

        const std::string fullName = ue4::FullNameOf(object);
        if (fullName.empty()) continue;

        if (ClassPathMatches(fullName, wanted)) {
            animOverrideClass_ = object;
            break;
        }
        const size_t dot = fullName.rfind('.');
        const std::string className = dot == std::string::npos ? fullName : fullName.substr(dot + 1);
        if (className.rfind("ABP_", 0) == 0 || className.rfind("AB_", 0) == 0) {
            if (animationBlueprints.size() < 40) animationBlueprints.push_back(fullName);
        }
    }

    if (animOverrideClass_ == nullptr) {
        // A wrong path must not need another restart to diagnose, so say what the
        // engine actually has.
        log::Warn("AnimOverride: 已加载的类里找不到 '{}';宠物保持原动画", wanted);
        log::Warn("AnimOverride: 这个服务器上已加载的动画蓝图有 {} 个:", animationBlueprints.size());
        for (const std::string& candidate : animationBlueprints) {
            log::Warn("AnimOverride:   {}", candidate);
        }
        if (animationBlueprints.empty()) {
            log::Warn("AnimOverride:   一个都没有 —— 说明这些 AnimBP 还没被加载过,"
                      "先把宠物召唤出来让引擎加载,再用 #重载宠物配置 重试");
        }
    } else {
        animOverrideResolved_ = true;
        log::Info("AnimOverride: 目标动画蓝图 '{}' -> {}", wanted, ue4::FullNameOf(animOverrideClass_));
    }
}

// Lists the UFunctions on an object's class chain whose name contains keyword.
// Used when a lookup fails: the alternative is guessing a second name and taking
// another restart to find out it was wrong too.
void PetManager::LogFunctionsMatching(void* object, std::string_view keyword) {
    if (object == nullptr || keyword.empty()) return;

    const ue4::Layout& layout = ue4::Get().layout;
    int printed = 0;

    log::Info("AnimOverride: 网格组件 class='{}' 上名字含 '{}' 的函数:",
              ue4::NameToString(ue4::NameOf(ue4::ClassOf(object))), keyword);

    int depth = 0;
    for (void* cursor = ue4::ClassOf(object); cursor != nullptr && depth < 32; ++depth) {
        void* child = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildren, nullptr);
        for (int guard = 0; child != nullptr && guard < 8192; ++guard) {
            const std::string childName = ue4::NameToString(ue4::NameOf(child));
            if (ContainsIgnoreCase(childName, keyword)) {
                log::Info("AnimOverride:   fn '{}' (declared on '{}') isFunction={}", childName,
                          ue4::NameToString(ue4::NameOf(cursor)),
                          ue4::ObjectIsA(child, "Function") ? "yes" : "no");
                ++printed;
            }
            child = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(child) + layout.ufieldNext, nullptr);
        }

        void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper, nullptr);
        if (next == cursor) break;
        cursor = next;
    }

    if (printed == 0) {
        log::Info("AnimOverride:   一个都没有 —— 这个网格的类链上没有任何 Anim* 函数");
    }
}

void PetManager::ApplyAnimOverride(PetInstance& instance) {
    if (instance.actor == nullptr) return;

    // A different actor means a different mesh: start over, or a re-summoned pet
    // would keep the zombie's animation for the rest of the session.
    if (instance.animOverrideActor != instance.actor) {
        instance.animOverrideActor = instance.actor;
        instance.animOverrideApplied = false;
        instance.animOverrideClass = nullptr;
        instance.animOverrideOriginal = nullptr;
    }

    const bool wantOverride = animOverrideClass_ != nullptr;

    // Nothing to do when the feature is off and this pet was never switched; and
    // nothing to do when it already carries exactly the class that is wanted.
    if (!wantOverride && !instance.animOverrideApplied) return;
    if (wantOverride && instance.animOverrideApplied && instance.animOverrideClass == animOverrideClass_) return;

    // Mesh and materials are deliberately left alone: only AnimClass is written,
    // so the pet keeps the zombie's skin.
    void* mesh = game::ReadObjectProperty(instance.actor, "Mesh");
    if (mesh == nullptr) mesh = game::ReadObjectProperty(instance.actor, "CharacterMesh0");
    if (mesh == nullptr) return;   // LogAppearance already reports this case

    // Before the first swap, remember what the engine was using, so clearing the
    // config can hand control back instead of leaving the pet on a class no config
    // mentions any more.
    if (!instance.animOverrideApplied) {
        instance.animOverrideOriginal = game::ReadObjectProperty(mesh, "AnimClass");
    }

    void* target = wantOverride ? animOverrideClass_ : instance.animOverrideOriginal;
    if (target == nullptr) {
        if (!wantOverride && !animOverrideReported_) {
            animOverrideReported_ = true;
            log::Warn("AnimOverride: 配置已清空,但这只宠物的原始动画类没记下来,无法还原;"
                      "重启一次服务器即可回到引擎默认动画");
        }
        instance.animOverrideApplied = false;
        instance.animOverrideClass = nullptr;
        return;
    }

    // The setter is DISCOVERED, not assumed.
    //
    // The first attempt called SetAnimInstanceClass -- the name UE4's headers use.
    // A dump of this mesh's real function surface proved that name does not exist
    // anywhere on the class chain: this engine build calls it SetAnimClass. The
    // dump listed all 28 Anim* functions with their declaring classes, so the name
    // came from the engine rather than from documentation.
    //
    // The parameter is discovered the same way, and it has to be: SetObject does no
    // type check, so writing eight bytes into a one-byte parameter corrupts the
    // block silently instead of failing.
    static constexpr std::array<std::string_view, 2> kSetterNames = {"SetAnimInstanceClass", "SetAnimClass"};

    void* function = nullptr;
    std::string usedSetter;
    std::string usedParameter;
    std::string diagnosis;

    for (const std::string_view candidate : kSetterNames) {
        void* found = ue4::FindFunctionOnObject(mesh, candidate);
        if (found == nullptr) {
            // The strict lookup carries an ObjectIsA(node,"Function") test that is
            // known to hide real functions on this build -- it hid TakeItemInHands
            // on a pet pawn, which is why FindFunctionByChain exists. Try it before
            // concluding the function is absent.
            found = game::FindFunctionByChain(mesh, std::string(candidate), &diagnosis);
        }
        if (found == nullptr) continue;

        ue4::Params probe(found);
        if (!probe.Valid()) continue;   // a name match that is not really a function

        std::string parameter;
        if (probe.ParameterSize("NewClass") == static_cast<int32_t>(sizeof(void*))) {
            parameter = "NewClass";
        } else if (probe.ParameterSize("AnimClass") == static_cast<int32_t>(sizeof(void*))) {
            parameter = "AnimClass";
        } else {
            // Fall back to the function's own parameter list, accepting it only when
            // exactly one parameter is pointer-sized: a setter takes the class it is
            // named after, and an ambiguous function is not worth calling blind.
            for (const std::string& name : probe.ParameterNames()) {
                if (probe.ParameterSize(name) != static_cast<int32_t>(sizeof(void*))) continue;
                if (!parameter.empty()) {
                    parameter.clear();
                    break;
                }
                parameter = name;
            }
        }
        if (parameter.empty()) continue;

        function = found;
        usedSetter = std::string(candidate);
        usedParameter = parameter;
        break;
    }

    if (function == nullptr) {
        if (!animOverrideReported_) {
            animOverrideReported_ = true;
            log::Warn("AnimOverride: 网格上找不到可用的动画设置函数（{}）", diagnosis);
            // Print what IS there rather than guess again.
            LogFunctionsMatching(mesh, "Anim");
        }
        return;
    }

    ue4::Params params(function);
    if (!params.Valid() || !params.SetObject(usedParameter, target)) {
        if (!animOverrideReported_) {
            animOverrideReported_ = true;
            log::Warn("AnimOverride: {} 的 '{}' 参数写入失败", usedSetter, usedParameter);
        }
        return;
    }

    if (!ue4::Invoke(mesh, function, params)) {
        if (!animOverrideReported_) {
            animOverrideReported_ = true;
            log::Warn("AnimOverride: {} 调用失败", usedSetter);
        }
        return;
    }

    if (!animOverrideReported_) {
        animOverrideReported_ = true;
        log::Info("AnimOverride: 用的是 {}({}) —— 这个名字是从引擎的函数面带里读出来的",
                  usedSetter, usedParameter);

        // Read the state back instead of trusting the call's return value.
        //
        // The call reported success and the pet did not change, which leaves two
        // very different explanations that this settles:
        //   * AnimClass still reads the old class -> the setter did not take;
        //   * AnimClass reads the new class       -> the server changed, and what
        //     the player sees is decided somewhere else (a dedicated server does
        //     not replicate bone transforms: each client runs its own animation
        //     blueprint, created from the pawn's class defaults).
        void* readBack = game::ReadObjectProperty(mesh, "AnimClass");
        log::Info("AnimOverride: 读回 AnimClass = '{}'",
                  readBack != nullptr && ue4::IsValidObject(readBack) ? ue4::FullNameOf(readBack)
                                                                     : std::string("<null>"));

        // AnimationMode says whether AnimClass is even consulted: with
        // AnimationSingleNode the component plays one sequence and ignores it.
        const int32_t modeOffset = FindPropertyOffset(ue4::ClassOf(mesh), "AnimationMode");
        if (modeOffset >= 0) {
            const uint8_t mode =
                ue4::ReadAt<uint8_t>(reinterpret_cast<uintptr_t>(mesh) + static_cast<uintptr_t>(modeOffset),
                                     uint8_t{0xFF});
            log::Info("AnimOverride: AnimationMode offset=0x{:X} value={} (0=AnimationBlueprint, 1=SingleNode)",
                      modeOffset, mode);
        } else {
            log::Info("AnimOverride: 网格上没有 AnimationMode 属性");
        }

        // Does THIS process have a live animation instance at all? A dedicated
        // server that never ticks animation would explain "the call succeeded and
        // nothing changed" without the client being involved.
        if (void* hasInstance = ue4::FindFunctionOnObject(mesh, "HasValidAnimationInstance")) {
            ue4::Params probe(hasInstance);
            if (probe.Valid()) {
                const std::vector<std::string>& names = probe.ParameterNames();
                if (names.size() == 1 && ue4::Invoke(mesh, hasInstance, probe)) {
                    log::Info("AnimOverride: HasValidAnimationInstance -> {}（本进程是否有活着的动画实例）",
                              probe.GetBool(names[0]) ? "true" : "false");
                }
            }
        }
    }

    instance.animOverrideApplied = wantOverride;
    instance.animOverrideClass = wantOverride ? animOverrideClass_ : nullptr;

    if (wantOverride) {
        log::Info("AnimOverride: 宠物动画已切换为 '{}'(模型和材质未改动)", ue4::FullNameOf(animOverrideClass_));
    } else {
        log::Info("AnimOverride: 配置已清空,宠物动画还原为 '{}'",
                  target != nullptr ? ue4::FullNameOf(target) : std::string("<引擎默认>"));
    }
}

// ---------------------------------------------------------------------------
// Pet.MeshOverride
//
// Why this exists at all: a server-side AnimClass swap was proven to work ON THE
// SERVER (the property reads back as the new class, AnimationMode is
// AnimationBlueprint, a live anim instance exists) and to be invisible to the
// player. UE4's dedicated server does not replicate bone transforms and AnimClass
// is not a replicated property -- each machine builds its mesh component from the
// pawn class's defaults and runs its own animation blueprint.
//
// SkeletalMesh, by contrast, IS replicated (UPROPERTY(ReplicatedUsing=
// OnRep_SkeletalMesh)). If that holds on this build, then "human animation on a
// zombie skin" is reachable after all, by the other route: make the pet a human
// pawn so each client runs the human AnimBP from its own class defaults, and
// override only the MESH back to the zombie's. This knob is the cheap test of that
// premise, and is useful on its own as a reskin.
// ---------------------------------------------------------------------------

void PetManager::ResolveMeshOverride() {
    const std::string wanted = config::Get().pet.meshOverride;
    if (meshOverrideResolved_ && wanted == meshOverrideSource_) return;

    meshOverrideSource_ = wanted;
    meshOverrideAsset_ = nullptr;
    meshOverrideReported_ = false;

    if (wanted.empty()) {
        meshOverrideResolved_ = true;
        return;
    }

    // Only assets the engine has already loaded: loading one on demand is what
    // LoadClassByPath did, and it crashed the server four times.
    const int32_t count = ue4::ObjectCount();
    std::vector<std::string> loadedMeshes;

    for (int32_t index = 0; index < count; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr) continue;
        if (!ue4::IsValidObject(object) || !ue4::ObjectIsA(object, "SkeletalMesh")) continue;

        const std::string fullName = ue4::FullNameOf(object);
        if (fullName.empty()) continue;

        if (ClassPathMatches(fullName, wanted)) {
            meshOverrideAsset_ = object;
            break;
        }
        if (loadedMeshes.size() < 30) loadedMeshes.push_back(fullName);
    }

    if (meshOverrideAsset_ == nullptr) {
        // A wrong path must be fixable without another restart, so say what there is.
        log::Warn("MeshOverride: 已加载的模型里找不到 '{}';宠物保持原模型", wanted);
        log::Warn("MeshOverride: 这台服务器上已加载的骨骼模型(最多列 30 个):");
        for (const std::string& name : loadedMeshes) {
            log::Warn("MeshOverride:   {}", name);
        }
    } else {
        meshOverrideResolved_ = true;
        log::Info("MeshOverride: 目标模型 '{}' -> {}", wanted, ue4::FullNameOf(meshOverrideAsset_));
    }
}

void PetManager::ApplyMeshOverride(PetInstance& instance) {
    if (instance.actor == nullptr) return;

    if (instance.meshOverrideActor != instance.actor) {
        instance.meshOverrideActor = instance.actor;
        instance.meshOverrideApplied = false;
        instance.meshOverrideAsset = nullptr;
        instance.meshOverrideOriginal = nullptr;
    }

    const bool wantOverride = meshOverrideAsset_ != nullptr;
    if (!wantOverride && !instance.meshOverrideApplied) return;
    if (wantOverride && instance.meshOverrideApplied && instance.meshOverrideAsset == meshOverrideAsset_) return;

    void* mesh = game::ReadObjectProperty(instance.actor, "Mesh");
    if (mesh == nullptr) mesh = game::ReadObjectProperty(instance.actor, "CharacterMesh0");
    if (mesh == nullptr) return;

    if (!instance.meshOverrideApplied) {
        instance.meshOverrideOriginal = game::ReadObjectProperty(mesh, "SkeletalMesh");
    }

    void* target = wantOverride ? meshOverrideAsset_ : instance.meshOverrideOriginal;
    if (target == nullptr) {
        instance.meshOverrideApplied = false;
        instance.meshOverrideAsset = nullptr;
        return;
    }

    // SkeletalMesh is a property, but the setter is what reinitialises the pose, so
    // the function is called rather than the property written.
    static constexpr std::array<std::string_view, 3> kSetterNames = {"SetSkeletalMesh", "SetSkeletalMeshAsset",
                                                                     "SetSkinnedAsset"};

    for (const std::string_view candidate : kSetterNames) {
        void* function = ue4::FindFunctionOnObject(mesh, candidate);
        if (function == nullptr) function = game::FindFunctionByChain(mesh, std::string(candidate), nullptr);
        if (function == nullptr) continue;

        ue4::Params params(function);
        if (!params.Valid()) continue;

        // Two parameters here, so the "only one pointer-sized parameter" rule used
        // for the animation setter cannot choose them. Each is picked by its own
        // size instead, and written under the name the function reports.
        std::string meshParameter;
        std::string boolParameter;
        for (const std::string& name : params.ParameterNames()) {
            const int32_t size = params.ParameterSize(name);
            if (size == static_cast<int32_t>(sizeof(void*)) && meshParameter.empty()) {
                meshParameter = name;
            } else if (size == 1 && boolParameter.empty()) {
                boolParameter = name;
            }
        }
        if (meshParameter.empty()) continue;
        if (!params.SetObject(meshParameter, target)) continue;
        if (!boolParameter.empty()) params.SetBool(boolParameter, true);

        if (!ue4::Invoke(mesh, function, params)) {
            if (!meshOverrideReported_) {
                meshOverrideReported_ = true;
                log::Warn("MeshOverride: {} 调用失败", candidate);
            }
            return;
        }

        instance.meshOverrideApplied = wantOverride;
        instance.meshOverrideAsset = wantOverride ? meshOverrideAsset_ : nullptr;

        if (!meshOverrideReported_) {
            meshOverrideReported_ = true;
            log::Info("MeshOverride: 用的是 {}({}{})", candidate, meshParameter,
                      boolParameter.empty() ? "" : ", " + boolParameter);
            void* readBack = game::ReadObjectProperty(mesh, "SkeletalMesh");
            log::Info("MeshOverride: 读回 SkeletalMesh = '{}'",
                      readBack != nullptr && ue4::IsValidObject(readBack) ? ue4::FullNameOf(readBack)
                                                                          : std::string("<null>"));
        }
        log::Info("MeshOverride: 宠物模型已切换为 '{}'", ue4::FullNameOf(target));
        return;
    }

    if (!meshOverrideReported_) {
        meshOverrideReported_ = true;
        log::Warn("MeshOverride: 网格上没有换模型的函数");
        LogFunctionsMatching(mesh, "Mesh");
    }
}

// ---------------------------------------------------------------------------
// Pet.SkinMesh
//
// This uses the only channel that has been MEASURED to reach a client's screen.
//
// Three routes were tried before it, and the log settles all three:
//   * writing the pet's own SkeletalMesh (row above) succeeds on the server, reads
//     back as the new asset, and changes nothing on any client;
//   * writing AnimClass has the same fate;
//   * replacing the shared prisoner body (RootMeshV3) in a client pak does reach the
//     screen -- but it repaints every player, prisoner and NPC that uses it, which is
//     exactly what this feature must not do.
// What DOES reach a client is an actor the mod spawns and attaches itself: the katana
// spawned into the pet's hand is visible to players on their clients.
//
// So the skin is an actor: a SkeletalMeshActor carrying the configured mesh, attached
// to the pet's mesh at a socket and then master-posed to that same mesh, which is what
// makes it wear the pet's bones instead of standing rigidly on the socket. Only a client
// that has the asset installed has anything to draw; everyone else sees the pet exactly
// as before, and no other character in the world is touched by any of it. The pet's own
// CharacterMesh0 is never written to.
// ---------------------------------------------------------------------------

// Whether the pet's mesh really has a socket by this name.
//
// The attach call cannot answer that itself: K2_AttachToComponent reports success and
// silently parks the actor at the parent's origin when the socket does not exist -- the
// same trap LogSockets documents for the weapon. DoesSocketExist is the engine's own
// answer, so the fallback chain below is decided by it rather than by a guess.
//
// `verified` comes back false when the engine exposes no DoesSocketExist at all; the
// caller then uses the name it was given and says in the log that it could not check.
static bool SocketExistsOn(void* meshComponent, const std::string& socketName, bool& verified) {
    verified = false;
    if (meshComponent == nullptr || socketName.empty()) return false;

    void* function = FindFunctionAnyWay(meshComponent, "DoesSocketExist");
    if (function == nullptr) return false;

    ue4::FName socket;
    if (!game::StringToName(socketName, socket)) return false;

    ue4::Params params(function);
    if (!params.Valid()) return false;

    // One parameter, and it is an FName. Its size is checked first for the reason
    // Params::ParameterSize exists: a name match that takes something else is not this
    // function, and writing through it would be worse than not asking.
    std::string parameter;
    for (const std::string& name : params.ParameterNames()) {
        if (name == "ReturnValue") continue;
        parameter = name;
        break;
    }
    if (parameter.empty()) return false;
    if (params.ParameterSize(parameter) != static_cast<int32_t>(sizeof(ue4::FName))) return false;
    if (!params.SetName(parameter, socket)) return false;
    if (!ue4::Invoke(meshComponent, function, params)) return false;

    verified = true;
    return params.GetBool("ReturnValue");
}

// The skeleton a SkeletalMesh is drawn on, by full name, for the one diagnostic that
// predicts whether master posing can work at all.
static std::string SkeletonOfMeshAsset(void* meshAsset) {
    if (meshAsset == nullptr || !ue4::IsValidObject(meshAsset)) return "<none>";

    const int32_t offset = FindPropertyOffset(ue4::ClassOf(meshAsset), "Skeleton");
    if (offset < 0) return "<no Skeleton property>";

    void* skeleton = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(meshAsset) + static_cast<uintptr_t>(offset),
                                         nullptr);
    if (skeleton == nullptr || !ue4::IsValidObject(skeleton)) return "<null>";
    return ue4::FullNameOf(skeleton);
}

// One pass over the whole object array looking for an ALREADY-LOADED SkeletalMesh whose
// full name matches the configured path.
//
// Split out of ResolveSkinMesh because the on-demand load below asks the same question
// twice: once before the load, and once after it. `others` collects up to 30 loaded mesh
// names, which is what makes a miss diagnosable from the log instead of from another boot.
static void* FindLoadedSkinMesh(const std::string& wanted, std::vector<std::string>& others) {
    const int32_t count = ue4::ObjectCount();
    for (int32_t index = 0; index < count; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr) continue;
        if (!ue4::IsValidObject(object) || !ue4::ObjectIsA(object, "SkeletalMesh")) continue;

        const std::string fullName = ue4::FullNameOf(object);
        if (fullName.empty()) continue;

        if (ClassPathMatches(fullName, wanted)) return object;
        if (others.size() < 30) others.push_back(fullName);
    }
    return nullptr;
}

// Pet.SkinMesh may name a BLUEPRINT CLASS whose default mesh IS the skin, instead of naming
// the mesh asset: a pak can ship a SkeletalMeshActor subclass with the skin already set on
// its component, and that is the path an operator reading the asset in the editor will
// paste. The configured path is taken as such a class when it ends in "_C" or when whatever
// the on-demand loader hands back turns out to be a class object.
//
// The mesh is read off the class's DEFAULT OBJECT -- the only place a blueprint's authored
// component defaults are visible without spawning anything. That is exact for
// ASkeletalMeshActor and its subclasses, and it is the same route this file's appearance
// survey already uses to read 'Mesh' + 'SkeletalMesh' off a class default object.
//
// It does NOT cover a blueprint that sets its mesh in a construction script or at BeginPlay:
// a CDO ran neither, so there is nothing to read, and the caller then reports a miss exactly
// as it does today. That is the honest limit of a cheap, safe, spawn-free reading.
//
// `how` carries the wording for the log, so the operator can see which route answered.
static void* MeshFromSkinClass(void* klass, std::string& how) {
    if (klass == nullptr || !ue4::IsValidObject(klass) || !ue4::ObjectIsA(klass, "Class")) {
        return nullptr;
    }

    void* cdo = ue4::FindClassDefaultObject(klass);
    if (cdo == nullptr || !ue4::IsValidObject(cdo)) {
        how = "这个类没有默认对象(CDO),读不到它的网格";
        return nullptr;
    }

    // The component: first the property ASkeletalMeshActor declares for it, then 'Mesh' (the
    // pawn spelling the survey reads), then the default object's own component list.
    void* component = nullptr;
    for (const std::string_view property : {"SkeletalMeshComponent", "Mesh"}) {
        component = game::ReadObjectProperty(cdo, property);
        if (component != nullptr && ue4::IsValidObject(component)) break;
        component = nullptr;
    }
    if (component == nullptr) {
        for (void* candidate : game::CollectActorComponents(cdo)) {
            if (candidate == nullptr || !ue4::IsValidObject(candidate)) continue;
            const std::string className = ue4::NameToString(ue4::NameOf(ue4::ClassOf(candidate)));
            if (className.find("SkeletalMeshComponent") == std::string::npos) continue;
            component = candidate;
            break;
        }
    }
    if (component == nullptr) {
        how = "这个类的默认对象上没有骨骼网格组件";
        return nullptr;
    }

    void* mesh = game::ReadObjectProperty(component, "SkeletalMesh");
    if (mesh == nullptr || !ue4::IsValidObject(mesh) || !ue4::ObjectIsA(mesh, "SkeletalMesh")) {
        how = "这个类的默认骨骼网格组件上没有设 SkeletalMesh";
        return nullptr;
    }
    how = "类的默认骨骼网格组件上的 SkeletalMesh";
    return mesh;
}

void PetManager::ResolveSkinMesh() {
    const std::string wanted = config::Get().pet.skinMesh;
    if (skinResolved_ && wanted == skinSource_) return;

    // A NEW config value earns a fresh retry window. A repeat of the value that just failed
    // does NOT, and that distinction is the whole of this change: ApplySkinAttachment sets
    // skinNextResolveAt_ = now + 10 s and increments skinResolveAttempts_ *immediately before*
    // calling this function, so clearing those two members here erased the very bound they
    // exist to impose. The result was a window that never closed -- with a path that never
    // resolves, the throttled "one walk per 10 s, 18 walks" would have become one full
    // object-array walk (and now also one blocking load) per AI tick, forever, on the game
    // thread, which is the "server disabled its own AI on a slow-tick watchdog" shape this mod
    // avoids everywhere else. The manual levers are unaffected: #重载宠物配置 calls this
    // function directly, and a changed string still resets the window.
    const bool newValue = (wanted != skinSource_);

    skinSource_ = wanted;
    skinMeshAsset_ = nullptr;
    skinActorClass_ = nullptr;
    skinReported_ = false;
    skinStalled_ = false;
    if (newValue) {
        skinResolveAttempts_ = 0;   // a new value earns a fresh retry window
        skinNextResolveAt_ = std::chrono::steady_clock::now();
    }

    if (wanted.empty()) {
        skinResolved_ = true;   // "off" is a settled answer
        return;
    }

    // Same rule -- and the same walk -- as ResolveMeshOverride: an asset the engine has
    // ALREADY loaded always wins, because it costs nothing and cannot fail.
    const int32_t count = ue4::ObjectCount();
    std::vector<std::string> loadedMeshes;
    skinMeshAsset_ = FindLoadedSkinMesh(wanted, loadedMeshes);

    if (skinMeshAsset_ == nullptr) {
        // THE ASSET LIVES IN A CLIENT PAK, SO NOTHING ON THIS SERVER HAS LOADED IT.
        //
        // The walk above only ever sees what something has already referenced. The skin sits
        // at a /Game/PetSkin/... path that only the player's client uses, so on a dedicated
        // server the walk can only ever miss -- which is what "服务器上没有这个资源" really
        // meant. The same pak goes into the server's own Content\Paks\~mods folder, so the
        // FILES are present; the missing step is asking the engine to load them.
        //
        // Deliberately NOT behind Pet.OnDemandClassLoad. That switch guards a loader any
        // hand-typed path can aim at any class, and it is the one that crashed the live server
        // five times. This call serves exactly one asset, inside a pak the operator themselves
        // put on the server, and it is the only reason the loader exists at all -- gating it
        // would leave the feature permanently dead.
        //
        // One attempt per resolve pass. The pass is already bounded by the retry window in
        // ApplySkinAttachment (18 passes, one every 10 s), so a path naming a file nobody
        // shipped costs a bounded amount and then stops; nothing here retries by itself.
        log::Info("SkinMesh: 已加载的模型里没有 '{}',尝试按需加载它(本趟只试一次)", wanted);
        if (wanted.find('/') == std::string::npos) {
            log::Warn("SkinMesh: 注意 '{}' 里没有 '/':按需加载只能按完整路径进行"
                      "(例如 /Game/PetSkin/SK_LunaS5.SK_LunaS5),短名只能匹配到已加载的资源", wanted);
        }

        // DISARMED BY DEFAULT -- measured, twice, on the live server.
        //
        // The first two revisions of this call killed the server outright. Both runs stopped at
        // exactly one line, with no crash dump and no further log output at all:
        //     LoadObject: invoking LoadAsset_Blocking('...') param=Asset size=40 returnOffset=0x28
        // The second of them was asked for the VANILLA path '.../RootMeshV3.RootMeshV3', so the
        // crash has nothing to do with a pak, a missing asset or the skin -- a blocking load
        // issued from this thread is what the process does not survive. ResolveSkinMesh runs on
        // the worker/loader thread; the one on-demand loader this mod has ever used successfully,
        // LoadClassByPath for the pet class, is driven from the game thread instead.
        //
        // So the loader stays in the tree, proved and reachable, but it is now behind the same
        // deliberate switch that gates that other loader: an operator has to ask for it. Turning
        // it on is expected to crash the server until the call is moved to the game thread, and
        // that must be done deliberately, not by filling in a cosmetic config value.
        if (!config::Get().pet.onDemandClassLoad) {
            log::Warn("SkinMesh: 找到了资源才能挂皮肤,但 '{}' 不在已加载的资源里。按需加载被 "
                      "'Pet.OnDemandClassLoad' 挡住了 —— 实测这个调用会直接打死服务器(两次),所以默认不给走。"
                      "宠物保持原样。", wanted);
            return;
        }

        void* loadedObject = game::LoadObjectByPath(wanted);
        if (loadedObject == nullptr || !ue4::IsValidObject(loadedObject)) {
            log::Warn("SkinMesh: 按需加载 '{}' 失败(资源不在服务器挂载的 pak 里,或软路径没解析出来);"
                      "宠物保持原样", wanted);
            // Deliberately no second walk here: a load that returned null cannot have added
            // anything to the object array, and a walk costs seconds -- it would only ask the
            // same "没有" again. Retrying is the retry window's job, not this function's.
        } else {
            log::Info("SkinMesh: 按需加载成功 '{}' -> '{}'", wanted, ue4::FullNameOf(loadedObject));

            if (ue4::ObjectIsA(loadedObject, "SkeletalMesh")) {
                // The plain case: the path named the mesh itself.
                skinMeshAsset_ = loadedObject;
            } else {
                // The path may name the skin ACTOR rather than the mesh -- a blueprint class
                // (a path ending in _C) or the blueprint asset itself, whose generated class
                // is where the authored component defaults live.
                void* klass = loadedObject;
                std::string classRoute = "配置的路径本身就是一个类";
                if (!ue4::ObjectIsA(klass, "Class") && ue4::ObjectIsA(klass, "Blueprint")) {
                    void* generated = game::ReadObjectProperty(klass, "GeneratedClass");
                    if (generated != nullptr && ue4::IsValidObject(generated) &&
                        ue4::ObjectIsA(generated, "Class")) {
                        klass = generated;
                        classRoute = "蓝图资源,取它生成的类";
                    }
                }
                if (ue4::ObjectIsA(klass, "Class")) {
                    std::string how;
                    skinMeshAsset_ = MeshFromSkinClass(klass, how);
                    log::Info("SkinMesh: 按需加载回来的 '{}' 是{},从它的默认对象取网格: {}",
                              ue4::FullNameOf(klass), classRoute, how);
                } else {
                    log::Warn("SkinMesh: 按需加载回来的 '{}' 既不是骨骼网格也不是类(class='{}'),"
                              "不能当皮肤用", ue4::FullNameOf(loadedObject),
                              ue4::NameToString(ue4::NameOf(ue4::ClassOf(loadedObject))));
                }
            }

            if (skinMeshAsset_ == nullptr) {
                // Re-check the object array, and only after a load that returned SOMETHING: the
                // load pulled a whole package into memory, so a fresh pass may now see the mesh
                // the path names even though the object handed back was not it. Asking again
                // after a null load would only pay seconds for the same answer.
                log::Info("SkinMesh: 按需加载回来的对象不能直接用,重新扫一遍对象表确认 '{}' 是否已加载",
                          wanted);
                std::vector<std::string> ignored;
                skinMeshAsset_ = FindLoadedSkinMesh(wanted, ignored);
                if (skinMeshAsset_ != nullptr) {
                    log::Info("SkinMesh: 重新扫描找到了 '{}'", ue4::FullNameOf(skinMeshAsset_));
                } else {
                    log::Warn("SkinMesh: 重新扫描仍然找不到 '{}';宠物保持原样", wanted);
                }
            }
        }
    }

    if (skinMeshAsset_ == nullptr) {
        // A miss is deliberately NOT latched, for the same reason AnimClassOverride does
        // not latch one: at startup the world has not loaded its content yet, so "not
        // found" is a statement about the moment, and a hand-typed path has to be fixable
        // with #重载宠物配置 rather than another restart.
        log::Warn("SkinMesh: 已加载的模型里找不到 '{}'(按需加载也没拿到);宠物不加皮肤", wanted);
        log::Warn("SkinMesh: 这台服务器上已加载的骨骼模型(最多列 30 个):");
        for (const std::string& name : loadedMeshes) {
            log::Warn("SkinMesh:   {}", name);
        }
        log::Warn("SkinMesh: 注意:自定义皮肤的资源在客户端 pak 里,服务器要按需加载它,就必须把同一个 pak "
                  "也放进服务器自己的 Content\\Paks\\~mods 里;先用一个原版模型确认这条通道能通,"
                  "再换成 pak 里的资源");
        return;
    }

    // The actor to carry it. SkeletalMeshActor is the engine's own class -- a world
    // survey found 15 live instances of it -- and it is preferred because it needs no
    // project content and no pak on the server.
    skinActorClass_ = ue4::FindClass("SkeletalMeshActor");
    std::string classSource = "FindClass(\"SkeletalMeshActor\")";
    if (skinActorClass_ == nullptr) {
        // Fallback: any LOADED class whose name contains it. A Blueprint subclass carries
        // the same component, so it is just as usable; which one was taken is logged.
        for (int32_t index = 0; index < count; ++index) {
            void* object = ue4::ObjectAt(index);
            if (object == nullptr) continue;
            if (!ue4::IsValidObject(object) || !ue4::ObjectIsA(object, "Class")) continue;

            const std::string fullName = ue4::FullNameOf(object);
            if (fullName.empty()) continue;
            if (!ContainsIgnoreCase(fullName, "SkeletalMeshActor")) continue;

            skinActorClass_ = object;
            classSource = "名字里含 'SkeletalMeshActor' 的已加载类";
            break;
        }
    }

    if (skinActorClass_ == nullptr) {
        log::Warn("SkinMesh: 这台服务器上找不到任何 SkeletalMeshActor 类,皮肤无法生成(宠物保持原样)");
        return;
    }

    skinResolved_ = true;
    log::Info("SkinMesh: 目标皮肤 '{}' -> {}", wanted, ue4::FullNameOf(skinMeshAsset_));
    log::Info("SkinMesh: 生成用的类 = '{}' (来自 {})", ue4::FullNameOf(skinActorClass_), classSource);
    log::Info("SkinMesh: 皮肤的骨架 = '{}'", SkeletonOfMeshAsset(skinMeshAsset_));
}

void PetManager::ApplySkinAttachment(PetInstance& instance) {
    if (instance.actor == nullptr) return;

    // A different pet actor means the skin on the old one is meaningless: take it down
    // rather than leave a second body standing where the previous pet was. This is the
    // same "the actor changed, start over" test the two overrides above use.
    if (instance.skinForActor != instance.actor) {
        DestroySkinAttachment(instance, "pet actor changed");
        instance.skinForActor = instance.actor;
        skinStalled_ = false;   // a fresh body is worth one more attempt
    }

    // Off -- or the asset is not loaded here. Clearing the config takes an existing skin
    // off live instead of leaving the pet wearing something no config mentions any more.
    if (skinMeshAsset_ == nullptr) {
        // Retry window. The startup resolve runs before the world has loaded anything, so a
        // path that is certainly loaded later (".../RootMeshV3.RootMeshV3" is what the pet's
        // own body is drawn with, and the 02:56 boot still logged it as not found) misses on
        // the first try. Once a pet actor exists its body mesh is in memory, so the very same
        // lookup succeeds -- but the walk costs seconds (and now also carries one on-demand
        // load attempt) and this runs from the AI tick, so it is throttled to one attempt per
        // 10 s and capped at 18 attempts (three minutes), after which a hand-typed path that
        // never exists stops costing anything. Those two members are cleared only when the
        // configured string CHANGES -- see the note in ResolveSkinMesh; clearing them on every
        // pass is what used to make this bound a fiction.
        if (!skinResolved_ && !skinSource_.empty() && skinResolveAttempts_ < 18) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= skinNextResolveAt_) {
                skinNextResolveAt_ = now + std::chrono::seconds(10);
                ++skinResolveAttempts_;
                ResolveSkinMesh();
                if (skinMeshAsset_ != nullptr) skinStalled_ = false;
            }
        }
        if (skinMeshAsset_ == nullptr) {
            DestroySkinAttachment(instance, "Pet.SkinMesh is empty or unresolved");
            return;
        }
    }

    // Already wearing exactly this asset: nothing to do. THIS is the line that keeps the
    // attachment from being duplicated -- this runs on every AI tick for the whole
    // session, and one spawned actor per tick would fill the world in seconds.
    if (instance.skinActor != nullptr && ue4::IsValidObject(instance.skinActor) &&
        instance.skinAsset == skinMeshAsset_) {
        return;
    }

    // A stale pointer (the engine collected the actor), a different asset, or a failure
    // that a reload has since cleared: drop whatever is there and build again.
    DestroySkinAttachment(instance, "rebuilding the skin");

    if (skinActorClass_ == nullptr || skinStalled_) {
        if (!skinReported_) {
            skinReported_ = true;
            log::Warn("SkinMesh: 皮肤没有挂上({}),宠物保持原样",
                      skinActorClass_ == nullptr ? "没有可用的骨骼网格 actor 类" : "上一次尝试已经失败");
        }
        return;
    }

    // The pet's OWN mesh component: the anchor of the attachment and the master of the
    // pose. It is only ever READ from here on -- nothing below writes to the pet.
    void* petMesh = game::CallReturnObject(instance.actor, "GetMesh");
    if (petMesh == nullptr) petMesh = game::ReadObjectProperty(instance.actor, "Mesh");
    if (petMesh == nullptr) petMesh = game::ReadObjectProperty(instance.actor, "CharacterMesh0");
    if (petMesh == nullptr || !ue4::IsValidObject(petMesh)) {
        // Deliberately NOT a stall. Nothing has been spawned at this point, so a retry
        // costs three property reads, and a mesh component that is not readable yet on
        // the very first tick is worth waiting for. The line is throttled instead of
        // printed four times a second.
        if (log::ShouldLogThrottled("pet.skin_no_mesh", 30)) {
            log::Warn("SkinMesh: 找不到宠物的骨骼网格组件,皮肤暂时挂不上(宠物未被改动)");
        }
        return;
    }

    // --- spawn -----------------------------------------------------------------
    // The same proven helper the katana uses, with the pet itself as the world context:
    // the owner's pawn is not involved in this feature at all.
    void* skin = SpawnPetActor(instance.actor, skinActorClass_, game::GetActorLocation(instance.actor), 1.0);
    if (skin == nullptr) {
        skinStalled_ = true;
        log::Warn("SkinMesh: 生成 '{}' 失败,皮肤未挂上", ue4::FullNameOf(skinActorClass_));
        return;
    }

    // Purely cosmetic, so it must not collide with anything, block movement or be
    // shootable -- the identical treatment the weapon copy gets in GiveWeapon.
    if (void* noCollision = ue4::FindFunctionOnObject(skin, "SetActorEnableCollision")) {
        ue4::Params params(noCollision);
        if (params.Valid()) {
            for (const std::string& name : params.ParameterNames()) {
                if (name == "ReturnValue") continue;
                if (params.SetBool(name, false)) break;
            }
            ue4::Invoke(skin, noCollision, params);
        }
    }

    // --- replication -----------------------------------------------------------
    // A server-spawned SkeletalMeshActor does NOT reach clients. bReplicates defaults to false on
    // AActor and SkeletalMeshActor.cpp only ever turns it on inside its backwards-compat path for
    // the old SkeletalPhysicsActor class -- so the actor exists on the server and nowhere else.
    //
    // Measured, 03:03 run: the asset resolved, the actor spawned, the mesh was set (read back as
    // RootMeshV3), it attached at 'root', SetMasterPoseComponent succeeded and both skeletons were
    // Prisoner3 -- every step logged OK -- and the player saw nothing, with no mention of that
    // actor anywhere in the client log. The pet's katana is visible for exactly the opposite
    // reason: SCUM's item actors replicate by design.
    //
    // AActor::SetReplicates is UFUNCTION(BlueprintCallable, BlueprintAuthorityOnly) in 4.27, so it
    // is reachable through the one mechanism this mod has. It also does the two things that cannot
    // be done by poking the property: fix RemoteRole and put the actor on the network actor list.
    // Whether it worked is answered by the player's screen, not by a log line: bReplicates is a
    // packed bitfield and this mod has no byte-property reader to check it with.
    {
        void* setReplicates = ue4::FindFunctionOnObject(skin, "SetReplicates");
        if (setReplicates == nullptr) setReplicates = game::FindFunctionByChain(skin, "SetReplicates", nullptr);
        if (setReplicates == nullptr) {
            log::Warn("SkinMesh: 这个 actor 上没有 SetReplicates —— 皮肤只会存在于服务端,客户端看不见");
        } else {
            ue4::Params params(setReplicates);
            bool called = false;
            if (params.Valid()) {
                for (const std::string& name : params.ParameterNames()) {
                    if (name == "ReturnValue") continue;
                    if (params.SetBool(name, true)) { called = true; break; }
                }
                if (called) ue4::Invoke(skin, setReplicates, params);
            }
            log::Info("SkinMesh: 已对皮肤 actor 调用 SetReplicates({}) —— {}", called ? "true" : "<未找到参数>",
                      called ? "它现在应该会被复制到客户端" : "调用失败,客户端仍看不到");
        }
    }

    // --- the component ---------------------------------------------------------
    void* skinMesh = game::ReadObjectProperty(skin, "SkeletalMeshComponent");
    if (skinMesh == nullptr || !ue4::IsValidObject(skinMesh)) {
        // Fallback: the actor's own component list, picking the skeletal one by class
        // name. A Blueprint subclass is free to rename the property.
        skinMesh = nullptr;
        for (void* component : game::CollectActorComponents(skin)) {
            if (component == nullptr || !ue4::IsValidObject(component)) continue;
            const std::string className = ue4::NameToString(ue4::NameOf(ue4::ClassOf(component)));
            if (className.find("SkeletalMeshComponent") == std::string::npos) continue;
            skinMesh = component;
            break;
        }
    }
    if (skinMesh == nullptr) {
        log::Warn("SkinMesh: '{}' 身上没有骨骼网格组件,皮肤未挂上", ue4::FullNameOf(skin));
        game::DestroyActor(skin);
        skinStalled_ = true;
        return;
    }

    // --- set the mesh ----------------------------------------------------------
    // Deliberately a COPY of the path ApplyMeshOverride proved on the pet's own mesh --
    // same three setter names, same discovery of which parameter takes the asset and
    // which one is the bool, same read-back verification -- rather than a second,
    // unproven way of putting a mesh on a component.
    static constexpr std::array<std::string_view, 3> kSetterNames = {"SetSkeletalMesh", "SetSkeletalMeshAsset",
                                                                     "SetSkinnedAsset"};
    bool meshSet = false;

    for (const std::string_view candidate : kSetterNames) {
        void* function = ue4::FindFunctionOnObject(skinMesh, candidate);
        if (function == nullptr) function = game::FindFunctionByChain(skinMesh, std::string(candidate), nullptr);
        if (function == nullptr) continue;

        ue4::Params params(function);
        if (!params.Valid()) continue;

        // Two parameters here, so the "only one pointer-sized parameter" rule used for the
        // animation setter cannot choose them: each is picked by its own size.
        std::string meshParameter;
        std::string boolParameter;
        for (const std::string& name : params.ParameterNames()) {
            if (name == "ReturnValue") continue;
            const int32_t size = params.ParameterSize(name);
            if (size == static_cast<int32_t>(sizeof(void*)) && meshParameter.empty()) {
                meshParameter = name;
            } else if (size == 1 && boolParameter.empty()) {
                boolParameter = name;
            }
        }
        if (meshParameter.empty()) continue;
        if (!params.SetObject(meshParameter, skinMeshAsset_)) continue;
        if (!boolParameter.empty()) params.SetBool(boolParameter, true);

        if (!ue4::Invoke(skinMesh, function, params)) {
            log::Warn("SkinMesh: {} 调用失败", candidate);
            break;
        }

        void* readBack = game::ReadObjectProperty(skinMesh, "SkeletalMesh");
        log::Info("SkinMesh: 用的是 {}({}{});读回 SkeletalMesh = '{}'", candidate, meshParameter,
                  boolParameter.empty() ? "" : ", " + boolParameter,
                  readBack != nullptr && ue4::IsValidObject(readBack) ? ue4::FullNameOf(readBack)
                                                                     : std::string("<null>"));
        meshSet = true;
        break;
    }

    if (!meshSet) {
        log::Warn("SkinMesh: 皮肤 actor 的网格组件上没有换模型的函数(和 MeshOverride 走的是同一条路),皮肤未挂上");
        LogFunctionsMatching(skinMesh, "Mesh");
        game::DestroyActor(skin);
        skinStalled_ = true;
        return;
    }

    // --- attach ----------------------------------------------------------------
    // Fallback chain: the configured socket, then "root", then the mesh component
    // itself. A missing socket is not something the attach call reports -- it parks the
    // actor at the parent's origin and returns success -- so each name is asked about
    // first, and the one that was actually used is logged.
    const std::string configured = config::Get().pet.skinMeshSocket;
    std::vector<std::string> chain;
    chain.push_back(configured.empty() ? std::string("pelvis") : configured);
    if (chain.back() != "root") chain.push_back("root");

    std::string usedSocket = "None";
    bool socketVerified = false;
    for (const std::string& candidate : chain) {
        bool verified = false;
        if (SocketExistsOn(petMesh, candidate, verified)) {
            usedSocket = candidate;
            socketVerified = true;
            break;
        }
        if (!verified) {
            // No DoesSocketExist on this mesh, so existence cannot be checked at all. Use
            // what the config asked for rather than silently overrule the operator.
            usedSocket = candidate;
            log::Warn("SkinMesh: 无法确认宠物网格上是否存在 '{}' 插槽(网格上没有 DoesSocketExist),按配置直接使用",
                      candidate);
            break;
        }
        log::Warn("SkinMesh: 宠物的网格上没有 '{}' 插槽,试下一个", candidate);
    }
    if (usedSocket == "None") {
        log::Warn("SkinMesh: 宠物的网格上既没有 '{}' 也没有 'root',改为直接挂在网格组件本身(NAME_None)",
                  chain.front());
    }

    if (!game::AttachToSocket(skin, petMesh, usedSocket)) {
        log::Warn("SkinMesh: 挂到 '{}' 失败,皮肤未挂上(宠物未被改动)", usedSocket);
        game::DestroyActor(skin);
        skinStalled_ = true;
        return;
    }

    // --- follow the pet's bones -------------------------------------------------
    // Attached, the actor sits rigidly on the socket. SetMasterPoseComponent makes the
    // SKIN copy the pet's bone transforms every frame, which is what turns a standing
    // body into a worn skin. The direction matters: the pet is the master and the skin is
    // the slave, so nothing here is done to the pet's own component.
    bool posed = false;
    std::string poseHow;
    void* setMaster = FindFunctionAnyWay(skinMesh, "SetMasterPoseComponent");
    if (setMaster == nullptr) {
        log::Warn("SkinMesh: 皮肤网格上没有 SetMasterPoseComponent —— 它会停在插槽上不动(宠物本身不受影响)");
    } else {
        ue4::Params params(setMaster);
        std::string masterParameter;
        std::string boolParameter;
        if (params.Valid()) {
            for (const std::string& name : params.ParameterNames()) {
                if (name == "ReturnValue") continue;
                const int32_t size = params.ParameterSize(name);
                if (size == static_cast<int32_t>(sizeof(void*)) && masterParameter.empty()) {
                    masterParameter = name;
                } else if (size == 1 && boolParameter.empty()) {
                    boolParameter = name;   // bForceUpdate, when this build has one
                }
            }
        }
        if (!params.Valid()) {
            log::Warn("SkinMesh: SetMasterPoseComponent 的参数块无法构建,皮肤不会跟随宠物动作");
        } else if (masterParameter.empty()) {
            log::Warn("SkinMesh: SetMasterPoseComponent 上没有可用的组件参数,皮肤不会跟随宠物动作");
        } else if (!params.SetObject(masterParameter, petMesh)) {
            log::Warn("SkinMesh: SetMasterPoseComponent 的 '{}' 参数写入失败", masterParameter);
        } else {
            if (!boolParameter.empty()) params.SetBool(boolParameter, true);
            if (ue4::Invoke(skinMesh, setMaster, params)) {
                posed = true;
                poseHow = boolParameter.empty() ? masterParameter : masterParameter + ", " + boolParameter;
            } else {
                log::Warn("SkinMesh: SetMasterPoseComponent 调用失败,皮肤不会跟随宠物动作");
            }
        }
    }

    instance.skinActor = skin;
    instance.skinMeshComponent = skinMesh;
    instance.skinAsset = skinMeshAsset_;

    if (!skinReported_) {
        skinReported_ = true;
        log::Info("SkinMesh: 皮肤 actor '{}' 已生成并挂到宠物的网格上", ue4::FullNameOf(skin));
        log::Info("SkinMesh: 插槽 = '{}'{}", usedSocket, socketVerified ? "" : "(插槽存在性未能确认)");
        if (posed) {
            log::Info("SkinMesh: 已用 SetMasterPoseComponent({}) 跟随宠物骨骼", poseHow);
        } else {
            log::Warn("SkinMesh: 未能设置主姿势,皮肤不会跟着宠物动(宠物本身不受影响)");
        }

        // The one diagnostic that predicts whether the pose call can work at all: master
        // posing copies bone transforms, so both meshes have to be drawn on the same
        // skeleton. Two different skeletons are the likeliest reason for a skin that
        // renders but never moves.
        const std::string petSkeleton = SkeletonOfMeshAsset(game::ReadObjectProperty(petMesh, "SkeletalMesh"));
        const std::string skinSkeleton = SkeletonOfMeshAsset(skinMeshAsset_);
        log::Info("SkinMesh: 骨架 -- 宠物 '{}' / 皮肤 '{}'", petSkeleton, skinSkeleton);
        if (petSkeleton != skinSkeleton) {
            log::Warn("SkinMesh: 两者骨架不同,引擎会忽略 SetMasterPoseComponent,皮肤不会跟随宠物动作");
        }
    }
    log::Info("SkinMesh: 宠物皮肤已挂上 '{}'", ue4::FullNameOf(skinMeshAsset_));
}

void PetManager::DestroySkinAttachment(PetInstance& instance, const char* why) {
    // The skin is a cosmetic copy, exactly like the weapon: there is nothing to hand
    // back, so it is destroyed. Every path that removes the pet calls this, which is what
    // keeps a custom body from being left standing where a pet used to be.
    if (instance.skinActor == nullptr) {
        instance.skinMeshComponent = nullptr;
        instance.skinAsset = nullptr;
        return;
    }

    void* doomed = instance.skinActor;
    instance.skinActor = nullptr;
    instance.skinMeshComponent = nullptr;
    instance.skinAsset = nullptr;

    if (!ue4::IsValidObject(doomed)) return;   // the engine already collected it

    // Verified, with a retry queue, for the same reason the weapon path has one:
    // DestroyActor on this engine has a documented history of reporting success without
    // destroying anything at all.
    game::DestroyActor(doomed);
    if (ue4::IsValidObject(doomed)) {
        log::Warn("SkinMesh: 皮肤 actor 扛过了 DestroyActor,排队重试");
        std::scoped_lock lock(livePetsMutex_);
        pendingSkinPurge_.push_back(doomed);
    } else {
        log::Info("SkinMesh: 皮肤 actor 已销毁 ({})", why != nullptr ? why : "no reason");
    }
}

void PetManager::DestroyOrphanedSkins() {
    // Game thread, from the pet tick. Mirrors DestroyOrphanedWeapons, for the same
    // reason: an actor that outlives its pet is a second body standing in the world.

    // Retry anything that refused to die.
    {
        std::vector<void*> doomed;
        {
            std::scoped_lock lock(livePetsMutex_);
            if (!pendingSkinPurge_.empty()) doomed.swap(pendingSkinPurge_);
        }
        for (void* actor : doomed) {
            if (actor == nullptr || !ue4::IsValidObject(actor)) continue;
            game::DestroyActor(actor);
            if (ue4::IsValidObject(actor)) {
                std::scoped_lock lock(livePetsMutex_);
                pendingSkinPurge_.push_back(actor);   // still alive: try again next tick
            } else {
                log::Info("SkinMesh: 残留的皮肤 actor 终于销毁了");
            }
        }
    }

    // The pet may have been destroyed without any of the mod's own paths running -- the
    // engine collected it, or it was killed and removed. The skin attached to it is then
    // nobody's.
    for (auto& [steamId, instance] : pets_) {
        if (instance.skinActor == nullptr) continue;

        if (!ue4::IsValidObject(instance.skinActor)) {
            instance.skinActor = nullptr;
            instance.skinMeshComponent = nullptr;
            instance.skinAsset = nullptr;
            continue;
        }
        if (instance.actor != nullptr && ue4::IsValidObject(instance.actor)) continue;

        log::Warn("Pet {}: the pet is gone but its skin actor is still standing; destroying it", steamId);
        DestroySkinAttachment(instance, "the pet is gone");
    }
}

void PetManager::LogComponents(void* actor) {
    // Lists EVERY component on the actor, not just the ones a keyword matches.
    //
    // The operator sees a gun in the pet's hands that no property admits to: on the
    // live guard, _itemInHands, _itemInHandsIndex, _mountedWeaponStation,
    // RightHandAttachmentSocket and LeftHandAttachmentSocket are ALL null, and
    // the pawn's BlueprintCreatedComponents array is empty -- so the mesh, the
    // weapon and the clothing are none of them in the places a property scan looks.
    //
    // They are in the ATTACHMENT TREE instead. A SCUM character's cloth and held
    // items are actors parented under the character mesh at runtime, which is
    // exactly why CollectAttachChildren exists in this codebase already (it was
    // written for SCUM items, whose meshes are built the same way). Walking that
    // tree from the pawn's Mesh is the one place the gun can actually be seen --
    // and whatever is found there can be hidden or destroyed by name.
    if (actor == nullptr) return;

    const std::string actorClass = ue4::NameToString(ue4::NameOf(ue4::ClassOf(actor)));
    const std::vector<void*> components = game::CollectActorComponents(actor);
    log::Info("COMPONENTS '{}': {} blueprint component(s)", actorClass, components.size());

    for (void* component : components) {
        if (component == nullptr || !ue4::IsValidObject(component)) continue;

        const std::string className = ue4::NameToString(ue4::NameOf(ue4::ClassOf(component)));
        const std::string name = ue4::NameToString(ue4::NameOf(component));

        const bool isMesh = className.find("SkeletalMeshComponent") != std::string::npos;
        std::string extra;

        if (isMesh) {
            void* asset = game::ReadObjectProperty(component, "SkeletalMesh");
            extra = std::format(" MESH asset='{}'",
                                asset != nullptr && ue4::IsValidObject(asset) ? ue4::FullNameOf(asset)
                                                                              : std::string("<null>"));
        }

        log::Info("COMPONENTS   '{}' class='{}'{}", name, className, extra);
    }

    // Native components are invisible to the array above but visible in the class's
    // own property list: MeleeCombatComponent, CharacterMesh0 and friends are
    // UPROPERTY object fields, so reading each one as an object names them and
    // gives their class -- no offsets, no guessing.
    int nativeReported = 0;
    void* cls = ue4::ClassOf(actor);
    int depth = 0;
    while (cls != nullptr && depth < 16) {
        void* child = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cls) + ue4::Get().layout.ustructChildren,
                                          nullptr);
        for (int guard = 0; child != nullptr && guard < 8192; ++guard) {
            const std::string name = ue4::NameToString(ue4::NameOf(child));
            if (!name.empty() && (name.find("Component") != std::string::npos ||
                                  name.find("Mesh") != std::string::npos)) {
                void* value = game::ReadObjectProperty(actor, name);
                if (value != nullptr && ue4::IsValidObject(value)) {
                    log::Info("COMPONENTS native prop '{}' -> class='{}'", name,
                              ue4::NameToString(ue4::NameOf(ue4::ClassOf(value))));
                    ++nativeReported;
                }
            }
            child = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(child) + ue4::Get().layout.ufieldNext,
                                        nullptr);
        }
        void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cls) + ue4::Get().layout.ustructSuper,
                                        nullptr);
        if (next == cls) break;
        cls = next;
        ++depth;
    }
    log::Info("COMPONENTS native prop scan: {} component-ish object propert(ies)", nativeReported);

    // The attachment tree: this is where a held weapon and worn cloth live.
    void* mesh = game::ReadObjectProperty(actor, "Mesh");
    if (mesh == nullptr || !ue4::IsValidObject(mesh)) {
        log::Info("COMPONENTS '{}': no Mesh property, cannot walk the attachment tree", actorClass);
        return;
    }

    const std::vector<void*> attached = game::CollectAttachChildren(mesh, 3);
    log::Info("COMPONENTS '{}': {} attached child(ren) under Mesh (depth 3) -- held items and cloth",
              actorClass, attached.size());

    for (void* child : attached) {
        if (child == nullptr || !ue4::IsValidObject(child)) continue;

        const std::string className = ue4::NameToString(ue4::NameOf(ue4::ClassOf(child)));
        const std::string name = ue4::NameToString(ue4::NameOf(child));

        // The asset is what identifies a gun; class names on their own are generic
        // (StaticMeshComponent, SkeletalMeshComponent) and would not name the weapon.
        std::string assetText = "<none>";
        for (const char* property : {"SkeletalMesh", "StaticMesh", "StaticMeshAsset"}) {
            void* asset = game::ReadObjectProperty(child, property);
            if (asset != nullptr && ue4::IsValidObject(asset)) {
                assetText = ue4::FullNameOf(asset);
                break;
            }
        }

        log::Info("COMPONENTS   attached '{}' class='{}' asset='{}'", name, className, assetText);
    }
}

void PetManager::LogOverlappingPawns(void* actor) {
    // Who else is standing exactly where the pet stands?
    //
    // The operator reported clipping -- a zombie model overlapping the guard -- and the
    // component count says the pawn itself carries no second mesh worth hiding (and its
    // Mesh property is singular). Clipping with a second creature is what two ACTORS at one
    // position looks like, so this lists every candidate pawn within a few metres of the
    // pet with its class, distance and whether it is the pet, the owner, or something the
    // mod has forgotten about.
    //
    // Candidates come from the worker's snapshot, which is the only pawn list available
    // here without an eight-second object-array walk on the game thread.
    if (actor == nullptr) return;

    const FVectorD here = game::GetActorLocation(actor);
    const std::vector<void*> candidates = SnapshotCandidates();

    log::Info("OVERLAP '{}' at ({:.0f},{:.0f},{:.0f}) -- scanning {} candidate pawn(s) within 500cm",
              ue4::NameToString(ue4::NameOf(ue4::ClassOf(actor))), here.x, here.y, here.z,
              candidates.size());

    int printed = 0;
    for (void* other : candidates) {
        if (other == nullptr || !ue4::IsValidObject(other)) continue;
        const double distance = game::Distance(here, game::GetActorLocation(other));
        if (distance > 500.0) continue;

        const bool isSelf = other == actor;
        const std::string className = ue4::NameToString(ue4::NameOf(ue4::ClassOf(other)));
        log::Info("OVERLAP   {}{:.0f}cm  '{}'  {}  owner={} controller={}",
                  isSelf ? "[THIS PET] " : "", distance, ue4::NameToString(ue4::NameOf(other)), className,
                  IsLivePet(other) ? "yes" : "no",
                  game::GetControllerOf(other) != nullptr ? "yes" : "no(no controller)");
        if (++printed >= 20) break;
    }

    if (printed == 0) {
        log::Info("OVERLAP   nothing else within 500cm -- the duplicate is not a nearby pawn from "
                  "this list (it may be the parked keeper, or past the candidate list's range)");
    }
}

void PetManager::LogSockets(void* meshComponent) {
    // Lists the skeletal mesh's attach sockets, so a melee weapon can be hung on
    // the right one. Attaching to a socket name that does not exist fails
    // silently (the weapon ends up at the actor root, i.e. at its feet), so the
    // real names have to be read rather than guessed.
    if (meshComponent == nullptr) return;

    static std::unordered_set<void*> done;
    if (!done.insert(meshComponent).second) return;

    const int32_t meshOffset = FindPropertyOffset(ue4::ClassOf(meshComponent), "SkeletalMesh");
    if (meshOffset < 0) {
        log::Warn("SOCKETS: SkeletalMesh property not found");
        return;
    }
    void* mesh = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(meshComponent) + meshOffset, nullptr);
    if (mesh == nullptr || !ue4::IsValidObject(mesh)) return;

    const int32_t socketsOffset = FindPropertyOffset(ue4::ClassOf(mesh), "Sockets");
    log::Info("SOCKETS mesh='{}' Sockets@0x{:X}", ue4::NameToString(ue4::NameOf(mesh)), socketsOffset);
    if (socketsOffset < 0) return;

    const auto base = reinterpret_cast<uintptr_t>(mesh) + static_cast<uintptr_t>(socketsOffset);
    void* data = ue4::ReadAt<void*>(base, nullptr);
    const int32_t count = ue4::ReadAt<int32_t>(base + sizeof(void*), 0);
    if (data == nullptr || count <= 0 || count > 512) {
        log::Info("  SOCKETS: mesh-level array is empty (count={})", count);
        // SCUM defines its attach points on the shared skeleton rather than on the
        // mesh -- which is exactly why this array is empty. Follow Skeleton and
        // dump that instead.
        LogSkeletonSockets(mesh);
        return;
    }

    log::Info("  SOCKETS: {} entries", count);
    for (int32_t i = 0; i < count; ++i) {
        void* socket = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(data) + static_cast<size_t>(i) * sizeof(void*),
                                          nullptr);
        if (socket == nullptr || !ue4::IsValidObject(socket)) continue;

        void* socketClass = ue4::ClassOf(socket);
        const int32_t nameOffset = FindPropertyOffset(socketClass, "SocketName");
        const int32_t boneOffset = FindPropertyOffset(socketClass, "BoneName");

        std::string socketName = "<?>";
        std::string boneName = "<?>";
        if (nameOffset >= 0) {
            socketName = ue4::NameToString(
                ue4::ReadAt<ue4::FName>(reinterpret_cast<uintptr_t>(socket) + static_cast<uintptr_t>(nameOffset)));
        }
        if (boneOffset >= 0) {
            boneName = ue4::NameToString(
                ue4::ReadAt<ue4::FName>(reinterpret_cast<uintptr_t>(socket) + static_cast<uintptr_t>(boneOffset)));
        }
        log::Info("  SOCKETS socket '{}' -> bone '{}'", socketName, boneName);
    }
}

void PetManager::LogSkeletonSockets(void* mesh) {
    // Attach points live on the USkeleton in this game, not on the mesh.
    if (mesh == nullptr) return;

    const int32_t skeletonOffset = FindPropertyOffset(ue4::ClassOf(mesh), "Skeleton");
    void* skeleton = skeletonOffset >= 0
                         ? ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(mesh) +
                                                  static_cast<uintptr_t>(skeletonOffset),
                                              nullptr)
                         : nullptr;
    if (skeleton == nullptr || !ue4::IsValidObject(skeleton)) {
        log::Warn("  SKELETON: no Skeleton on the mesh (offset={})", skeletonOffset);
        return;
    }

    const int32_t socketsOffset = FindPropertyOffset(ue4::ClassOf(skeleton), "Sockets");
    log::Info("  SKELETON '{}' Sockets@0x{:X}", ue4::NameToString(ue4::NameOf(skeleton)), socketsOffset);

    // --- FIRST: WHAT IS ON THESE OBJECTS AT ALL ------------------------------------------
    //
    // Four attempts to reach the bone names have failed, and every one of them guessed an entry
    // point: a field offset (wrong: 117 zeros), an array layout (wrong), a function name via the
    // permissive lookup (hidden), the same name via the chain walk (absent). The method that has
    // never failed in this project is the other order: list what exists, then choose. So the mesh
    // and the skeleton are enumerated here -- properties and functions whose names mention Bone,
    // Skeleton or Ref -- and the next attempt picks from that list instead of inventing a name.
    {
        const ue4::Layout& layout = ue4::Get().layout;
        const ue4::PropertyLayout& props = ue4::Properties();

        const std::pair<const char*, void*> targets[] = {{"MESH", mesh}, {"SKELETON", skeleton}};
        for (const auto& [label, target] : targets) {
            if (target == nullptr || !ue4::IsValidObject(target)) {
                log::Warn("  BONE-SURVEY {}: <none>", label);
                continue;
            }
            int depth = 0;
            for (void* cursor = ue4::ClassOf(target); cursor != nullptr && depth < 12; ++depth) {
                const std::string className = ue4::NameToString(ue4::NameOf(cursor));

                for (void* property = ue4::ReadAt<void*>(
                         reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildProperties, nullptr);
                     property != nullptr;) {
                    const std::string name = ue4::NameToString(
                        ue4::ReadAt<ue4::FName>(reinterpret_cast<uintptr_t>(property) +
                                                static_cast<uintptr_t>(props.fieldName)));
                    if (name.find("Bone") != std::string::npos ||
                        name.find("Skeleton") != std::string::npos || name == "RefSkeleton") {
                        const int32_t offset = ue4::ReadAt<int32_t>(
                            reinterpret_cast<uintptr_t>(property) +
                                static_cast<uintptr_t>(props.propertyOffset), -1);
                        const int32_t size = ue4::ReadAt<int32_t>(
                            reinterpret_cast<uintptr_t>(property) +
                                static_cast<uintptr_t>(props.propertyElementSize), -1);
                        log::Info("  BONE-SURVEY {} prop '{}' offset=0x{:X} size={} (on '{}')", label, name,
                                  offset, size, className);
                    }
                    property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) +
                                                      props.fieldNext, nullptr);
                }

                for (void* function = ue4::ReadAt<void*>(
                         reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildren, nullptr);
                     function != nullptr;) {
                    const std::string name = ue4::NameToString(ue4::NameOf(function));
                    if (name.find("Bone") != std::string::npos) {
                        log::Info("  BONE-SURVEY {} fn '{}' (on '{}')", label, name, className);
                    }
                    function = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(function) +
                                                      layout.ufieldNext, nullptr);
                }

                void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper,
                                                nullptr);
                if (next == cursor) break;
                cursor = next;
            }
        }
    }

    // --- THE BONE LIST, ASKED OF THE ENGINE ITSELF ---------------------------------------
    //
    // Everything below this point that tries to find the bone array by reflection has now been
    // falsified once: the field at offset 56 held 117 entries of pure zeros and -1s, which cannot
    // be a skeleton. Rather than guess a second layout, the ENGINE is asked -- USkinnedMeshComponent
    // exposes two BlueprintCallable functions that answer exactly this question:
    //
    //     GetNumBones()             -> int32
    //     GetBoneName(BoneIndex)    -> FName
    //
    // No field offsets, no array layout, no assumptions: the same reflection channel this mod
    // already uses for every other engine call. The FName comes back inside the parameter block
    // at ReturnValue's own offset, which is why Params::RawBlock/ParameterOffset exist.
    {
        // FindFunctionByChain, NOT FindFunctionAnyWay: the latter's ObjectIsA(node,"Function")
        // test hides functions that really are there -- the same trap that hid TakeItemInHands on
        // the pet pawn earlier tonight, and it is exactly why FunctionByChain exists. Its
        // diagnosis string is printed so that even a failure says what the chain contained.
        std::string diagnosisCount;
        std::string diagnosisName;
        void* fnCount = game::FindFunctionByChain(mesh, "GetNumBones", &diagnosisCount);
        void* fnName = game::FindFunctionByChain(mesh, "GetBoneName", &diagnosisName);
        if (fnCount == nullptr || fnName == nullptr) {
            log::Warn("  BONES-ENGINE: GetNumBones={} GetBoneName={} -- unavailable on this component",
                      fnCount != nullptr ? "yes" : "no", fnName != nullptr ? "yes" : "no");
        } else {
            ue4::Params count(fnCount);
            int32_t boneCount = 0;
            if (count.Valid() && ue4::Invoke(mesh, fnCount, count)) {
                boneCount = count.GetInt32("ReturnValue", 0);
            }
            log::Info("  BONES-ENGINE: the mesh reports {} bone(s)", boneCount);

            std::string all;
            for (int32_t index = 0; index < boneCount && index < 300; ++index) {
                ue4::Params ask(fnName);
                if (!ask.Valid()) break;
                bool wrote = false;
                for (const std::string& parameter : ask.ParameterNames()) {
                    if (parameter == "ReturnValue") continue;
                    if (ask.SetInt32(parameter, index)) { wrote = true; break; }
                }
                if (!wrote || !ue4::Invoke(mesh, fnName, ask)) continue;

                const int32_t offset = ask.ParameterOffset("ReturnValue");
                ue4::FName value{};
                if (offset >= 0 && ask.RawBlock() != nullptr) {
                    std::memcpy(&value, static_cast<uint8_t*>(ask.RawBlock()) + offset, sizeof(value));
                }
                const std::string text = ue4::NameToString(value);
                log::Info("  BONE-ENGINE[{}] '{}'", index, text);
                if (!text.empty()) {
                    if (!all.empty()) all += ',';
                    all += text;
                }
            }
            log::Info("  BONES-ENGINE-ALL: {}", all);
        }
    }

    // --- THE REAL BONE LIST, printed while the skeleton is in hand -----------------------
    //
    // This is the data the pet-skin work has been missing from the start. The 22-bone mapping
    // table used to rename the Luna model was built from NAMING CONVENTION (pelvis / spine_1 /
    // clavicle_l ...), never from SCUM's own skeleton -- and the first client test proved the
    // cost: the pet rendered as a katana with no body, which is what a mesh bound to bones the
    // skeleton does not have looks like.
    //
    // USkeleton::BoneTree is a TArray<FBoneNode>{ FName Name; int32 ParentIndex; ... }, found by
    // name through reflection rather than by a hardcoded offset. Printing name + parent index is
    // enough to rebuild the hierarchy and to settle every open question in the mapping
    // (spine_4, Ribcage, neck_01, jaw ...).
    {
        const int32_t boneTreeOffset = FindPropertyOffset(ue4::ClassOf(skeleton), "BoneTree");
        if (boneTreeOffset < 0) {
            log::Warn("  BONES: the skeleton has no 'BoneTree' property; bone names unavailable");
        } else {
            const auto arrayAddress = reinterpret_cast<uintptr_t>(skeleton) +
                                      static_cast<uintptr_t>(boneTreeOffset);
            void* data = ue4::ReadAt<void*>(arrayAddress, nullptr);
            const int32_t count = ue4::ReadAt<int32_t>(arrayAddress + 8, 0);
            log::Info("  BONES: {} entr(ies) in BoneTree (offset={})", count, boneTreeOffset);

            // THE LAYOUT IS NOT WHAT WAS ASSUMED, SO IT GETS READ OFF THE BYTES.
            //
            // The first version read each element as 16 bytes with the FName at +0 and printed
            // 117 x "None" -- the entry COUNT was right (117 is a character skeleton's bone count)
            // so the array is the right one, but the element layout is not: every name resolved to
            // FName index 0. Guessing a second layout is what this project keeps getting punished
            // for, so the first four elements are dumped as raw hex and the real stride/field
            // offsets will be read off them instead.
            for (int32_t probe = 0; probe < 4 && probe < count; ++probe) {
                std::string hex;
                for (int32_t byte = 0; byte < 48; ++byte) {
                    const uint8_t value = ue4::ReadAt<uint8_t>(
                        reinterpret_cast<uintptr_t>(data) +
                            static_cast<uintptr_t>(probe) * 16u + static_cast<uintptr_t>(byte),
                        0);
                    hex += std::format("{:02X} ", value);
                }
                log::Info("  BONE-RAW[{}] (16-byte stride): {}", probe, hex);
            }
            for (int32_t probe = 0; probe < 3 && probe < count; ++probe) {
                std::string hex;
                for (int32_t byte = 0; byte < 48; ++byte) {
                    const uint8_t value = ue4::ReadAt<uint8_t>(
                        reinterpret_cast<uintptr_t>(data) +
                            static_cast<uintptr_t>(probe) * 24u + static_cast<uintptr_t>(byte),
                        0);
                    hex += std::format("{:02X} ", value);
                }
                log::Info("  BONE-RAW[{}] (24-byte stride): {}", probe, hex);
            }
            std::string names;
            for (int32_t index = 0; index < count && index < 300; ++index) {
                const auto element = reinterpret_cast<uintptr_t>(data) + static_cast<uintptr_t>(index) * 16u;
                const std::string boneName = ue4::NameToString(ue4::ReadAt<ue4::FName>(element, ue4::FName{}));
                const int32_t parent = ue4::ReadAt<int32_t>(element + 8, -1);
                log::Info("  BONE[{}] '{}' parent={}", index, boneName, parent);
                if (!boneName.empty()) {
                    if (!names.empty()) names += ',';
                    names += boneName;
                }
            }
            log::Info("  BONES-ALL: {}", names);
        }
    }
    if (socketsOffset < 0) return;

    const auto base = reinterpret_cast<uintptr_t>(skeleton) + static_cast<uintptr_t>(socketsOffset);
    void* data = ue4::ReadAt<void*>(base, nullptr);
    const int32_t count = ue4::ReadAt<int32_t>(base + sizeof(void*), 0);
    if (data == nullptr || count <= 0 || count > 2048) {
        log::Warn("  SKELETON: sockets array empty too (count={})", count);
        return;
    }

    log::Info("  SKELETON: {} socket(s)", count);
    for (int32_t i = 0; i < count; ++i) {
        void* socket = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(data) + static_cast<size_t>(i) * sizeof(void*),
                                          nullptr);
        if (socket == nullptr || !ue4::IsValidObject(socket)) continue;

        void* socketClass = ue4::ClassOf(socket);
        const int32_t nameOffset = FindPropertyOffset(socketClass, "SocketName");
        const int32_t boneOffset = FindPropertyOffset(socketClass, "BoneName");

        std::string socketName = "<?>";
        std::string boneName = "<?>";
        if (nameOffset >= 0) {
            socketName = ue4::NameToString(
                ue4::ReadAt<ue4::FName>(reinterpret_cast<uintptr_t>(socket) + static_cast<uintptr_t>(nameOffset)));
        }
        if (boneOffset >= 0) {
            boneName = ue4::NameToString(
                ue4::ReadAt<ue4::FName>(reinterpret_cast<uintptr_t>(socket) + static_cast<uintptr_t>(boneOffset)));
        }
        log::Info("  SKELETON socket '{}' -> bone '{}'", socketName, boneName);
    }
}

void PetManager::LogItemFields(void* actor) {
    // Where does SCUM keep "the item this pawn is holding"? The control surface
    // showed only setters (TakeItemInHands / RemoveItemFromHands); state of that
    // kind lives in a property, so this lists the candidates with their offsets and
    // current values.
    if (actor == nullptr) return;

    static std::unordered_set<void*> done;
    void* cls = ue4::ClassOf(actor);
    if (cls == nullptr || !done.insert(cls).second) return;

    const ue4::Layout& layout = ue4::Get().layout;
    const ue4::PropertyLayout& props = ue4::Properties();

    // The last six are here because the armed-NPC pet's remaining problems are all state
    // that its own native AI sets. bIsInCombatMode and MeleeTarget were inferred from the
    // OnRep_ functions and BOTH came back as "no such property" -- so the real names have
    // to be read off the pawn instead of inferred from the notifies. "Weapon" is included
    // for the same reason: the gun it draws has to live somewhere.
    static constexpr std::array<std::string_view, 18> kKeywords = {
        "ItemInHand", "ItemInHands", "HandItem", "InHands",   "Weapon",  "Equipped",
        "Station",    "Holster",     "Loadout",  "Equipment", "Hands",   "Attach",
        "Combat",     "Aggro",       "Alert",    "Threat",    "Enemy",   "Melee"};

    log::Info("ITEMFIELDS class='{}'", ue4::NameToString(ue4::NameOf(cls)));

    int depth = 0;
    for (void* cursor = cls; cursor != nullptr && depth < 16; ++depth) {
        void* property =
            ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildProperties, nullptr);
        for (int guard = 0; property != nullptr && guard < 4096; ++guard) {
            const std::string text = ue4::NameToString(ue4::ReadAt<ue4::FName>(
                reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.fieldName)));
            if (!text.empty()) {
                for (std::string_view keyword : kKeywords) {
                    if (text.find(keyword) == std::string::npos) continue;
                    const auto offset = ue4::ReadAt<int32_t>(
                        reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyOffset), -1);
                    void* value = nullptr;
                    if (offset >= 0 && offset < 0x4000) {
                        value = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(actor) +
                                                        static_cast<uintptr_t>(offset),
                                                    nullptr);
                    }
                    log::Info("  ITEMFIELDS prop '{}' offset=0x{:X} -> {}", text, offset,
                              value != nullptr && ue4::IsValidObject(value) ? ue4::FullNameOf(value)
                                                                           : std::string("<null>"));
                    break;
                }
            }
            property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
        }
        void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper, nullptr);
        if (next == cursor) break;
        cursor = next;
    }
}

void PetManager::DealDamage(PetInstance& instance) {
    // The last line of defence: a player is never damaged, whatever the bookkeeping says.
    //
    // The candidate loop and the owner's-target path both filter players out, but those are
    // bookkeeping decisions made earlier in the tick. This one is checked at the moment damage
    // would be applied, so no path -- present or added later -- can make the pet hit a player.
    if (instance.target != nullptr && game::IsPlayerControlled(instance.target)) {
        if (instance.target != instance.ownerPawn) {
            log::Warn("Pet {}: refusing to damage a player ({}); dropping the target", instance.steamId,
                      ue4::NameToString(ue4::NameOf(instance.target)));
        }
        instance.target = nullptr;
        instance.overriddenTarget = nullptr;
        ApplyTargetOverride(instance, instance.actor);
        return;
    }

    // The mod settles the damage itself, on its own channel.
    //
    // SCUM resolves a zombie's melee as "no damage to zombies", so a zombie pet
    // can never kill anything with its own attack -- measured directly: the pet
    // hurt its owner but dealt nothing at all to another zombie, same animation
    // and same function. Driving UGameplayStatics::ApplyDamage directly is not
    // subject to that rule, and it is what makes the per-level DamageMult in
    // PetMod.json mean anything.
    if (instance.target == nullptr || gameplayStaticsCdo_ == nullptr) return;

    constexpr uint64_t kHitIntervalMs = 1000;  // one landed hit per second
    const uint64_t now = NowMs();
    if (instance.lastAttackMs != 0 && now - instance.lastAttackMs < kHitIntervalMs) return;

    void* function = ue4::FindFunctionOnObject(gameplayStaticsCdo_, "ApplyDamage");
    if (function == nullptr) {
        if (log::ShouldLogThrottled("pet.no_applydamage", 120)) {
            log::Warn("Pet {}: UGameplayStatics::ApplyDamage is unavailable; no damage channel", instance.steamId);
        }
        return;
    }

    double multiplier = 1.0;
    const auto& levels = config::Get().levels;
    for (const auto& profile : levels) {
        if (profile.level == instance.level) {
            multiplier = profile.damageMult;
            break;
        }
    }
    const auto damage = static_cast<float>(kBaseDamage * multiplier);

    ue4::Params params(function);
    if (!params.Valid()) return;
    if (!params.SetObject("DamagedActor", instance.target)) {
        if (log::ShouldLogThrottled("pet.damage_params", 120)) {
            std::string listing;
            for (const std::string& name : params.ParameterNames()) {
                if (!listing.empty()) listing += ", ";
                listing += name;
            }
            log::Warn("Pet {}: ApplyDamage parameters are [{}]", instance.steamId, listing);
        }
        return;
    }
    params.SetFloat("BaseDamage", damage);
    params.SetObject("EventInstigator", instance.aiController);
    params.SetObject("DamageCauser", instance.actor);

    instance.lastAttackMs = now;
    const bool ok = ue4::Invoke(gameplayStaticsCdo_, function, params);
    if (log::ShouldLogThrottled("pet.damage_dealt", 2)) {
        log::Info("Pet {}: dealt {:.1f} damage to {} (invoke {})", instance.steamId, damage,
                  ue4::NameToString(ue4::NameOf(instance.target)), ok ? "ok" : "failed");
    }
}

void PetManager::RunFollow(PetInstance& instance, const FVectorD& ownerLocation, double distance,
                           const mode::ModePolicy& policy) {
    (void)ownerLocation;
    if (instance.aiController == nullptr) return;

    // Roughly 4 m is close enough; only order a move when meaningfully behind,
    // otherwise the pet would jitter around the player.
    //
    // 护卫模式把这个容忍距离收紧到 300 cm（"贴着主人"），其余模式仍是 400 cm。
    // 它是模式里唯一影响"跟随"的数字 —— 目的只是让护卫模式看起来真的在护着人。
    const double followAcceptance = mode::FollowAcceptance(policy);
    if (distance <= followAcceptance) {
        game::StopMovement(instance.aiController);
        game::ClearActorFocus(instance.aiController);
        return;
    }

    void* goal = instance.ownerPawn != nullptr ? instance.ownerPawn : instance.ownerController;
    game::MoveToActor(instance.aiController, goal, followAcceptance * 0.75);
}

void PetManager::DetectStuck(PetInstance& instance, const FVectorD& ownerLocation,
                             const mode::ModePolicy& policy) {
    const auto& tuning = config::Get().tuning;
    const uint64_t now = NowMs();
    const FVectorD position = game::GetActorLocation(instance.actor);

    // Refresh the record every tick, not only on movement. The sweep after a hard
    // restart searches around this point, and the previous version only updated it
    // when the pet moved more than the stuck tolerance -- which is how a sweep
    // ended up reporting "matched 1 pawn(s), destroyed 0".
    if (!instance.petClassName.empty()) {
        store::Get().NotePet(instance.steamId, instance.petClassName, position.x, position.y, position.z);
        store::Get().MaybeAutosave(30);
    }

    const bool madeProgress = game::Distance(position, instance.lastPosition) > tuning.stuckDistanceTolerance;
    if (madeProgress) {
        instance.lastPosition = position;
        instance.lastProgressMs = now;
        return;
    }

    // Only intervene when the pet is idle: a pet standing still while fighting
    // is normal.
    if (instance.target != nullptr) {
        instance.lastProgressMs = now;
        return;
    }
    if (instance.lastProgressMs == 0) {
        instance.lastProgressMs = now;
        return;
    }

    // ...and only when it is idle OUTSIDE the follow leash.
    //
    // This is the condition that was missing. An idle pet standing beside its owner
    // is doing exactly what it should; the previous version called that "stuck" after
    // three seconds and recalled it, forever -- and RecallNearOwner drops the pet at
    // owner + forward * SpawnOffset, i.e. wherever the owner is facing. So the player
    // saw their pet teleport to wherever they looked, roughly every twelve seconds,
    // while the log filled with "stuck for 3s, recalling to owner".
    //
    // 这里的"多远算跑出去了"用模式的值：护卫模式 0.6 倍（2100 cm，"回来得利索"），
    // 自由模式 2.0 倍（7000 cm，"允许走远，但最终还是要回来"）。
    const double distanceToOwner = game::Distance(position, ownerLocation);
    if (distanceToOwner <= policy.recallDistance) {
        instance.lastPosition = position;
        instance.lastProgressMs = now;
        return;
    }

    // 卡住多久算卡住也按模式走：护卫模式 4 秒（主人不该等一个卡住的宠物），
    // 自由模式 12 秒（大范围游走本来就会有更长的移动时间）。
    const uint64_t stuckForMs = now - instance.lastProgressMs;
    if (stuckForMs < static_cast<uint64_t>(policy.stuckSecondsBeforeRecall) * 1000ULL) return;

    if (log::ShouldLogThrottled("pet.stuck", 10)) {
        log::Info("Pet {} [mode {}]: stuck for {:.0f}s, recalling to owner", instance.steamId,
                  mode::InternalName(policy.mode), static_cast<double>(stuckForMs) / 1000.0);
    }
    RecallNearOwner(instance, ownerLocation);
    instance.lastProgressMs = now;
}

void PetManager::RecallNearOwner(PetInstance& instance, const FVectorD& ownerLocation) {
    const auto& tuning = config::Get().tuning;
    void* anchor = instance.ownerPawn != nullptr ? instance.ownerPawn : instance.ownerController;

    FVectorD forward = game::CallReturnVector(anchor, "GetActorForwardVector");
    const double length = std::sqrt(forward.x * forward.x + forward.y * forward.y);
    if (length < 0.01) {
        forward = FVectorD{1.0, 0.0, 0.0};
    } else {
        forward.x /= length;
        forward.y /= length;
    }

    const FVectorD destination{ownerLocation.x + forward.x * tuning.spawnOffset,
                               ownerLocation.y + forward.y * tuning.spawnOffset,
                               ownerLocation.z + tuning.spawnZOffset};

    if (game::SetActorLocation(instance.actor, destination, true)) {
        instance.lastPosition = destination;
        instance.lastProgressMs = NowMs();
        game::ClearActorFocus(instance.aiController);
    }
}

}  // namespace pet::pet
