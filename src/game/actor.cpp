#include "game/actor.h"

#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "game/target_rules.h"
#include "ue4/fname_pool.h"
#include "ue4/object_array.h"

namespace pet::game {
namespace {

// Scratch buffers handed to engine parameters that are references (FHitResult&,
// FRotator&, ...). Kept alive for the duration of a single call.
struct Scratch {
    std::vector<void*> buffers;

    void* Allocate(size_t bytes) {
        void* block = _aligned_malloc(bytes, 16);
        if (block != nullptr) {
            std::memset(block, 0, bytes);
            buffers.push_back(block);
        }
        return block;
    }

    ~Scratch() {
        for (void* buffer : buffers) _aligned_free(buffer);
    }
};

// Points a by-reference parameter at a zeroed scratch buffer when the parameter
// is stored as a pointer (size 8) rather than by value.
void PrepareReferenceParam(ue4::Params& params, std::string_view name, Scratch& scratch, size_t bytes) {
    void* existing = params.GetObjectPtr(name);
    if (existing != nullptr) return;
    void* block = scratch.Allocate(bytes);
    if (block != nullptr) params.SetObject(name, block);
}

}  // namespace

void* CallReturnObject(void* object, std::string_view functionName) {
    if (object == nullptr) return nullptr;
    void* function = ue4::FindFunctionOnObject(object, functionName);
    if (function == nullptr) return nullptr;

    ue4::Params params(function);
    if (!params.Valid()) return nullptr;
    if (!ue4::Invoke(object, function, params)) return nullptr;
    return params.GetObjectPtr("ReturnValue");
}

std::string CallReturnString(void* object, std::string_view functionName) {
    if (object == nullptr) return {};
    void* function = ue4::FindFunctionOnObject(object, functionName);
    if (function == nullptr) return {};

    ue4::Params params(function);
    if (!params.Valid()) return {};
    if (!ue4::Invoke(object, function, params)) return {};
    return params.GetString("ReturnValue");
}

FVectorD CallReturnVector(void* object, std::string_view functionName) {
    if (object == nullptr) return {};
    void* function = ue4::FindFunctionOnObject(object, functionName);
    if (function == nullptr) return {};

    ue4::Params params(function);
    if (!params.Valid()) return {};
    if (!ue4::Invoke(object, function, params)) return {};
    return params.GetVector("ReturnValue");
}

bool CallReturnBool(void* object, std::string_view functionName, bool fallback) {
    if (object == nullptr) return fallback;
    void* function = ue4::FindFunctionOnObject(object, functionName);
    if (function == nullptr) return fallback;

    ue4::Params params(function);
    if (!params.Valid()) return fallback;
    if (!ue4::Invoke(object, function, params)) return fallback;
    return params.GetBool("ReturnValue", fallback);
}

double CallReturnDouble(void* object, std::string_view functionName, double fallback) {
    if (object == nullptr) return fallback;
    void* function = ue4::FindFunctionOnObject(object, functionName);
    if (function == nullptr) return fallback;

    ue4::Params params(function);
    if (!params.Valid()) return fallback;
    if (!ue4::Invoke(object, function, params)) return fallback;

    if (params.HasParameter("ReturnValue")) {
        const float asFloat = params.GetFloat("ReturnValue", static_cast<float>(fallback));
        return asFloat;
    }
    return fallback;
}

FVectorD GetActorLocation(void* actor) {
    if (actor == nullptr) return {};
    // K2_GetActorLocation is the Blueprint-exposed getter available on every AActor.
    FVectorD location = CallReturnVector(actor, "K2_GetActorLocation");
    if (location.x == 0.0 && location.y == 0.0 && location.z == 0.0) {
        // Fall back to the C++-named accessor used by some builds.
        location = CallReturnVector(actor, "GetActorLocation");
    }
    return location;
}

bool SetActorLocation(void* actor, const FVectorD& location, bool teleport) {
    if (actor == nullptr) return false;
    void* function = ue4::FindFunctionOnObject(actor, "K2_SetActorLocation");
    if (function == nullptr) return false;

    ue4::Params params(function);
    if (!params.Valid()) return false;

    Scratch scratch;
    params.SetVector("NewLocation", location);
    params.SetBool("bSweep", false);
    PrepareReferenceParam(params, "SweepHitResult", scratch, 0x200);
    params.SetBool("bTeleport", teleport);
    return ue4::Invoke(actor, function, params);
}

double GetActorYaw(void* actor) {
    if (actor == nullptr) return 0.0;
    const FVectorD rotator = CallReturnVector(actor, "K2_GetActorRotation");
    // For a rotator, y is yaw.
    return rotator.y;
}

bool SetActorRotation(void* actor, double yaw, double pitch) {
    if (actor == nullptr) return false;
    void* function = ue4::FindFunctionOnObject(actor, "K2_SetActorRotation");
    if (function == nullptr) return false;

    ue4::Params params(function);
    if (!params.Valid()) return false;

    params.SetRotator("NewRotation", pitch, yaw, 0.0);
    params.SetBool("bTeleport", true);
    return ue4::Invoke(actor, function, params);
}

bool SetActorScale(void* actor, double uniformScale) {
    if (actor == nullptr) return false;
    void* function = ue4::FindFunctionOnObject(actor, "SetActorScale3D");
    if (function == nullptr) return false;

    ue4::Params params(function);
    if (!params.Valid()) return false;

    params.SetVector("NewScale3D", FVectorD{uniformScale, uniformScale, uniformScale});
    return ue4::Invoke(actor, function, params);
}

bool DestroyActor(void* actor) {
    if (actor == nullptr) return false;

    // K2_DestroyActor reports success on the SCUM radiation zombie without the
    // actor actually going away -- measured live: the call returned fine and the
    // pawn was still alive afterwards, which is why a "despawned" pet stayed in
    // the world as an ordinary zombie. So the call is followed by a liveness
    // check and a chain of fallbacks, each of which is also verified.
    void* function = ue4::FindFunctionOnObject(actor, "K2_DestroyActor");
    if (function != nullptr) {
        ue4::Params params(function);
        if (params.Valid()) ue4::Invoke(actor, function, params);
    }
    if (!ue4::IsValidObject(actor)) return true;

    // 1. Let the engine schedule the removal itself.
    if (void* lifespan = ue4::FindFunctionOnObject(actor, "SetLifeSpan"); lifespan != nullptr) {
        ue4::Params params(lifespan);
        if (params.Valid()) {
            for (const std::string& name : params.ParameterNames()) {
                if (name == "ReturnValue") continue;
                params.SetFloat(name, 0.01f);
                break;
            }
            ue4::Invoke(actor, lifespan, params);
        }
    }

    // 2. Tear the visual and physical parts down first: a pawn with live skeletal
    //    and movement components refuses to go quietly in some builds.
    for (const char* componentName : {"Mesh", "CharacterMesh", "CharacterMesh0", "CapsuleComponent"}) {
        void* component = CallReturnObject(actor, componentName);
        if (component == nullptr) continue;
        if (void* destroyComponent = ue4::FindFunctionOnObject(component, "K2_DestroyComponent")) {
            ue4::Params params(destroyComponent);
            if (params.Valid()) {
                for (const std::string& name : params.ParameterNames()) {
                    if (name == "ReturnValue") continue;
                    params.SetObject(name, component);
                    break;
                }
                ue4::Invoke(component, destroyComponent, params);
            }
        }
    }

    // 3. Try the direct C++ entry point exposed by some builds.
    ue4::CallNoArgs(actor, "Destroy");

    // The caller checks IsValidObject afterwards and reports a survivor, so the
    // return value only says whether anything was attempted.
    return true;
}

void* GetActorOwner(void* actor) { return CallReturnObject(actor, "GetOwner"); }

void* GetActorInstigator(void* actor) { return CallReturnObject(actor, "GetInstigator"); }

void* GetControllerOf(void* pawn) { return CallReturnObject(pawn, "GetController"); }

void* GetPawnOf(void* controller) { return CallReturnObject(controller, "K2_GetPawn"); }

bool MoveToActor(void* aiController, void* goal, double acceptanceRadius) {
    if (aiController == nullptr || goal == nullptr) return false;
    void* function = ue4::FindFunctionOnObject(aiController, "MoveToActor");
    if (function == nullptr) return false;

    ue4::Params params(function);
    if (!params.Valid()) return false;

    params.SetObject("Goal", goal);
    params.SetFloat("AcceptanceRadius", static_cast<float>(acceptanceRadius));
    params.SetBool("bStopOnOverlap", true);
    params.SetBool("bUsePathfinding", true);
    params.SetBool("bCanStrafe", false);
    params.SetObject("FilterClass", nullptr);
    params.SetBool("bAllowPartialPath", true);
    return ue4::Invoke(aiController, function, params);
}

bool SetActorFocus(void* aiController, void* actor) {
    if (aiController == nullptr || actor == nullptr) return false;
    for (const std::string_view name : {"K2_SetFocus", "SetFocus"}) {
        if (void* function = ue4::FindFunctionOnObject(aiController, name)) {
            ue4::Params params(function);
            if (!params.Valid()) continue;
            if (!params.SetObject("NewFocus", actor)) params.SetObject("FocusActor", actor);
            if (ue4::Invoke(aiController, function, params)) return true;
        }
    }
    return false;
}

bool ClearActorFocus(void* aiController) {
    if (aiController == nullptr) return false;
    for (const std::string_view name : {"K2_ClearFocus", "ClearFocus"}) {
        if (void* function = ue4::FindFunctionOnObject(aiController, name)) {
            ue4::Params params(function);
            if (!params.Valid()) continue;
            if (ue4::Invoke(aiController, function, params)) return true;
        }
    }
    return false;
}

bool StopMovement(void* aiController) {
    if (aiController == nullptr) return false;
    return ue4::CallNoArgs(aiController, "StopMovement");
}

bool IsPlayerControlled(void* pawn) {
    if (pawn == nullptr) return false;
    void* controller = GetControllerOf(pawn);
    if (controller == nullptr) return false;
    return ue4::ObjectIsA(controller, "PlayerController");
}

// --- "is this pawn a person?" --------------------------------------------------------------
//
// Declared here because ClassifyPawn below announces the deciding test and the definition
// (with the reasoning) sits further down, next to the other logging helper.
void LogPlayerTestOnce(PlayerPawnTest test, const std::string& className, const std::string& evidence);

// The pet has to be able to tell a player from a creature, and the FIRST test is the one
// that is actually reliable on this build because it is the engine's own answer, not a name
// guess: a pawn possessed by a player controller.
//
//     NEARBY 'BP_Prisoner_C_2147337038' class='BP_Prisoner_C' ... 304 cm from the pet
//     CONTROL-SURFACE controller 'BP_ConZPlayerController_C_2147341728'
//         class='BP_ConZPlayerController_C'
//       CONTROL-SURFACE controller fn 'Server_RequestGameEventTeamChange'
//         (declared on 'ConZPlayerController')
//       CONTROL-SURFACE controller fn 'SetViewTargetWithBlend' (declared on 'PlayerController')
//
// -- read off this server's own log (PetMod_20260920_180135.log, 21:19:59.744-59.749). So the
// chain is BP_ConZPlayerController_C -> ConZPlayerController -> PlayerController, and
// IsA("PlayerController") is true for a real player and false for the guard's
// NPCGuardAIController / NPCControllerState* brain (same log, 22:18:04:295: 'Guard table'
// lists NPCGuardAIController as a separate class).
//
// The fallbacks exist because "the mod's test did not fire" and "the game did not answer"
// must not look the same in a log: on a build where GetController is not BlueprintCallable,
// the controller test cannot fire for ANYONE and the pet would happily attack players while
// every line said "creature". Each fallback is therefore announced the first time it is the
// test that decides the answer, so which one works on this server can be read out of one
// session instead of guessed at.
PlayerPawnTest IsPlayerPawn(void* pawn, std::string* evidence) {
    const auto finish = [&](PlayerPawnTest test, const std::string& detail) {
        if (evidence != nullptr) *evidence = detail;
        return test;
    };

    if (pawn == nullptr) return finish(PlayerPawnTest::No, "null pawn");

    // 1. The pawn's controller. This is what IsPlayerControlled already does, and it is the
    //    one test whose evidence is unambiguous: only a player controller ever possesses a
    //    prisoner on a dedicated server.
    void* controller = GetControllerOf(pawn);
    if (controller != nullptr && ue4::IsValidObject(controller)) {
        const std::string controllerClass = ue4::NameToString(ue4::NameOf(ue4::ClassOf(controller)));
        if (ue4::ObjectIsA(controller, "PlayerController")) {
            return finish(PlayerPawnTest::Controller, "controller=" + controllerClass);
        }
        // A controller that is NOT a player controller is proof of the opposite, and it is
        // worth more than any name: it is a creature's AI controller.
        return finish(PlayerPawnTest::No, "AI controller=" + controllerClass);
    }

    // 2. The PlayerState property. Every possessed pawn in UE4 carries AC pawn::PlayerState
    //    (declared on APawn, so it resolves through the SuperStruct chain). A non-null
    //    PlayerState on a pawn whose controller could not be read still means "a person".
    void* playerState = ReadObjectProperty(pawn, "PlayerState");
    if (playerState != nullptr && ue4::IsValidObject(playerState)) {
        return finish(PlayerPawnTest::PlayerState,
                      "PlayerState=" + ue4::NameToString(ue4::NameOf(ue4::ClassOf(playerState))));
    }

    // 3. The Outer chain. A player controller is not always reachable from the pawn, but the
    //    pawn of a player IS reachable from its controller, and controllers own their pawns
    //    in the object graph on this build. Same walk the chat router uses to answer a
    //    player's message.
    for (void* cursor = pawn; cursor != nullptr;) {
        if (ue4::ObjectIsA(cursor, "PlayerController")) {
            return finish(PlayerPawnTest::OwningController,
                          "owning controller=" + ue4::NameToString(ue4::NameOf(ue4::ClassOf(cursor))));
        }
        void* outer = ue4::OuterOf(cursor);
        if (outer == cursor || outer == nullptr) break;
        cursor = outer;
    }

    // Nothing answered. Deliberately "No" rather than "unknown": the caller logs the test
    // that decided, and a pawn with no controller, no PlayerState and no owning controller
    // is exactly what every zombie and animal on this server looks like.
    return finish(PlayerPawnTest::No, "no controller, no PlayerState, no owning controller");
}

rules::PawnClass ClassifyPawn(void* pawn, bool forPlayer, bool forPet, const std::unordered_set<void*>& excluded,
                              std::string_view petClassName) {
    rules::PawnClass result;
    if (pawn == nullptr) {
        result.reason = "null pawn";
        return result;
    }

    result.className = ue4::NameToString(ue4::NameOf(ue4::ClassOf(pawn)));

    // The member/owner checks do not need the engine at all, so they run first and the
    // reflection is skipped for them: the pet asks this question about its own actor and its
    // owner on every tick.
    if (forPlayer || forPet || excluded.count(pawn) != 0) {
        return rules::ClassifyFromEvidence(pawn, std::move(result.className), false, forPlayer, forPet, excluded,
                                           petClassName);
    }

    std::string evidence;
    const PlayerPawnTest test = IsPlayerPawn(pawn, &evidence);
    const bool player = test == PlayerPawnTest::Controller || test == PlayerPawnTest::PlayerState ||
                        test == PlayerPawnTest::OwningController;
    if (player) {
        LogPlayerTestOnce(test, result.className, evidence);
    }
    return rules::ClassifyFromEvidence(pawn, std::move(result.className), player, forPlayer, forPet, excluded,
                                       petClassName);
}

// One line per test, per session, on purpose. This is a question about the BUILD, not about
// one pawn: the answer ("the controller test works, the PlayerState fallback never fires")
// does not change between pawns, and printing it per pawn would be the flood the operator
// already complained about. Whoever reads the log learns which of the three tests this
// server actually answers.
void LogPlayerTestOnce(PlayerPawnTest test, const std::string& className, const std::string& evidence) {
    if (test == PlayerPawnTest::No) return;

    static std::mutex        mutex;
    static std::unordered_set<int> announced;
    {
        std::scoped_lock lock(mutex);
        if (!announced.insert(static_cast<int>(test)).second) return;
    }
    log::Info("TargetFilter: player test #{} ({}) decided the first '{}' -- {}", static_cast<int>(test),
              PlayerPawnTestName(test), className, evidence);
}

const char* PlayerPawnTestName(PlayerPawnTest test) {
    switch (test) {
        case PlayerPawnTest::Controller:       return "controller is a PlayerController";
        case PlayerPawnTest::PlayerState:      return "non-null PlayerState";
        case PlayerPawnTest::OwningController: return "owning PlayerController on the Outer chain";
        case PlayerPawnTest::No:               break;
    }
    return "not a player";
}

std::vector<void*> ReadPerceivedHostileActors(void* perception, std::string* diagnosis) {
    // What the guard's own brain currently considers HOSTILE. This is the one question the
    // mod could not answer before, and it is the reason the earlier attempts failed: the
    // guard's attack does not go through focus (documented at length in pet_ai.cpp), and the
    // melee target it swings at is a replicated property that is not always set either. The
    // perception component, however, holds the affiliation verdict itself.
    //
    // UAIPerceptionComponent::GetPerceivedHostileActors is a BlueprintCallable const method
    // in UE4.27 with a single TArray<AActor*> out parameter ('Out Actors', i.e. OutActors):
    // https://dev.epicgames.com/documentation/en-us/unreal-engine/BlueprintAPI/AI/Perception/GetPerceivedHostileActors
    //
    // MEMORY: the engine allocates the array on ITS heap and would normally free it through
    // FProperty::DestroyValue in the generated parameter destructor, which this mod never
    // runs -- Params only frees its own block (see Params::~Params). The returned buffer is
    // therefore LEAKED, deliberately: reading it is safe, freeing it through the wrong
    // allocator would not be. The call is made from a throttled path (only while a player is
    // actually near the pet) so the leak is a handful of bytes per second while a player is
    // standing next to a pet, and never at all on an empty server.
    std::vector<void*> out;
    if (perception == nullptr || !ue4::IsValidObject(perception)) {
        if (diagnosis != nullptr) *diagnosis = "no perception component";
        return out;
    }

    void* function = ue4::FindFunctionOnObject(perception, "GetPerceivedHostileActors");
    if (function == nullptr) function = ue4::FindFunctionOnObject(perception, "GetPerceivedActors");
    if (function == nullptr) {
        if (diagnosis != nullptr) *diagnosis = "neither GetPerceivedHostileActors nor GetPerceivedActors is on it";
        return out;
    }

    // UFunction::ReturnValueOffset is 0xFFFF when the function returns nothing. The same
    // constant the component collector uses; declared locally because that helper lives in an
    // anonymous namespace further down this file.
    const uint16_t returnOffset = ue4::ReadAt<uint16_t>(reinterpret_cast<uintptr_t>(function) + 0xB8,
                                                        uint16_t{0xFFFF});
    if (returnOffset == 0xFFFF) {
        if (diagnosis != nullptr) *diagnosis = "the function returns nothing";
        return out;
    }

    ue4::Params params(function);
    if (!params.Valid()) {
        if (diagnosis != nullptr) *diagnosis = "could not build the parameter block";
        return out;
    }

    if (!ue4::Invoke(perception, function, params)) {
        if (diagnosis != nullptr) *diagnosis = "the invoke failed";
        return out;
    }

    // The TArray lives at ReturnValueOffset: { Data*, Num(int32), Max(int32) }. The same
    // three fields CollectSceneComponents reads, which is where this shape was measured.
    const auto* block = static_cast<const uint8_t*>(params.Data()) + returnOffset;
    void*            data  = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(block) + 0, nullptr);
    const int32_t    count = ue4::ReadAt<int32_t>(reinterpret_cast<uintptr_t>(block) + 8, 0);
    if (data == nullptr || count <= 0 || count > 256) {
        if (diagnosis != nullptr) {
            *diagnosis = std::format("{} reported {} hostile actor(s)", ue4::NameToString(ue4::NameOf(function)),
                                     count);
        }
        return out;
    }

