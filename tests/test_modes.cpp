// 战斗模式（自动/护卫/自由）的单元测试。
//
// 和亲密度那份测试同一个理由：这一次改动里能"不需要引擎就证伪"的部分，正好就是最
// 容易悄悄坏掉的部分。
//
//   * 三种模式的中英文写法（含大小写、含 NUL 结尾 —— FString 转出来的字符串真的会带
//     终结符，命令层为此专门写过注释）；
//   * 模式 x Global 的取值换算：自动模式必须**一个字节都不改**今天的数值，
//     护卫/自由模式必须落在夹取区间内，而不是被一个手滑的倍率带到天上；
//   * "该不该脱战、该不该收回"的判定表边界 —— 这一类判断在游戏里只能靠日志观察，
//     方向搞反了（比如把"目标离主人太远"和"宠物自己离主人太远"搞混）在日志里
//     看起来完全一样。
//
// 跑起来不需要游戏、不需要网络、不需要状态文件。
#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/state_store.h"
#include "pet/pet_mode.h"

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    std::printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) ++g_failures;
}

using pet::config::GlobalTuning;
using pet::config::ModeSettings;
using pet::config::ModeTuning;
using pet::pet::mode::DisengageReason;
using pet::pet::mode::Mode;
using pet::pet::mode::ModePolicy;

// 一份与出厂配置一致的 Global 段（就是 PetMod.json 默认值），
// 以及铺好默认值的模式表 —— 与 Config::Load 起点的状态一致。
GlobalTuning DefaultTuning() { return GlobalTuning{}; }

ModeSettings DefaultModes() {
    ModeSettings modes;
    modes.Sanitize();
    return modes;
}

ModePolicy PolicyFor(Mode mode) {
    return pet::pet::mode::ResolvePolicy(mode, DefaultTuning(), DefaultModes());
}

bool Near(double a, double b, double tolerance = 0.001) { return (a - b) < tolerance && (b - a) < tolerance; }

void TestParsing() {
    std::printf("\n-- 解析（中英文、大小写、NUL 结尾）--\n");

    Mode parsed = Mode::Free;

    // 中文，需求里写的三个词。
    Check(pet::pet::mode::TryParse("自动", parsed) && parsed == Mode::Auto, "'自动' -> Auto");
    Check(pet::pet::mode::TryParse("护卫", parsed) && parsed == Mode::Guard, "'护卫' -> Guard");
    Check(pet::pet::mode::TryParse("自由", parsed) && parsed == Mode::Free, "'自由' -> Free");

    // 英文别名，需求点名要有。
    Check(pet::pet::mode::TryParse("auto", parsed) && parsed == Mode::Auto, "'auto' -> Auto");
    Check(pet::pet::mode::TryParse("guard", parsed) && parsed == Mode::Guard, "'guard' -> Guard");
    Check(pet::pet::mode::TryParse("free", parsed) && parsed == Mode::Free, "'free' -> Free");

    // 大小写与首尾空白：玩家打命令时两样都会出现。
    Check(pet::pet::mode::TryParse("  GUARD ", parsed) && parsed == Mode::Guard,
          "'  GUARD ' 也认（大小写不敏感 + 去空白）");
    Check(pet::pet::mode::TryParse("Auto", parsed) && parsed == Mode::Auto, "'Auto' 也认");

    // NUL 结尾：命令层记录过一个真实事故 —— FString 转出来的中文命令带着 '\0'，
    // 于是"宠物信息\0" 和 "宠物信息" 比较不相等。模式参数走的是同一条路。
    Check(pet::pet::mode::TryParse(std::string("护卫\0", 7), parsed) && parsed == Mode::Guard,
          "带 NUL 终结符的 '护卫' 仍然解析成功");

    // 不认识的写法必须**失败**，不能悄悄变成默认模式：玩家写了错字，
    // 要看到"未知的模式"，而不是"切换成功"却什么都没变。
    Check(!pet::pet::mode::TryParse("", parsed), "空串不认");
    Check(!pet::pet::mode::TryParse("aggressive9", parsed), "拼错的写法不认");
    Check(!pet::pet::mode::TryParse("自主", parsed), "别的中文词不认");
    Check(!pet::pet::mode::TryParse(" auto free ", parsed), "两个词不认");

    // ParseOr 是给状态文件用的宽容版：坏值回落，而不是让玩家没有模式。
    Check(pet::pet::mode::ParseOr("garbage", Mode::Guard) == Mode::Guard, "ParseOr 坏值回落");
    Check(pet::pet::mode::ParseOr("", Mode::Auto) == Mode::Auto, "ParseOr 空串回落");

    // 存文件的名字必须是稳定标识，不能是中文：改了它等于把所有人的设置清成默认。
    Check(std::string(pet::pet::mode::InternalName(Mode::Auto)) == "auto", "InternalName(Auto)='auto'");
    Check(std::string(pet::pet::mode::InternalName(Mode::Guard)) == "guard", "InternalName(Guard)='guard'");
    Check(std::string(pet::pet::mode::InternalName(Mode::Free)) == "free", "InternalName(Free)='free'");
    Check(std::string(pet::pet::mode::DisplayName(Mode::Guard)) == "护卫", "DisplayName(Guard)='护卫'");
}

