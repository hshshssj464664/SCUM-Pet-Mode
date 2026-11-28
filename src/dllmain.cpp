// SCUMPetMod entry point.
//
// The DLL is loaded by the version.dll proxy very early in the server's life,
// so nothing here may touch UE4 state synchronously. All initialisation runs on
// a worker thread and waits for the engine's object array to come up.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "commands/command_router.h"
#include "core/config.h"
#include "core/log.h"
#include "core/state_store.h"
#include "game/hooks.h"
#include "pet/pet.h"
#include "ue4/dump.h"
#include "ue4/object_array.h"
#include "ue4/offsets.h"
#include "ue4/reflection.h"

namespace {

HMODULE           g_module = nullptr;
std::atomic<bool> g_shuttingDown{false};
std::thread       g_worker;

// How long to keep retrying engine discovery while the server is still booting.
// The pinned addresses are only *populated* once the engine has come up, so the
// first attempts deliberately fail fast and wait rather than running the
// multi-minute private-memory fallback.
constexpr int kDiscoveryTimeoutSeconds = 600;
constexpr int kDiscoveryRetrySeconds = 5;

void ApplyLogLevelFromConfig() {
    const std::string level = pet::config::Get().logLevel;
    if (level == "Trace") pet::log::SetLevel(pet::log::Level::Trace);
    else if (level == "Debug") pet::log::SetLevel(pet::log::Level::Debug);
    else if (level == "Info") pet::log::SetLevel(pet::log::Level::Info);
    else if (level == "Warn") pet::log::SetLevel(pet::log::Level::Warn);
    else if (level == "Error") pet::log::SetLevel(pet::log::Level::Error);
}

void RunShutdown() {
    if (g_shuttingDown.exchange(true)) return;

    pet::log::Info("Shutting down SCUMPetMod");
    pet::game::hooks::Remove();
    pet::pet::PetManager::Instance().Shutdown();
    pet::store::Flush();
    pet::config::Shutdown();
    pet::log::Shutdown();
}

void WorkerMain() {
    pet::log::Init();
    pet::log::Info("SCUMPetMod starting (loaded via the version.dll proxy)");

    if (!pet::config::Initialize()) {
        pet::log::Warn("Configuration problems detected; continuing with built-in defaults");
    }
    ApplyLogLevelFromConfig();

    const std::filesystem::path configDir = pet::config::DefaultConfigDirectory();
    pet::store::Initialize(configDir);

    // 回滚（2026-09-22）之后这里不再有"背包启动对账"那一步：口袋与容器携带整套已经删掉，
    // 状态文件里跟它们有关的字段也一起删了，所以没有"上一次进程死在归还中"这种中间态要对账。
    // 复活那条路的额度（RescueUsedToday/RescueDay）仍是落盘字段，读进来就是最终状态。

    // --- wait for the engine ------------------------------------------------
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kDiscoveryTimeoutSeconds);
    bool resolved = false;

    while (!g_shuttingDown.load() && std::chrono::steady_clock::now() < deadline) {
        if (pet::ue4::Initialize()) {
            resolved = true;
            break;
        }
        pet::log::Info("Engine not ready yet; retrying in {}s", kDiscoveryRetrySeconds);
        std::this_thread::sleep_for(std::chrono::seconds(kDiscoveryRetrySeconds));
    }

    if (!resolved) {
        pet::log::Error("Gave up resolving the UE4 runtime after {}s. The mod stays dormant.",
                        kDiscoveryTimeoutSeconds);
        pet::log::Error("Pin the addresses manually in PetOffsets.json and restart.");
        pet::log::Info("Writing an offline diagnostic dump so this needs no further restarts");
        pet::ue4::WriteMemoryDump(configDir / "PetModDump");
        return;
    }

    pet::ue4::WriteReport(configDir / "PetOffsets.report.txt");

    if (!pet::config::Get().pet.enable) {
        pet::log::Info("Pet.Enable is false; resolution finished but no hooks will be installed");
        return;
    }