    out.reserve(static_cast<size_t>(count));
    for (int32_t i = 0; i < count; ++i) {
        void* actor = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(data) + static_cast<uintptr_t>(i) * 8, nullptr);
        if (actor != nullptr && ue4::IsValidObject(actor)) out.push_back(actor);
    }
    if (diagnosis != nullptr) {
        *diagnosis = std::format("{} reported {} hostile actor(s)", ue4::NameToString(ue4::NameOf(function)),
                                 count);
    }
    return out;
}

bool ForgetPerceivedActors(void* perception) {
    if (perception == nullptr || !ue4::IsValidObject(perception)) return false;
    // CallNoArgs resolves the function itself; looking it up first as well would only
    // duplicate the walk.
    if (ue4::FindFunctionOnObject(perception, "ForgetAll") == nullptr) return false;
    return ue4::CallNoArgs(perception, "ForgetAll");
}

bool IsPlayerPawnForPet(void* pawn, bool forPlayer, bool forPet, const std::unordered_set<void*>& excluded,
                        std::string_view petClassName) {
    return ClassifyPawn(pawn, forPlayer, forPet, excluded, petClassName).kind == rules::PawnKind::Player;
}

bool IsCreaturePawn(void* pawn, bool forPlayer, bool forPet, const std::unordered_set<void*>& excluded,
                    std::string_view petClassName) {
    // Only Creature may be attacked. A corpse, another pet, a player and an unclassifiable
    // pawn are all excluded, and the reasons are in the PawnClass the caller can log.
    return ClassifyPawn(pawn, forPlayer, forPet, excluded, petClassName).kind == rules::PawnKind::Creature;
}