void TestAutoIsTheOldBehaviour() {
    std::printf("\n-- 自动模式 = 今天的行为，一个数都不变 --\n");

    const GlobalTuning tuning = DefaultTuning();
    const ModePolicy auto_ = pet::pet::mode::ResolvePolicy(Mode::Auto, tuning, DefaultModes());

    Check(Near(auto_.sightRadius, tuning.sightRadius),
          "视野 = Global.SightRadius（12000）—— 自动模式不缩小也不放大搜索范围");
    Check(Near(auto_.attackRangeMultiplier, 1.0),
          "攻击距离倍率 = 1.0 —— 攻击距离在自动模式下与今天完全一致");
    Check(Near(auto_.recallDistance, tuning.maxDistance),
          "回召半径 = Global.MaxDistance（3500）—— 与今天一致");
    Check(Near(auto_.disengageDistance, 0.0),
          "脱战距离 = 0（不启用）—— 这次改动唯一的新规则在自动模式下是死的");
    Check(Near(auto_.stuckSecondsBeforeRecall, 8.0), "卡住判定 = 8 秒（与今天一致）");
    Check(Near(auto_.giveUpChaseMs, 10000.0), "放弃追击 = 10 秒（与今天一致）");
    Check(Near(pet::pet::mode::FollowAcceptance(auto_), 400.0), "跟随容忍距离 = 400 cm（与今天一致）");
}

void TestGuardIsDefensive() {
    std::printf("\n-- 护卫模式：贴着主人打 --\n");

    const GlobalTuning tuning = DefaultTuning();
    const ModePolicy guard = pet::pet::mode::ResolvePolicy(Mode::Guard, tuning, DefaultModes());

    Check(Near(guard.sightRadius, 6000.0), "视野 0.5 x 12000 = 6000 cm（只有主人身边的威胁才考虑）");
    Check(Near(guard.disengageDistance, 1000.0),
          "脱战 0.2 x 5000 = 1000 cm（目标离主人超过 10 米就松手）");
    Check(Near(guard.recallDistance, 2100.0), "回召 0.6 x 3500 = 2100 cm（主人走远就把宠物收回来）");
    Check(Near(guard.attackRangeMultiplier, 1.0),
          "攻击距离倍率仍然是 1.0 —— 需求要的是'打谁、走多远'变，不是'打得多远'变");
    Check(Near(guard.giveUpChaseMs, 4000.0), "追不上 4 秒就放弃（默认 10 秒太长）");
    Check(Near(guard.stuckSecondsBeforeRecall, 4.0), "卡住 4 秒就召回（主人不该等）");
    Check(Near(pet::pet::mode::FollowAcceptance(guard), 300.0), "跟随容忍距离收紧到 300 cm");

    // 三条关系必须成立，否则护卫模式会自相矛盾：
    // 松手线 < 搜索线（否则选中的目标下一 tick 就被丢掉）；回召线 > 松手线
    // （否则宠物会在刚松手的位置立刻被判定"跑远了"而瞬移）。
    Check(guard.disengageDistance < guard.sightRadius, "脱战线 < 搜索半径（不会选了又丢）");
    Check(guard.recallDistance > guard.disengageDistance, "回召半径 > 脱战线（不会松手就瞬移）");
}

