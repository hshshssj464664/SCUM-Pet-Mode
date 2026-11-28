// 复活（凤凰针）：宠物把死掉的主人拉起来。
//
// ===========================================================================
// 为什么这个文件长这样（先说结论，再说为什么）
// ===========================================================================
//
// 需求：主人死的时候（宠物还活着），敲一条指令，延迟若干秒之后被拉起来，并从他**手里**
// 拿走那根凤凰针（2026-09-22 回滚：原来是"从宠物口袋里扣"，口袋/上交那整套已经删掉了）；
// 手里没有就明确失败、什么都不扣；每天每个玩家有次数上限，回复里报
// 已用/剩余；**官方那一条路在这个 build 上不存在**（早先的探测在全 log 里搜
// Revive|Respawn|Conscious 只命中一个 NetClient 通知 Admin_Client_SendRespawnTimes ——
// 服务器发给客户端的，不是服务器端的复活动作），所以要么找到可用的路，要么自己造，
// 要么明确报告"没有安全路径"。最后一条硬约束是：**复活没成功就绝不扣物品**。
//
// 因此这里的结构是"**先验证、后取针**"，而不是"先取针、再复活"：
//
//   1. 意图落盘（`RescueUsedToday` 的账**不**在这一步动；额度只在成功之后才记），
//   2. 延迟 N 秒（配置），期间每个 tick 复查"主人还死着吗、宠物还在吗、针还在手里吗"，
//   3. 执行复活动作（引擎那半：一串按优先级排列的候选函数，见 revive.cpp），
//   4. **验证**：主人现在是不是真的活了（同一个判据函数，前后各跑一次），
//   5. 只有第 4 步为真，才从手里拿走那根针 + 记一次额度 + 落盘。
//
// 第 4 步失败时不扣任何东西，并把"试过哪几个函数、各自返回什么"写进日志 —— 那正是
// "报告阻塞而不是报告成功"所需要的那份证据。
//
// 这个文件刻意**不含任何 UE4 头文件**：判据、状态机、额度、回显全部是纯逻辑，测试能直接
// 覆盖（见 tests/test_revive.cpp）。真正碰引擎的那一半在 revive_exec.cpp。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pet::revive {

// ---------------------------------------------------------------------------
// 主人此刻是死是活 —— 判据
// ---------------------------------------------------------------------------
// 复活这条路唯一需要知道的事实。四个取值不是"更细的粒度"，而是四种**下一步不一样**的
// 情况，所以它们必须分开：
enum class State {
    Unknown = 0,    // 读不出来（没有 pawn、没有控制器、状态读不到）—— 既不算活也不算死
    Alive,          // 站着、有 pawn、没死 —— 复活**不该**执行
    Dead,           // 死了（pawn 已经没了，或者明确读到了死亡标记）—— 这才是复活的目标
    Unconscious,    // 昏着（pawn 还在，但处于昏迷/击倒状态）—— 这是最容易救的一种，
                    // 也是"宠物来救主人"最现实的形态
};

const char* StateName(State state);

// 引擎侧读到的原始事实。**全部是值**，没有指针 —— 这样判据本身可以被测试完整覆盖，
// 而"怎么读到这些值"（反射、属性名、函数名）留在 revive.cpp。
//
// 每一个字段都写清"不知道"是什么样子：读不到就传默认值，判据会退到 Unknown，而不是
// 猜一个"活"或"死"。
struct Observation {
    bool hasController = false;  // 控制器还在（玩家还连着）
    bool hasPawn = false;        // 角色实体还在世界里
    // 明确读到"已经死了"（例如 bIsDead / IsDead / Health<=0 这一类读到了）。
    bool deadFlag = false;
    // 明确读到"昏着"（例如 bIsUnconscious / 身上挂着 Unconsciousness 症状）。
    bool unconsciousFlag = false;
    // 读到的生命值（0..1 或绝对值都行，只看"是不是 0"）。< 0 = 读不到。
    double health = -1.0;
};

// 判据。顺序有讲究：
//   * pawn 不在了 —— 这是"死透了"最常见的样子（SCUM 死亡时角色实体被移除）。控制器还在
//     而 pawn 没了，就是 Dead。控制器也没了（掉线）不算 Dead：那救不了，也不需要救。
//   * pawn 在，但读到了死亡标记 —— Dead。
//   * pawn 在，读到了昏迷标记（或者血量为 0）—— Unconscious。
//   * pawn 在，什么都没读到 —— **Alive**（保守：宁可说"他活着，不用救"，也不能在没证据的
//     情况下声称他死了然后扣掉一个凤凰针）。
State Classify(const Observation& observation);

