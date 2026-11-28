// 战斗模式（Combat mode）：自动 / 护卫 / 自由。
//
// 需求原文："支持自动、护卫、自由三种战斗模式，按需要切换。"
//
// 这一节刻意只做一件事：把一个模式换算成**现有那几个旋钮的一组取值**。
// 它不新增任何 AI 机制 —— 目标搜索、面向、追击、挥砍、状态机全部还是原来的路，
// 模式只改"打谁"和"能走多远"：
//
//   自动 Auto   今天的行为，一个数都不变（所有倍率 = 1）。它是默认值，
//               所以没设置过模式的玩家不会被这次改动影响。
//   护卫 Guard  防守型：只在主人身边打。目标必须离主人足够近（视野 x0.5 ->
//               6000 cm，超过 Disengage*0.5 = 800 cm 就松手），主人一走远就把
//               宠物收回来（回召半径 x0.6 -> 2100 cm），追不上也很快放弃。
//   自由 Free   进攻型：更大的活动范围（视野 x1.6、攻击距离 x1.5、弃敌距离 x1.4、
//               回召半径 x2.0），但仍保留一条"最终会回去"的链子，不是无限放养。
//
// 为什么不直接写死绝对距离：PetMod.json 的 Global 段是运营实际在调的那张表。
// 模式若写绝对值，就会和 Global 打架（改 SightRadius 对护卫模式毫无作用），
// 所以模式是**倍率**，作用在 Global 的生效值上；倍率本身也全部可在
// PetMod.json 的 Modes 段里改，改完 #重载宠物配置 即生效，不需要重新编译。
//
// 本文件是纯逻辑（不碰引擎、不碰配置单例的写路径），所以三个模式的取值解析、
// 夹取和"该不该脱战"的判定表可以在 tests/test_modes.cpp 里直接跑。
#pragma once

#include <string>
#include <string_view>

#include "core/config.h"

namespace pet::pet::mode {

// 顺序即 PetMod.json 里 Modes 表的顺序，也是命令回显里列出的顺序。
enum class Mode {
    Auto = 0,  // 自动
    Guard,     // 护卫
    Free,      // 自由
    Count,
};

inline constexpr int kModeCount = static_cast<int>(Mode::Count);

// 默认模式。Auto 是这次改动之前的行为，所以它就是"没设置过"的答案。
inline constexpr Mode kDefaultMode = Mode::Auto;

// internalName: 存进状态文件的稳定标识（**不要改**，改了等于把所有人的设置清成默认）。
// displayName:  回显与日志里给玩家看的中文名。
// 日志行 "Mode: <steamid> 自动 -> 护卫" 用的就是 displayName。
const char* InternalName(Mode mode);   // "auto" / "guard" / "free"
const char* DisplayName(Mode mode);    // "自动" / "护卫" / "自由"

// 解析。中英文都认，大小写不敏感，首尾空白忽略（命令层另外还会剥掉 '#'）。
// 不认识的写法返回 false，由调用方决定怎么回话 —— 这里不猜、不静默落到默认值。
bool TryParse(std::string_view text, Mode& out);

// 宽容版：给**已经写进状态文件**的值用。文件里的值可能来自旧版本或者被手改过，
// 认不出来就返回 fallback（读一条坏记录不该让玩家的宠物没有模式）。
Mode ParseOr(std::string_view text, Mode fallback);

// --- "该不该脱战"的判定 ------------------------------------------------------
//
// 为什么单独拎出来：这是三种模式**唯一**新增的决策，其余全是取值换算。
// 判定表做成纯函数，是为了能在这里把所有边界（刚好等于阈值、上一个 tick 还在
// 冷却里、模式没变目标却在两秒后又被重新选中）都用单元测试钉住。
enum class DisengageReason {
    None = 0,
    TargetTooFarFromOwner,  // 目标跑出了本模式容许的护卫范围
    Cleared,                // 目标丢了/超距，本来就要清掉（没有东西可以"松手"）
};

const char* DisengageReasonTag(DisengageReason reason);

// 模式换算出来的**生效值**。Auto 的每一项都等于 Global 的原值。
struct ModePolicy {
    Mode   mode = kDefaultMode;
    double sightRadius = 0.0;          // 目标必须在主人这个半径内（目标搜索的硬边界）
    double disengageDistance = 0.0;    // 目标离主人超过它 -> 松手（0 = 不管，Auto 的取值）
    double recallDistance = 0.0;       // 宠物离主人超过它 -> 拉回身边
    double attackRangeMultiplier = 1.0;
    double giveUpChaseMs = 10000.0;    // 追不上多久算"追不上"
    double stuckSecondsBeforeRecall = 8.0;
    double disengageCooldownMs = 30000.0;  // 同一次脱战日志的节流窗口

    // 只影响日志措辞（"over the guard leash"/"hanging back"）。
    [[nodiscard]] bool isGuard() const { return mode == Mode::Guard; }
};

// 把配置解析成生效值。`tuning` 是 Global 段的生效值，
// `modes` 是 Modes 段（每个模式一组倍率，全部已 Sanitize 过）。
ModePolicy ResolvePolicy(Mode mode, const config::GlobalTuning& tuning, const config::ModeSettings& modes);

// --- 判定函数 ---------------------------------------------------------------
//
// 距离单位统一是厘米，时间单位统一是毫秒，与引擎里的写法一致，调用方不用换算。

// 目标该不该松手。ownerDistance = 目标到主人的距离；
// petToOwnerDistance = 宠物到主人的距离（<=0 表示本 tick 没测出来，当作"不知道"，不判）。
// targetLost = 目标已经被判为无效/超距。距离 <= 0 表示"没测出来"。
DisengageReason EvaluateTarget(const ModePolicy& policy, double ownerDistance, bool targetLost);

// 宠物自己被带远了，该回去。
bool ShouldReturnToOwner(const ModePolicy& policy, double petToOwnerDistance);

// 追不上多久算追不上。护卫模式另外有一条更短的硬上限：目标久未更新就放弃，
// 否则它会在"重新评分 -> 还是选同一个 -> 再追 10 秒"里把主人丢在身后。
// 返回值 <= 0 表示"立刻放弃"。
double ChaseAbandonMs(const ModePolicy& policy, double timeSinceTargetRefreshMs);

// RunFollow 的贴人容忍距离（厘米）：护卫模式贴得更紧。
double FollowAcceptance(const ModePolicy& policy);

[[nodiscard]] inline bool IsValid(Mode mode) {
    const int value = static_cast<int>(mode);
    return value >= 0 && value < kModeCount;
}

}  // namespace pet::pet::mode