void TestFreeIsAggressiveButLeashed() {
    std::printf("\n-- 自由模式：更大的圈，但仍然会回来 --\n");

    const GlobalTuning tuning = DefaultTuning();
    const ModePolicy free_ = pet::pet::mode::ResolvePolicy(Mode::Free, tuning, DefaultModes());
    const ModePolicy auto_ = pet::pet::mode::ResolvePolicy(Mode::Auto, tuning, DefaultModes());

    Check(Near(free_.sightRadius, 19200.0), "视野 1.6 x 12000 = 19200 cm");
    Check(free_.sightRadius > auto_.sightRadius, "比自动模式大（这就是'自由'的含义）");
    Check(Near(free_.disengageDistance, 7000.0), "脱战 1.4 x 5000 = 7000 cm");
    Check(Near(free_.recallDistance, 7000.0), "回召 2.0 x 3500 = 7000 cm");
    Check(Near(free_.attackRangeMultiplier, 1.5), "攻击距离 1.5 x 200 = 300 cm");
    Check(Near(free_.giveUpChaseMs, 20000.0), "追不上 20 秒才放弃（范围大，走的时间也长）");
    Check(Near(free_.stuckSecondsBeforeRecall, 12.0), "卡住 12 秒才召回");

    // "有界"这件事必须真的成立：再自由也不能是无限放养。
    // （护卫模式那条链子是 0.6 x 3500 = 2100 cm，自由模式是 7000 cm —— 更长，但不是没有。）
    Check(free_.recallDistance > 2100.0 && free_.recallDistance < 100000.0,
          "自由模式的链子比护卫模式长 3 倍多，但仍然是有限的");
}

void TestClamping() {
    std::printf("\n-- 夹取：配置写坏了不能把宠物变成怪物 --\n");

    ModeSettings wild;
    wild.Sanitize();
    // 一个手滑的配置：视野 100 倍、攻击 0 倍、回召 50 倍、脱战 -3 倍、冷却 0 秒。
    wild.perMode[1] = ModeTuning{.sightRadiusMultiplier = 100.0,
                                 .attackRangeMultiplier = 0.0,
                                 .disengageMultiplier = -3.0,
                                 .recallDistanceMultiplier = 50.0,
                                 .giveUpChaseSeconds = 0,
                                 .stuckSecondsBeforeRecall = 0,
                                 .disengageCooldownSeconds = 0};
    wild.Sanitize();

    const ModePolicy guard =
        pet::pet::mode::ResolvePolicy(Mode::Guard, DefaultTuning(), wild);

    Check(Near(guard.sightRadius, 12000.0 * pet::config::kSightRadiusMultiplierMax),
          "100 倍视野被夹到 5.0 倍（60000 cm），不会变成扫全图");    Check(Near(guard.attackRangeMultiplier, pet::config::kAttackRangeMultiplierMin),
          "0 倍攻击距离被夹到 0.25 倍，不会变成'永远打不到'");
    Check(Near(guard.recallDistance, 3500.0 * pet::config::kRecallDistanceMultiplierMax),
          "50 倍回召被夹到 10 倍");
    Check(Near(guard.disengageDistance, 0.0),
          "负数脱战倍率被夹到 0 = 该模式不做距离脱战（不是'负距离'）");
    Check(guard.giveUpChaseMs >= 1000.0 && guard.stuckSecondsBeforeRecall >= 2.0,
          "0 秒的追击/卡住时间被夹到下限，不会变成每 tick 触发一次");
    Check(guard.disengageCooldownMs >= 1000.0, "0 秒的日志冷却被夹到 1 秒（不会每 tick 一行日志）");

    // 反过来：把倍率写得很小也不能变成 0。
    ModeSettings tiny;
    tiny.Sanitize();
    tiny.perMode[2] = ModeTuning{.sightRadiusMultiplier = 0.0001,
                                 .attackRangeMultiplier = 1.0,
                                 .disengageMultiplier = 0.0,
                                 .recallDistanceMultiplier = 0.0,
                                 .giveUpChaseSeconds = 10,
                                 .stuckSecondsBeforeRecall = 8,
                                 .disengageCooldownSeconds = 30};
    tiny.Sanitize();
    const ModePolicy free_ = pet::pet::mode::ResolvePolicy(Mode::Free, DefaultTuning(), tiny);
    Check(free_.sightRadius >= 100.0, "极小的视野倍率仍有一个下限（600 cm），不是 0");

    // 缺行/越界：不能崩，也不能凭空改变行为 —— 回落到自动那一行。
    ModeSettings empty;
    const ModeTuning& fallback = empty.For(1);
    Check(Near(fallback.sightRadiusMultiplier, 1.0) && Near(fallback.disengageMultiplier, 0.0),
          "模式表为空时 For() 回落到自动模式（什么都不改）");
    Check(Near(empty.For(99).attackRangeMultiplier, 1.0), "越界索引同样回落，不崩");

    // 出厂默认表本身必须合法：Sanitize 过的默认值与 Config 的默认值一致。
    const std::vector<ModeTuning>& defaults = pet::config::DefaultModeTuning();
    Check(defaults.size() == 3, "默认模式表恰好 3 行（自动/护卫/自由）");
    ModeSettings shipped = DefaultModes();
    bool unchanged = shipped.perMode.size() == defaults.size();
    for (size_t i = 0; unchanged && i < defaults.size(); ++i) {
        unchanged = Near(shipped.perMode[i].sightRadiusMultiplier, defaults[i].sightRadiusMultiplier) &&
                    Near(shipped.perMode[i].disengageMultiplier, defaults[i].disengageMultiplier) &&
                    shipped.perMode[i].giveUpChaseSeconds == defaults[i].giveUpChaseSeconds;
    }
    Check(unchanged, "默认表本身已经在夹取区间内（Sanitize 不会改动出厂默认值）");
}

