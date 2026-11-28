// 通行证（BattlePass）：宠物升级时给主人的奖励。
//
// 需求："宠物升级时给主人发奖励（物品 / 宠物属性加成），整张奖励表要由管理员在面板上调整"。
//
// 这一份**只有纯逻辑**，和 affection.cpp 一样留在 pet_core：会算错的从来不是"怎么生成一件
// 物品"，而是"这个等级该发哪几行、加成叠加到多少、待领取的那几级算不算发过"。这三件事都
// 不需要引擎，所以它们必须能进 tests\test_battle_pass.cpp，而不是埋在 pet_manager 里等
// 下一次线上事故。
//
// ---------------------------------------------------------------------------
// 语义（实现与面板上那几个数字必须一致，否则运营填的表会骗人）
// ---------------------------------------------------------------------------
//
// 触发点在 PetManager::Upgrade() 里 store::SetLevel() 成功之后，而且**同一级只发一次**：
// 发过的等级记进 PetModState.json 的 Pets.<steamId>.BattlePassClaimed。
//
// StatBonus —— 该等级**及更高等级**的常驻加成。组合方式是明确的"等级表值 + 累计加成"：
//
//     生效值 = clamp( Levels[] 那一行的值 + Σ(所有 level <= 当前等级 的 StatBonus.Amount) )
//
// 前三个是倍率增量（0.05 = +5%），后两个是厘米增量。这是**加法**，不是"再乘一次百分比"：
// 等级表 5 级伤害 20 倍、通行证 5 级 +0.5，生效值就是 20.5，而不是 30。选加法是因为运营
// 在面板上填的是"加多少"，乘法会让同一个数字在不同等级下代表不同的量。
//
// StatBonus **升级即生效，与 RequireClaim 无关**：它描述的是"这只宠物到这一级属性是多少"，
// 是等级自身的属性，不是一件要玩家点领取的东西。RequireClaim 扣住的只是物品与亲密度。
// 这一点在面板上不会体现，所以它写在这里、也写进 README。
//
// Item —— 走 mod 已有的、防复制的那条路（bag_manager 的"掉在地上 + 校验生成成功"），
// 绝不收枪套、绝不按记录重建一件已经存在的物品。类名写错 / 类没加载：记一条 Warn 并跳过
// 这一行，升级本身绝不因此失败。
//
// AffectionBonus —— 走 store::SetAffection 那条管理员通道（不受 DailyCap 限制），
// 因为它是一次**奖励**，不是一次喂食。
//
// RequireClaim=true —— 升级时只把等级记进"待领取"，玩家用 #宠物领取 领。
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "core/config.h"
#include "game/player.h"

