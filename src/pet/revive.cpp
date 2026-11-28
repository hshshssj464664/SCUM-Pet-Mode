// 复活（凤凰针）：纯逻辑实现。见 revive.h 顶部的论证。
#include "pet/revive.h"

#include <algorithm>
#include <ctime>
#include <format>

namespace pet::revive {

const char* StateName(State state) {
    switch (state) {
        case State::Alive: return "活着";
        case State::Dead: return "已死亡";
        case State::Unconscious: return "昏迷";
        case State::Unknown: break;
    }
    return "未知";
}

State Classify(const Observation& observation) {
    // 控制器没了 = 这个人不在这台服务器上了。既不是死也不是活 —— 救不了，也不需要救。
    if (!observation.hasController) return State::Unknown;

    if (!observation.hasPawn) {
        // 控制器在、角色实体不在：SCUM 里这就是"死透了"的样子（死亡会把角色移除）。
        // 这一条放在"读死亡标记"之前，因为死亡之后标记本身也读不到了（对象没了）。
        return State::Dead;
    }

    // 角色还在，而且读到了明确的死亡标记。
    if (observation.deadFlag) return State::Dead;

    // 血量为 0 也是死 —— 有些路径（击倒到流血致死）在 pawn 还站着的瞬间读到 0。
    if (observation.health == 0.0) return State::Dead;

    // 昏着：明确的昏迷标记，或者"血还在但已经不能动"（这里只认明确的标记 ——
    // 血量低不等于昏迷，猜错了就会去救一个站着的人）。
    if (observation.unconsciousFlag) return State::Unconscious;

    // 角色在、没有死亡标记、没有昏迷标记：**活着**。这一条是保守的那一侧：
    // 没有证据说人死了，就不要扣他的凤凰针。
    return State::Alive;
}

bool RescueSucceeded(State before, const Observation& after) {
    // 只有"之前确实是死或昏"才谈得上"救活了"。之前是 Unknown 或 Alive 的话，
    // 这次救援本来就不该执行（调用方 bug），这里一律判失败 —— 不扣东西。
    if (before != State::Dead && before != State::Unconscious) return false;

    // 动作**之后**必须能读出"活着"，而且是有证据的活着（Alive，不是 Unknown）。
    // Unknown 不算成功：读不出来不能当成救活了，那正是"吃掉一个针却没救人"的形状。
    return Classify(after) == State::Alive;
}

int DayKeyFromUnix(int64_t unixSeconds) {
    const std::time_t stamp = static_cast<std::time_t>(unixSeconds);
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &stamp) != 0) return 0;
#else
    if (localtime_r(&stamp, &local) == nullptr) return 0;
#endif
    return (local.tm_year + 1900) * 10000 + (local.tm_mon + 1) * 100 + local.tm_mday;
}

QuotaDecision CheckQuota(int usedToday, int dailyLimit) {
    QuotaDecision out;
    if (dailyLimit <= 0) {
        out.ok = true;
        out.remaining = kUnlimitedRemaining;
        return out;
    }
    const int used = std::max(0, usedToday);
    if (used >= dailyLimit) {
        out.ok = false;
        out.remaining = 0;
        out.message = std::format("今天的复活次数已经用完了({}/{})。明天再来,或者让管理员调高 "
                                  "Revive.DailyLimit。",
                                  used, dailyLimit);
        return out;
    }
    out.ok = true;
    out.remaining = dailyLimit - used;
    return out;
}

const char* PhaseName(Phase phase) {
    switch (phase) {
        case Phase::Wait: return "wait";
        case Phase::Execute: return "execute";
        case Phase::AbortAlive: return "abort-alive";
        case Phase::AbortGone: return "abort-gone";
        case Phase::AbortNoPet: return "abort-no-pet";
        case Phase::AbortNoItem: return "abort-no-item";
    }
    return "?";
}

Phase DecidePhase(const Pending& pending, int64_t nowUnix, State state, bool controllerPresent,
                  bool petPresent, bool itemInHand) {
    // 取消的四条判定**排在"到点没有"之前**：延迟期间情况变了就该立刻停手，
    // 而不是等到点再判断 —— 早一点让玩家知道"这次救不成了"比准时沉默有用。
    if (!controllerPresent) return Phase::AbortGone;
    if (state == State::Alive) return Phase::AbortAlive;
    if (!petPresent) return Phase::AbortNoPet;
    if (!itemInHand) return Phase::AbortNoItem;

    if (nowUnix < pending.dueAtUnix) return Phase::Wait;
    return Phase::Execute;
}

std::string PhaseMessage(Phase phase, const Pending& pending, int itemCount) {
    switch (phase) {
        case Phase::Wait:
            return std::format("救援进行中:{} 秒后宠物会把你拉起来(消耗 {} ×{})。",
                               std::max<int64_t>(0, pending.dueAtUnix - pending.startedAtUnix),
                               pending.itemLabel, itemCount);
        case Phase::Execute:
            return {};
        case Phase::AbortAlive:
            return "你已经活着了,救援取消(没有消耗任何物品)。";
        case Phase::AbortGone:
            return "你断线了,救援取消。";
        case Phase::AbortNoPet:
            return "宠物不在你身边了,救援取消(没有消耗任何物品)。";
        case Phase::AbortNoItem:
            return std::format("你手里已经没有 {} 了,救援取消(没有消耗任何物品)。", pending.itemLabel);
    }
    return "救援状态异常,已取消。";
}

std::string Describe(const std::string& itemLabel, int usedToday, int dailyLimit, int inHand,
                     bool enabled, bool petPresent) {
    if (!enabled) return "复活功能已被管理员关闭。";

    std::string used;
    if (dailyLimit <= 0) {
        used = "今日不限次";
    } else {
        used = std::format("今日已用 {}/{}", std::max(0, usedToday), dailyLimit);
    }

    // 措辞跟着**取针方式**走：2026-09-22 回滚之后针是从主人**手里**拿的，宠物口袋那套已经
    // 删掉了。这句话如果说错（比如还在说"口袋里"），玩家会照着做错的事。
    std::string text = std::format("『宠物复活』消耗 {} · 手里{} · {}", itemLabel,
                                   inHand > 0 ? "拿着" : "没有", used);
    if (inHand <= 0) {
        text += std::format("\n你手里没有 {} —— 复活要**拿着**那根针(拿在手上),死了才救得起来。",
                            itemLabel);
    } else if (!petPresent) {
        text += "\n宠物现在不在场,救援需要它在旁边(除非管理员关掉 Revive.RequirePetAlive)。";
    } else {
        text += "\n输入 #宠物复活 让宠物来救你(只能在死亡/昏迷时用)。";
    }
    return text;
}

}  // namespace pet::revive