void TestDisengageTable() {
    std::printf("\n-- 脱战判定表 --\n");

    const ModePolicy guard = PolicyFor(Mode::Guard);
    const ModePolicy auto_ = PolicyFor(Mode::Auto);
    const ModePolicy free_ = PolicyFor(Mode::Free);

    using pet::pet::mode::EvaluateTarget;

    // 自动模式：无论多远都不因为模式松手（= 今天的行为）。
    Check(EvaluateTarget(auto_, 100.0, false) == DisengageReason::None, "自动: 100 cm -> 不松手");
    Check(EvaluateTarget(auto_, 99999.0, false) == DisengageReason::None,
          "自动: 99999 cm -> 仍然不因为模式松手（脱战距离是 0）");

    // 护卫模式：刚好等于阈值不松手，超过一点点就松手（边界钉在这里，
    // 免得以后有人把 > 改成 >= 而没人发现）。
    Check(EvaluateTarget(guard, 999.0, false) == DisengageReason::None, "护卫: 999 cm -> 继续打");
    Check(EvaluateTarget(guard, 1000.0, false) == DisengageReason::None,
          "护卫: 正好 1000 cm -> 仍然继续打（边界是'超过'）");
    Check(EvaluateTarget(guard, 1000.5, false) == DisengageReason::TargetTooFarFromOwner,
          "护卫: 1000.5 cm -> 松手");
    Check(EvaluateTarget(guard, 6000.0, false) == DisengageReason::TargetTooFarFromOwner,
          "护卫: 6000 cm -> 松手");

    // 自由模式：同一个距离在护卫模式下松手、在自由模式下继续 —— 三种模式的差别就在这里。
    Check(EvaluateTarget(free_, 1000.5, false) == DisengageReason::None,
          "自由: 同样的 1000.5 cm -> 继续打（自由模式的圈是 7000 cm）");
    Check(EvaluateTarget(free_, 7001.0, false) == DisengageReason::TargetTooFarFromOwner,
          "自由: 7001 cm -> 松手（仍然有界）");

    // 目标本来就丢了：这一条不是"模式要求松手"，日志不该重复报。
    Check(EvaluateTarget(guard, 99999.0, /*targetLost=*/true) == DisengageReason::Cleared,
          "目标已失效 -> Cleared（由原有路径处理，不重复报脱战）");
    // 距离测不出来（0 / 负数）时不判：宁可继续打，也不要因为一次读不到坐标就丢目标。
    Check(EvaluateTarget(guard, 0.0, false) == DisengageReason::None, "距离 0（未知）-> 不判");
    Check(EvaluateTarget(guard, -5.0, false) == DisengageReason::None, "距离为负 -> 不判");

    // 收回身边：用**宠物**到主人的距离，不是目标到主人的距离 —— 这两个搞反了
    // 是这次功能最容易犯的错，而在日志里两者长得一样。
    using pet::pet::mode::ShouldReturnToOwner;
    Check(!ShouldReturnToOwner(guard, 2099.0), "护卫: 宠物在 2099 cm -> 不收");
    Check(!ShouldReturnToOwner(guard, 2100.0), "护卫: 正好 2100 cm -> 不收（边界是'超过'）");
    Check(ShouldReturnToOwner(guard, 2101.0), "护卫: 2101 cm -> 收回身边");
    Check(!ShouldReturnToOwner(auto_, 3499.0), "自动: 3499 cm -> 不收（与今天一致）");
    Check(ShouldReturnToOwner(auto_, 3501.0), "自动: 3501 cm -> 收回（与今天一致）");
    Check(ShouldReturnToOwner(free_, 6999.0) == false, "自由: 6999 cm -> 不收（比自动模式宽松）");
    Check(ShouldReturnToOwner(free_, 7001.0), "自由: 7001 cm -> 收回");
    Check(!ShouldReturnToOwner(guard, 0.0), "距离未知（0）-> 不收");
}