// The readable forms used by every TargetFilter log line. Kept here so the log never prints a
// raw pointer for an actor whose name the engine can answer.
std::string ClassNameOf(void* object) {
    if (object == nullptr || !ue4::IsValidObject(object)) return "<gone>";
    return ue4::NameToString(ue4::NameOf(ue4::ClassOf(object)));
}

std::string ShortNameOf(void* object) {
    if (object == nullptr || !ue4::IsValidObject(object)) return "<gone>";
    return ue4::NameToString(ue4::NameOf(object));
}

double Distance(const FVectorD& a, const FVectorD& b) {
    const double dx = a.x - b.x;
    const double dy = a.y - b.y;
    const double dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

namespace {

// Static BlueprintCallable library functions live on the class-default object.
void* FindClassDefaultObject(const char* className) {
    if (className == nullptr) return nullptr;
    const std::string wanted = std::string("Default__") + className;

    const int32_t count = ue4::ObjectCount();
    for (int32_t index = 0; index < count; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr) continue;
        if (ue4::NameToString(ue4::NameOf(object)) == wanted) return object;
    }
    return nullptr;
}

uint16_t ReturnValueOffsetOf(void* function) {
    // UFunction::ReturnValueOffset is 0xFFFF when the function returns nothing.
    return ue4::ReadAt<uint16_t>(reinterpret_cast<uintptr_t>(function) + 0xB8, uint16_t{0xFFFF});
}

uint16_t ParmsSizeOf(void* function) {
    return ue4::ReadAt<uint16_t>(reinterpret_cast<uintptr_t>(function) + 0xB6, uint16_t{0});
}

}  // namespace

namespace {
// Defined further down in the file's anonymous namespace; declared here because the
// parameter-layout log inside LoadClassByPath needs them.
void*   FindPropertyIn(void* structOrFunction, std::string_view name);
int32_t FindPropertyOffsetIn(void* structOrFunction, std::string_view name);
}  // namespace

// Declared HERE, outside the anonymous namespace, because the definition below is also
// outside it. Declaring it inside and defining it outside makes two different
// functions in C++ -- the linkage check then fails with an unresolved external for
// pet::game::(anonymous namespace)::DumpFunctionsMatching.
//
// Lists the UFunctions on an object's class chain whose name contains `keyword`.
//
// This build does not carry every standard UE4 BlueprintCallable: the animation setter
// is SetAnimClass rather than SetAnimInstanceClass, and KismetSystemLibrary has no
// MakeSoftClassPath. Both were found out by trying the documented name first, and each
// miss cost a build, a deploy and a restart. Printing the real surface turns the next
// question into a log read.
static void DumpFunctionsMatching(void* object, std::string_view keyword);

