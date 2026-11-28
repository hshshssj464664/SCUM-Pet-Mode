// 复活（凤凰针）的判定测试。
//
// 这一份测的全是**会算错**的地方，而它们一行引擎代码都不需要：
//
//   * 状态判据：死 / 昏 / 活 / 未知四态怎么分。分错的代价是不对称的 —— 把"活"判成
//     "死"会扣掉一个凤凰针（不可逆），把"死"判成"活"只是救不了（可重试）。
//   * "救活了没有"的判据：Unknown **不算**活。这是整条路上最关键的一条断言：
//     它是"吃掉一个针却没救人"的守门人。
//   * 每日额度的日界与剩余次数。
//   * 延迟期间情况变了该走哪条取消分支（取消 = 一个针都不扣）。
//
// 引擎那一半（真的去调游戏函数）在这台机器上无法证明 —— 那部分只能靠真机日志，
// 见 docs 里的"未验证"一节。
#include <cstdio>
#include <string>

#include "pet/revive.h"

namespace {

int g_failures = 0;

void Check(bool condition, const char* what) {
    if (condition) {
        std::printf("  [PASS] %s\n", what);
    } else {
        std::printf("  [FAIL] %s\n", what);
        ++g_failures;
    }
}

using pet::revive::Classify;
using pet::revive::Observation;
using pet::revive::State;

Observation Alive() {
    Observation o;
    o.hasController = true;
    o.hasPawn = true;
    return o;
}

Observation DeadNoPawn() {
    Observation o;
    o.hasController = true;
    o.hasPawn = false;
    return o;
}

Observation DeadFlag() {
    Observation o = Alive();
    o.deadFlag = true;
    return o;
}

Observation KnockedOut() {
    Observation o = Alive();
    o.unconsciousFlag = true;
    return o;
}

// --- 1. 状态判据 -------------------------------------------------------------
void TestClassify() {
    std::printf("\n[1] 状态判据：四态怎么分\n");

    Check(Classify(Alive()) == State::Alive, "a pawn with no death/unconscious flag is ALIVE");
    Check(Classify(DeadNoPawn()) == State::Dead,
          "controller present but no pawn is DEAD -- that is what a destroyed character looks like");
    Check(Classify(DeadFlag()) == State::Dead, "an explicit death flag is DEAD");
    Check(Classify(KnockedOut()) == State::Unconscious, "an unconscious flag (with a live pawn) is UNCONSCIOUS");

    Observation zeroHealth = Alive();
    zeroHealth.health = 0.0;
    Check(Classify(zeroHealth) == State::Dead, "health 0 is DEAD even without a flag");

    Observation lowHealth = Alive();
    lowHealth.health = 0.05;
    Check(Classify(lowHealth) == State::Alive,
          "low health is NOT unconscious -- guessing here would send a rescue at a standing player");

    Observation noController;
    Check(Classify(noController) == State::Unknown,
          "no controller is UNKNOWN, not DEAD (they may simply be offline -- nothing to rescue)");

    Observation deadAndUnconscious = DeadFlag();
    deadAndUnconscious.unconsciousFlag = true;
    Check(Classify(deadAndUnconscious) == State::Dead,
          "a death flag wins over an unconscious flag (a corpse carries symptoms too)");

    Observation unknownHealth = Alive();
    unknownHealth.health = -1.0;
    Check(Classify(unknownHealth) == State::Alive,
          "unreadable health does not make someone dead -- the absence of evidence is not evidence of death");
}

// --- 2. "救活了没有" 的判据 ---------------------------------------------------
void TestRescueSucceeded() {
    std::printf("\n[2] 验证：什么叫『救活了』\n");

    Check(pet::revive::RescueSucceeded(State::Dead, Alive()),
          "dead before + alive after = the rescue succeeded");
    Check(pet::revive::RescueSucceeded(State::Unconscious, Alive()),
          "unconscious before + alive after = the rescue succeeded");

    // **整条路上最关键的一条。** 读不出来不能当成救活了 —— 那会扣掉一个针却没救人。
    Observation unknown;
    Check(!pet::revive::RescueSucceeded(State::Dead, unknown),
          "dead before + UNREADABLE after = FAILURE (an item must never be consumed on an unknown outcome)");
    Check(!pet::revive::RescueSucceeded(State::Dead, DeadNoPawn()),
          "still dead after the attempt = FAILURE, nothing is consumed");
    Check(!pet::revive::RescueSucceeded(State::Dead, KnockedOut()),
          "still unconscious after the attempt = FAILURE (half a rescue is not a rescue)");
    Check(!pet::revive::RescueSucceeded(State::Dead, DeadFlag()),
          "still flagged dead after the attempt = FAILURE");

    // 调用方 bug（对着一个活着的人发起救援）也必须判失败 —— 绝不能顺手扣一个针。
    Check(!pet::revive::RescueSucceeded(State::Alive, Alive()),
          "'reviving' someone who was already alive is not a success -- it must not consume anything");
    Check(!pet::revive::RescueSucceeded(State::Unknown, Alive()),
          "a rescue that started from an unknown state is not counted as a success either");
}

// --- 3. 每日额度 -------------------------------------------------------------
void TestQuota() {
    std::printf("\n[3] 每日额度\n");

    const auto first = pet::revive::CheckQuota(0, 1);
    Check(first.ok && first.remaining == 1, "0 used of a limit of 1 leaves 1");

    const auto spent = pet::revive::CheckQuota(1, 1);
    Check(!spent.ok && spent.remaining == 0, "1 used of a limit of 1 is refused");
    Check(spent.message.find("明天") != std::string::npos, "the refusal says when it resets");

    const auto roomy = pet::revive::CheckQuota(2, 5);
    Check(roomy.ok && roomy.remaining == 3, "2 used of 5 leaves 3");

    const auto unlimited = pet::revive::CheckQuota(9999, 0);
    Check(unlimited.ok && unlimited.remaining == pet::revive::kUnlimitedRemaining,
          "a limit of 0 means unlimited, and the reply says so instead of printing INT_MAX");

    const auto negative = pet::revive::CheckQuota(-5, 3);
    Check(negative.ok && negative.remaining == 3, "a negative used-count is treated as 0, never as a credit");

    // 日界：必须是**本地时间**的 YYYYMMDD，与亲密度那条路同一套（否则半夜会有一个数字跳、
    // 另一个不跳）。这里断言的是形状与单调性，不写死某一天 —— 测试不该依赖跑它的那天。
    const int64_t base = 1789000000;  // 2026-09 附近的某一刻
    const int today = pet::revive::DayKeyFromUnix(base);
    Check(today > 20000101 && today < 21000101, "the day key is a sane YYYYMMDD");
    Check(pet::revive::DayKeyFromUnix(base + 60) == today, "a minute later is the same day");
    Check(pet::revive::DayKeyFromUnix(base + 3 * 24 * 3600) != today, "three days later is not the same day");
}

// --- 4. 延迟期间的分支 -------------------------------------------------------
void TestPhases() {
    std::printf("\n[4] 延迟期间：该等、该救、还是该取消\n");

    pet::revive::Pending pending;
    pending.steamId = "76561198000000000";
    pending.startedAtUnix = 1000;
    pending.dueAtUnix = 1005;
    pending.dayKey = 20260921;
    pending.itemClass = "/Game/X/BP_Needle.BP_Needle_C";
    pending.itemLabel = "BP_Needle_C";

    using pet::revive::Phase;
    Check(pet::revive::DecidePhase(pending, 1002, State::Dead, true, true, true) == Phase::Wait,
          "before the delay expires we wait");
    Check(pet::revive::DecidePhase(pending, 1005, State::Dead, true, true, true) == Phase::Execute,
          "at the due second we execute");
    Check(pet::revive::DecidePhase(pending, 1009, State::Dead, true, true, true) == Phase::Execute,
          "past the due second we still execute (a late tick must not silently drop the rescue)");

    // 取消的四条。**每一条都意味着一个针都不扣** —— 这是它们存在的全部理由。
    Check(pet::revive::DecidePhase(pending, 1002, State::Alive, true, true, true) == Phase::AbortAlive,
          "if he is already alive we abort (someone else got there first; nothing is consumed)");
    Check(pet::revive::DecidePhase(pending, 1009, State::Alive, true, true, true) == Phase::AbortAlive,
          "and that check runs even after the deadline -- being alive always wins");
    Check(pet::revive::DecidePhase(pending, 1002, State::Dead, false, true, true) == Phase::AbortGone,
          "if he disconnected we abort (and abort BEFORE the deadline, so he is told early if he returns)");
    Check(pet::revive::DecidePhase(pending, 1002, State::Dead, true, false, true) == Phase::AbortNoPet,
          "if the pet is gone we abort (Revive.RequirePetAlive)");
    Check(pet::revive::DecidePhase(pending, 1002, State::Dead, true, true, false) == Phase::AbortNoItem,
          "if the needle is no longer in his hand we abort -- never take what is not there");

    // 取消的理由必须说人话：玩家看到的这句话要能回答"为什么没救成"。
    Check(pet::revive::PhaseMessage(Phase::AbortNoItem, pending, 1).find("没有消耗") != std::string::npos,
          "the 'no item' cancellation says explicitly that nothing was consumed");
    Check(pet::revive::PhaseMessage(Phase::AbortAlive, pending, 1).find("没有消耗") != std::string::npos,
          "the 'already alive' cancellation says so too");
    Check(pet::revive::PhaseMessage(Phase::AbortNoPet, pending, 1).find("宠物") != std::string::npos,
          "the 'no pet' cancellation names the reason");
    Check(pet::revive::PhaseMessage(Phase::Execute, pending, 1).empty(),
          "Execute has no player-facing message (the outcome message comes later)");
}

// --- 5. 回显 -----------------------------------------------------------------
void TestDescribe() {
    std::printf("\n[5] 回显：玩家要看得懂下一步\n");

    const std::string withStock = pet::revive::Describe("BP_Needle_C", 0, 1, 2, true, true);
    Check(withStock.find("#宠物复活") != std::string::npos, "with stock it tells the player the command to type");
    Check(withStock.find("0/1") != std::string::npos, "the daily usage is shown as used/limit");

    const std::string noStock = pet::revive::Describe("BP_Needle_C", 0, 1, 0, true, true);
    Check(noStock.find("手里") != std::string::npos,
          "with nothing in hand it says the needle must be HELD (the pocket is gone)");

    const std::string noPet = pet::revive::Describe("BP_Needle_C", 0, 1, 3, true, false);
    Check(noPet.find("不在场") != std::string::npos, "with the pet away it says the pet has to be there");

    const std::string off = pet::revive::Describe("BP_Needle_C", 0, 1, 3, false, true);
    Check(off.find("关闭") != std::string::npos, "with the feature off it says so");

    const std::string unlimited = pet::revive::Describe("BP_Needle_C", 7, 0, 3, true, true);
    Check(unlimited.find("不限次") != std::string::npos, "an unlimited daily limit reads as 不限次, not 7/0");
}

}  // namespace

int main() {
    std::printf("=== 复活（凤凰针）判定测试 ===\n");
    TestClassify();
    TestRescueSucceeded();
    TestQuota();
    TestPhases();
    TestDescribe();

    if (g_failures == 0) {
        std::printf("\n=== ALL TESTS PASSED (0 failures) ===\n");
        return 0;
    }
    std::printf("\n=== TESTS FAILED (%d failures) ===\n", g_failures);
    return 1;
}