namespace pet::battle_pass {

// --- 奖励的种类与可加成的属性 ------------------------------------------------

// `Type` 字段的取值。名字与面板的 REWARD_TYPES 一一对应，比较是**大小写敏感**的
// （写 "stattbonus" 不算数 —— 那是运营的笔误，应该看见一条 Warn，而不是被猜中）。
enum class RewardKind {
    kUnknown = 0,   // 不认识的种类：保留这一行、记 Warn、不生效
    kStatBonus,
    kItem,
    // 2026-09-22 回滚：`kAffectionBonus` 删除 —— 亲密度那一整套（含它的状态字段）已经不在
    // 代码里了，所以升级奖励里也没有"加亲密度"这种类型。老配置里写着 `AffectionBonus` 的行
    // 会解析成 kUnknown：**原样保留、不生效**，config::Sanitize 会为它记一条 Warn。
};

// `Stat` 字段的取值。顺序与面板的 REWARD_STATS 一致。
enum class StatKind {
    kUnknown = 0,
    kDamageMult,     // 倍率增量，作用在 Levels[].DamageMult 上
    kSpeedMult,      // 倍率增量，作用在 Levels[].SpeedMult 上
    kScale,          // 体型倍率增量，作用在 Levels[].Scale 上
    kMaxDistance,    // 厘米，作用在 Global.MaxDistance 上（回召半径）
    kSightRadius,    // 厘米，作用在 Global.SightRadius 上（感知半径）
};

[[nodiscard]] RewardKind ParseRewardKind(const std::string& text);
[[nodiscard]] StatKind   ParseStatKind(const std::string& text);

// 枚举名（写日志用，与配置里的字符串完全一致）。
[[nodiscard]] const char* RewardKindName(RewardKind kind);
[[nodiscard]] const char* StatKindName(StatKind kind);

// 一行奖励能不能发。**这是"有效"的唯一定义**，config::Sanitize 也调它来记 Warn，
// 两处不许各判一套。
//
//   合法：StatBonus 且 Stat 认识、Amount 是有限数；
//         Item 且 ItemClass 非空、Count >= 1。
//   不合法：Type 不认识、Stat 不认识、Amount 是 NaN/Inf、ItemClass 空、Count < 1。
[[nodiscard]] bool IsRewardRowUsable(const config::BattlePassReward& reward);

// --- 属性加成：等级表值 + 累计加成 -------------------------------------------

// 某个属性的累计增量。只累加**有效**的 StatBonus 行，且只累加 level <= `level` 的那些。
// 没有任何一行时返回 0.0（也就是"什么都不改"）。
[[nodiscard]] double AccumulatedBonus(StatKind stat, int level,
                                      const std::vector<config::BattlePassReward>& rewards);

// 五个属性的累计增量一起算出来。每次升级、每次解析模式策略都要用，分开调五次会走五遍
// 同一张表 —— 更重要的是，分开调就有机会有人漏掉其中一个。
struct StatBonuses {
    double damageMult = 0.0;
    double speedMult = 0.0;
    double scale = 0.0;
    double maxDistance = 0.0;
    double sightRadius = 0.0;

