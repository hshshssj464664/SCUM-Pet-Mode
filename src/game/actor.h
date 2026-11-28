// Actor helpers implemented purely through UE4 reflection calls.
#pragma once

#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "game/target_rules.h"
#include "ue4/reflection.h"
#include "ue4/ue_types.h"

namespace pet::game {

// UE4 math types live in the sibling pet::ue4 namespace.
using ue4::FVector;
using ue4::FVectorD;

// --- generic "call a UFUNCTION and read ReturnValue" helpers ---------------
void*       CallReturnObject(void* object, std::string_view functionName);
std::string CallReturnString(void* object, std::string_view functionName);
FVectorD    CallReturnVector(void* object, std::string_view functionName);
bool        CallReturnBool(void* object, std::string_view functionName, bool fallback = false);
double      CallReturnDouble(void* object, std::string_view functionName, double fallback = 0.0);

// --- actor primitives ------------------------------------------------------
FVectorD GetActorLocation(void* actor);
bool     SetActorLocation(void* actor, const FVectorD& location, bool teleport = true);
double   GetActorYaw(void* actor);
bool     SetActorRotation(void* actor, double yaw, double pitch = 0.0);
bool     SetActorScale(void* actor, double uniformScale);
bool     DestroyActor(void* actor);
void*    GetActorOwner(void* actor);
void*    GetActorInstigator(void* actor);

// --- controller/pawn -------------------------------------------------------
void* GetControllerOf(void* pawn);
void* GetPawnOf(void* controller);

// --- AI --------------------------------------------------------------------
// Both wrap the BlueprintCallable AAIController helpers. They return false when
// the controller does not expose the function.
bool MoveToActor(void* aiController, void* goal, double acceptanceRadius);
bool SetActorFocus(void* aiController, void* actor);
bool ClearActorFocus(void* aiController);
bool StopMovement(void* aiController);

// True when the pawn is driven by a player controller (used to keep pets from
// attacking players in PvE mode).
bool IsPlayerControlled(void* pawn);

// --- "is this pawn a person, and may the pet attack it?" -----------------------------------
//
// Classification of a nearby pawn, so that the pet engages CREATURES and never a player.
// Two layers, deliberately separated:
//
//   * rules:: in game/target_rules.h -- the name-only decision (corpse blueprints, the mod's
//     own pet class, non-combatant blueprints) and the final PawnKind. Pure, header-only,
//     and covered by tests/test_discovery.cpp, which runs with no game in it.
//   * this file -- the reflection half: asking the pawn for its controller.
//
// The names in the rules were read out of this server's own logs, not invented; see the
// header of game/target_rules.h for the exact lines.
//
// `IsPlayerPawn` is the single question "is this a person". It uses a documented chain of
// three tests and reports which one decided, because "the mod's test did not fire" and "the
// game did not answer" are indistinguishable in a log otherwise:
//
//   #1 Controller   -- GetController() is a PlayerController (or derives from one).
//                      On this build a player's pawn is 'BP_Prisoner_C' and its controller is
//                      'BP_ConZPlayerController_C' -> 'ConZPlayerController' -> 'PlayerController'.
//   #2 PlayerState  -- a non-null APawn::PlayerState property, for a build where the
//                      controller cannot be read.
//   #3 OwningController -- a PlayerController on the pawn's Outer chain.
//
// It deliberately does NOT classify by class name: SCUM spawns wild 'BP_Drifter_*' NPCs that
// look exactly like prisoners and are legitimate prey.
enum class PlayerPawnTest : int {
    No = 0,             // none of the tests says "player"
    Controller = 1,     // #1 decided
    PlayerState = 2,    // #2 decided (fallback)
    OwningController = 3,  // #3 decided (fallback)
};

const char* PlayerPawnTestName(PlayerPawnTest test);

// Runs the chain. `evidence` (optional) receives a short "controller=BP_ConZPlayerController_C"
// style string naming what actually answered.
PlayerPawnTest IsPlayerPawn(void* pawn, std::string* evidence = nullptr);

// One log line the first time each test decides an answer, so one session of play says which
// of the three works on this build. Never repeats for the same test.
void LogPlayerTestOnce(PlayerPawnTest test, const std::string& className, const std::string& evidence);

// Classifies `pawn` for the pet's target filter. `forPlayer`/`forPet` mark the pet's own
// owner / the pet itself, and `excluded` is the per-pet "never attack" set AcquireTarget
// builds (the pet, its owner, its controller, its weapon, its skin, every other pet).
rules::PawnClass ClassifyPawn(void* pawn, bool forPlayer, bool forPet,
                              const std::unordered_set<void*>& excluded, std::string_view petClassName);

// Convenience wrappers over ClassifyPawn, for call sites that only need the yes/no.
bool IsPlayerPawnForPet(void* pawn, bool forPlayer, bool forPet, const std::unordered_set<void*>& excluded,
                        std::string_view petClassName);
bool IsCreaturePawn(void* pawn, bool forPlayer, bool forPet, const std::unordered_set<void*>& excluded,
                    std::string_view petClassName);

// The actor's class name ("BP_Prisoner_C") and its own object name
// ("BP_Prisoner_C_2147337038"), or "<gone>" for a destroyed actor. Every TargetFilter log line
// goes through these, so no line ever prints a bare pointer.
std::string ClassNameOf(void* object);
std::string ShortNameOf(void* object);

// --- the guard brain's own opinion of who is hostile ---------------------------------------
//
// UAIPerceptionComponent::GetPerceivedHostileActors, read through ProcessEvent. This is the
// missing half of the earlier attempts: the guard's attack goes through neither focus nor
// (reliably) its melee target, but the perception component holds the affiliation verdict the
// attack is derived from. See the definition for the memory note.
//
// `diagnosis` receives what the engine answered, including the "0 hostile actor(s)" case,
// which is itself the evidence that the affiliation fix worked.
std::vector<void*> ReadPerceivedHostileActors(void* perception, std::string* diagnosis = nullptr);

// UAIPerceptionComponent::ForgetAll -- drops every perceived actor, so the pet's own brain has
// to perceive again from scratch (and, with the team id fixed, perceives the owner as a
// friendly rather than an enemy).
bool ForgetPerceivedActors(void* perception);

// Distance in Unreal units (centimetres).
double Distance(const FVectorD& a, const FVectorD& b);

// --- asset loading ---------------------------------------------------------
// Resolves an asset path such as
// "/Game/ConZ_Files/Characters/Zombies2/Blueprints/BP_Zombie_Nuclear.BP_Zombie_Nuclear_C"
// into a UClass, loading it if the engine has not streamed it in yet.
//
// UE4 only loads what something references, so a class can exist in the .pak and
// still be absent from the object array. Calling SCUM's own admin spawner proves
// the asset exists but leaves the operator repeating that step every restart;
// this does it in-process instead. Returns nullptr when the asset cannot be
// resolved, and the caller falls back to a class that is already loaded.
void* LoadClassByPath(const std::string& assetPath);

// Loads an OBJECT asset on demand -- a SkeletalMesh, a Blueprint, anything a
// "/Game/..." path can name that is not a class -- and returns it, or nullptr when it
// cannot be resolved. UKismetSystemLibrary::LoadAsset_Blocking, reached the same way as
// the class loader above: the engine parses the path (MakeSoftObjectPath), the engine
// converts it to the soft object reference the loader's parameter holds
// (Conv_SoftObjPathToSoftObjRef), and this only moves bytes between the two blocks.
//
// Gated at its ONE call site (ResolveSkinMesh) by Pet.OnDemandClassLoad -- the same
// switch that guards the class loader above, and on purpose: this call was measured
// killing the server twice, at exactly one log line ("LoadObject: invoking
// LoadAsset_Blocking(...)"), and the second time it was asked for a VANILLA path, so
// the crash is the blocking load itself being issued from that thread -- not the asset,
// not a pak. Refusing to load leaves the cosmetic feature dead but the server up.
// Pet.SkinMesh is empty by default, so nothing reaches the call at all until an operator
// both fills that path in and turns that switch on.
//
// A missing asset is a clean nullptr -- never a crash and never a retry loop: the caller
// attempts this at most once per resolve pass.
void* LoadObjectByPath(const std::string& assetPath);

// --- sockets / attachment --------------------------------------------------
// Builds an FName through UKismetStringLibrary::Conv_StringToName. There is no
// way to construct one from C++ directly, so this round-trips through the same
// Blueprint helper the class loader uses.
bool StringToName(const std::string& text, ue4::FName& out);

// Attaches `actor` to `parentComponent` at the named socket, snapping it into
// place (EAttachmentRule::SnapToTarget). Returns false when the actor exposes no
// K2_AttachToComponent or the socket name cannot be interned.
//
// The socket name must exist on the parent's Skeleton, not merely be plausible:
// SCUM's humanoid skeleton carries `hand_r_Socket` for exactly this purpose.
bool AttachToSocket(void* actor, void* parentComponent, const std::string& socketName);

// --- reading/writing reflected properties by name --------------------------
// All of these resolve the property through the calibrated FProperty layout and
// pick float or double components from the property's own ElementSize, because
// SCUM runs with large world coordinates enabled.
bool        ReadVectorProperty(void* object, std::string_view name, FVectorD& out);
bool        ReadRotatorProperty(void* object, std::string_view name, double& pitch, double& yaw, double& roll);
std::string ReadNameProperty(void* object, std::string_view name);

// --- 写入一个对象属性（自开接口需要的那一个原语）-----------------------------
//
// 需求的原话："没有正常入口或者走正常入口效果不好直接自开接口不走官方的接口。"
// 把主人手里的东西从**字段**上摘掉，是"上交"这件事在引擎层面真正发生的动作；有了它，
// 那条路就不再依赖 `Server_DropItemFromHands` 这个可能不存在、或者存在而什么都不做的
// 引擎入口。
//
// 安全边界写在这里，因为这是本项目唯一允许写对象属性的地方：
//   * 偏移与尺寸**从活动对象的属性链按名字读出来**（FindPropertyIn + AddressOfProperty），
//     不是猜的常量 —— 这条正是本项目三次事故的反面；
//   * **尺寸必须正好是指针大小（8 字节）**才写。写错尺寸会静默改坏相邻的字节，而那种
//     损坏会在很久之后、在游戏自己的代码里炸开，日志里什么都指不出来；
//   * 属性不存在、尺寸不符、对象无效 —— 一律**什么都不写**并返回 false。
// `outSize` 会带回实际读到的尺寸，调用方要把它写进日志（"为什么没写"必须能从日志读出来）。
bool ObjectPropertySize(void* object, std::string_view name, int32_t* outSize);
bool ClearObjectProperty(void* object, std::string_view name, int32_t* outSize);

// 把一个对象属性写成**指定的**对象指针。安全边界与 ClearObjectProperty 完全相同（偏移与尺寸
// 从活动属性链按名字读出来，且只在尺寸正好是指针大小时才写）。
//
// 用途是"把引擎自己刚才摘掉的那一件放回去" —— 这是问题 4（武士刀消失）唯一既可行又安全的
// 自开接口：不复刻任何东西、不按路径加载类，只是恢复引擎自己的状态。**不是**用来凭空造一件
// 东西出来的（那会走成复制）。
//
// 调用方必须自己限制次数：写回去之后引擎可能再次清掉它，那时候继续写就是和引擎打架。
bool SetObjectProperty(void* object, std::string_view name, void* value, int32_t* outSize);

// Moves a component relative to whatever it is attached to. Goes through
// K2_SetRelativeLocationAndRotation so the engine refreshes ComponentToWorld.
bool SetRelativeLocationAndRotation(void* component, const FVectorD& location, double pitch, double yaw,
                                    double roll);

// The socket name the actor's root component is currently attached at, or an
// empty string when it is not attached at a socket at all.
std::string RootSocketOf(void* actor);

// Detaches `actor` from whatever it is attached to, keeping its world transform
// (KeepWorld) so it stays where it was instead of snapping to the origin.
// Tries K2_DetachFromActor / DetachFromComponent, then K2_AttachToComponent with
// a null Parent. Returns false when the actor exposes neither.
//
// Used by the container carry path: the backpack/box has to end up on the ground
// where the pet was standing, not at (0,0,0).
bool DetachFromParent(void* actor, bool keepWorld = true);

// Reads an object-pointer property by name (walking the SuperStruct chain).
void* ReadObjectProperty(void* object, std::string_view name);

// Resolves a UFunction by walking UStruct::Children without the
// ObjectIsA(node,"Function") test that FindFunctionOnObject applies -- that test
// hides TakeItemInHands on a pet pawn even though the control-surface dump lists
// it. `diagnosis` receives what the walk found, for the log.
void* FindFunctionByChain(void* object, const std::string& name, std::string* diagnosis);

// AActor::K2_GetComponentsByClass(SceneComponent) -- the actor's scene
// components. Empty when the engine call is unavailable.
std::vector<void*> CollectSceneComponents(void* actor);

// The actor's own BlueprintCreatedComponents array. Unlike the engine call above
// this needs no UClass argument, which matters because LoadClassByPath can only
// resolve /Game assets.
std::vector<void*> CollectActorComponents(void* actor);

// USceneComponent::AttachChildren, recursively, `maxDepth` levels down. This is
// where a SCUM item's runtime-created meshes actually live.
std::vector<void*> CollectAttachChildren(void* component, int maxDepth);

// World-space rotation of a component / of a named socket on a mesh, as Euler
// degrees. Needed because the only way to learn how the game places a held item
// is to measure where it actually ends up relative to the hand.
bool GetComponentWorldRotation(void* component, double& pitch, double& yaw, double& roll);
bool GetSocketRotation(void* meshComponent, const std::string& socketName, double& pitch, double& yaw,
                       double& roll);

// Expresses a world-space vector in a rotator's own frame (inverse rotation).
FVectorD WorldToLocalDirection(const FVectorD& world, double pitch, double yaw, double roll);

// USkeletalMeshComponent::GetSocketLocation -- where a socket sits in the world.
// Returns false when the component does not expose the function.
bool GetSocketLocation(void* meshComponent, const std::string& socketName, FVectorD& out);

}  // namespace pet::game