void* LoadClassByPath(const std::string& assetPath) {
    // REFUSES unless Pet.OnDemandClassLoad or Pet.OnDemandPetClassLoad is on.
    //
    // This function crashed the live server five times, in five different revisions, the
    // last one dying in the middle of its own invoke. Two of its callers --
    // CollectSceneComponents asking for /Script/Engine.SceneComponent, and the summon-time
    // retry -- were written while this was a stub that returned nullptr, so they have always
    // been harmless and neither was gated when the switch was added. That left a route that
    // reaches the loader with the switch OFF, which is precisely the guarantee the switch
    // exists to give. The check belongs here, at the single point all callers pass through,
    // rather than at each call site where the next one added will forget it.
    //
    // Two switches now answer that check, and the pair is deliberate:
    //
    //   * OnDemandClassLoad is the general one, and it is the only one that arms the
    //     SkinMesh object loader as well -- see the note on LoadObjectByPath below, which
    //     records the two live crashes that switch is named after.
    //   * OnDemandPetClassLoad arms THIS function alone. It exists because the pet class is
    //     the one asset this loader has ever actually served successfully, and gating the
    //     pet's fast path behind the switch that also arms a known-crashing call is how the
    //     summon ends up taking 77 s after a restart (measured -- see config.h).
    if (!config::Get().pet.onDemandClassLoad && !config::Get().pet.onDemandPetClassLoad) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            log::Info("LoadClass '{}': on-demand loading is off (Pet.OnDemandClassLoad / "
                      "Pet.OnDemandPetClassLoad); refused",
                      assetPath);
        }
        return nullptr;
    }

    // Loads a class asset on demand: UKismetSystemLibrary::LoadClassAsset_Blocking.
    //
    // History matters here, because this function used to be a stub that refused to
    // load anything. Four earlier revisions crashed the live server, and the notes
    // they left behind blamed two things: 'Conv_StringToName corrupts paths containing
    // a dot', and the FString inside the TSoftClassPtr.
    //
    // Both are avoided now:
    //
    //  * The FName holds the WHOLE path, including the '.ClassName' part. A
    //    FSoftObjectPath may be written either way -- everything in AssetPathName with
    //    an empty SubPathString, or split across the two -- and the first form needs no
    //    FString at all. The parameter block is zero-filled, and zeroes ARE a valid
    //    empty FString, so the field the old revisions died writing is left untouched.
    //    That is the whole point of this revision: the crash site is not fixed, it is
    //    not entered.
    //
    //  * The name comes from UKismetStringLibrary::Conv_StringToName, whose FString
    //    input is written by Params::SetString -- the same call the chat replies have
    //    used successfully all along. If the old corruption was real it was in that
    //    input, not in the conversion.
    //
    // Called from the worker thread only: this pulls a package off disk.
    if (assetPath.empty()) return nullptr;

    void* library = FindClassDefaultObject("KismetSystemLibrary");
    if (library == nullptr) {
        log::Warn("LoadClass '{}': KismetSystemLibrary not found", assetPath);
        return nullptr;
    }

    void* function = ue4::FindFunctionOnObject(library, "LoadClassAsset_Blocking");
    if (function == nullptr) {
        log::Warn("LoadClass '{}': LoadClassAsset_Blocking not on KismetSystemLibrary", assetPath);
        return nullptr;
    }

    ue4::Params params(function);
    if (!params.Valid()) {
        log::Warn("LoadClass '{}': parameter block rejected", assetPath);
        return nullptr;
    }

    // The single non-return parameter is the soft class pointer. Taken by position
    // rather than by name: the name has not been read off this build.
    std::string softParameter;
    for (const std::string& name : params.ParameterNames()) {
        if (name == "ReturnValue") continue;
        softParameter = name;
        break;
    }
    if (softParameter.empty()) {
        log::Warn("LoadClass '{}': no input parameter on LoadClassAsset_Blocking", assetPath);
        return nullptr;
    }

    const int32_t parameterOffset = params.ParameterOffset(softParameter);
    const int32_t parameterSize = params.ParameterSize(softParameter);
    if (parameterOffset < 0 || parameterSize < 32) {
        log::Warn("LoadClass '{}': parameter '{}' offset={} size={} is not a soft object path",
                  assetPath, softParameter, parameterOffset, parameterSize);
        return nullptr;
    }

    auto* block = static_cast<uint8_t*>(params.Data());

    // Build the soft path by ASKING THE ENGINE, not by assembling the struct here.
    //
    // FSoftObjectPath has two accepted encodings: the whole path inside AssetPathName,
    // or a package path plus a SubPathString. The first was tried and the call came
    // back null with a name that read back perfectly -- so the name was right and the
    // encoding was not. The second needs an FString written into the block, which is
    // the field the four crashed revisions died on.
    //
    // MakeSoftClassPath takes the path as one ordinary string and returns the struct
    // already split the way this engine wants it, so neither problem is the caller's
    // to solve any more: the string goes through Params::SetString (the same call the
    // chat replies use), and the result is copied in as plain bytes.
    bool built = false;
    std::string makerFailure = "not attempted";

    void* maker = ue4::FindFunctionOnObject(library, "MakeSoftClassPath");
    if (maker == nullptr) {
        // The permissive lookup, because the strict one hides real functions here.
        //
        // ue4::FindFunctionOnObject additionally requires ObjectIsA(node,"Function"),
        // and this build fails that test for functions that plainly exist -- it hid
        // TakeItemInHands on a pet pawn. Third time this trap has cost a cycle.
        maker = FindFunctionByChain(library, "MakeSoftClassPath", nullptr);
    }
    if (maker == nullptr) {
        makerFailure = "no MakeSoftClassPath by either lookup";
    } else {
        ue4::Params makerParams(maker);
        if (!makerParams.Valid()) {
            makerFailure = "parameter block rejected";
        } else {
            std::string inputName;
            for (const std::string& name : makerParams.ParameterNames()) {
                if (name == "ReturnValue") continue;
                inputName = name;
                break;
            }
            const uint16_t makerReturnOffset = ReturnValueOffsetOf(maker);
            const int32_t makerBlockSize = makerParams.Size();
            const int32_t available = makerBlockSize - static_cast<int32_t>(makerReturnOffset);

            // The numbers, always. Every wrong turn in this function came from assuming a
            // shape instead of reading one, and each assumption cost a restart.
            {
                std::string shape;
                for (const std::string& name : makerParams.ParameterNames()) {
                    shape += std::format("{}({}@{}) ", name, makerParams.ParameterSize(name),
                                         makerParams.ParameterOffset(name));
                }
                log::Info("LoadClass: MakeSoftClassPath shape: block={} returnOffset=0x{:X} available={} params=[{}]",
                          makerBlockSize, makerReturnOffset, available, shape);
            }

            if (inputName.empty()) {
                makerFailure = "no input parameter";
            } else if (makerReturnOffset == 0xFFFF) {
                makerFailure = "no return offset";
            } else if (available < 16) {
                makerFailure = std::format("only {} bytes at the return offset", available);
            } else if (!makerParams.SetString(inputName, assetPath)) {
                makerFailure = "SetString on the path failed";
            } else if (!ue4::Invoke(library, maker, makerParams)) {
                makerFailure = "MakeSoftClassPath invocation returned false";
            } else {
                // 24 bytes from MakeSoftClassPath is NOT what LoadClassAsset_Blocking wants.
                //
                // The control probe settled that: loading BP_Zombie_Nuclear -- an asset
                // SCUM's own spawner loads on this server, so certainly present -- also
                // came back null, which ruled out "the asset is missing" and left the
                // parameter itself. The function dump then showed the missing step:
                // MakeSoftClassPath produces a 24-byte FSoftClassPath, the loader's
                // parameter is a 40-byte soft class REFERENCE, and the engine ships
                // Conv_SoftClassPathToSoftClassRef to turn one into the other.
                //
                // So the path is not assembled by hand at any point: the engine parses it,
                // the engine converts it, and this only moves bytes between the two blocks.
                constexpr int32_t kWrapperHead = 0;
                auto* softPath = static_cast<const uint8_t*>(makerParams.Data()) +
                                 static_cast<size_t>(makerReturnOffset);

                void* converter = ue4::FindFunctionOnObject(library, "Conv_SoftClassPathToSoftClassRef");
                if (converter == nullptr) {
                    converter = FindFunctionByChain(library, "Conv_SoftClassPathToSoftClassRef", nullptr);
                }

                bool converted = false;
                if (converter != nullptr) {
                    ue4::Params convParams(converter);
                    if (convParams.Valid()) {
                        std::string convInput;
                        for (const std::string& name : convParams.ParameterNames()) {
                            if (name == "ReturnValue") continue;
                            convInput = name;
                            break;
                        }
                        const int32_t convInputOffset =
                            convInput.empty() ? -1 : convParams.ParameterOffset(convInput);
                        const int32_t convInputSize = convInput.empty() ? 0 : convParams.ParameterSize(convInput);
                        const uint16_t convReturnOffset = ReturnValueOffsetOf(converter);
                        const int32_t convBlockSize = convParams.Size();
                        const int32_t convAvailable = convBlockSize - static_cast<int32_t>(convReturnOffset);

                        if (convReturnOffset == 0xFFFF) {
                            makerFailure = "converter has no return offset";
                        } else if (convInputOffset < 0 || convInputSize < 24) {
                            makerFailure = std::format("converter input is {}@{}, not a soft class path",
                                                       convInputSize, convInputOffset);
                        } else if (convAvailable < 32) {
                            makerFailure = std::format("converter returns only {} bytes", convAvailable);
                        } else {
                            log::Info("LoadClass: Conv_SoftClassPathToSoftClassRef shape: block={} "
                                      "returnOffset=0x{:X} available={} input={}({}@{})",
                                      convBlockSize, convReturnOffset, convAvailable, convInput,
                                      convInputSize, convInputOffset);
                            std::memcpy(static_cast<uint8_t*>(convParams.Data()) + convInputOffset, softPath, 24);
                            if (!ue4::Invoke(library, converter, convParams)) {
                                makerFailure = "converter invocation returned false";
                            } else {
                                const int32_t room = parameterSize - kWrapperHead;
                                const int32_t copySize = convAvailable < room ? convAvailable : room;
                                std::memcpy(block + parameterOffset + kWrapperHead,
                                            static_cast<const uint8_t*>(convParams.Data()) +
                                                static_cast<size_t>(convReturnOffset),
                                            static_cast<size_t>(copySize));
                                converted = true;
                                built = true;
                                log::Info("LoadClass: converted the soft path to a {}-byte soft class reference",
                                          copySize);
                            }
                        }
                    } else {
                        makerFailure = "converter parameter block rejected";
                    }
                } else {
                    makerFailure = "no Conv_SoftClassPathToSoftClassRef";
                }

                if (!converted) {
                    // Last resort: the raw 24 bytes. Cheap, and if the loader ever accepts
                    // the path form directly this is what makes it work.
                    const int32_t room = parameterSize - kWrapperHead;
                    const int32_t copySize = available < room ? available : room;
                    std::memcpy(block + parameterOffset + kWrapperHead, softPath,
                                static_cast<size_t>(copySize));
                    built = true;
                    log::Info("LoadClass: no conversion ({}); copied {} raw path bytes instead",
                              makerFailure, copySize);
                }

                for (const int32_t probe : {0, 8}) {
                    ue4::FName read{};
                    std::memcpy(&read, block + parameterOffset + probe, sizeof(read));
                    log::Info("LoadClass: bytes at parameter+{} read back as '{}'", probe,
                              ue4::NameToString(read));
                }
            }
        }
    }

    if (!built) {
        // Fallback: the name-only encoding. Kept because it is cheap and harmless, and
        // because a build without MakeSoftClassPath should still be attempted rather
        // than refused.
        ue4::FName pathName{};
        if (!StringToName(assetPath, pathName)) {
            log::Warn("LoadClass '{}': Conv_StringToName failed", assetPath);
            return nullptr;
        }
        // Measured live on this build: inside the 40-byte soft-class parameter the FName
        // sits at +8 and the FString at +16. Only the FName is written; the FString stays
        // as the zeroes Params already put there.
        std::memcpy(block + parameterOffset + 8, &pathName, sizeof(pathName));
        log::Info("LoadClass: falling back to the name-only encoding ('{}') because {}",
                  ue4::NameToString(pathName), makerFailure);
    }

    const uint16_t returnOffset = ReturnValueOffsetOf(function);
    if (returnOffset == 0xFFFF) {
        log::Warn("LoadClass '{}': no return offset", assetPath);
        return nullptr;
    }

    // Logged BEFORE the call. If the process dies in the engine, this line is the
    // evidence that the block was built and the call was reached -- the previous four
    // attempts died without saying which step they were on.
    log::Info("LoadClass: invoking LoadClassAsset_Blocking('{}') param={} size={} returnOffset=0x{:X}",
              assetPath, softParameter, parameterSize, returnOffset);

    if (!ue4::Invoke(library, function, params)) {
        log::Warn("LoadClass '{}': ProcessEvent returned false", assetPath);
        return nullptr;
    }

    void* loaded = nullptr;
    std::memcpy(&loaded, block + returnOffset, sizeof(loaded));

    if (loaded == nullptr || !ue4::IsValidObject(loaded)) {
        log::Warn("LoadClass '{}': call returned null (the asset is not in any mounted pak, "
                  "or the soft path did not resolve)",
                  assetPath);
        // Say what the library actually offers instead of guessing a third function name.
        DumpFunctionsMatching(library, "Soft");
        DumpFunctionsMatching(library, "Path");

        // And settle the question a null cannot answer by itself: is the MECHANISM still
        // broken, or is this particular asset simply not in the server's mounted paks?
        //
        // The control is BP_Zombie_Nuclear -- a blueprint SCUM's own spawner loads on
        // this server, so it is certainly inside a mounted pak, and it is certainly not
        // in memory at this point (that is why the mod has a loader command at all). A
        // successful control load means the plumbing works and the guard asset is absent;
        // a failed one means the plumbing is still wrong and the asset question is open.
        static constexpr std::string_view kControlPath =
            "/Game/ConZ_Files/Characters/Zombies2/Blueprints/BP_Zombie_Nuclear.BP_Zombie_Nuclear_";
        if (assetPath != kControlPath) {
            log::Info("LoadClass: control probe -- loading a known-present asset '{}'", kControlPath);
            void* control = LoadClassByPath(std::string(kControlPath));
            log::Info("LoadClass: control probe {} ({})",
                      control != nullptr ? "SUCCEEDED -- the loader works, so the guard asset is absent"
                                         : "FAILED -- the loader itself is still wrong",
                      control != nullptr ? ue4::FullNameOf(control) : std::string("<null>"));
        }
        return nullptr;
    }

    log::Info("LoadClass '{}' -> {}", assetPath, ue4::FullNameOf(loaded));
    return loaded;
}