    [[nodiscard]] bool Any() const;
};
[[nodiscard]] StatBonuses BonusesForLevel(int level,
                                          const std::vector<config::BattlePassReward>& rewards);

// --- 待领取：每个玩家一个等级队列 ---------------------------------------------

// 单行奖励发出去的结果。`Message` 是给玩家看的那一句（行里没写就由调用方给默认文案）。
struct RewardLine {
    RewardKind  kind = RewardKind::kUnknown;
    StatKind    stat = StatKind::kUnknown;
    double      amount = 0.0;
    std::string itemClass;
    int         count = 0;
    std::string message;
};

// 某个等级在**升级那一刻**该处理哪些行（该等级完全有效的行，顺序照配置里的行序）。
[[nodiscard]] std::vector<RewardLine> RewardsForLevel(
    int level, const std::vector<config::BattlePassReward>& rewards);

// `level` 该不该进"待领取"：该等级有需要领取的行（Item / AffectionBonus）、有效、
// 而且还没发过。纯判断，不改任何东西。
//
// StatBonus 不算"需要领取"，所以**只有** StatBonus 的等级不会进队列 —— 那样玩家会看到
// 一条永远领不出东西的待领取记录。
[[nodiscard]] bool ShouldQueueLevel(int level, const std::vector<config::BattlePassReward>& rewards);

// 升到 `level` 之后、`requireClaim` 为真（或者升级那次发放没成功）时，该记进待领取的等级。
//
// `claimed` 是发过的等级，`pending` 是已经在队列里的等级（避免同一条记两次）。
// 返回**合并后**的完整队列：已排序、去重、每项都在 [1, maxLevel] 内。
//
// 判定用的是"`claimed` 里没有这一级"而不是"比 max(claimed) 大"：等级可以被管理员用
// #设置宠物等级 直接跳过去，也可以回退。用差集才能两种情况下都对。
[[nodiscard]] std::vector<int> PendingAfterLevel(
    int level, int maxLevel, bool requireClaim, const std::vector<int>& claimed,
    const std::vector<int>& pending, const std::vector<config::BattlePassReward>& rewards);

// 玩家进服 / 打开 #宠物通行证 时的对账：把"1..当前等级 里该进队列却还没记的等级"补上。
// 与 PendingAfterLevel 同一套差集规则，只是入口不同（一个是升级、一个是登录）。
[[nodiscard]] std::vector<int> PendingAfterLogin(
    int level, int maxLevel, bool requireClaim, const std::vector<int>& claimed,
    const std::vector<int>& pending, const std::vector<config::BattlePassReward>& rewards);

// 待领取队列里、当前确实还能领的那些等级（升序去重）。它就是 #宠物通行证 列出来的东西。
[[nodiscard]] std::vector<int> ClaimableLevels(const std::vector<int>& pending,
                                               const std::vector<int>& claimed);

// --- 落盘用的规范化 -----------------------------------------------------------

// 从 JSON 读回来的等级数组：只留正数、去重、升序。写坏的数组（字符串、负数、0）在这里
// 就被挡掉，不会一路带到"发过没有"的判断里。
[[nodiscard]] std::vector<int> NormalizeLevels(std::vector<int> levels);

// --- 引擎侧（定义分散在两个目标里，理由是链接）--------------------------------
//
// 判定全在上面那些纯函数里，这三条只负责"把结果落到世界上"，所以它们短、而且失败路径
// 只有一条：记日志、跳过、升级照常成功。
//
// 但它们在**哪个目标**里是有讲究的：给物品要调 bag::BagManager（属于 DLL 目标），
// 而 pet/battle_pass.cpp 属于 pet_core（单测直接链接它）。所以"真的去生成一件物品"这一步
// 走一层转交：
//
//   SpawnBattlePassItem            -> 声明在这里，实现在 pet/battle_pass_grant.cpp（DLL 目标）
//   GrantForLevel / ClaimPending   -> 实现仍在 pet_core，只调上面那一个符号
//
// 这样单测目标只需要提供一个替身（tests/battle_pass_item_stub.cpp），就能把整条
// "升级 -> 选行 -> 排队 -> 领取 -> 记账"的链路链起来测 —— 而它正是会算错的那部分。
// 与 affection.cpp / affection_feed.cpp 的分法完全相同，理由也一样。

// 在主人身前生成 `count` 件 `itemClass`，返回**真的生成成功**的件数。
//
// 实现在 bag_manager 那条防复制的路径上：只按已加载的类生成、逐个校验、绝不碰枪套与
// 存档槽位、绝不按记录重建。类没加载或生成失败 -> 返回 0，调用方记 Warn 并跳过。
int SpawnBattlePassItem(const game::PlayerRef& player, const std::string& itemClass, int count,
                        const std::string& reason);

// 把某个等级里需要领取的行发出去，成功返回 true。任何一行失败都只记一条 Warn 并跳过，
// **绝不**让升级 / 领取失败。
bool GrantPendingLevel(const game::PlayerRef& player, int level,
                       const std::vector<config::BattlePassReward>& rewards);

// 升级那一刻的统一入口：
//   * `requireClaim` false -> 当场发（StatBonus 只是记在等级上，不需要动作）；
//   * `requireClaim` true  -> 把该等级记进待领取（PendingAfterLevel 的结果写回 store）。
// 返回写给玩家的那一句（可能为空）。日志行在这里发，一行一次。
std::string GrantForLevel(const game::PlayerRef& player, int level, bool requireClaim);

// #宠物领取：把待领取的全部领掉。返回给玩家的那一句。
std::string ClaimPending(const game::PlayerRef& player);

// #宠物通行证：列出待领取。纯只读，不写状态文件。
std::string DescribePending(const game::PlayerRef& player);

// 登录时对账（补上"该进队列却没记"的等级）。挂在球员登录路径上，只写状态、不发东西。
void ReconcileAtLogin(const std::string& steamId, int level);

}  // namespace pet::battle_pass
