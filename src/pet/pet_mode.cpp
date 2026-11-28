// 战斗模式：取值换算与脱战判定。见 pet_mode.h 的说明。
//
// 这个文件里没有一处引擎调用，也没有配置的写路径 —— 它只把"模式 + Global 旋钮"
// 算成一组生效值，纯函数，可重复调用，所以能在单元测试里逐条钉住。
#include "pet/pet_mode.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace pet::pet::mode {
namespace {

struct ModeNames {
    const char* internal;
    const char* display;
};

// 索引就是 Mode 的值。加模式时只改这一张表 + config::ModeSettings 的默认值。
constexpr ModeNames kNames[kModeCount] = {
    {"auto", "自动"},
    {"guard", "护卫"},
    {"free", "自由"},
};

// 与命令层同一套 ASCII-only 小写化：std::tolower 在非 "C" locale 下会把 UTF-8
// 的字节当 DBCS 处理并改写它们，那样 "自动" 会变得和自己的字面量不相等。
std::string ToLowerAscii(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x80) c = static_cast<char>(std::tolower(uc));
    }
    return out;
}

std::string TrimAscii(std::string_view text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
                           text[begin] == '\n' || text[begin] == '\0')) {
        ++begin;
    }
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' ||
                           text[end - 1] == '\n' || text[end - 1] == '\0')) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

// 一个模式可以有几个写法。"petmode" 这类英文别名是需求里点名要的；
// 单个字母是给快捷键绑定用的（SCUM 的按键绑定里打不出中文）。
struct Alias {
    const char* text;
    Mode        mode;
};

constexpr Alias kAliases[] = {
    {"自动", Mode::Auto},   {"auto", Mode::Auto},   {"a", Mode::Auto},
    {"护卫", Mode::Guard},  {"guard", Mode::Guard}, {"g", Mode::Guard},   {"defend", Mode::Guard},
    {"自由", Mode::Free},   {"free", Mode::Free},   {"f", Mode::Free},    {"aggressive", Mode::Free},
};

// 护卫模式追上目标的时间上限。
//
// 为什么不是"沿用 Global 的 10 秒"：护卫模式的意义就是"别追远"。目标两秒才重新评分
// 一次（AcquireTarget 的 lastRetargetMs），所以 10 秒 = 最多 5 次重新选中同一个追不上的
// 目标，主人早就不在原地了。4 秒是一个够走到眼前目标的时间，也短到不会把主人丢下。
constexpr double kGuardStaleTargetMs = 4000.0;

// 护卫模式贴人的容忍距离（厘米）。沿用 RunFollow 里那个 400 cm 的常数，
// 但护卫模式按倍率收紧，所以这里把它写成一个具名常量而不是散在算式里。
constexpr double kFollowAcceptance = 400.0;

double SafeMul(double base, double factor) { return base * factor; }

}  // namespace

const char* InternalName(Mode mode) {
    return IsValid(mode) ? kNames[static_cast<int>(mode)].internal : kNames[0].internal;
}

const char* DisplayName(Mode mode) {
    return IsValid(mode) ? kNames[static_cast<int>(mode)].display : kNames[0].display;
}

bool TryParse(std::string_view text, Mode& out) {
    const std::string lowered = ToLowerAscii(TrimAscii(text));
    if (lowered.empty()) return false;

    for (const Alias& alias : kAliases) {
        if (lowered == alias.text) {
            out = alias.mode;
            return true;
        }
    }
    return false;
}

Mode ParseOr(std::string_view text, Mode fallback) {
    Mode parsed = fallback;
    if (TryParse(text, parsed)) return parsed;
    return fallback;
}

const char* DisengageReasonTag(DisengageReason reason) {
    switch (reason) {
        case DisengageReason::TargetTooFarFromOwner: return "target-out-of-guard-range";
        case DisengageReason::Cleared:               return "target-cleared";
        case DisengageReason::None:                  break;
    }
    return "none";
}

