// 通行证的实现：纯逻辑 + 三个引擎侧的入口。规则见 battle_pass.h 顶部。
//
// 文件里两半分得很清楚，因为它们的验证方式完全不同：
//
//   * 匿名命名空间之外的那些纯函数（解析、累计、选行、排队差集）没有任何副作用，也不依赖
//     引擎状态 —— tests\test_battle_pass.cpp 直接链它们；
//   * 底下三个 GrantForLevel / ClaimPending / DescribePending 是"落到世界上"的那一层：
//     它们只做把纯函数的结果发出去这一件事，失败路径只有"记一条 Warn、跳过"。
#include "pet/battle_pass.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/state_store.h"

namespace pet::battle_pass {
namespace {

// 数值的"能用"判定。NaN / Inf 都要挡掉：NaN 参与的任何比较都是 false，一路走到
// std::clamp 里就是未定义行为，而配置是可以手改的 —— 一个 "Amount": 1e999 就能把它带进来。
bool IsFinite(double value) { return std::isfinite(value); }

// 2026-09-22 回滚：这里原来有一个 `AmountAsInt`，只用于把 AffectionBonus 的 Amount 变成
// 整数点数。亲密度那一套删掉之后它没有调用方了，直接删除（留一个"取整"辅助函数在这里会
// 让人以为还有谁在用点数）。
// 注意 `IsFinite` **必须留着**：StatBonus 的 Amount 仍然要挡 NaN/Inf。

// 1..level 的等级集合。越界（level < 1）时是空集，不是"1 级"。
std::vector<int> LevelsUpTo(int level) {
    std::vector<int> out;
    for (int value = 1; value <= level; ++value) out.push_back(value);
    return out;
}

bool Contains(const std::vector<int>& values, int value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

// 一份"发过 / 排队中"的等级集合，用来算差集。
std::vector<int> MissingLevels(const std::vector<int>& candidates, const std::vector<int>& claimed,
                               const std::vector<int>& pending) {
    std::vector<int> out;
    for (const int level : candidates) {
        if (Contains(claimed, level) || Contains(pending, level)) continue;
        out.push_back(level);
    }
    return out;
}

// 一行奖励的可读写法，给日志和玩家消息用。与面板上的那一列同一个形状
// （"StatBonus DamageMult +0.5" / "物品 Chocolate_Bar x2"）。
std::string DescribeLine(const RewardLine& line) {
    switch (line.kind) {
        case RewardKind::kStatBonus:
            return std::format("{} {}{:+.3g}", RewardKindName(line.kind), StatKindName(line.stat),
                               line.amount);
        case RewardKind::kItem:
            return std::format("{} {} x{}", RewardKindName(line.kind), line.itemClass, line.count);
        default:
            break;
    }
    return "Unknown";
}

// 某个等级在**日志/回显**里的那一句：优先用行里写的 Message，没有就用 DescribeLine。
std::string LineMessage(const RewardLine& line) {
    if (!line.message.empty()) return line.message;
    return DescribeLine(line);
}

// 把若干句拼成一行（用 " | " 分开）。空表返回空串，调用方据此不给消息。
std::string JoinMessages(const std::vector<RewardLine>& lines) {
    std::string out;
    for (const RewardLine& line : lines) {
        const std::string text = LineMessage(line);
        if (text.empty()) continue;
        if (!out.empty()) out += " | ";
        out += text;
    }
    return out;
}

// 该等级的统计句：几件、几种。日志行里带上它，是为了让"这条日志对应哪一行配置"一眼可查。
std::string DescribeBreakdown(const std::vector<RewardLine>& lines) {
    std::string out;
    for (const RewardLine& line : lines) {
        if (!out.empty()) out += ", ";
        out += DescribeLine(line);
    }
    return out;
}

// 当前等级下、这个玩家**还没领**的等级（升序）。所有入口都用它，避免各算一套。
std::vector<int> OutstandingLevels(const std::string& steamId, int level) {
    const auto& cfg = config::Get().battlePass;
    if (!cfg.enable || !cfg.requireClaim) return {};
    const store::StateStore::BattlePassState state = store::Get().GetBattlePass(steamId);
    return MissingLevels(LevelsUpTo(std::clamp(level, 1, std::max(1, config::Get().MaxLevel()))),
                         state.claimed, state.pending);
}

}  // namespace

// --- 解析 --------------------------------------------------------------------

RewardKind ParseRewardKind(const std::string& text) {
    if (text == "StatBonus") return RewardKind::kStatBonus;
    if (text == "Item") return RewardKind::kItem;
    // 2026-09-22 回滚：`AffectionBonus` 不再被认识 —— 亲密度那一整套已经删掉。
    // 老配置里还有这种行时它会落到 kUnknown：**行原样保留、但不生效**，而且
    // config::Sanitize 会因为 IsRewardRowUsable 为假记一条 Warn（不静默丢弃）。
    return RewardKind::kUnknown;
}

StatKind ParseStatKind(const std::string& text) {
    if (text == "DamageMult") return StatKind::kDamageMult;
    if (text == "SpeedMult") return StatKind::kSpeedMult;
    if (text == "Scale") return StatKind::kScale;
    if (text == "MaxDistance") return StatKind::kMaxDistance;
    if (text == "SightRadius") return StatKind::kSightRadius;
    return StatKind::kUnknown;
}

const char* RewardKindName(RewardKind kind) {
    switch (kind) {
        case RewardKind::kStatBonus: return "StatBonus";
        case RewardKind::kItem: return "Item";
        default: break;
    }
    return "Unknown";
}

const char* StatKindName(StatKind kind) {
    switch (kind) {
        case StatKind::kDamageMult: return "DamageMult";
        case StatKind::kSpeedMult: return "SpeedMult";
        case StatKind::kScale: return "Scale";
        case StatKind::kMaxDistance: return "MaxDistance";
        case StatKind::kSightRadius: return "SightRadius";
        default: break;
    }
    return "Unknown";
}

bool IsRewardRowUsable(const config::BattlePassReward& reward) {
    switch (ParseRewardKind(reward.type)) {
        case RewardKind::kStatBonus:
            // Stat 必须认识、Amount 必须是有限数。0 是合法的（等于没加成），
            // 负数是合法的（面板允许 Scale 到 -0.9，那是"变小"）。
            return ParseStatKind(reward.stat) != StatKind::kUnknown && IsFinite(reward.amount);
        case RewardKind::kItem:
            // 类名必须非空、Count 必须 >= 1。类名对不对**不在这里判** —— 那是游戏数据，
            // 只有运行时才知道（生成那一侧会在失败时记 Warn 并跳过）。
            return !reward.itemClass.empty() && reward.count >= 1;
        default:
            // 不认识的种类：保留这一行、但不生效。调用方（config::Sanitize）会记一条 Warn。
            break;
    }
    return false;
}

// --- 属性加成 ----------------------------------------------------------------

double AccumulatedBonus(StatKind stat, int level, const std::vector<config::BattlePassReward>& rewards) {
    if (stat == StatKind::kUnknown || level < 1) return 0.0;

    double total = 0.0;
    for (const config::BattlePassReward& reward : rewards) {
        // "该等级及更高等级"：只累加 <= level 的那些行。
        if (reward.level > level) continue;
        if (!IsRewardRowUsable(reward)) continue;
        if (ParseRewardKind(reward.type) != RewardKind::kStatBonus) continue;
        if (ParseStatKind(reward.stat) != stat) continue;
        total += reward.amount;
    }
    return IsFinite(total) ? total : 0.0;
}

bool StatBonuses::Any() const {
    return damageMult != 0.0 || speedMult != 0.0 || scale != 0.0 || maxDistance != 0.0 ||
           sightRadius != 0.0;
}

StatBonuses BonusesForLevel(int level, const std::vector<config::BattlePassReward>& rewards) {
    StatBonuses out;
    if (level < 1) return out;
    out.damageMult = AccumulatedBonus(StatKind::kDamageMult, level, rewards);
    out.speedMult = AccumulatedBonus(StatKind::kSpeedMult, level, rewards);
    out.scale = AccumulatedBonus(StatKind::kScale, level, rewards);
    out.maxDistance = AccumulatedBonus(StatKind::kMaxDistance, level, rewards);
    out.sightRadius = AccumulatedBonus(StatKind::kSightRadius, level, rewards);
    return out;
}

// --- 选行 --------------------------------------------------------------------

std::vector<RewardLine> RewardsForLevel(int level, const std::vector<config::BattlePassReward>& rewards) {
    std::vector<RewardLine> out;
    if (level < 1) return out;

    for (const config::BattlePassReward& reward : rewards) {
        if (reward.level != level) continue;
        if (!IsRewardRowUsable(reward)) continue;

        RewardLine line;
        line.kind = ParseRewardKind(reward.type);
        line.stat = ParseStatKind(reward.stat);
        line.amount = reward.amount;
        line.itemClass = reward.itemClass;
        line.count = reward.count;
        line.message = reward.message;
        out.push_back(std::move(line));
    }
    return out;
}

bool ShouldQueueLevel(int level, const std::vector<config::BattlePassReward>& rewards) {
    for (const RewardLine& line : RewardsForLevel(level, rewards)) {
        // StatBonus 不算：它升级即生效，领不出来任何东西。把它记进队列只会给玩家留一条
        // 永远领不到东西的待领取记录。回滚之后只剩 Item 这一种"要领"的东西。
        if (line.kind == RewardKind::kItem) return true;
    }
    return false;
}

std::vector<int> PendingAfterLevel(int level, int maxLevel, bool requireClaim,
                                   const std::vector<int>& claimed, const std::vector<int>& pending,
                                   const std::vector<config::BattlePassReward>& rewards) {
    std::vector<int> merged = NormalizeLevels(pending);
    if (!requireClaim) return merged;

    const int ceiling = std::max(1, maxLevel);
    for (const int candidate : LevelsUpTo(level)) {
        if (candidate > ceiling) break;
        if (!ShouldQueueLevel(candidate, rewards)) continue;
        if (Contains(claimed, candidate)) continue;   // 已经发过了，不再排队
        if (Contains(merged, candidate)) continue;    // 已经在队列里
        merged.push_back(candidate);
    }
    return NormalizeLevels(std::move(merged));
}

std::vector<int> PendingAfterLogin(int level, int maxLevel, bool requireClaim,
                                   const std::vector<int>& claimed, const std::vector<int>& pending,
                                   const std::vector<config::BattlePassReward>& rewards) {
    // 与升级那条路**同一个差集规则**，刻意合成一个实现：两条路各写一遍迟早会漂开，
    // 而漂开的那一天表现为"升级记了、登录又记一次"（重复发放）或者"升级记了、登录抹掉"。
    return PendingAfterLevel(level, maxLevel, requireClaim, claimed, pending, rewards);
}

std::vector<int> ClaimableLevels(const std::vector<int>& pending, const std::vector<int>& claimed) {
    // 排过队、而且还没发过的那些。claimed 里已经有的（万一两条记录不一致）不再出现 ——
    // 不一致时宁可少发一次，也绝不重复发。
    std::vector<int> out;
    for (const int level : NormalizeLevels(pending)) {
        if (Contains(claimed, level)) continue;
        out.push_back(level);
    }
    return out;
}

std::vector<int> NormalizeLevels(std::vector<int> levels) {
    std::erase_if(levels, [](int level) { return level < 1; });
    std::sort(levels.begin(), levels.end());
    levels.erase(std::unique(levels.begin(), levels.end()), levels.end());
    return levels;
}

// --- 引擎侧 ------------------------------------------------------------------

bool GrantPendingLevel(const game::PlayerRef& player, int level,
                       const std::vector<config::BattlePassReward>& rewards) {
    const std::vector<RewardLine> lines = RewardsForLevel(level, rewards);
    if (lines.empty()) return true;  // 没有行 = 没什么可失败

    bool allApplied = true;
    for (const RewardLine& line : lines) {
        switch (line.kind) {
            case RewardKind::kStatBonus:
                // 属性加成是等级自身的属性，升级那一刻就已经由 stat 查表带上了
                // （pet_levels.cpp 里的 ScaleForLevel / DamageMultForLevel / SpeedMultiplierForLevel
                //  和 mode::EffectiveTuning 都加了 AccumulatedBonus）。
                // 这里**故意不做任何事** —— 在这里再叠加一次就是双倍加成。
                break;

            case RewardKind::kItem: {
                // 走转交（SpawnBattlePassItem -> game::SpawnItemOnGround）：那边是 mod 已有的、
                // 防复制的那条生成路径，见 battle_pass.h 里那段说明。
                const int spawned = SpawnBattlePassItem(player, line.itemClass, line.count, "BattlePass");
                if (spawned != line.count) {
                    // 类没加载 / 生成失败：记一条 Warn 并**跳过这一行**（Warn 由生成那一侧打，
                    // 带上实际生成了几件）。升级本身绝不能因为一个错类名失败，而"发出去一半"
                    // 也不该让整个等级留在待领取里反复重试（类名写错是永久的，那会变成每次
                    // 领取都刷一条 Warn）。
                    allApplied = false;
                }
                break;
            }

            default:
                break;
        }
    }
    return allApplied;
}

std::string GrantForLevel(const game::PlayerRef& player, int level, bool requireClaim) {
    const auto& cfg = config::Get().battlePass;
    if (!cfg.enable || player.steamId.empty()) return {};
    if (level < 1) return {};

    const store::StateStore::BattlePassState before = store::Get().GetBattlePass(player.steamId);
    if (Contains(before.claimed, level)) return {};  // 这一级发过了（重复升级 / 重连）

    // 待领取那条路：升级只记一条，玩家用 #宠物领取 领。
    const std::vector<int> pending =
        PendingAfterLevel(level, config::Get().MaxLevel(), requireClaim, before.claimed,
                          before.pending, cfg.rewards);
    if (requireClaim) {
        if (!Contains(pending, level)) {
            // 这一级没有需要领取的行（或者只有 StatBonus）—— 什么都不用做：
            // StatBonus 已经在等级属性里生效了。
            return {};
        }
        // **先写状态、再告诉玩家**：反过来会出现"玩家看到了、状态里没有"，
        // 而那样他下一次领取时这一级就没了。此刻还没有生成任何物品，所以没有复制风险。
        store::Get().SetBattlePass(player.steamId, before.claimed, pending);
        store::Flush();

        const std::string summary = DescribeBreakdown(RewardsForLevel(level, cfg.rewards));
        log::Info("BattlePass: {} level {} -> queued for claim ({}); claim with #宠物领取", player.steamId,
                  level, summary.empty() ? "no reward rows" : summary);
        return std::format("『宠物system』:{} 级通行证奖励待领取({}),输入 #宠物领取 领取。", level, summary);
    }

    // 自动发放那条路。**顺序是刻意的**：先发、后记 claimed ——
    // 反过来的话，进程在"记了、还没发"之间崩掉就是永久少发一次。
    const bool applied = GrantPendingLevel(player, level, cfg.rewards);
    if (!applied) {
        // 有行没发成（多半是类名写错、或者类没加载）。这一级仍然记进 claimed，不留在待领取里
        // 反复重试：类名写错是永久的，反复重试只会每次领取刷一条 Warn，而且"发了一半"
        // 也无法回滚。上面那些 Warn 就是运营看到它的地方。
        log::Warn("BattlePass: {} level {} was granted with rows that could not be applied; the level is "
                  "closed so it will not be retried",
                  player.steamId, level);
    }
    std::vector<int> claimed = before.claimed;
    claimed.push_back(level);
    store::Get().SetBattlePass(player.steamId, claimed, pending);
    store::Flush();

    const std::string summary = DescribeBreakdown(RewardsForLevel(level, cfg.rewards));
    log::Info("BattlePass: {} level {} -> granted {}", player.steamId, level,
              summary.empty() ? "no reward rows" : summary);
    if (summary.empty()) return {};
    return std::format("『宠物system』:{} 级通行证奖励:{}。", level, summary);
}

std::string ClaimPending(const game::PlayerRef& player) {
    const auto& cfg = config::Get().battlePass;
    if (player.steamId.empty()) return "无法识别你的身份。";
    if (!cfg.enable) return "『宠物system』:通行证功能已被管理员关闭。";
    if (!cfg.requireClaim) {
        // RequireClaim=false 时奖励在升级那一刻就发了。这里明确说出来，而不是回一句
        // "没有待领取"—— 后者会让运营以为奖励丢了。
        return "『宠物system』:本服通行证奖励在升级时自动发放,没有需要领取的东西。";
    }

    store::PetRecord record;
    if (!store::Get().TryGet(player.steamId, record) || !record.owned) {
        return "『宠物system』:你还没有宠物。";
    }

    const store::StateStore::BattlePassState before = store::Get().GetBattlePass(player.steamId);
    const std::vector<int> claimable = ClaimableLevels(before.pending, before.claimed);
    if (claimable.empty()) return "『宠物system』:你没有待领取的通行证奖励。";

    std::vector<int> claimed = before.claimed;
    std::vector<int> stillPending = before.pending;
    std::string granted;
    int grantedLevels = 0;

    for (const int level : claimable) {
        const bool applied = GrantPendingLevel(player, level, cfg.rewards);
        // 无论发成没发成，这一级都从待领取里拿走：见 GrantForLevel 里同一条理由
        // （类名写错是永久的，留在队列里只会让每次领取都刷一条 Warn）。
        claimed.push_back(level);
        std::erase(stillPending, level);
        if (!applied) {
            log::Warn("BattlePass: {} level {} claim had rows that could not be applied; the level is closed "
                      "anyway (see the Warns above for which row)",
                      player.steamId, level);
        }
        const std::string summary = DescribeBreakdown(RewardsForLevel(level, cfg.rewards));
        log::Info("BattlePass: {} level {} -> claimed {}", player.steamId, level,
                  summary.empty() ? "no reward rows" : summary);
        if (!summary.empty()) {
            if (!granted.empty()) granted += " | ";
            granted += std::format("{} 级:{}", level, summary);
        }
        ++grantedLevels;
    }

    store::Get().SetBattlePass(player.steamId, claimed, stillPending);
    store::Flush();

    if (granted.empty()) {
        return std::format("『宠物system』:领取了 {} 级的通行证奖励。", grantedLevels);
    }
    return std::format("『宠物system』:已领取 {} 级通行证奖励 —— {}。", grantedLevels, granted);
}

std::string DescribePending(const game::PlayerRef& player) {
    const auto& cfg = config::Get().battlePass;
    if (player.steamId.empty()) return "无法识别你的身份。";
    if (!cfg.enable) return "『宠物system』:通行证功能已被管理员关闭。";

    store::PetRecord record;
    if (!store::Get().TryGet(player.steamId, record) || !record.owned) {
        return "『宠物system』:你还没有宠物。";
    }

    const int level = std::clamp(record.level, 1, std::max(1, config::Get().MaxLevel()));
    // 只读对账：把"1..当前等级 该排队却没记"的等级算出来给玩家看，**不写状态文件**。
    // 真正的补记在登录路径上（ReconcileAtLogin），这里写文件会让一条查询指令产生副作用。
    const store::StateStore::BattlePassState state = store::Get().GetBattlePass(player.steamId);
    std::vector<int> pending = PendingAfterLogin(level, config::Get().MaxLevel(), cfg.requireClaim,
                                                 state.claimed, state.pending, cfg.rewards);
    const std::vector<int> claimable = ClaimableLevels(pending, state.claimed);

    if (!cfg.requireClaim) {
        return std::format("『宠物system』:本服通行证奖励在升级时自动发放(当前 {} 级,已发放 {} 级)。",
                           level, state.claimed.size());
    }
    if (claimable.empty()) {
        return std::format("『宠物system』:当前 {} 级,没有待领取的通行证奖励。", level);
    }

    std::string list;
    for (const int pendingLevel : claimable) {
        const std::string summary = DescribeBreakdown(RewardsForLevel(pendingLevel, cfg.rewards));
        if (!list.empty()) list += " | ";
        list += summary.empty() ? std::format("{} 级", pendingLevel)
                                : std::format("{} 级:{}", pendingLevel, summary);
    }
    return std::format("『宠物system』:待领取 {} 条 —— {}。输入 #宠物领取 领取。", claimable.size(), list);
}

void ReconcileAtLogin(const std::string& steamId, int level) {
    const auto& cfg = config::Get().battlePass;
    if (!cfg.enable || steamId.empty()) return;

    const store::StateStore::BattlePassState state = store::Get().GetBattlePass(steamId);
    // 自动发放那条路上什么都不用补：升级时已经发过了，而"漏掉的等级"没有安全的补发方式
    // （玩家可能已经不在那个等级上）。所以登录对账只补**待领取队列**。
    const std::vector<int> pending = PendingAfterLogin(level, config::Get().MaxLevel(), cfg.requireClaim,
                                                       state.claimed, state.pending, cfg.rewards);
    if (pending == state.pending) return;  // 没变化就不写文件

    store::Get().SetBattlePass(steamId, state.claimed, pending);
    store::Flush();
    for (const int queued : ClaimableLevels(pending, state.claimed)) {
        if (Contains(state.pending, queued)) continue;  // 本来就在队列里，不是这次补的
        log::Info("BattlePass: {} level {} -> queued at login (reached level {}, not recorded yet)",
                  steamId, queued, level);
    }
}

}  // namespace pet::battle_pass