namespace {

// Strict lookup first, the permissive one second -- the pair FindFunctionAnyWay uses in
// the pet layer, for the same measured reason: ue4::FindFunctionOnObject additionally
// requires ObjectIsA(node,"Function"), and this build fails that test for functions that
// plainly exist. It hid MakeSoftClassPath on KismetSystemLibrary, which is a function the
// loader below cannot work without.
void* FindFunctionEither(void* object, std::string_view name) {
    if (void* found = ue4::FindFunctionOnObject(object, name)) return found;
    return FindFunctionByChain(object, std::string(name), nullptr);
}

// The single input parameter of a BlueprintCallable.
//
// Taken by POSITION, not by name: ReturnValue is always present and always skipped, and
// the name that is left has not been read off every function on this build. LoadAsset's
// parameter happens to be called 'Asset', and nothing here depends on that.
std::string FirstInputParameter(const ue4::Params& params) {
    for (const std::string& name : params.ParameterNames()) {
        if (name == "ReturnValue") continue;
        return name;
    }
    return {};
}

}  // namespace

void* LoadObjectByPath(const std::string& assetPath) {
    // Loads an OBJECT asset on demand -- a SkeletalMesh, a Blueprint, anything a
    // "/Game/..." path can name that is not a class:
    // UKismetSystemLibrary::LoadAsset_Blocking.
    //
    // REFUSES NOTHING AND IS NOT GATED. LoadClassByPath above is gated behind
    // Pet.OnDemandClassLoad, and that gate is not repeated here on purpose. The switch
    // exists because the class loader can be pointed at ANY class by a hand-typed path and
    // crashed the live server five times; its whole value is that no path reaches a loader
    // until an operator asks for it. This function serves a different and much narrower
    // purpose: the one cosmetic asset named by Pet.SkinMesh, which lives in a pak the
    // operator copies into the server's own ~mods folder. Nothing else calls it, it is
    // always asked for the same string, and refusing would leave the feature permanently
    // dead -- which is exactly the problem it was written to solve. It stays bounded the
    // same way the rest of the mod is: its only caller attempts it at most once per
    // resolve pass, inside a window of 18 passes throttled to one every 10 s.
    //
    // The mechanism is COPIED from LoadClassByPath rather than invented, because that is
    // the only route to a blocking load that is known to survive this build:
    //   1. ask the ENGINE to parse the path string (MakeSoftObjectPath). The FSoftObjectPath
    //      it returns is where this build's own idea of path encoding lives, so no
    //      FName/FString is assembled by hand -- that is what the four crashed revisions did;
    //   2. ask the ENGINE to convert that path into the soft object REFERENCE the loader's
    //      parameter actually holds (Conv_SoftObjPathToSoftObjRef -- note the name: the
    //      class side is Conv_SoftClassPathToSoftClassRef, so the object side cannot be
    //      guessed from it, and a wrong converter name is invisible because the raw-byte
    //      fallback below would still "build" something the loader then rejects);
    //   3. copy those bytes into the parameter block and call.
    //
    // Called from the worker thread on its normal path (startup, and #重载宠物配置). One
    // retry reached from the pet tick also lands here -- see ResolveSkinMesh in pet_ai.cpp.
    if (assetPath.empty()) return nullptr;

    void* library = FindClassDefaultObject("KismetSystemLibrary");
    if (library == nullptr) {
        log::Warn("LoadObject '{}': KismetSystemLibrary not found", assetPath);
        return nullptr;
    }

    void* function = FindFunctionEither(library, "LoadAsset_Blocking");
    if (function == nullptr) {
        // Say what the library actually offers instead of guessing a second name: this and
        // LoadClassAsset_Blocking sit two lines apart in the engine's own header, and a
        // guessed name is a build, a deploy and a restart away from being found out.
        log::Warn("LoadObject '{}': no LoadAsset_Blocking on KismetSystemLibrary", assetPath);
        DumpFunctionsMatching(library, "Load");
        return nullptr;
    }

    ue4::Params params(function);
    if (!params.Valid()) {
        log::Warn("LoadObject '{}': parameter block rejected", assetPath);
        return nullptr;
    }

    // The single non-return parameter is the soft object pointer. Taken by position, the
    // same way the class loader takes its own.
    const std::string softParameter = FirstInputParameter(params);
    if (softParameter.empty()) {
        log::Warn("LoadObject '{}': no input parameter on LoadAsset_Blocking", assetPath);
        return nullptr;
    }

    const int32_t parameterOffset = params.ParameterOffset(softParameter);
    const int32_t parameterSize = params.ParameterSize(softParameter);
    // 24 bytes is the FSoftObjectPath inside the reference. A parameter smaller than that
    // is not this one, and writing through it would be worse than not loading at all.
    if (parameterOffset < 0 || parameterSize < 24) {
        log::Warn("LoadObject '{}': parameter '{}' offset={} size={} is not a soft object reference",
                  assetPath, softParameter, parameterOffset, parameterSize);
        return nullptr;
    }
    log::Info("LoadObject: parameter '{}' offset={} size={}", softParameter, parameterOffset, parameterSize);

    auto* block = static_cast<uint8_t*>(params.Data());

    // No wrapper head is added here (the class loader carries a kWrapperHead constant for
    // its own parameter): the parameter IS the reference, so the copy starts at its offset.
    bool built = false;
    std::string makerFailure = "not attempted";

    void* maker = FindFunctionEither(library, "MakeSoftObjectPath");
    if (maker == nullptr) {
        makerFailure = "no MakeSoftObjectPath by either lookup";
    } else {
        ue4::Params makerParams(maker);
        if (!makerParams.Valid()) {
            makerFailure = "parameter block rejected";
        } else {
            const std::string inputName = FirstInputParameter(makerParams);
            const uint16_t makerReturnOffset = ReturnValueOffsetOf(maker);
            const int32_t available = makerParams.Size() - static_cast<int32_t>(makerReturnOffset);

            // The numbers, always. Every wrong turn in the class loader came from assuming
            // a shape instead of reading one, and each assumption cost a restart.
            {
                std::string shape;
                for (const std::string& name : makerParams.ParameterNames()) {
                    shape += std::format("{}({}@{}) ", name, makerParams.ParameterSize(name),
                                         makerParams.ParameterOffset(name));
                }
                log::Info("LoadObject: MakeSoftObjectPath shape: block={} returnOffset=0x{:X} available={} params=[{}]",
                          makerParams.Size(), makerReturnOffset, available, shape);
            }

            if (inputName.empty()) {
                makerFailure = "no input parameter";
            } else if (makerReturnOffset == 0xFFFF) {
                makerFailure = "no return offset";
            } else if (available < 16) {
                makerFailure = std::format("only {} bytes at the return offset", available);
            } else if (!makerParams.SetString(inputName, assetPath)) {
                makerFailure = "SetString on the path failed";
            } else if (!ue4::Invoke(library, maker, makerParams)) {
                makerFailure = "MakeSoftObjectPath invocation returned false";
            } else {
                auto* softPath = static_cast<const uint8_t*>(makerParams.Data()) +
                                 static_cast<size_t>(makerReturnOffset);

                // Both spellings are tried, and the one that answered is logged: the engine's
                // real name for this conversion has no "Object" in the middle of the path
                // part, which is not what the class-side name suggests.
                std::string converterName = "Conv_SoftObjPathToSoftObjRef";
                void* converter = FindFunctionEither(library, converterName);
                if (converter == nullptr) {
                    converterName = "Conv_SoftObjectPathToSoftObjectRef";
                    converter = FindFunctionEither(library, converterName);
                }

                bool converted = false;
                if (converter == nullptr) {
                    makerFailure = "no soft-object-path converter";
                } else {
                    ue4::Params convParams(converter);
                    if (!convParams.Valid()) {
                        makerFailure = "converter parameter block rejected";
                    } else {
                        const std::string convInput = FirstInputParameter(convParams);
                        const int32_t convInputOffset =
                            convInput.empty() ? -1 : convParams.ParameterOffset(convInput);
                        const int32_t convInputSize = convInput.empty() ? 0 : convParams.ParameterSize(convInput);
                        const uint16_t convReturnOffset = ReturnValueOffsetOf(converter);
                        const int32_t convAvailable =
                            convParams.Size() - static_cast<int32_t>(convReturnOffset);

                        if (convReturnOffset == 0xFFFF) {
                            makerFailure = "converter has no return offset";
                        } else if (convInputOffset < 0 || convInputSize < 24) {
                            makerFailure = std::format("converter input is {}@{}, not a soft object path",
                                                       convInputSize, convInputOffset);
                        } else if (convAvailable < 24) {
                            makerFailure = std::format("converter returns only {} bytes", convAvailable);
                        } else {
                            log::Info("LoadObject: {} shape: block={} returnOffset=0x{:X} available={} input={}({}@{})",
                                      converterName, convParams.Size(), convReturnOffset, convAvailable,
                                      convInput, convInputSize, convInputOffset);
                            std::memcpy(static_cast<uint8_t*>(convParams.Data()) + convInputOffset,
                                        softPath, 24);
                            if (!ue4::Invoke(library, converter, convParams)) {
                                makerFailure = "converter invocation returned false";
                            } else {
                                // Ends inside the parameter: the reference may be larger than
                                // the slot the loader declared, and a copy that overruns the
                                // block is a crash inside the engine with nothing in the log.
                                const int32_t copySize = convAvailable < parameterSize ? convAvailable
                                                                                       : parameterSize;
                                std::memcpy(block + parameterOffset,
                                            static_cast<const uint8_t*>(convParams.Data()) +
                                                static_cast<size_t>(convReturnOffset),
                                            static_cast<size_t>(copySize));
                                converted = true;
                                built = true;
                                log::Info("LoadObject: {} converted the path; copied {} bytes into the "
                                          "soft object reference", converterName, copySize);
                            }
                        }
                    }
                }

                if (!converted) {
                    // Last resort, exactly as in the class loader: the raw path bytes. Cheap,
                    // and if a build ever accepts the path form directly this is what makes it
                    // work instead of reporting a converter problem that is not the real one.
                    const int32_t copySize = available < parameterSize ? available : parameterSize;
                    std::memcpy(block + parameterOffset, softPath, static_cast<size_t>(copySize));
                    built = true;
                    log::Info("LoadObject: no conversion ({}); copied {} raw path bytes instead",
                              makerFailure, copySize);
                }
            }
        }
    }

    if (!built) {
        // The name-only encoding, kept for the same reason the class loader keeps it: cheap,
        // harmless, and better than refusing a build that has no MakeSoftObjectPath.
        ue4::FName pathName{};
        if (parameterSize < 16) {
            log::Warn("LoadObject '{}': parameter '{}' is only {} bytes and no soft path could be built "
                      "({}); giving up", assetPath, softParameter, parameterSize, makerFailure);
            return nullptr;
        }
        if (!StringToName(assetPath, pathName)) {
            log::Warn("LoadObject '{}': Conv_StringToName failed ({}); giving up",
                      assetPath, makerFailure);
            return nullptr;
        }
        // Measured live on this build for the class loader's identically shaped parameter:
        // the FName sits at +8 and the FString at +16. Only the FName is written; the FString
        // stays as the zeroes Params already put there, and zeroes are a valid empty FString.
        std::memcpy(block + parameterOffset + 8, &pathName, sizeof(pathName));
        log::Info("LoadObject: falling back to the name-only encoding ('{}') because {}",
                  ue4::NameToString(pathName), makerFailure);
    }

    const uint16_t returnOffset = ReturnValueOffsetOf(function);
    if (returnOffset == 0xFFFF) {
        log::Warn("LoadObject '{}': no return offset", assetPath);
        return nullptr;
    }

    // Logged BEFORE the call, for the same reason the class loader logs there: if the
    // process dies inside the engine, this line is the evidence that the block was built
    // and the call was reached.
    log::Info("LoadObject: invoking LoadAsset_Blocking('{}') param={} size={} returnOffset=0x{:X}",
              assetPath, softParameter, parameterSize, returnOffset);

    if (!ue4::Invoke(library, function, params)) {
        log::Warn("LoadObject '{}': ProcessEvent returned false", assetPath);
        return nullptr;
    }

    void* loaded = nullptr;
    std::memcpy(&loaded, block + returnOffset, sizeof(loaded));

    if (loaded == nullptr || !ue4::IsValidObject(loaded)) {
        // A missing asset is a clean nullptr. No control probe and no second attempt: the
        // only thing the caller can do with a miss is report it, and it already bounds how
        // often this is asked.
        log::Warn("LoadObject '{}': call returned null (the asset is not in any pak this server has "
                  "mounted, or the soft path did not resolve)", assetPath);
        return nullptr;
    }

    log::Info("LoadObject '{}' -> '{}' (class '{}')", assetPath, ue4::FullNameOf(loaded),
              ue4::NameToString(ue4::NameOf(ue4::ClassOf(loaded))));
    return loaded;
}
}
#include "game/actor.h"