ModePolicy ResolvePolicy(Mode mode, const config::GlobalTuning& tuning,
                         const config::ModeSettings& modes) {
    if (!IsValid(mode)) mode = kDefaultMode;

    // config 不认识 pet::pet::mode::Mode（那是本模块的类型），表是按 mode 的整数值索引的。
    const config::ModeTuning& knobs = modes.For(static_cast<int>(mode));

    ModePolicy policy;
    policy.mode = mode;

    // 生效值 = Global 的生效值 x 本模式倍率。
    //
    // 每一项都夹到 Sanitize 允许的同一个区间（见 config.h 里那些 kXxxMin/Max 常量）：
    // 一个 Modes 段里手滑写下的 5 倍视野不能变成"扫全图"（60000 cm 的上限已经比
    // Global.MaxDistance 的最坏情况还远），一个 0.01 倍的攻击距离也不能变成
    // "永远打不到"。夹取的权威在 config，这里只是不让运行时逃离那个区间。
    policy.sightRadius = std::clamp(SafeMul(tuning.sightRadius, knobs.sightRadiusMultiplier),
                                    config::kEffectiveSightRadiusMin,
                                    config::kEffectiveSightRadiusMax);
    policy.recallDistance = std::clamp(SafeMul(tuning.maxDistance, knobs.recallDistanceMultiplier),
                                       config::kEffectiveRecallDistanceMin,
                                       config::kEffectiveRecallDistanceMax);
    policy.attackRangeMultiplier =
        std::clamp(knobs.attackRangeMultiplier, config::kAttackRangeMultiplierMin,
                   config::kAttackRangeMultiplierMax);

    // 脱战距离：0 是**合法值**，含义是"这个模式不做距离脱战"（Auto 就是它）。
    //
    // 所以这里必须先判零再夹 —— 直接 clamp(0.0, 100.0, 30000.0) 会把 Auto 的
    // "不启用"悄悄变成"100 cm 就松手"，那等于让默认模式也带上了这次新增的行为。
    // 单元测试里那条 "自动: 99999 cm -> 仍然不因为模式松手" 就是为了钉住这一点。
    if (knobs.disengageMultiplier > 0.0) {
        policy.disengageDistance = std::clamp(SafeMul(tuning.loseTargetDistance, knobs.disengageMultiplier),
                                              config::kEffectiveDisengageMin,
                                              config::kEffectiveDisengageMax);
    } else {
        policy.disengageDistance = 0.0;
    }

    policy.disengageCooldownMs = std::clamp(knobs.disengageCooldownSeconds, 1, 600) * 1000.0;
    policy.giveUpChaseMs = std::clamp(knobs.giveUpChaseSeconds, 1, 600) * 1000.0;
    policy.stuckSecondsBeforeRecall =
        static_cast<double>(std::clamp(knobs.stuckSecondsBeforeRecall,
                                       config::kStuckSecondsMin, config::kStuckSecondsMax));

    return policy;
}

DisengageReason EvaluateTarget(const ModePolicy& policy, double ownerDistance, bool targetLost) {
    // 目标本来就无效/超距：这一条走的是原有的清目标路径（那里有它自己的日志），
    // 所以这里只报告"本来就要清掉"，不重复打一条脱战行。
    if (targetLost) return DisengageReason::Cleared;
    if (ownerDistance <= 0.0) return DisengageReason::None;  // 没测出来，不判

    // 唯一一条新增的松手条件。它的本意就是护卫模式的"别追出主人的身边"：
    // 目标一旦离主人超过这个圈，宠物就不再跟。Auto 的 disengageDistance 是 0
    // （"不管"），所以这条分支对今天的行为是死的。
    if (policy.disengageDistance > 0.0 && ownerDistance > policy.disengageDistance) {
        return DisengageReason::TargetTooFarFromOwner;
    }
    return DisengageReason::None;
}

bool ShouldReturnToOwner(const ModePolicy& policy, double petToOwnerDistance) {
    if (petToOwnerDistance <= 0.0) return false;
    if (policy.recallDistance <= 0.0) return false;
    return petToOwnerDistance > policy.recallDistance;
}

double ChaseAbandonMs(const ModePolicy& policy, double timeSinceTargetRefreshMs) {
    // 护卫模式：目标久未重新评分就放弃。AcquireTarget 只在"够不着"时才重新评分，
    // 间隔至少 2 秒，所以这一条是"别把主人留在身后"的最后一道保险。
    if (policy.isGuard() && timeSinceTargetRefreshMs >= kGuardStaleTargetMs) {
        return 0.0;
    }
    return std::max(1.0, policy.giveUpChaseMs);
}

double FollowAcceptance(const ModePolicy& policy) {
    if (!policy.isGuard()) return kFollowAcceptance;
    // 护卫模式贴得更紧：0.75 倍 -> 300 cm。再紧会让宠物在主人脚边来回抖
    // （RunFollow 只在超出容忍距离时才下移动指令，抖动来自这个值太小）。
    return kFollowAcceptance * 0.75;
}

}  // namespace pet::pet::mode
