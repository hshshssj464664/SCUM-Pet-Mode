// 复活（凤凰针）：引擎那一半的实现。见 revive_exec.h 顶部的五条纪律。
#include "pet/revive_exec.h"

#include <algorithm>
#include <string_view>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "game/actor.h"
#include "game/hooks.h"
#include "game/player_item.h"   // 取针：HandHoldsItemMatching（只读）/ ConsumeHeldItem（支付）
#include "pet/pet.h"
#include "ue4/object_array.h"
#include "ue4/reflection.h"
#include "ue4/ue_types.h"

namespace pet::revive {
namespace {

// --- 只读判据：一组零参 getter ------------------------------------------------
//
// 为什么是"一组"而不是一个名字。属性名/函数名**不可能**在这一侧被证明：我看不到运行时，
// 而 pak 里的 Blueprint 不导出函数名。所以这里列出**所有可能的名字**，逐个问引擎存不存在，
// 存在的才调用。多问几个是安全的（FindFunctionOnObject 对一个不存在的名字只返回空），
// 少问一个才会让判据退回 Unknown 然后拒绝救人。
//
// 命中与否每次都写进 evidence，所以"为什么判成 Unknown"永远能从日志里读出来。
struct BoolProbe {
    const char* object = "pawn";  // "pawn" 或 "controller"
    const char* name = nullptr;
    bool        expect = true;    // 真值表示"这个 probe 说的是'死了/昏了'"
};

const BoolProbe kDeadProbes[] = {
    {"pawn", "IsDead", true},
    {"pawn", "isDead", true},
    {"pawn", "IsDeadOrDying", true},
    {"pawn", "IsAlive", false},          // 反向：IsAlive()==false 也是死了
    {"controller", "IsDead", true},
};

const BoolProbe kUnconsciousProbes[] = {
    {"pawn", "IsUnconscious", true},
    {"pawn", "isUnconscious", true},
    {"pawn", "IsKnockedOut", true},
    {"pawn", "IsKnockedDown", true},
    {"pawn", "IsIncapacitated", true},
    {"pawn", "IsConscious", false},      // 反向：IsConscious()==false 就是昏着
};

// 读一个 probe。返回 std::nullopt = "这个函数在这个 build 上不存在"（与"存在且返回 false"
// 是两件完全不同的事，必须分开 —— 前者要写进 evidence 说明我们的判据没覆盖到，
// 后者是引擎真的回答了"他还活着"）。
struct ProbeResult {
    bool        exists = false;
    bool        value = false;
};

ProbeResult RunProbe(void* pawn, void* controller, const BoolProbe& probe) {
    void* target = std::string_view(probe.object) == "controller" ? controller : pawn;
    if (target == nullptr) return ProbeResult{};
    void* function = ue4::FindFunctionOnObject(target, probe.name);
    if (function == nullptr) return ProbeResult{};
    // CallReturnBool 在没有 ReturnValue 参数时返回 fallback(false)，所以它同时告诉我们
    // "函数存在"和"它的返回值"。存在性单独判过了，这里只要值。
    return ProbeResult{true, game::CallReturnBool(target, probe.name, false)};
}

// 一组 probe 里只要有一个"给出结论"，就返回那个结论。
// `want` 是我们要的那个真值（对 kDeadProbes 就是 true）。
bool AnyProbeConcludes(void* pawn, void* controller, const BoolProbe* probes, size_t count, bool want,
                       std::string* evidence, const char* label) {
    for (size_t index = 0; index < count; ++index) {
        const ProbeResult result = RunProbe(pawn, controller, probes[index]);
        if (!result.exists) continue;
        // probe 自带 expect：它描述的是"真值意味着什么"。
        const bool concluded = (result.value == probes[index].expect);
        if (evidence != nullptr) {
            *evidence += std::string(evidence->empty() ? "" : " ") + label + ":" + probes[index].name +
                         "=" + (result.value ? "true" : "false");
        }
        if (concluded && probes[index].expect == want) return true;
    }
    return false;
}

// --- 复活候选 ----------------------------------------------------------------
//
// 顺序 = 从"最可能是正解而且最温和"到"最激进"。每一个都先问存在性；不存在就跳过。
//
// **2026-09-21 线上普查的实测结果（这份名单的第一条就是这么被证实的）**：
// 主人敲了 `#宠物调试 复活`，服务端日志里的 REVIVE-SURVEY 列出了 52 个含关键词的函数，
// 其中 21 个在玩家/角色类上。**`Revive` 确实存在**：
//
//     REVIVE-SURVEY fn='Revive' owner='Prisoner' parmsSize=0 num=0 flags=0x04020401 [Native]
//
// flags 0x04020401 = BlueprintCallable | Public | Native | Final —— 一条普通（非 RPC）的
// 服务端可调用函数，正是这里要找的东西。同一次普查还给出了 `IsConscious`（owner
// ConZCharacter，parmsSize=1，那个 1 就是返回的 bool）和一组 Prisoner 上的 respawn RPC。
//
// 所以"这个 build 上没有任何复活入口"的旧结论是**错的**，而它当时之所以看起来对，是因为
// 名单里的候选一个都没被调用过：`Revive` 是无参函数，而当时的 Params 把 ParmsSize 0 判成
// "参数块建不起来"，于是唯一的正解被静默跳过。修好零参数那一支之后，这条名单才开始真正生效。
//
// 为什么**不**加入 `Server_SpawnScreenWakeUp` / `Server_RespawnAtCommonSpawnLocation`：
// 它们是 NetServer RPC（flags 里带 0x00200000），设计上由客户端发出、在服务端执行；
// 在服务端**直接**调用它们等于手工伪造一次客户端请求，而且后者还要一个 12 字节的坐标参数
// ——全零就是"重生到世界原点"。这两件事都可能把服务器搞崩，而本项目已经为"猜着调用引擎
// 接口"崩过三次。`Revive` 是普通函数，没有这些问题，所以它是正解，RPC 那两条不用碰。
struct Candidate {
    const char* object;      // "pawn" / "controller"
    const char* name;
    const char* group;
    // 这个函数需要写参数吗？目前**没有任何一个**候选是我们确知参数表的，所以全部按
    // "零参或全零参数块"调用。字段留着是为了下一轮（那时会先跑 Survey 看参数表）。
    bool zeroArgs = true;
};

const Candidate kCandidates[] = {
    // 1. 直接的复活
    {"pawn", "Revive", "direct"},
    {"pawn", "RevivePlayer", "direct"},
    {"pawn", "Resurrect", "direct"},
    {"pawn", "Server_Revive", "direct"},
    {"controller", "RevivePlayer", "direct"},
    {"controller", "Server_RevivePlayer", "direct"},

    // 2. 昏迷（最可能是正解的一组）
    {"pawn", "WakeUp", "unconscious"},
    {"pawn", "ReviveFromUnconscious", "unconscious"},
    {"pawn", "SetUnconscious", "unconscious"},
    {"pawn", "EndKnockout", "unconscious"},
    {"pawn", "StopKnockout", "unconscious"},

    // 3. 血量 / 免疫（最后手段）
    {"pawn", "Heal", "health"},
    {"pawn", "SetImmortality", "health"},
    {"pawn", "FullHeal", "health"},
};

}  // namespace

bool OwnerPresent(const game::PlayerRef& player) { return player.controller != nullptr; }

bool PetPresentFor(const std::string& steamId) {
    // 宠物必须**存在而且活着**：救援是"宠物来救主人"，一只不在场的宠物救不了人。
    // 这里复用 PetManager 自己的判据（IsLivePetActor），不另写一套"宠物在不在"的定义 ——
    // 两套定义迟早会在"宠物刚被销毁但记录还在"这种边界上分叉。
    void* actor = nullptr;
    return ::pet::pet::PetManager::Instance().IsLivePetActor(steamId, &actor) && actor != nullptr;
}

std::string FindReviveItemClass(const game::PlayerRef& player, const std::string& hint) {
    // **从主人手里**找那根针（2026-09-22 回滚之后的唯一取针方式）。
    //
    // 回滚把"宠物口袋 / 上交 / 取回"整套删掉了，所以针不可能再存在口袋里 —— 它只能拿在手上。
    // 这一步是**只读**的：只是看一眼手里那件是不是配置要的那种，不移动、不销毁任何东西。
    // 真正把它拿走是救援**验证成功之后**才做的事（见 PetManager::TickRescue 第 5 步）。
    if (hint.empty() || player.steamId.empty()) return {};
    if (player.pawn == nullptr || !ue4::IsValidObject(player.pawn)) return {};

    std::string found;
    if (!game::HandHoldsItemMatching(player, hint, &found)) return {};
    return found;
}

revive::Observation ObserveOwner(const game::PlayerRef& player, std::string* evidence) {
    std::string local;
    std::string* text = evidence != nullptr ? evidence : &local;
    text->clear();

    revive::Observation observation;
    observation.hasController = player.controller != nullptr;
    if (!observation.hasController) {
        *text = "no controller";
        return observation;
    }

    // 角色实体。**两种读法都要试**：PlayerRef.pawn 是我们在解析身份时读到的，而
    // PlayerController::GetPawn() 是引擎自己回答的。死亡之后两者可能不一致（一边已经
    // 清空、另一边还指着那个正在被销毁的对象），而"哪一个还是活的"正是判据要的输入。
    void* pawn = player.pawn;
    if (!ue4::IsValidObject(pawn)) {
        if (void* viaCall = game::CallReturnObject(player.controller, "GetPawn")) {
            if (ue4::IsValidObject(viaCall)) {
                pawn = viaCall;
                *text += "pawn via GetPawn()";
            }
        }
    }
    if (pawn == nullptr || !ue4::IsValidObject(pawn)) {
        observation.hasPawn = false;
        *text += (*text).empty() ? "no pawn" : "; no valid pawn";
        // 控制器在、角色没了 —— Classify 会判 Dead。这是 SCUM 里死亡最常见的样子。
        return observation;
    }
    observation.hasPawn = true;
    if (text->empty()) *text = "pawn=" + game::ClassNameOf(pawn);

    // 死亡标记：一组 probe 里任意一个给出结论就算数。
    observation.deadFlag =
        AnyProbeConcludes(pawn, player.controller, kDeadProbes,
                          sizeof(kDeadProbes) / sizeof(kDeadProbes[0]), /*want=*/true, text, "dead");

    // 昏迷标记。**只有在没判死的时候才问**：一个死了的人身上挂着昏迷症状是正常的，
    // 那种情况下"昏着"是错的那一侧（会让救援去救一个已经死了的人，然后扣针）。
    if (!observation.deadFlag) {
        observation.unconsciousFlag =
            AnyProbeConcludes(pawn, player.controller, kUnconsciousProbes,
                              sizeof(kUnconsciousProbes) / sizeof(kUnconsciousProbes[0]),
                              /*want=*/true, text, "unconscious");
    }

    // 生命值。只读**明确安全**的零参 getter，读不到就保持 -1（= 不知道）。
    // 这一步是锦上添花：判据不依赖它，它有结论时也只是补一条证据。
    const double health = game::CallReturnDouble(pawn, "GetHealth", -1.0);
    if (health < 0.0) {
        const double percent = game::CallReturnDouble(pawn, "GetHealthPercent", -1.0);
        if (percent >= 0.0) observation.health = percent;
    } else {
        observation.health = health;
    }
    if (observation.health >= 0.0) {
        *text += std::string(" health=") + std::to_string(observation.health);
    }

    return observation;
}

bool AttemptRescue(const game::PlayerRef& player, std::string* method) {
    // 先在**动作之前**读一次状态：这是"先验证后扣除"里那个"之前"。调用方已经读过一次，
    // 但那一次是在延迟开始时读的 —— 延迟期间他可能已经被别人救起来了，所以这里必须重读，
    // 而且这一次读数要与动作之后的那一次配对使用。
    std::string beforeEvidence;
    const revive::Observation beforeObservation = ObserveOwner(player, &beforeEvidence);
    const revive::State before = revive::Classify(beforeObservation);

    if (before == revive::State::Alive) {
        // 已经活了：什么都不做。调用方会按 AbortAlive 取消，一个针都不扣。
        if (method != nullptr) *method = "already-alive";
        log::Info("Revive: owner {} is already alive ({}); no action taken", player.steamId, beforeEvidence);
        return false;
    }
    if (before == revive::State::Unknown) {
        if (method != nullptr) *method = "unknown-state";
        log::Warn("Revive: cannot tell whether owner {} is dead or alive ({}); refusing to act -- nothing will be "
                  "consumed",
                  player.steamId, beforeEvidence);
        return false;
    }

    log::Info("Revive: owner {} reads as {} ({}) -- trying the candidate list", player.steamId,
              revive::StateName(before), beforeEvidence);

    void* pawn = player.pawn;
    if (!ue4::IsValidObject(pawn)) pawn = game::CallReturnObject(player.controller, "GetPawn");

    // --- 没有 pawn 就没有候选可试，而且这**不是**"这个 build 没有复活入口" --------------
    //
    // 这两件事以前写成同一句话（都会走到下面那个"一个候选都不存在"的分支），处置却完全不同：
    // 前者要换一条不依赖 pawn 的路，后者要换入口名。而且那个分支会**顺手跑一次普查** ——
    // 一次约 8 秒的全量对象数组遍历，跑在游戏线程上（正是问题 1 里把服务器挂死的那类操作）。
    // 没有 pawn 时跑它毫无意义：普查回答的是"这台服务器上有哪些复活函数"，而这里的问题是
    // "要救的那个人现在没有可调用的实体"。
    if (pawn == nullptr || !ue4::IsValidObject(pawn)) {
        log::Error("Revive: owner {} has no usable pawn right now (player.pawn={}, GetPawn()={}); the {} "
                   "candidate function(s) live ON the pawn, so none of them can be tried. This is NOT "
                   "'this build has no revive entry point' -- the survey is deliberately skipped because it "
                   "could not change that answer. Nothing was consumed.",
                   player.steamId, player.pawn != nullptr ? "set but stale" : "null",
                   player.controller != nullptr ? "no pawn" : "no controller",
                   sizeof(kCandidates) / sizeof(kCandidates[0]));
        if (method != nullptr) *method = "no-pawn";
        return false;
    }

    bool anyCalled = false;
    bool anyExisted = false;

    for (const Candidate& candidate : kCandidates) {
        void* target = std::string_view(candidate.object) == "controller" ? player.controller : pawn;
        if (target == nullptr || !ue4::IsValidObject(target)) continue;

        void* function = ue4::FindFunctionOnObject(target, candidate.name);
        if (function == nullptr) {
            // 不存在是**预期之内**的（这是同一个函数名在不同 build 上的常见情形），
            // 所以记 Debug 而不是 Warn：普查那一条（SurveyReviveFunctions）会汇总说明。
            log::Debug("Revive try fn='{}' group='{}' target={} exists=no", candidate.name,
                       candidate.group, candidate.object);
            continue;
        }
        anyExisted = true;

        // 参数块。全部候选按"零参或全零"调用 —— 理由见 revive_exec.h 第 3 条：
        // 全零不会让引擎去解引用一个没初始化过的坐标，而**猜**一个非零参数才会。
        //
        // 这里曾经是这条路上唯一的拦路虎：`Prisoner::Revive` 是**无参**函数（普查打印的是
        // parmsSize=0），而当时的 Params 把"ParmsSize 0"当成"建不出参数块"而拒绝，
        // 于是这个唯一存在的正解被静默跳过，救援永远不可能成功。零参数那一支已经修好
        // （见 ue4/reflection.cpp），Size() 打印出来的 0 就是"这是一次无参调用"的证据。
        ue4::Params params(function);
        if (!params.Valid()) {
            log::Warn("Revive try fn='{}' exists=yes but the parameter block could not be built "
                      "(ParmsSize {}); skipped",
                      candidate.name, ue4::ParmsSizeOf(function));
            continue;
        }

        const bool invoked = ue4::Invoke(target, function, params);
        anyCalled = true;
        // 返回值照记：有些函数用返回值报告"救成了没有"，那也是证据的一部分。
        const bool returned = params.HasParameter("ReturnValue") ? params.GetBool("ReturnValue", false) : false;
        log::Info("Revive try fn='{}' group='{}' target={} exists=yes parms={} invoked={} returned={}",
                  candidate.name, candidate.group, candidate.object, params.Size(),
                  invoked ? "yes" : "no", returned ? "true" : "false");

        if (invoked) {
            if (method != nullptr) *method = candidate.name;
            // **这里不 return。** 一个候选被调用成功不代表人就活了（引擎完全可能返回
            // "调用成功"而什么都没做）。继续把剩下的候选也试一遍，然后由调用方重新观测、
            // 用"状态真的变了吗"下结论。多试几个的代价是一次多余的调用，收益是不必再来回折腾。
        }
    }

    if (!anyExisted) {
        // 一个候选都不存在：这个 build 上没有任何我们认识的复活入口。这不是"失败"，
        // 是**没有路**，所以要说清楚，并且立刻把普查结果写下来给主人看。
        log::Error("Revive: NONE of the {} candidate revive functions exists on this build for owner {} "
                   "(pawn={}); the rescue cannot be performed. Running the survey so the log names what DOES "
                   "exist -- nothing was consumed",
                   sizeof(kCandidates) / sizeof(kCandidates[0]), player.steamId,
                   pawn != nullptr ? game::ClassNameOf(pawn) : std::string("<none>"));
        SurveyReviveFunctions();
        if (method != nullptr) *method = "no-candidate-exists";
        return false;
    }
    if (!anyCalled) {
        // "找到了但一个都调不动"和"一个都没找到"是两件不同的事，日志必须分得开 ——
        // 线上那条 "drop fn called=no" 就是因为这两件事写了同一句话而把人带偏的。
        log::Warn("Revive: candidate(s) EXIST on this build but none could be invoked for owner {} "
                  "(pawn={}); nothing was consumed",
                  player.steamId, pawn != nullptr ? game::ClassNameOf(pawn) : std::string("<none>"));
        if (method != nullptr) *method = "none-invocable";
        return false;
    }
    return true;
}

void SurveyReviveFunctions() {
    // 这一趟是**只读**的：遍历对象数组里的 UFunction 对象，把名字里含复活/昏迷关键词的
    // 列出来，带上 owner、参数块大小、参数个数、标志位。它不调用任何东西。
    //
    // 放在游戏线程上跑是刻意的（调用点都在游戏线程）：对象数组遍历约 8 秒，写在别的线程上
    // 会有别的麻烦；而这一趟只在"管理员敲了调试指令"或"第一次救援失败"时跑一次。
    // "dead"/"alive"/"die" 是后补的，而且它们比复活那一组更要紧：判据（kDeadProbes /
    // kUnconsciousProbes）靠的就是这些名字，而第一版关键词表里没有它们，于是 2026-09-21
    // 那次线上普查只回答了"有没有复活的入口"，没回答"我们判得出他死没死吗"。
    // 一次普查要能把两个问题都答掉，否则下一次还得再让主人敲一遍。
    static constexpr std::string_view kKeywords[] = {
        "revive", "resurrect", "unconscious", "conscious", "knockout", "knock",
        "respawn", "wakeup", "wake", "incapacit", "health", "immortal",
        "dead",   "alive",     "dying",       "die",       "death",    "life",
    };

    const int32_t count = ue4::ObjectCount();
    int seen = 0;
    int matched = 0;

    log::Info("REVIVE-SURVEY: scanning {} objects for revive/conscious-related UFunctions", count);

    for (int32_t index = 0; index < count; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr) continue;

        const std::string name = ue4::NameToString(ue4::NameOf(object));
        if (name.size() < 4) continue;

        std::string lower;
        lower.reserve(name.size());
        for (char c : name) lower.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c));

        bool interesting = false;
        for (std::string_view keyword : kKeywords) {
            if (lower.find(keyword) != std::string::npos) {
                interesting = true;
                break;
            }
        }
        if (!interesting) continue;
        if (!ue4::IsValidObject(object) || !ue4::ObjectIsA(object, "Function")) continue;

        ++seen;
        void* outer = ue4::OuterOf(object);
        const std::string owner = outer != nullptr ? ue4::NameToString(ue4::NameOf(outer)) : std::string("-");

        // 只报**玩家/角色相关**的那些：全量会淹掉日志（这台服务器上 health 开头的函数很多）。
        // "看得见的那些"才是主人明天要在日志里找的东西。
        const bool relevant = owner.find("Prisoner") != std::string::npos ||
                              owner.find("Player") != std::string::npos ||
                              owner.find("Character") != std::string::npos ||
                              owner.find("Pawn") != std::string::npos ||
                              owner.find("BodyEffect") != std::string::npos ||
                              owner.find("Symptom") != std::string::npos;
        if (!relevant) {
            log::Debug("REVIVE-SURVEY fn='{}' owner='{}' (not player-related; listed for completeness)", name,
                       owner);
            continue;
        }

        ++matched;
        const auto base = reinterpret_cast<uintptr_t>(object);
        // 偏移来自 ue4::Get().layout —— 与 command_router.cpp 的 LogChatFunctionSurvey 同一处来源，
        // 不写死数字：那几个字段的偏移是**标定**出来的（见 offsets.cpp 的 take() 列表），
        // 写死会在下次游戏更新时静默读错地方。
        const ue4::Layout& layout = ue4::Get().layout;
        const auto parmsSize = ue4::ReadAt<uint16_t>(base + layout.ufunctionParmsSize, uint16_t{0});
        const auto numParms = ue4::ReadAt<uint8_t>(base + 0xB4, uint8_t{0});
        const auto flags = ue4::ReadAt<uint32_t>(base + layout.ufunctionFlags, uint32_t{0});

        std::string kind;
        if ((flags & 0x00200000) != 0) kind += "NetServer ";
        if ((flags & 0x01000000) != 0) kind += "NetClient ";
        if ((flags & 0x00004000) != 0) kind += "NetMulticast ";
        if ((flags & 0x00000400) != 0) kind += "Native ";
        if (kind.empty()) kind = "blueprint/plain";

        log::Info("REVIVE-SURVEY fn='{}' owner='{}' parmsSize={} num={} flags=0x{:08X} [{}]", name, owner,
                  parmsSize, numParms, flags, kind);
    }

    log::Info("REVIVE-SURVEY done: {} revive/conscious-related UFunction(s), {} of them on player/character/"
              "symptom classes -- if the list above is empty, this build has NO revive entry point and the "
              "rescue can never succeed",
              seen, matched);
}

}  // namespace pet::revive
