// 复活（凤凰针）：真正碰引擎的那一半。
//
// ===========================================================================
// 这个文件要解决的问题，以及它为什么长这样
// ===========================================================================
//
// 需求要的是"主人死了，宠物用凤凰针把他拉起来"。而**官方那一条路在这个 build 上不存在**：
// 早先的探测在全 log 里搜 Revive|Respawn|Conscious|Unconscious 只命中一个
// `Admin_Client_SendRespawnTimes`（owner=PlayerRpcChannel，NetClient 标志 —— 服务器发给
// 客户端的通知，不是服务器端的复活动作）。pak 普查里也没有任何 Revive/Respawn 的管理
// 指令（`AdminCommands/` 下有 ShowRespawnTimers，那是"显示重生计时"）。
//
// 所以这条路是**自己造的**，而且是在"我看不见运行时"的前提下造的。这个约束决定了写法：
//
//   1. **不猜属性偏移。** 状态判据只走 UFunction 调用（`IsDead` / `IsUnconscious` 这类
//      零参 getter），走的是引擎自己的反射与 ProcessEvent。读属性需要知道名字**和类型**
//      （8 字节还是 4 字节），猜错就是静默写坏相邻的那七个字节 —— 这条纪律在 actor.cpp 的
//      Params 注释里写着，这里照办。
//   2. **只调用确实存在的函数。** 每个候选都先 FindFunctionOnObject 问一次；不存在就跳过，
//      绝不对着空指针 ProcessEvent。
//   3. **参数块按函数自己的参数表来。** 零参函数传空块；有参函数先打印它的参数名与大小，
//      只填我们**确知**的那几个（例如 bUnconscious=false），其余保持全零。全零是安全的：
//      不传位置时引擎原地处理，而猜一个非零参数才可能让引擎去解引用垃圾指针 —— 掉落路径
//      那段注释里已经写过这件事。
//   4. **每一步都留痕。** 试过哪些函数、存不存在、参数块多大、返回什么，全部写日志。
//      这是"报告阻塞"时那份证据的来源 —— 也是主人明天测试时唯一能看的东西。
//   5. **验证在前，扣物品在后。** 本文件只回答"他活了吗"，扣针那一步在 PetManager 里，
//      只有这里点头之后才会执行（见 revive.h 顶部的顺序）。
//
// 如果这一串候选**一个都不存在**，功能会明确失败并说清原因，而**不会**扣掉主人的凤凰针。
#pragma once

#include <string>

#include "game/player.h"
#include "pet/revive.h"

namespace pet::revive {

// 读主人此刻的状态。**只读**，只调零参 getter 与读已知安全的属性。
//
// `evidence`（可空）收到一段给日志用的说明：读到的是哪个函数/属性、结果是什么。
// 它存在的理由和 game::IsPlayerPawn 的 evidence 一样 —— "我们的判据没触发"和"引擎没回答"
// 在日志里必须能分开。
revive::Observation ObserveOwner(const game::PlayerRef& player, std::string* evidence);

// 主人在场（控制器还在）。与 ObserveOwner 分开是因为调用点需要它而不要一次完整观测。
bool OwnerPresent(const game::PlayerRef& player);

// 宠物此刻在场且活着。救援要求它在旁边（Revive.RequirePetAlive）。
bool PetPresentFor(const std::string& steamId);

// 把配置里的 `Revive.ItemClassHint`（子串）解析成**这个玩家**口袋里实际存在的那一种物品的
// 完整对象路径。解析不到返回空串 —— 调用方据此拒绝救援，绝不"随便挑一个"。
std::string FindReviveItemClass(const game::PlayerRef& player, const std::string& hint);

// 试着把主人拉起来。返回 true **只表示"这一串动作被调用过"**，不表示成功 ——
// 成功与否由调用方重新 ObserveOwner 之后用 RescueSucceeded 判定（那是唯一可信的判据）。
//
// 每个候选函数一行日志：`REVIVE try fn='X' exists=yes/no parms=N result=...`。
bool AttemptRescue(const game::PlayerRef& player, std::string* method);

// 开一次"这个 build 上到底有哪些复活相关函数"的普查，把结果写进日志。
// 由 `#宠物调试 复活` 触发（管理员指令），也由第一次救援失败时自动跑一次 ——
// 主人第一次试用失败之后，日志里就已经有答案了，不必再来回试。
void SurveyReviveFunctions();

}  // namespace pet::revive