    // --- bring the pet system online ---------------------------------------
    // The engine is still coming up when this thread runs: only a fraction of the
    // object array exists yet and UFunction instances may not have been created,
    // which makes parameter-layout calibration impossible. Retry rather than
    // giving up on the first attempt.
    bool managerReady = false;
    const auto managerDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(300);
    while (!g_shuttingDown.load() && std::chrono::steady_clock::now() < managerDeadline) {
        if (pet::pet::PetManager::Instance().Initialize()) {
            managerReady = true;
            break;
        }
        pet::log::Info("PetManager not ready yet (engine still loading); retrying in 10s");
        std::this_thread::sleep_for(std::chrono::seconds(10));
    }
    if (!managerReady) {
        pet::log::Error("PetManager initialisation failed after retries; running without pet functionality");
        pet::log::Info("Writing a UFunction dump so the layout can be read off the real bytes");
        pet::ue4::WriteMemoryDump(configDir / "PetModDump");
        return;
    }

    if (!pet::game::hooks::Install()) {
        pet::log::Error("Hook installation failed; the pet system is inactive");
        return;
    }

    pet::log::Info("SCUMPetMod is online");

    // The engine is fully up now, so drop any memoised lookup that legitimately
    // failed while assets were still streaming in.
    pet::ue4::ClearFunctionCache();

    // One-shot startup surveys. Both walk the whole object array and between them
    // produce ~84% of a session's log lines, so they are opt-in: with
    // StartupDiagnostics off the log is short enough that a real error stands out.
    if (pet::config::Get().startupDiagnostics) {
        // One-shot: report the chat/command UFunctions that actually exist here.
        pet::commands::LogChatFunctionSurvey();

        // One-shot: report which classes the world's live pawns actually use, so the
        // pet can be a class the engine knows how to render.
        pet::pet::PetManager::Instance().LogPawnClasses();

        // Is a radiation-zone zombie class loaded at all? Live pawns only cover what
        // has already spawned; these scan every loaded UClass instead.
        pet::pet::PetManager::Instance().LogClassesMatching("Nuclear");
        pet::pet::PetManager::Instance().LogClassesMatching("Zombie");
    } else {
        pet::log::Info("Startup diagnostics are off (set StartupDiagnostics=true in PetMod.json "
                       "to print the UFunction survey and the PAWNCLASS/CLASSMATCH dumps)");
    }

    // Watchdog. Two jobs:
    //   1. keep the log useful while the server runs;
    //   2. validate the hooked address. UObject::ProcessEvent always receives a
    //      UFunction as its second argument, so an address whose callers never
    //      pass one is the wrong virtual -- reject it and try the next
    //      structural candidate automatically, without an operator restart.
    bool     verdictPending = true;
    uint64_t lastSampled = ~uint64_t{0};
    int      frozenTicks = 0;

    // "The target was never called" is only evidence that the address is wrong if
    // the engine is doing anything at all.
    //
    // A freshly booted, player-less server can go twenty seconds without a single
    // ProcessEvent call. Counting that as a verdict rejected the CORRECT candidate
    // (the one every earlier session validated, rva +0x2D0C0E0 vtable 0x44), and
    // the sweep then walked down a list of wrong ones until no hook was left --
    // which is exactly what "Unrecognized command" in the game chat was.
    //
    // ObjectCount is the cheap independent liveness signal: during a live world it
    // moves constantly. While it is static, silence proves nothing.
    int32_t  lastObjectCount = -1;
    uint64_t verdictStartedMs = 0;
    static constexpr uint64_t kVerdictCeilingMs = 20ull * 60ull * 1000ull;