#include <cmath>
#include <cstring>
#include <vector>

#include "core/log.h"
#include "ue4/fname_pool.h"
#include "ue4/object_array.h"

namespace pet::game {
namespace {

// Same walk as elsewhere in the mod, but returning the property itself so the
// caller can also read its ElementSize (needed to tell an FVector of doubles
// apart from one of floats on this build).
void* FindPropertyIn(void* structOrFunction, std::string_view name) {
    if (structOrFunction == nullptr) return nullptr;

    const ue4::Layout& layout = ue4::Get().layout;
    const ue4::PropertyLayout& props = ue4::Properties();

    int depth = 0;
    for (void* cursor = structOrFunction; cursor != nullptr && depth < 32; ++depth) {
        void* property =
            ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildProperties, nullptr);
        for (int guard = 0; property != nullptr && guard < 4096; ++guard) {
            const std::string text = ue4::NameToString(ue4::ReadAt<ue4::FName>(
                reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.fieldName)));
            if (text == name) return property;
            property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
        }
        void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper, nullptr);
        if (next == cursor) break;
        cursor = next;
    }
    return nullptr;
}

int32_t FindPropertyOffsetIn(void* structOrFunction, std::string_view name) {
    void* property = FindPropertyIn(structOrFunction, name);
    if (property == nullptr) return -1;
    return ue4::ReadAt<int32_t>(
        reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(ue4::Properties().propertyOffset), -1);
}

// Resolves a property to (address in the object, element size). Returns 0 when
// the property is missing or its offset is implausible.
uintptr_t AddressOfProperty(void* object, void* property, int32_t* outSize, int32_t* outOffset) {
    if (object == nullptr || property == nullptr) return 0;

    const ue4::PropertyLayout& props = ue4::Properties();
    const int32_t offset = ue4::ReadAt<int32_t>(
        reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyOffset), -1);
    if (offset < 0 || offset > 0x4000) return 0;

    if (outSize != nullptr) {
        *outSize = ue4::ReadAt<int32_t>(
            reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyElementSize), 0);
    }
    if (outOffset != nullptr) *outOffset = offset;
    return reinterpret_cast<uintptr_t>(object) + static_cast<uintptr_t>(offset);
}

}  // namespace

bool ObjectPropertySize(void* object, std::string_view name, int32_t* outSize) {
    if (outSize != nullptr) *outSize = -1;
    if (object == nullptr || !ue4::IsValidObject(object) || name.empty()) return false;

    int32_t size = 0;
    const uintptr_t address = AddressOfProperty(object, FindPropertyIn(ue4::ClassOf(object), name), &size, nullptr);
    if (address == 0) return false;
    if (outSize != nullptr) *outSize = size;
    return true;
}

bool ClearObjectProperty(void* object, std::string_view name, int32_t* outSize) {
    if (outSize != nullptr) *outSize = -1;
    if (object == nullptr || !ue4::IsValidObject(object) || name.empty()) return false;

    int32_t size = 0;
    const uintptr_t address = AddressOfProperty(object, FindPropertyIn(ue4::ClassOf(object), name), &size, nullptr);
    if (address == 0) return false;
    if (outSize != nullptr) *outSize = size;

    // 只写指针大小的属性。尺寸不对就**什么都不写** —— 这条不是保守，是必须：写 8 个字节到
    // 一个 1 字节的属性上会静默改掉相邻的七个字节，而那种损坏会在很久之后、在游戏自己的
    // 代码里炸开，日志里指不出任何东西。本项目为此吃过亏（reflection.h 的 SetObject 那段）。
    if (size != static_cast<int32_t>(sizeof(void*))) return false;

    // 偏移与尺寸都来自活动对象的属性链（不是猜的常量），所以这一次写入落在的位置是
    // **由引擎自己告诉我们的**。清零指针本身不会让引擎去解引用任何东西。
    *reinterpret_cast<void**>(address) = nullptr;
    return true;
}

bool SetObjectProperty(void* object, std::string_view name, void* value, int32_t* outSize) {
    if (outSize != nullptr) *outSize = -1;
    if (object == nullptr || !ue4::IsValidObject(object) || name.empty()) return false;
    // 只接受一个**当前有效**的对象：写一个死指针进去会让引擎在下一帧解引用它。
    if (value == nullptr || !ue4::IsValidObject(value)) return false;

    int32_t size = 0;
    const uintptr_t address = AddressOfProperty(object, FindPropertyIn(ue4::ClassOf(object), name), &size, nullptr);
    if (address == 0) return false;
    if (outSize != nullptr) *outSize = size;
    if (size != static_cast<int32_t>(sizeof(void*))) return false;

    *reinterpret_cast<void**>(address) = value;
    return true;
}

// Lists the UFunctions on an object's class chain whose name contains `keyword`.
//
// This build does not carry every standard UE4 BlueprintCallable: the animation
// setter is SetAnimClass rather than SetAnimInstanceClass, and KismetSystemLibrary has
// no MakeSoftClassPath. Both were found out by trying the documented name first, and
// each miss cost a build, a deploy and a restart. Printing the real surface turns the
// next question into a log read.
void DumpFunctionsMatching(void* object, std::string_view keyword) {
    if (object == nullptr || keyword.empty()) return;

    const ue4::Layout& layout = ue4::Get().layout;
    log::Info("FUNCS '{}' on '{}':", keyword, ue4::NameToString(ue4::NameOf(ue4::ClassOf(object))));

    int printed = 0;
    int depth = 0;
    for (void* cursor = ue4::ClassOf(object); cursor != nullptr && depth < 32; ++depth) {
        void* child = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildren, nullptr);
        for (int guard = 0; child != nullptr && guard < 8192; ++guard) {
            const std::string childName = ue4::NameToString(ue4::NameOf(child));
            if (childName.find(keyword) != std::string::npos) {
                log::Info("FUNCS   '{}' (declared on '{}')", childName,
                          ue4::NameToString(ue4::NameOf(cursor)));
                ++printed;
                if (printed >= 60) return;
            }
            child = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(child) + layout.ufieldNext, nullptr);
        }
        void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper, nullptr);
        if (next == cursor) break;
        cursor = next;
    }

    if (printed == 0) log::Info("FUNCS   (none)");
}

bool StringToName(const std::string& text, ue4::FName& out) {
    // the same BlueprintCallable the class loader already uses. The parameter is
    // named `inString` on this build, so the first non-return parameter is taken
    // rather than a guessed name.
    void* stringLib = FindClassDefaultObject("KismetStringLibrary");
    if (stringLib == nullptr) return false;

    void* function = ue4::FindFunctionOnObject(stringLib, "Conv_StringToName");
    if (function == nullptr) return false;

    const uint16_t returnOffset = ReturnValueOffsetOf(function);
    if (returnOffset == 0xFFFF) return false;

    ue4::Params params(function);
    if (!params.Valid()) return false;

    std::string inputName;
    for (const std::string& name : params.ParameterNames()) {
        if (name == "ReturnValue") continue;
        inputName = name;
        break;
    }
    if (inputName.empty() || !params.SetString(inputName, text)) return false;
    if (!ue4::Invoke(stringLib, function, params)) return false;

    std::memcpy(&out, static_cast<const uint8_t*>(params.Data()) + returnOffset, sizeof(out));
    return true;
}

