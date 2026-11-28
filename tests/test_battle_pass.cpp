// 通行证（BattlePass）的单元测试。
//
// 这套功能里会**算错**的部分，全都不需要引擎：
//
//   * 奖励选行与累计 —— 某个等级该发哪几行、加成加到多少（"该等级及更高等级"这条语义
//     最容易写成"只有这一级"）；
//   * RequireClaim 的排队差集 —— 重复排队 = 重复发放，漏排队 = 奖励消失，两个方向都要钉住；
//   * 配置的 load -> save 往返 —— Config::Load 结尾那次 Save() 是会把不认识的键**静默抹掉**
//     的，所以"这一段活过一轮"必须真的写文件、真的读回来，不能靠读代码相信。
//
// 2026-09-22 回滚：这份测试原来有一半在测 `Affection.GainMultiplierByLevel`（分级喂食倍率）
// 与 `AffectionBonus` 这种奖励类型。亲密度那一整套删掉之后那两半也删了；剩下的是
// 现在**还在生效**的规则，另加一组"老配置文件里那些键现在会被怎么对待"的断言。
#include <windows.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "core/state_store.h"
#include "pet/battle_pass.h"

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    std::printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) ++g_failures;
}

// 浮点比较。0.05 + 0.10 在 double 里是 0.15000000000000002，不是 0.15 —— 加成的累计
// 本来就是加法，所以断言必须按"到这个量级就算相等"来写，否则测的是二进制表示而不是逻辑。
bool Near(double a, double b) { return std::abs(a - b) < 1e-9; }