    while (!g_shuttingDown.load()) {
        // One second, not ten.
        //
        // The loop below is what keeps the pet's candidate list current, and the operator's
        // report is that a zombie standing in his face is ignored ("还是不会主动攻击僵尸就在我脸上").
        // The log proves the mechanism: three seconds after the summon the list held 112 pawns
        // with nothing within 150 m of the owner, sixteen seconds later it held 202 and the same
        // zombie was there at 229 cm -- and was killed on the spot. The work is split now, so a
        // one-second cadence is cheap: the incremental pass walks only the object slots created
        // since the last pass (milliseconds), and the full eight-second rebuild keeps its own,
        // much slower schedule below.
        std::this_thread::sleep_for(std::chrono::seconds(1));


        // Rebuild the pet target list on THIS thread. The game thread must never
        // do it: one walk of the 1.6M-entry object array costs ~8 seconds, and
        // doing that inside the ProcessEvent detour starved the engine until its
        // hang detector killed the server.
        //
        // Full rebuild rarely, incremental pass every time. The full rebuild is the only thing
        // that can notice a pawn whose object was created before the mod started; the
        // incremental pass is what notices the zombie that just spawned.
        static uint64_t lastFullCandidateRefreshMs = 0;
        const uint64_t scanClockMs = ::GetTickCount64();
        if (lastFullCandidateRefreshMs == 0 || scanClockMs - lastFullCandidateRefreshMs > 60000) {
            lastFullCandidateRefreshMs = scanClockMs;
            pet::pet::PetManager::Instance().RefreshCandidates();
        } else {
            pet::pet::PetManager::Instance().RefreshCandidatesIncremental();
        }

        // `#宠物调试` and `#重载宠物配置` ask for a rescan; it runs here because it
        // walks the whole object array and must never touch the game thread.
        if (pet::pet::ConsumeClassSearchRequest()) {
            // Rebuild FIRST. The two class surveys below are pure diagnostics and
            // each walks 1.6M objects (~8 s); with the rebuild queued behind them a
            // summon issued in between still read the stale table -- measured live,
            // the table was 57 seconds late and the player had already run out of
            // retries by then.
            pet::pet::PetManager::Instance().RebuildClassTable();
            pet::pet::PetManager::Instance().RefreshCandidates();

            // A keyword typed by an operator is an explicit request, so it prints
            // whatever the diagnostics switch says -- they are standing there
            // waiting for the answer. Without one this stays the quiet startup
            // survey pair.
            const std::vector<std::string> keywords = pet::pet::TakeClassSearchFragments();
            // `#宠物调试 网格` is the class->mesh survey: which loaded Guard/Zombie/NPC class uses
            // which skeletal mesh, and how many classes share it -- the content-side answer to
            // "can the pet have an appearance of its own without changing anything else?".
            //
            // It runs HERE on purpose: the chat command only queued it, so this is the worker
            // thread. The first two attempts put the same walk in the worker loop's head, inside
            // the log-lock path, and silenced the thread and its logging entirely -- proven by the
            // 23:05 session ('is online' and 'candidate list refreshed' both missing) against the
            // 23:12 session where both returned.
            bool wantsMeshSurvey = false;
            for (const std::string& keyword : keywords) {
                if (keyword == "网格" || keyword == "meshclass" || keyword == "mesh") wantsMeshSurvey = true;
            }
            if (wantsMeshSurvey) pet::pet::PetManager::Instance().SurveyAppearanceClasses();
            if (!keywords.empty()) {
                for (const std::string& keyword : keywords) {
                    pet::pet::PetManager::Instance().LogClassesMatching(keyword);
                }
            } else if (pet::config::Get().startupDiagnostics) {
                pet::pet::PetManager::Instance().LogClassesMatching("Nuclear");
                pet::pet::PetManager::Instance().LogClassesMatching("Zombie");
            }
        }

        const uint64_t sampled = pet::game::hooks::SampledCalls();
        const uint64_t isFunction = pet::game::hooks::Arg2WasFunction();

        if (verdictPending && pet::game::hooks::IsInstalled()) {
            const uint64_t nowMs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
            if (verdictStartedMs == 0) verdictStartedMs = nowMs;

            // IS THE ENGINE ALIVE? Measured over a WINDOW, not since the previous pass.
            //
            // This is where the third crash came from, and it is worth writing down exactly
            // why, because the code that killed the server looked reasonable:
            //
            //     const bool engineBusy = objectCount != lastObjectCount;   // previous pass!
            //     ...
            //     frozenTicks = (sampled == lastSampled && engineBusy) ? frozenTicks + 1 : 0;
            //     if (frozenTicks >= 2) { reject -> TryNextCandidate(); }
            //
            // With a ten-second worker loop that test was fine: a booting world allocates more
            // than 65,536 objects every ten seconds, so the count always moved. The loop was
            // shortened to one second for the candidate list, and now two consecutive passes can
            // legitimately see the same count -- whereupon the mod concluded the engine was
            // frozen, declared the CORRECT ProcessEvent candidate dead, and hooked the next
            // address in the list. The engine then called it and the server died at +58 s,
            // before the operator had even logged in:
            //
            //     Candidate #0 rejected: 0/0 sampled calls carried a UFunction (the target was
            //     never called)
            //     Hook attempt #1: rva +0x2CA1890 is now being validated against live traffic
            //     ... SCUM.log: Fatal error.
            //
            // Two independent things are therefore fixed here: liveness is now a sixty-second
            // window rather than a comparison against the previous pass, and -- more importantly
            // -- ABSENCE OF CALLS IS NO LONGER EVIDENCE. See the verdict below.
            static int32_t  lastSeenObjectCount = -1;
            static uint64_t lastObjectCountChangeMs = 0;

            const int32_t objectCount = pet::ue4::ObjectCount();
            if (objectCount != lastSeenObjectCount) {
                lastSeenObjectCount = objectCount;
                lastObjectCountChangeMs = nowMs;
            }
            const bool engineBusy = lastObjectCountChangeMs != 0 && (nowMs - lastObjectCountChangeMs) < 60000;
            lastObjectCount = objectCount;

            frozenTicks = (sampled == lastSampled && engineBusy) ? frozenTicks + 1 : 0;
            lastSampled = sampled;
            const int candidate = pet::game::hooks::CurrentCandidateIndex();

            if (sampled >= 200 && isFunction * 2 >= sampled) {
                pet::log::Info("Candidate #{} ACCEPTED as UObject::ProcessEvent: {}/{} sampled calls carried a UFunction",
                               candidate, isFunction, sampled);
                verdictPending = false;
            } else if (sampled >= 50 && isFunction * 2 < sampled) {
                // POSITIVE evidence only: the address IS being called, and what arrives is not a
                // UFunction. That is a wrong address, and walking to the next candidate is the
                // right move. Being called zero times is NOT evidence -- it is a quiet world, and
                // a previous build that treated silence as a verdict rejected the correct hook and
                // left the mod with none.
                pet::log::Warn("Candidate #{} rejected: {}/{} sampled calls carried a UFunction", candidate,
                               isFunction, sampled);
                if (!pet::game::hooks::TryNextCandidate()) {
                    pet::log::Error("No ProcessEvent candidate survived validation; chat commands stay inactive");
                    verdictPending = false;
                }
                lastSampled = ~uint64_t{0};
                frozenTicks = 0;
                continue;
            } else if (frozenTicks >= 20 && engineBusy) {
                // The engine is demonstrably working and this address is still never called.
                // Keep it anyway when it is the address the structural scan VERIFIED: sweeping
                // away from a known-good hook is how a working server turns into a dead one, and
                // the only thing a wrong-but-silent address costs is that the mod does nothing.
                pet::log::Warn("Candidate #{}: no calls in {} frozen passes, but the engine is busy "
                               "(object array at {}) -- keeping it rather than walking into an "
                               "unverified address",
                               candidate, frozenTicks, objectCount);
                frozenTicks = 0;
            } else if (nowMs - verdictStartedMs > kVerdictCeilingMs) {
                // Pathological case: a server that never gets busy enough to judge.
                // Keep the candidate the structural scan ranked first rather than
                // walking into the rest of the list on no evidence -- that walk is
                // what left the mod with no hook at all.
                pet::log::Warn("Candidate #{}: no verdict after {} minutes of an idle engine; keeping it",
                               candidate, (nowMs - verdictStartedMs) / 60000);
                verdictPending = false;
            }
        }


        if (pet::config::Get().verboseUeLogging) {
            pet::log::Debug("watchdog: {} events, hooks {}; candidate #{} arg2-was-UFunction {}/{}",
                            pet::game::hooks::EventCount(),
                            pet::game::hooks::IsInstalled() ? "installed" : "removed",
                            pet::game::hooks::CurrentCandidateIndex(), pet::game::hooks::Arg2WasFunction(),
                            pet::game::hooks::SampledCalls());
        }
    }
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID /*reserved*/) {
    switch (reason) {
        case DLL_PROCESS_ATTACH: {
            g_module = module;
            ::DisableThreadLibraryCalls(module);

            // Never do real work under the loader lock: LoadLibrary, JSON
            // parsing and allocation can all deadlock there.
            try {
                g_worker = std::thread(WorkerMain);
            } catch (...) {
                return FALSE;
            }
            return TRUE;
        }

        case DLL_PROCESS_DETACH:
            RunShutdown();
            if (g_worker.joinable()) {
                // Detach rather than join: during process teardown the worker
                // may already be blocked inside engine code.
                g_worker.detach();
            }
            return TRUE;

        case DLL_THREAD_ATTACH:
        case DLL_THREAD_DETACH:
        default:
            return TRUE;
    }
}

// Lets the proxy loader (and the operator) query the mod version.
extern "C" __declspec(dllexport) const char* SCUMPetMod_Version() { return PET_MOD_VERSION; }