bool AttachToSocket(void* actor, void* parentComponent, const std::string& socketName) {
    // K2_AttachToComponent(Parent, SocketName, LocationRule, RotationRule,
    //                     ScaleRule, bWeldSimulatedBodies)
    //
    // The three rules are enum bytes with no setter on Params, so they are written
    // straight into the parameter block at the offsets read off the function
    // itself. Leaving them at zero would mean KeepRelative, which drops the weapon
    // at the pawn's origin instead of into its hand.
    if (actor == nullptr || parentComponent == nullptr) return false;

    void* function = ue4::FindFunctionOnObject(actor, "K2_AttachToComponent");
    if (function == nullptr) {
        log::Warn("AttachToSocket: the actor exposes no K2_AttachToComponent");
        return false;
    }

    ue4::FName socket;
    if (!StringToName(socketName, socket)) {
        log::Warn("AttachToSocket: could not build an FName for '{}'", socketName);
        return false;
    }

    ue4::Params params(function);
    if (!params.Valid()) return false;

    for (const std::string& name : params.ParameterNames()) {
        if (name == "Parent") params.SetObject(name, parentComponent);
        else if (name == "SocketName") params.SetName(name, socket);
    }

    auto* block = static_cast<uint8_t*>(params.Data());
    int rulesWritten = 0;
    for (const char* rule : {"LocationRule", "RotationRule", "ScaleRule"}) {
        const int32_t offset = FindPropertyOffsetIn(function, rule);
        if (offset >= 0 && offset < 0x400) {
            block[offset] = 2;  // EAttachmentRule::SnapToTarget
            ++rulesWritten;
        }
    }

    const bool ok = ue4::Invoke(actor, function, params);

    // 规则字节到底写进去没有，必须说出来。没写进去时它们保持 0 = KeepRelative，而那就是
    // "插槽名设上了、东西却停在交接处的地面上"的形状 —— 2026-09-22 线上两次都是这样：
    // 背包的 RootSocketOf 已经变成 'ArrowsBackpackMSocket'，离那个插槽却还有 199 cm。
    log::Info("AttachToSocket '{}' on '{}' (invoke {}, rule bytes written {}/3)", socketName,
              ue4::FullNameOf(parentComponent), ok ? "ok" : "failed", rulesWritten);

    // --- 显式对齐（不再依赖那个枚举参数）------------------------------------------
    //
    // 不管规则字节生效没有，把 actor 的**世界位置**直接设到插槽上。两个接口都是本项目已经
    // 用熟的：`GetSocketLocation`（读插槽世界坐标）与 `SetActorLocation`（归还容器那条路一直
    // 在用它，日志里有真实坐标）。挂上去之后 actor 的相对变换会跟着更新，所以这一步不会每帧打架。
    //
    // 只在"确实偏了"的时候动手（>1 cm），所以已经挂对的情况一个字都不改。
    if (ok) {
        ue4::FVectorD socketWhere{};
        if (GetSocketLocation(parentComponent, socketName, socketWhere)) {
            const double before = Distance(GetActorLocation(actor), socketWhere);
            if (before > 1.0) {
                SetActorLocation(actor, socketWhere, true);
                const double after = Distance(GetActorLocation(actor), socketWhere);
                log::Info("AttachToSocket '{}': the engine's own rules did not place it (was {:.0f} cm away); "
                          "snapped it to the socket explicitly with SetActorLocation -> {:.0f} cm",
                          socketName, before, after);
            }
        }
    }
    return ok;
}

bool DetachFromParent(void* actor, bool keepWorld) {
    // 与 AttachToSocket 相反的那一步，用在"宠物把背包/箱子放下来"这条路上。
    //
    // 先试 K2_DetachFromActor(LocationRule, RotationRule, ScaleRule)。三个规则是枚举字节，
    // 与 AttachToSocket 里那句同一个写法：属性偏移从函数自己身上读出来，然后直接写进参数块。
    // 值取 KeepWorld(1)：解挂之后 actor 必须**留在原地**，掉到世界原点去就等于把箱子弄丢了。
    // 留一个 DetachFromComponent 的别名分支 —— 不同版本的蓝图库里这两个名字都在用。
    if (actor == nullptr) return false;

    for (const char* name : {"K2_DetachFromActor", "DetachFromComponent"}) {
        void* function = ue4::FindFunctionOnObject(actor, name);
        if (function == nullptr) continue;

        ue4::Params params(function);
        if (!params.Valid()) continue;

        auto* block = static_cast<uint8_t*>(params.Data());
        for (const char* rule : {"LocationRule", "RotationRule", "ScaleRule"}) {
            const int32_t offset = FindPropertyOffsetIn(function, rule);
            if (offset >= 0 && offset < 0x400) block[offset] = static_cast<uint8_t>(keepWorld ? 1 : 0);
        }

        const bool ok = ue4::Invoke(actor, function, params);
        log::Info("DetachFromParent: invoked '{}' on '{}' (keepWorld={}, invoke {})", name,
                  ue4::FullNameOf(actor), keepWorld ? 1 : 0, ok ? "ok" : "failed");
        return ok;
    }

    // 兜底：K2_AttachToComponent 的 Parent 传空指针就是"解挂"。规则在这里没有意义
    // （没有父组件可谈），所以只清 Parent。
    void* attach = ue4::FindFunctionOnObject(actor, "K2_AttachToComponent");
    if (attach == nullptr) {
        log::Warn("DetachFromParent: '{}' exposes neither K2_DetachFromActor nor K2_AttachToComponent",
                  ue4::FullNameOf(actor));
        return false;
    }

    ue4::Params params(attach);
    if (!params.Valid()) return false;
    for (const std::string& paramName : params.ParameterNames()) {
        if (paramName == "Parent") params.SetObject(paramName, nullptr);
    }
    const bool ok = ue4::Invoke(actor, attach, params);
    log::Info("DetachFromParent: '{}' detached via K2_AttachToComponent(Parent=null) (invoke {})",
              ue4::FullNameOf(actor), ok ? "ok" : "failed");
    return ok;
}

bool ReadVectorProperty(void* object, std::string_view name, FVectorD& out) {
    int32_t size = 0;
    const uintptr_t address = AddressOfProperty(object, FindPropertyIn(ue4::ClassOf(object), name), &size, nullptr);
    if (address == 0) return false;

    // SCUM ships with large world coordinates, so FVector components are doubles
    // here; the float path stays for a build that does not.
    if (size >= 24) {
        out.x = ue4::ReadAt<double>(address + 0, 0.0);
        out.y = ue4::ReadAt<double>(address + 8, 0.0);
        out.z = ue4::ReadAt<double>(address + 16, 0.0);
        return true;
    }
    if (size >= 12) {
        out.x = ue4::ReadAt<float>(address + 0, 0.0f);
        out.y = ue4::ReadAt<float>(address + 4, 0.0f);
        out.z = ue4::ReadAt<float>(address + 8, 0.0f);
        return true;
    }
    return false;
}

bool ReadRotatorProperty(void* object, std::string_view name, double& pitch, double& yaw, double& roll) {
    int32_t size = 0;
    const uintptr_t address = AddressOfProperty(object, FindPropertyIn(ue4::ClassOf(object), name), &size, nullptr);
    if (address == 0) return false;

    if (size >= 24) {
        pitch = ue4::ReadAt<double>(address + 0, 0.0);
        yaw = ue4::ReadAt<double>(address + 8, 0.0);
        roll = ue4::ReadAt<double>(address + 16, 0.0);
        return true;
    }
    if (size >= 12) {
        pitch = ue4::ReadAt<float>(address + 0, 0.0f);
        yaw = ue4::ReadAt<float>(address + 4, 0.0f);
        roll = ue4::ReadAt<float>(address + 8, 0.0f);
        return true;
    }
    return false;
}

std::string ReadNameProperty(void* object, std::string_view name) {
    int32_t size = 0;
    const uintptr_t address = AddressOfProperty(object, FindPropertyIn(ue4::ClassOf(object), name), &size, nullptr);
    if (address == 0 || size < 8) return std::string();

    // FName is an 8-byte (ComparisonIndex, Number) pair; NameToString handles the
    // FNamePool decode the rest of the mod already relies on.
    return ue4::NameToString(ue4::ReadAt<ue4::FName>(address));
}

bool SetRelativeLocationAndRotation(void* component, const FVectorD& location, double pitch, double yaw,
                                    double roll) {
    // Written through K2_SetRelativeLocationAndRotation rather than by poking
    // RelativeLocation/RelativeRotation directly: writing the properties leaves
    // the component's cached ComponentToWorld stale, so the mesh would not move
    // until something else forced a transform update.
    if (component == nullptr) return false;

    void* function = ue4::FindFunctionOnObject(component, "K2_SetRelativeLocationAndRotation");
    if (function == nullptr) {
        log::Warn("SetRelativeLocationAndRotation: the component exposes no K2_SetRelativeLocationAndRotation");
        return false;
    }

    ue4::Params params(function);
    if (!params.Valid()) return false;

    params.SetVector("NewLocation", location);
    params.SetRotator("NewRotation", pitch, yaw, roll);
    params.SetBool("bSweep", false);
    params.SetBool("bTeleport", false);

    const bool ok = ue4::Invoke(component, function, params);
    log::Info("SetRelativeLocationAndRotation loc=({:.2f},{:.2f},{:.2f}) rot=(p{:.2f},y{:.2f},r{:.2f}) invoke {}",
              location.x, location.y, location.z, pitch, yaw, roll, ok ? "ok" : "failed");
    return ok;
}

void* ReadObjectProperty(void* object, std::string_view name) {
    int32_t size = 0;
    const uintptr_t address = AddressOfProperty(object, FindPropertyIn(ue4::ClassOf(object), name), &size, nullptr);
    if (address == 0 || size < 8) return nullptr;
    return ue4::ReadAt<void*>(address, nullptr);
}