std::filesystem::path TempDir(const std::wstring& name) {
    wchar_t buffer[MAX_PATH]{};
    ::GetTempPathW(MAX_PATH, buffer);
    std::filesystem::path dir(buffer);
    dir /= name;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

// 一行奖励的简写，让用例读起来像那张表本身。
pet::config::BattlePassReward StatRow(int level, const char* stat, double amount,
                                      const char* message = "") {
    pet::config::BattlePassReward row;
    row.level = level;
    row.type = "StatBonus";
    row.stat = stat;
    row.amount = amount;
    row.message = message;
    return row;
}

pet::config::BattlePassReward ItemRow(int level, const char* itemClass, int count,
                                      const char* message = "") {
    pet::config::BattlePassReward row;
    row.level = level;
    row.type = "Item";
    row.itemClass = itemClass;
    row.count = count;
    row.message = message;
    return row;
}

// 2026-09-22 回滚：`AffectionRow` 与 `MakeAffection` 两个 helper 随亲密度功能一起删除。
// 老配置里写着 `Type: "AffectionBonus"` 的行仍然有用处 —— 见下面 [3] 里那条
// "不认识的种类要原样保留、但不生效"的断言。

std::string ReadAll(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    pet::log::Init(L"PetModBattlePassTestLogs");
    std::printf("=== ScumPetMod battle pass / level multiplier test ===\n");
    using pet::battle_pass::AccumulatedBonus;
    using pet::battle_pass::BonusesForLevel;
    using pet::battle_pass::ClaimableLevels;
    using pet::battle_pass::IsRewardRowUsable;
    using pet::battle_pass::NormalizeLevels;
    using pet::battle_pass::ParseRewardKind;
    using pet::battle_pass::ParseStatKind;
    using pet::battle_pass::PendingAfterLevel;
    using pet::battle_pass::PendingAfterLogin;
    using pet::battle_pass::RewardsForLevel;
    using pet::battle_pass::RewardKind;
    using pet::battle_pass::ShouldQueueLevel;
    using pet::battle_pass::StatKind;

    // --- 1. 解析：Type / Stat ------------------------------------------------
    std::printf("\n[1] Type / Stat parsing is case-sensitive on purpose\n");
    {
        Check(ParseRewardKind("StatBonus") == RewardKind::kStatBonus, "StatBonus is recognised");
        Check(ParseRewardKind("Item") == RewardKind::kItem, "Item is recognised");
        // 2026-09-22 回滚：`AffectionBonus` **不再**被认识 —— 亲密度那一整套已经删掉。
        // 老配置里还有这种行时它落到 kUnknown：行原样保留、不生效，config::Sanitize 会
        // 为它记一条 Warn。这条断言就是那个行为。
        Check(ParseRewardKind("AffectionBonus") == RewardKind::kUnknown,
              "AffectionBonus is NO LONGER recognised (its feature was rolled back) -- it reads as unknown");
        Check(ParseRewardKind("stattbonus") == RewardKind::kUnknown, "a typo is NOT guessed at");
        Check(ParseRewardKind("") == RewardKind::kUnknown, "an empty Type is unknown");
        Check(ParseRewardKind("LaterThing") == RewardKind::kUnknown,
              "a kind this version does not know stays unknown (the row is kept as written)");

        Check(ParseStatKind("DamageMult") == StatKind::kDamageMult, "DamageMult is recognised");
        Check(ParseStatKind("SpeedMult") == StatKind::kSpeedMult, "SpeedMult is recognised");
        Check(ParseStatKind("Scale") == StatKind::kScale, "Scale is recognised");
        Check(ParseStatKind("MaxDistance") == StatKind::kMaxDistance, "MaxDistance is recognised");
        Check(ParseStatKind("SightRadius") == StatKind::kSightRadius, "SightRadius is recognised");
        Check(ParseStatKind("damagemult") == StatKind::kUnknown, "and the match is exact, not case-folded");
        Check(ParseStatKind("Health") == StatKind::kUnknown, "an unsupported stat is unknown");

        Check(IsRewardRowUsable(StatRow(1, "DamageMult", 0.05)), "a well-formed StatBonus row is usable");
        Check(!IsRewardRowUsable(StatRow(1, "Health", 0.05)), "an unknown Stat makes the row unusable");
        Check(IsRewardRowUsable(ItemRow(1, "Chocolate_Bar", 2)), "a well-formed Item row is usable");
        Check(!IsRewardRowUsable(ItemRow(1, "", 2)), "an Item row with no class is unusable");
        Check(!IsRewardRowUsable(ItemRow(1, "Chocolate_Bar", 0)), "Count 0 is unusable");

        // 回滚之后：一个 AffectionBonus 行**不再可用**（它现在就是"不认识的种类"）。
        pet::config::BattlePassReward oldAffection = ItemRow(1, "", 0);  // 只为拿一个干净的结构
        oldAffection.type = "AffectionBonus";
        oldAffection.amount = 30;
        Check(!IsRewardRowUsable(oldAffection),
              "an AffectionBonus row is now unusable -- the row is kept as written but never granted");

        pet::config::BattlePassReward bad = StatRow(1, "DamageMult", 0.05);
        bad.type = "LaterThing";
        Check(!IsRewardRowUsable(bad), "an unknown Type is unusable, so the row is skipped not crashed");
    }

    // --- 4. 加成累计：等级表值 + 累计 ----------------------------------------
    std::printf("\n[4] StatBonus accumulates for that level AND every level above it\n");
    {
        const std::vector<pet::config::BattlePassReward> rewards = {
            StatRow(1, "DamageMult", 0.05),
            StatRow(2, "DamageMult", 0.10),
            StatRow(2, "SpeedMult", 0.20),
            StatRow(3, "MaxDistance", 500.0),
            StatRow(3, "SightRadius", 1000.0),
            StatRow(4, "Scale", 0.10),
            ItemRow(2, "Chocolate_Bar", 2),
        };

        Check(Near(AccumulatedBonus(StatKind::kDamageMult, 1, rewards), 0.05), "level 1 has its own +0.05");
        Check(Near(AccumulatedBonus(StatKind::kDamageMult, 2, rewards), 0.15),
              "level 2 = 0.05 + 0.10 (it accumulates, it does not replace)");
        Check(Near(AccumulatedBonus(StatKind::kDamageMult, 5, rewards), 0.15),
              "and level 5 keeps both (that level and above)");
        Check(Near(AccumulatedBonus(StatKind::kSpeedMult, 2, rewards), 0.20), "a different stat is separate");
        Check(Near(AccumulatedBonus(StatKind::kSpeedMult, 3, rewards), 0.20), "and stays 0.20 above it");
        Check(AccumulatedBonus(StatKind::kMaxDistance, 2, rewards) == 0.0, "level 2 has no cm bonus yet");
        Check(AccumulatedBonus(StatKind::kMaxDistance, 3, rewards) == 500.0, "level 3 has +500 cm");
        Check(Near(AccumulatedBonus(StatKind::kScale, 4, rewards), 0.10), "Scale accumulates too");
        Check(AccumulatedBonus(StatKind::kDamageMult, 0, rewards) == 0.0, "level 0 has nothing");
        Check(AccumulatedBonus(StatKind::kUnknown, 9, rewards) == 0.0, "an unknown stat is always 0");
        Check(AccumulatedBonus(StatKind::kDamageMult, 9, {}) == 0.0, "an empty table adds nothing");

        // 无效的行一个数都不加：这就是"类名写错只跳过这一行"在属性侧的落点。
        const std::vector<pet::config::BattlePassReward> withBad = {
            StatRow(1, "DamageMult", 0.05),
            StatRow(1, "Health", 100.0),
            StatRow(1, "DamageMult", 0.0),  // 0 是合法的：等于没加成
        };
        Check(Near(AccumulatedBonus(StatKind::kDamageMult, 1, withBad), 0.05),
              "an unknown Stat row contributes nothing");

        const auto bonuses = BonusesForLevel(3, rewards);
        Check(Near(bonuses.damageMult, 0.15) && Near(bonuses.speedMult, 0.20) &&
                  bonuses.maxDistance == 500.0 && bonuses.sightRadius == 1000.0 &&
                  bonuses.scale == 0.0,
              "BonusesForLevel returns all five at once");
        Check(bonuses.Any(), "and Any() says something is set");
        Check(!BonusesForLevel(1, {}).Any(), "an empty table means Every() is false");

        // 组合方式就是"等级表值 + 累计"，用宠物属性那几个函数的形状直接验一遍：
        // 等级表 5 级伤害 20 倍 + 通行证累计 0.5 -> 20.5（而不是 30）。
        const double tableValue = 20.0;
        Check(Near(tableValue + AccumulatedBonus(StatKind::kDamageMult, 5, {StatRow(3, "DamageMult", 0.5)}),
                   20.5),
              "composition is level-table value + accumulated bonus (additive, not multiplicative)");
    }

    // --- 5. 选行 -------------------------------------------------------------
    std::printf("\n[5] reward selection per level\n");
    {
        const std::vector<pet::config::BattlePassReward> rewards = {
            StatRow(1, "DamageMult", 0.05, "一级礼包"),
            ItemRow(1, "Chocolate_Bar", 2),
            ItemRow(2, "Canned_Beans", 1),
            StatRow(2, "Health", 5.0),  // 无效行：必须被跳过，绝不带进发放
        };

        const auto level1 = RewardsForLevel(1, rewards);
        Check(level1.size() == 2, "level 1 selects exactly its two rows");
        Check(level1[0].kind == RewardKind::kStatBonus && level1[0].amount == 0.05, "the first is the StatBonus");
        Check(level1[0].message == "一级礼包", "the row's Message is carried through");
        Check(level1[1].kind == RewardKind::kItem && level1[1].count == 2, "the second is the item");

        const auto level2 = RewardsForLevel(2, rewards);
        Check(level2.size() == 1, "level 2's invalid Stat row is skipped (1 of 2 rows remains)");
        Check(level2[0].kind == RewardKind::kItem, "and the item is what is left");

        Check(RewardsForLevel(3, rewards).empty(), "a level with no rows selects nothing");
        Check(RewardsForLevel(0, rewards).empty(), "level 0 selects nothing");
    }

    // --- 6. RequireClaim 排队 ------------------------------------------------
    std::printf("\n[6] RequireClaim queueing\n");
    {
        const std::vector<pet::config::BattlePassReward> rewards = {
            StatRow(1, "DamageMult", 0.05),  // 只有属性：不该排队
            ItemRow(2, "Chocolate_Bar", 2),  // 要领取
            ItemRow(3, "Canned_Beans", 1),   // 要领取
            StatRow(4, "SpeedMult", 0.10),   // 只有属性：不该排队
        };

        Check(!ShouldQueueLevel(1, rewards), "a level with only StatBonus never enters the queue");
        Check(ShouldQueueLevel(2, rewards), "a level with an Item does");
        Check(ShouldQueueLevel(3, rewards), "a second item level does too");
        Check(!ShouldQueueLevel(4, rewards), "level 4 is Stat-only again");

        // requireClaim=false：队列永远是空的。
        Check(PendingAfterLevel(3, 9, /*requireClaim=*/false, {}, {}, rewards).empty(),
              "with RequireClaim false nothing is ever queued");

        // requireClaim=true：升到 3 级要排 2 和 3（1 和 4 是纯属性）。
        const auto queued = PendingAfterLevel(3, 9, true, {}, {}, rewards);
        Check(queued == std::vector<int>({2, 3}), "levelling to 3 queues levels 2 and 3");

        // 已经领过的等级不再排队 —— 这就是"重启之后不会重复发"的那一条。
        const auto afterClaim = PendingAfterLevel(3, 9, true, {2, 3}, {}, rewards);
        Check(afterClaim.empty(), "levels already in Claimed are not queued again");

        // 已经在队列里的等级不会被记两次（同一条记录写两遍就变成发两次）。
        const auto twice = PendingAfterLevel(3, 9, true, {}, {2}, rewards);
        Check(twice == std::vector<int>({2, 3}), "a level already pending is not added twice");

        // 一次跳级：管理员把等级从 1 直接设到 3，2 级那一条也要补上。
        Check(PendingAfterLevel(3, 9, true, {}, {}, rewards) == std::vector<int>({2, 3}),
              "a level jump queues every skipped claimable level");

        // 越界：等级表的长度就是上界。
        const auto capped = PendingAfterLevel(30, /*maxLevel=*/3, true, {}, {}, rewards);
        Check(capped == std::vector<int>({2, 3}), "levels beyond the table's end are not queued");

        // 登录对账走的是同一套差集：同一个输入必须给同一个答案。
        Check(PendingAfterLogin(3, 9, true, {}, {}, rewards) == queued,
              "login reconciliation uses the same difference rule as levelling");

        // 待领取里已经领过的不再出现（两条记录不一致时宁可少发一次）。
        Check(ClaimableLevels({2, 3}, {2}) == std::vector<int>({3}),
              "a level in both lists is treated as claimed");
        Check(ClaimableLevels({}, {}) .empty(), "an empty queue claims nothing");
        Check(ClaimableLevels({3, 2, 2}, {}) == std::vector<int>({2, 3}),
              "the claim list is sorted and de-duplicated");

        // 等级数组的规范化（写坏的状态文件在这里被挡掉）。
        Check(NormalizeLevels({3, -1, 0, 3, 2, 1}) == std::vector<int>({1, 2, 3}),
              "NormalizeLevels drops non-positive values, sorts and de-duplicates");
    }

    // --- 7. 配置往返：这一段必须活下来，被回滚掉的那一段必须消失 -----------------
    //
    // 这一节是整份测试里最重要的一节。Config::Load() 的最后两步是 Save() + Sanitize()
    // —— **每次启动都会把整份配置按 ToJson 重写一遍**。所以一个只加进 Load、没加进
    // ToJson 的键，会在下一次启动时被静默抹掉（不报错、不提示，面板上那张表就没了）。
    // 验证它只有一个可靠办法：写一份带这个键的配置，Load 一次（它自己会 Save），
    // 再把文件**读回来**看键还在不在、值还是不是那个值。
    //
    // 2026-09-22 回滚之后这里多了一条反向断言：老文件里的 `Affection` 段（以及它下面的
    // `GainMultiplierByLevel`）**必须消失** —— 那一整套功能已经不在代码里，留着键就等于
    // 让面板显示一个不存在的旋钮。
    std::printf("\n[7] config round trip: BattlePass survives, the rolled-back section is dropped\n");
    {
        const std::filesystem::path dir = TempDir(L"PetModBattlePassConfigTest");
        const std::filesystem::path path = dir / "PetMod.json";

        // 一份与面板写下来的形状一致的配置：亲密度那一段（老文件里会有）+ 几行奖励。
        const std::string written = R"({
  "LogLevel": "Info",
  "Affection": {
    "Enabled": true,
    "Max": 1000,
    "GainNormal": 10,
    "GainPreferred": 30,
    "DailyCap": 0,
    "MinLevelToFeed": 1,
    "PreferFoods": ["Chocolate", "Coffee"],
    "GainMultiplierByLevel": [1.0, 1.0, 1.2, 1.2, 1.5, 1.5, 2.0, 2.0, 3.0]
  },
  "BattlePass": {
    "Enable": true,
    "RequireClaim": true,
    "Rewards": [
      { "Level": 1, "Type": "StatBonus", "Stat": "DamageMult", "Amount": 0.05, "Message": "1 级礼包:伤害 +5%" },
      { "Level": 2, "Type": "Item", "ItemClass": "Chocolate_Bar", "Count": 2, "Message": "" },
      { "Level": 3, "Type": "AffectionBonus", "Amount": 30, "Message": "亲密度 +30" }
    ]
  }
})";
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << written;
        }
        Check(std::filesystem::exists(path), "a config carrying both sections was written");

        // 第一轮：Load 会自己 Save 一次（config.cpp 里那句 "Keep the on-disk file in sync"）。
        pet::config::Config first;
        Check(first.Load(path), "the config loads");
        Check(first.battlePass.enable && first.battlePass.requireClaim, "BattlePass Enable/RequireClaim read");
        Check(first.battlePass.rewards.size() == 3, "all three reward rows were read");
        Check(first.MaxLevel() == 9, "the level table came from the defaults (9 rows)");

        // 读回来的文件里：BattlePass 在，Affection 不在。
        const std::string afterFirst = ReadAll(path);
        Check(afterFirst.find("\"Affection\"") == std::string::npos,
              "after Load's own Save the Affection section is GONE -- that feature was rolled back");
        Check(afterFirst.find("GainMultiplierByLevel") == std::string::npos,
              "and so is its per-level multiplier key");
        Check(afterFirst.find("\"BattlePass\"") != std::string::npos,
              "the whole BattlePass section is still there");
        Check(afterFirst.find("Chocolate_Bar") != std::string::npos, "the Item row's class survived the rewrite");

        // 第二轮：真的重新读一遍（第二次 Load 又会 Save 一次）。这一段要**仍然**在，
        // 而且值要对得上 —— 这才叫"面板填的表不会被 Mod 的启动归一化吃掉"。
        pet::config::Config second;
        Check(second.Load(path), "the rewritten config loads again");
        Check(second.battlePass.rewards.size() == 3, "the reward table came back whole");

        const std::string afterSecond = ReadAll(path);
        Check(afterSecond.find("\"Affection\"") == std::string::npos,
              "and the removed section does not come back on a second round trip");
        Check(afterSecond.find("\"BattlePass\"") != std::string::npos, "and so is BattlePass");

        // 一次真实的保存（Save 走的是同一份 ToJson）。
        Check(second.Save(), "an explicit Save succeeds");
        const std::string afterSave = ReadAll(path);
        Check(afterSave.find("\"BattlePass\"") != std::string::npos,
              "the section is intact after an explicit Save as well");

        // 逐字段核对：面板把行写进 JSON，Mod 读出来必须一行都不少地还回文件里。
        const pet::config::BattlePassReward& statRow = second.battlePass.rewards[0];
        Check(statRow.level == 1 && statRow.type == "StatBonus" && statRow.stat == "DamageMult" &&
                  statRow.amount == 0.05 && statRow.message == "1 级礼包:伤害 +5%",
              "the StatBonus row round-tripped field for field");
        const pet::config::BattlePassReward& itemRow = second.battlePass.rewards[1];
        Check(itemRow.level == 2 && itemRow.type == "Item" && itemRow.itemClass == "Chocolate_Bar" &&
                  itemRow.count == 2,
              "the Item row round-tripped field for field");
        Check(second.battlePass.rewards[2].type == "AffectionBonus" &&
                  second.battlePass.rewards[2].message == "亲密度 +30",
              "the old AffectionBonus row is KEPT as written (dropping it would silently rewrite the file)");

        // 手改文件兜底：越界的值会被 Sanitize 夹住并**保留键**，不是删掉。
        {
            const std::filesystem::path badPath = dir / "Bad.json";
            std::ofstream out(badPath, std::ios::binary | std::ios::trunc);
            out << R"({
  "Affection": { "GainMultiplierByLevel": [-5, 1000, "oops", 1.25] },
  "BattlePass": { "Enable": true, "Rewards": [
      { "Level": 99, "Type": "Item", "ItemClass": "X", "Count": 999999 },
      { "Level": 2, "Type": "LaterThing", "Amount": 1 },
      "not an object"
  ] }
})";
            out.close();

            pet::config::Config bad;
            Check(bad.Load(badPath), "a config with out-of-range values still loads (nothing throws)");
            Check(bad.battlePass.rewards.size() == 2, "the non-object row was skipped, not fatal");
            Check(bad.battlePass.rewards[0].level <= bad.MaxLevel(),
                  "an out-of-range Level is clamped into the level table");
            Check(bad.battlePass.rewards[0].count == pet::config::kBattlePassItemCountMax,
                  "Count is clamped to the panel's 10000");
            Check(bad.battlePass.rewards[1].type == "LaterThing",
                  "an unknown Type is KEPT as written (only warned about)");

            const std::string badAfter = ReadAll(badPath);
            Check(badAfter.find("LaterThing") != std::string::npos,
                  "an unknown row survives the rewrite");
            Check(badAfter.find("\"Affection\"") == std::string::npos,
                  "and the rolled-back section is dropped even from a hand-written file");
        }

        // 老配置（没有 BattlePass 这一段）：行为必须与以前完全一样。
        {
            const std::filesystem::path oldPath = dir / "Old.json";
            std::ofstream out(oldPath, std::ios::binary | std::ios::trunc);
            out << R"({ "LogLevel": "Info", "Affection": { "Max": 1000, "GainNormal": 10 } })";
            out.close();

            pet::config::Config old;
            Check(old.Load(oldPath), "a pre-BattlePass config loads");
            Check(!old.battlePass.enable, "with BattlePass absent, Enable is false (nothing changes)");
            Check(old.battlePass.rewards.empty(), "and there are no rewards");
        }
    }

    // --- 8. 通行证状态落盘 ---------------------------------------------------
    //
    // claimed / pending 漏登记 Save 的后果比"字段消失"严重：claimed 丢了 = 玩家重启之后
    // 把每一级奖励**再领一遍**（复制），pending 丢了 = 已经排好的待领取凭空消失。
    // 所以这里真的写一次文件、真的重新 Load 一次。
    std::printf("\n[8] battle pass state survives write -> restart -> read back\n");
    {
        const std::filesystem::path dir = TempDir(L"PetModBattlePassStateTest");
        pet::store::Initialize(dir);
        pet::store::Get().SetSessionId(777);

        const std::string who = "76561198000000000";
        pet::store::Get().SetOwned(who, true, "player");
        pet::store::Get().SetLevel(who, 5);
        Check(pet::store::Get().SetBattlePass(who, {1, 2, 3}, {4, 5}), "the state is written");
        pet::store::Get().Save();

        pet::store::Initialize(dir);  // 等价于一次重启
        const auto state = pet::store::Get().GetBattlePass(who);
        Check(state.claimed == std::vector<int>({1, 2, 3}), "Claimed survived the restart");
        Check(state.pending == std::vector<int>({4, 5}), "Pending survived the restart");

        // 会话结束之后 claimed 仍然是"发过"的凭据 —— 这正是重启不会重复发的原因。
        const auto afterRestart = pet::store::Get().GetBattlePass(who);
        Check(pet::battle_pass::ClaimableLevels(afterRestart.pending, afterRestart.claimed) ==
                  std::vector<int>({4, 5}),
              "and the queue is still claimable after the restart");

        // 写坏的数组要被挡在读取侧，而不是一路带进"发过没有"的判断。
        {
            const std::filesystem::path path = dir / "PetModState.json";
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << R"({ "Version": 1, "Pets": { "steam-bad-bp": {
                "Level": 4, "Owned": true,
                "BattlePassClaimed": [1, "two", 0, -3, 2, 2],
                "BattlePassPending": "not an array" } } })";
            out.close();

            pet::store::Initialize(dir);
            const auto bad = pet::store::Get().GetBattlePass("steam-bad-bp");
            Check(bad.claimed == std::vector<int>({1, 2}),
                  "a hand-broken Claimed array is normalised (only positive integers, sorted, unique)");
            Check(bad.pending.empty(), "a non-array Pending reads as empty rather than crashing");
        }

        // 老状态文件（一个键都没有）：空队列，不报错。
        {
            const std::filesystem::path path = dir / "PetModState.json";
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << R"({ "Version": 1, "Pets": { "steam-old": { "Level": 3, "Owned": true } } })";
            out.close();

            pet::store::Initialize(dir);
            const auto old = pet::store::Get().GetBattlePass("steam-old");
            Check(old.claimed.empty() && old.pending.empty(),
                  "a pre-BattlePass state row reads as 'nothing granted, nothing queued'");
        }
    }

    std::printf("\n=== %s (%d failure%s) ===\n", g_failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED", g_failures,
                g_failures == 1 ? "" : "s");
    pet::log::Shutdown();
    return g_failures == 0 ? 0 : 1;
}