void TestChaseAbandon() {
    std::printf("\n-- 追击放弃时间 --\n");

    const ModePolicy guard = PolicyFor(Mode::Guard);
    const ModePolicy auto_ = PolicyFor(Mode::Auto);
    const ModePolicy free_ = PolicyFor(Mode::Free);

    using pet::pet::mode::ChaseAbandonMs;

    Check(Near(ChaseAbandonMs(auto_, 0.0), 10000.0), "自动: 10 秒（与今天一致）");
    Check(Near(ChaseAbandonMs(auto_, 60000.0), 10000.0), "自动: 目标再旧也是 10 秒");
    Check(Near(ChaseAbandonMs(guard, 0.0), 4000.0), "护卫: 4 秒");
    Check(Near(ChaseAbandonMs(guard, 3999.0), 4000.0), "护卫: 目标 3.9 秒未更新 -> 还是 4 秒");
    Check(Near(ChaseAbandonMs(guard, 4000.0), 0.0), "护卫: 目标 4 秒未更新 -> 立刻放弃（别把主人丢下）");
    Check(Near(ChaseAbandonMs(free_, 30000.0), 20000.0), "自由: 20 秒（不受那条硬上限影响）");

    // 一个模式都没选（越界的 Mode）也不能崩。
    Check(ChaseAbandonMs(PolicyFor(static_cast<Mode>(42)), 0.0) > 0.0, "越界模式 -> 回落到自动，不崩");
}

// --- 持久化 ------------------------------------------------------------------
//
// 模式存在**每玩家的宠物记录**里（PetModState.json 的 Pets.<steamid>.CombatMode），
// 所以它和等级、亲密度共用同一次原子写入。这一节验证的是那条路上最容易静默失败的一步：
// Save 写的是固定键集合，Load 少读一个键就等于"玩家的设置在下一次重启后消失"，
// 而且不会有任何报错。测试真的落一次盘、重启一次状态存储、再读回来。
void TestPersistence() {
    std::printf("\n-- 持久化（写盘 -> 重启 -> 读回）--\n");

    wchar_t buffer[MAX_PATH]{};
    ::GetTempPathW(MAX_PATH, buffer);
    std::filesystem::path dir(buffer);
    dir /= L"PetModModeTest";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    pet::store::Initialize(dir);
    const std::string steamId = "76561190000000001";

    Check(pet::store::Get().GetCombatMode(steamId).empty(),
          "从未设置过的玩家读到空串 = 默认模式（旧状态文件不需要迁移）");

    pet::store::Get().SetCombatMode(steamId, pet::pet::mode::InternalName(Mode::Guard));
    pet::store::Get().Save();
    pet::store::Initialize(dir);  // 重启

    const std::string afterRestart = pet::store::Get().GetCombatMode(steamId);
    Check(afterRestart == "guard", "护卫模式活过了写盘 -> 重启 -> 读回（Load 与 Save 都登记了这个键）");
    Check(pet::pet::mode::ParseOr(afterRestart, Mode::Auto) == Mode::Guard, "读回来的值解析成 Guard");
    Check(pet::store::Get().Count() == 1, "只写了一行记录，没有多建");

    // 改回自动，再重启一次：写路径必须真的覆盖，而不是只在第一次生效。
    pet::store::Get().SetCombatMode(steamId, pet::pet::mode::InternalName(Mode::Auto));
    pet::store::Get().Save();
    pet::store::Initialize(dir);
    Check(pet::store::Get().GetCombatMode(steamId) == "auto", "改回 Auto 也活过重启");

    // 读路径必须是纯读：宠物 tick 每个 tick 都来问一次模式，一次读就把状态标脏的话，
    // 节流自动保存会变成"每 30 秒重写一次状态文件"。
    pet::store::Get().SetCombatMode(steamId, pet::pet::mode::InternalName(Mode::Free));
    pet::store::Get().Save();
    Check(pet::store::Get().GetCombatMode(steamId) == "free", "第三次写也读得回来");
    Check(pet::store::Get().GetCombatMode(steamId) == "free", "只读查询不改变值");
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("=== ScumPetMod combat-mode test (自动 / 护卫 / 自由) ===\n");

    TestParsing();
    TestAutoIsTheOldBehaviour();
    TestGuardIsDefensive();
    TestFreeIsAggressiveButLeashed();
    TestClamping();
    TestDisengageTable();
    TestChaseAbandon();
    TestPersistence();

    std::printf("\n=== %s (%d failure%s) ===\n", g_failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED",
                g_failures, g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
