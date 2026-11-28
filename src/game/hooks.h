// Hooking the engine entry point.
//
// UObject::ProcessEvent is a single, universal choke point: every Blueprint
// event, RPC and admin command flows through it, and it is called many times
// per frame. Intercepting it gives both (a) a game-thread tick to drive the pet
// AI from, and (b) visibility into chat/login/logout without needing to locate
// each of those functions separately.
#pragma once

#include <cstdint>

namespace pet::game::hooks {

// Installs the detour. Requires the UE4 layer to be resolved and the property
// layout to be calibrated.
bool Install();

// Removes the detour and stops all pet activity.
void Remove();

// Number of engine events observed since load (diagnostics).
uint64_t EventCount();

// Hook-target validation: of the sampled events, how many had a genuine
// UFunction as the second argument. UObject::ProcessEvent always does.
uint64_t SampledCalls();
uint64_t Arg2WasFunction();

// True once the detour is active.
bool IsInstalled();

// How many structural candidates the discovery layer produced, and which one is
// currently hooked.
size_t CandidateCount();
int    CurrentCandidateIndex();

// Moves to the next candidate, unhooking the current one first. Used when the
// live-traffic validation shows the hooked address is not ProcessEvent (its
// second argument is never a UFunction). Returns false when the list is
// exhausted.
bool TryNextCandidate();

// The 32-byte melee action captured off the wire, or nullptr if none has been seen yet.
//
// MeleeCombatComponent::Server_StartMeleeAttack takes a struct this mod cannot build, so one
// is caught from live traffic instead and replayed. See hooks.cpp for the full reasoning.
const uint8_t* CapturedMeleeAction();

// Where the template in use came from, in words ("live execution from BP_Prisoner_C with
// .../SM_KatanaSpecial", or "saved template from ..."). Logged with every replay so that
// "the pet swung" and "the pet remembered a swing" are never confused with each other.
const char* MeleeActionOrigin();
bool        MeleeActionIsFromCache();
bool        MeleeActionIsBladed();

// Tells this file which pawn is the pet, so the pet's OWN swings can be told apart from
// everybody else's: they get their PlayRate scaled (attack speed) and they are dropped outright
// when the pet is aiming at a player. Registered by the pet manager when a pet spawns.
void SetPetPawnForMeleeSpeed(void* pawn);

// --- "模组现在有没有在指挥这只宠物？" -------------------------------------------
//
// 2026-09-22 的实测把"宠物攻击主人"这件事拆开了，结论和原来的假设不一样：
//
//   * **守卫大脑自己**在朝主人做出招动作（一秒一次，而主人就站在 77 cm 处）；
//   * 而 `Server_HandleMeleeAttackCapsuleHit`（真正结算伤害的那一次调用）在整个会话里
//     **一次都没有被调用** —— 那些挥砍其实一下都没打中；
//   * 模组自己的索敌是对的：`no target -- … 0 player`，它从来没选过玩家。
//
// 所以看起来像"宠物在打主人"的，是引擎的守卫大脑在自由发挥，而模组拦不住它：旧判据问的是
// AI 控制器的 `GetFocusActor`，而**这台 build 的控制器上根本没有这个函数**（CONTROL-SURFACE
// 转储里没有它）—— 那个守卫从上线起就是死代码。
//
// 现在拦掉的判据换成模组**自己**知道的事实：这一次挥砍是不是模组指派的。不是、而且玩家就在
// 近战范围内，那就是引擎在朝人乱挥 —— 吞掉。模组指派的那一刀永远不吞，宠物该打架照打。
void SetPetEngaged(bool engaged);
void SetPlayerWithinMeleeRange(bool within);

}  // namespace pet::game::hooks