bool GetSocketLocation(void* meshComponent, const std::string& socketName, FVectorD& out) {
    // USkeletalMeshComponent::GetSocketLocation(InSocketName) -> FVector.
    //
    // Used as the honesty check on an attachment: comparing the weapon's world
    // location against the hand socket's tells us whether it actually landed in
    // the hand instead of somewhere inside the pawn.
    if (meshComponent == nullptr) return false;

    void* function = ue4::FindFunctionOnObject(meshComponent, "GetSocketLocation");
    if (function == nullptr) return false;

    ue4::FName socket;
    if (!StringToName(socketName, socket)) return false;

    ue4::Params params(function);
    if (!params.Valid()) return false;

    if (params.HasParameter("InSocketName")) params.SetName("InSocketName", socket);

    if (!ue4::Invoke(meshComponent, function, params)) return false;
    out = params.GetVector("ReturnValue", out);
    return true;
}

void* FindFunctionByChain(void* object, const std::string& name, std::string* diagnosis) {
    // Same walk as FindFunctionOnObject, minus the ObjectIsA(node, "Function")
    // test.
    //
    // That test rejects TakeItemInHands on a pet pawn: the control-surface dump
    // (which enumerates the identical UStruct::Children chain without the test)
    // lists it as declared on Prisoner, yet FindFunctionOnObject reports the pawn
    // exposes no such function. Rather than guess why, this path accepts the name
    // match and reports what it found; Params() then rejects anything whose
    // ParmsSize is not a real function's, so a wrong node cannot be called.
    if (object == nullptr) return nullptr;

    const ue4::Layout& layout = ue4::Get().layout;

    int depth = 0;
    for (void* cursor = ue4::ClassOf(object); cursor != nullptr && depth < 32; ++depth) {
        void* child =
            ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructChildren, nullptr);
        for (int guard = 0; child != nullptr && guard < 8192; ++guard) {
            const std::string childName = ue4::NameToString(ue4::NameOf(child));
            if (childName == name) {
                if (diagnosis != nullptr) {
                    *diagnosis = std::format("name match on '{}'; nodeClass='{}'; isFunction={}",
                                             ue4::NameToString(ue4::NameOf(cursor)),
                                             ue4::NameToString(ue4::NameOf(ue4::ClassOf(child))),
                                             ue4::ObjectIsA(child, "Function") ? "yes" : "no");
                }
                return child;
            }
            child = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(child) + layout.ufieldNext, nullptr);
        }

        void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cursor) + layout.ustructSuper, nullptr);
        if (next == cursor) break;
        cursor = next;
    }

    if (diagnosis != nullptr) *diagnosis = "no node with that name anywhere on the class chain";
    return nullptr;
}

std::vector<void*> CollectSceneComponents(void* actor) {
    // AActor::K2_GetComponentsByClass returns a TArray<UActorComponent*> in the
    // parameter block, which is read here as {Data, Num, Max}.
    std::vector<void*> out;
    if (actor == nullptr) return out;

    void* sceneComponentClass = LoadClassByPath("/Script/Engine.SceneComponent");
    if (sceneComponentClass == nullptr) {
        log::Warn("CollectSceneComponents: could not resolve /Script/Engine.SceneComponent");
        return out;
    }

    void* function = ue4::FindFunctionOnObject(actor, "K2_GetComponentsByClass");
    if (function == nullptr) return out;

    const uint16_t returnOffset = ReturnValueOffsetOf(function);
    if (returnOffset == 0xFFFF) return out;

    ue4::Params params(function);
    if (!params.Valid()) return out;

    for (const std::string& name : params.ParameterNames()) {
        if (name == "ReturnValue") continue;
        params.SetObject(name, sceneComponentClass);
        break;
    }

    if (!ue4::Invoke(actor, function, params)) return out;

    auto* block = static_cast<const uint8_t*>(params.Data()) + returnOffset;
    void* data = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(block) + 0, nullptr);
    const int32_t count = ue4::ReadAt<int32_t>(reinterpret_cast<uintptr_t>(block) + 8, 0);
    if (data == nullptr || count <= 0 || count > 512) return out;

    out.reserve(static_cast<size_t>(count));
    for (int32_t i = 0; i < count; ++i) {
        void* component =
            ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(data) + static_cast<uintptr_t>(i) * 8, nullptr);
        if (component != nullptr) out.push_back(component);
    }
    return out;
}

std::vector<void*> CollectActorComponents(void* actor) {
    // Reads the actor's own BlueprintCreatedComponents array.
    //
    // The engine route (K2_GetComponentsByClass) needs a UClass object to filter
    // by, and LoadClassByPath only resolves /Game assets -- /Script/Engine.
    // SceneComponent comes back null, which is why enumeration returned nothing.
    // This array is a plain TArray<UActorComponent*> on AActor, so it needs no
    // class at all.
    std::vector<void*> out;
    if (actor == nullptr) return out;

    // Deliberately only this one: OwnedComponents is a TSet on UE4.27, and
    // reading a TSet through TArray's three fields would produce garbage.
    void* property = FindPropertyIn(ue4::ClassOf(actor), "BlueprintCreatedComponents");
    if (property == nullptr) {
        log::Warn("CollectActorComponents: the actor has no BlueprintCreatedComponents array");
        return out;
    }

    int32_t size = 0;
    int32_t offset = 0;
    const uintptr_t address = AddressOfProperty(actor, property, &size, &offset);
    if (address == 0) return out;

    // A TArray is { Data*, Num(int32), Max(int32) } -- 16 bytes, whether its
    // elements are pointers or not.
    void* data = ue4::ReadAt<void*>(address + 0, nullptr);
    const int32_t count = ue4::ReadAt<int32_t>(address + 8, 0);
    if (data == nullptr || count <= 0 || count > 1024) return out;

    out.reserve(static_cast<size_t>(count));
    for (int32_t i = 0; i < count; ++i) {
        void* component =
            ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(data) + static_cast<uintptr_t>(i) * 8, nullptr);
        if (component != nullptr) out.push_back(component);
    }
    return out;
}

std::vector<void*> CollectAttachChildren(void* component, int maxDepth) {
    // USceneComponent::AttachChildren, walked a couple of levels deep.
    //
    // BlueprintCreatedComponents is empty on a SCUM item: its meshes are created
    // at runtime and parented under the actor's root, so the attachment tree is
    // the only place they can be found.
    std::vector<void*> out;
    if (component == nullptr || maxDepth <= 0) return out;

    void* property = FindPropertyIn(ue4::ClassOf(component), "AttachChildren");
    if (property == nullptr) return out;

    int32_t size = 0;
    const uintptr_t address = AddressOfProperty(component, property, &size, nullptr);
    if (address == 0) return out;

    void* data = ue4::ReadAt<void*>(address + 0, nullptr);
    const int32_t count = ue4::ReadAt<int32_t>(address + 8, 0);
    if (data == nullptr || count <= 0 || count > 256) return out;

    for (int32_t i = 0; i < count; ++i) {
        void* child =
            ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(data) + static_cast<uintptr_t>(i) * 8, nullptr);
        if (child == nullptr) continue;
        out.push_back(child);
        for (void* grandChild : CollectAttachChildren(child, maxDepth - 1)) out.push_back(grandChild);
    }
    return out;
}

bool GetComponentWorldRotation(void* component, double& pitch, double& yaw, double& roll) {
    // USceneComponent::K2_GetComponentRotation -> FRotator.
    if (component == nullptr) return false;

    void* function = ue4::FindFunctionOnObject(component, "K2_GetComponentRotation");
    if (function == nullptr) return false;

    ue4::Params params(function);
    if (!params.Valid()) return false;
    if (!ue4::Invoke(component, function, params)) return false;

    const FVectorD value = params.GetRotator("ReturnValue", FVectorD{});
    pitch = value.x;
    yaw = value.y;
    roll = value.z;
    return true;
}

bool GetSocketRotation(void* meshComponent, const std::string& socketName, double& pitch, double& yaw,
                       double& roll) {
    if (meshComponent == nullptr) return false;

    void* function = ue4::FindFunctionOnObject(meshComponent, "GetSocketRotation");
    if (function == nullptr) return false;

    ue4::FName socket;
    if (!StringToName(socketName, socket)) return false;

    ue4::Params params(function);
    if (!params.Valid()) return false;
    if (params.HasParameter("InSocketName")) params.SetName("InSocketName", socket);
    if (!ue4::Invoke(meshComponent, function, params)) return false;

    const FVectorD value = params.GetRotator("ReturnValue", FVectorD{});
    pitch = value.x;
    yaw = value.y;
    roll = value.z;
    return true;
}

FVectorD WorldToLocalDirection(const FVectorD& world, double pitch, double yaw, double roll) {
    // Expresses a world-space vector in the frame of an FRotator, i.e. applies
    // the inverse rotation. Built from UE's FRotationMatrix basis vectors:
    //   forward = ( CP*CY,            CP*SY,            SP    )
    //   right   = ( SR*SP*CY - CR*SY, SR*SP*SY + CR*CY, -SR*CP)
    //   up      = (-(CR*SP*CY + SR*SY), CY*SR - CR*SP*SY, CR*CP)
    constexpr double kDegToRad = 3.14159265358979323846 / 180.0;

    const double p = pitch * kDegToRad, y = yaw * kDegToRad, r = roll * kDegToRad;
    const double cp = std::cos(p), sp = std::sin(p);
    const double cy = std::cos(y), sy = std::sin(y);
    const double cr = std::cos(r), sr = std::sin(r);

    const FVectorD forward{cp * cy, cp * sy, sp};
    const FVectorD right{sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
    const FVectorD up{-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};

    return FVectorD{world.x * forward.x + world.y * forward.y + world.z * forward.z,
                    world.x * right.x + world.y * right.y + world.z * right.z,
                    world.x * up.x + world.y * up.y + world.z * up.z};
}

std::string RootSocketOf(void* actor) {
    // The socket the game itself is holding this actor at. Copying it -- rather
    // than assuming a name -- is what makes the pet's grip match the owner's.
    void* root = CallReturnObject(actor, "K2_GetRootComponent");
    if (root == nullptr) return std::string();
    return ReadNameProperty(root, "AttachSocketName");
}

}  // namespace pet::game