// 复活成功的判据：**不是**"函数返回了 true"，而是"状态从死/昏变成了活"。这是"先验证后扣除"
// 里那一步验证的全部内容。`after` 必须是动作**之后**重新读到的观察值。
//
// 注意 Unknown 不算成功：读不出来不能当成救活了 —— 那正是"吃掉一个针却没救人"的形状。
bool RescueSucceeded(State before, const Observation& after);

// ---------------------------------------------------------------------------
// 每日额度
// ---------------------------------------------------------------------------
// 日界。用服务器**本地时间**的 YYYYMMDD，与亲密度那条路（AffectionDay）完全同一套做法：
// 两个"每天"要是用了不同的时区，运营会看到一个数字在半夜跳、另一个不跳。
int DayKeyFromUnix(int64_t unixSeconds);

// 额度判定。`usedToday` 传的是"**已经**用掉的次数"（调用方先按 dayKey 取过），
// `dailyLimit` <= 0 = 不限次。
struct QuotaDecision {
    bool ok = false;
    int  remaining = 0;      // 还剩几次（不限次时给一个很大的数，回显用）
    std::string message;     // ok 为真时是空串
};

QuotaDecision CheckQuota(int usedToday, int dailyLimit);

// 不限次时 remaining 回显用的值。用一个足够大的数而不是 INT_MAX：回显里写"还剩 2147483647 次"
// 很蠢，而 999 一眼就知道是"不限"。
inline constexpr int kUnlimitedRemaining = 999;

// ---------------------------------------------------------------------------
// 待执行的救援
// ---------------------------------------------------------------------------
// 一次救援的全部状态。**只有本进程内存里有它**是刻意的：延迟只有几秒，跨重启保留一个
// "正在救援"没有任何意义（重启之后那个玩家多半已经不在线了），而留着它会多一条
// "重启后该不该扣针"的模糊状态 —— 模糊状态正是要避免的东西。
//
// 额度在状态文件里、针在主人在线时的**手里**，所以重启最坏的结果是"这次救援没做完"，
// 而不是"拿走了一个针却没人活"或"白救一次不记账"。
struct Pending {
    std::string steamId;
    int         startedAtUnix = 0;
    int         dueAtUnix = 0;         // 到点才执行
    int         dayKey = 0;            // 开始时的那一天（跨零点时按**开始**那天记账）
    std::string itemClass;             // 要从手里拿走的那一种（解析后的完整路径）
    std::string itemLabel;
    bool        announced = false;
};

// 该不该现在动手。`state` 是**此刻**重新读到的状态：延迟期间主人可能已经被人救起来了
// （那就什么都不做、也不扣东西），也可能已经彻底断线。
enum class Phase {
    Wait = 0,      // 还没到点，继续等
    Execute,       // 到点了，去救
    AbortAlive,    // 他已经活了 —— 取消，什么都不扣
    AbortGone,     // 他断线了（没有控制器）—— 取消
    AbortNoPet,    // 宠物不在场了（RequirePetAlive）—— 取消
    AbortNoItem,   // 他手里已经没有那一种了 —— 取消
};

const char* PhaseName(Phase phase);

Phase DecidePhase(const Pending& pending, int64_t nowUnix, State state, bool controllerPresent,
                  bool petPresent, bool itemInHand);

// 每个 Phase 给玩家的一句话。取消的四种各有各的说法 —— "为什么没救成"比"没救成"有用得多。
std::string PhaseMessage(Phase phase, const Pending& pending, int itemCount);

// ---------------------------------------------------------------------------
// 回显
// ---------------------------------------------------------------------------
// `#宠物复活` 不带参数时的回显（也是配额用完/手里没针时的说明）。放在纯逻辑里，
// 测试能直接断言"数字和下一步都对"。`inHand` = 他手里现在有没有那根针（0/1）。
std::string Describe(const std::string& itemLabel, int usedToday, int dailyLimit, int inHand,
                     bool enabled, bool petPresent);

}  // namespace pet::revive
