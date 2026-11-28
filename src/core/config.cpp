#include "core/config.h"

#include <windows.h>

#include <algorithm>
#include <fstream>
#include <string>
#include <vector>

#include "core/log.h"
#include "json.hpp"
#include "pet/battle_pass.h"

namespace pet::config {
namespace {

using nlohmann::json;

Config g_config;

// 模式默认表的唯一定义。见 config.h 的 DefaultModeTuning 注释（每个数字对应哪条需求）。
//
// 用指定初始化器（designated initializer）而不是按位置写：这一行有 7 个数字，位置写法
// 只要有人加了一个字段就会整体错位，而错位之后仍然编译通过、只是数值全变了 ——
// 那是最难查的一类配置事故。
const std::vector<ModeTuning> kDefaultModeTuning = {
    // 自动 Auto —— 今天的行为，一个数都不变。
    ModeTuning{.sightRadiusMultiplier = 1.0,
               .attackRangeMultiplier = 1.0,
               .disengageMultiplier = 0.0,
               .recallDistanceMultiplier = 1.0,
               .giveUpChaseSeconds = 10,
               .stuckSecondsBeforeRecall = 8,
               .disengageCooldownSeconds = 30},
    // 护卫 Guard —— 只在主人身边打。
    ModeTuning{.sightRadiusMultiplier = 0.5,
               .attackRangeMultiplier = 1.0,
               .disengageMultiplier = 0.2,
               .recallDistanceMultiplier = 0.6,
               .giveUpChaseSeconds = 4,
               .stuckSecondsBeforeRecall = 4,
               .disengageCooldownSeconds = 30},
    // 自由 Free —— 更大的圈，但仍然会回来。
    ModeTuning{.sightRadiusMultiplier = 1.6,
               .attackRangeMultiplier = 1.5,
               .disengageMultiplier = 1.4,
               .recallDistanceMultiplier = 2.0,
               .giveUpChaseSeconds = 20,
               .stuckSecondsBeforeRecall = 12,
               .disengageCooldownSeconds = 30},
};

ModeTuning ModeFromJson(const json& node, const ModeTuning& fallback) {
    if (!node.is_object()) return fallback;
    ModeTuning out = fallback;
    out.sightRadiusMultiplier = node.value("SightRadiusMultiplier", out.sightRadiusMultiplier);
    out.attackRangeMultiplier = node.value("AttackRangeMultiplier", out.attackRangeMultiplier);
    out.disengageMultiplier = node.value("DisengageMultiplier", out.disengageMultiplier);
    out.recallDistanceMultiplier = node.value("RecallDistanceMultiplier", out.recallDistanceMultiplier);
    out.giveUpChaseSeconds = node.value("GiveUpChaseSeconds", out.giveUpChaseSeconds);
    out.stuckSecondsBeforeRecall = node.value("StuckSecondsBeforeRecall", out.stuckSecondsBeforeRecall);
    out.disengageCooldownSeconds = node.value("DisengageCooldownSeconds", out.disengageCooldownSeconds);
    return out;
}

json ModeToJson(const ModeTuning& mode) {
    return json{
        {"SightRadiusMultiplier", mode.sightRadiusMultiplier},
        {"AttackRangeMultiplier", mode.attackRangeMultiplier},
        {"DisengageMultiplier", mode.disengageMultiplier},
        {"RecallDistanceMultiplier", mode.recallDistanceMultiplier},
        {"GiveUpChaseSeconds", mode.giveUpChaseSeconds},
        {"StuckSecondsBeforeRecall", mode.stuckSecondsBeforeRecall},
        {"DisengageCooldownSeconds", mode.disengageCooldownSeconds},
    };
}

std::string ToUtf8(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}

// 2026-09-22 回滚：这里原来有一个 `NumberArrayFromJson`，唯一用途是读
// `Affection.GainMultiplierByLevel`（分级喂食倍率）。那一节配置随亲密度功能一起删掉了，
// 于是这个辅助函数也没有调用方了 —— 直接删掉，不留一个"以后可能用得上"的死函数。

json LevelToJson(const LevelProfile& level) {
    return json{
        {"Level", level.level},           {"Scale", level.scale},
        {"DamageMult", level.damageMult}, {"SpeedMult", level.speedMult},
        {"UpgradeCost", level.upgradeCost}, {"UpgradeCurrency", level.currency},
        {"BagSlots", level.bagSlots},
    };
}

LevelProfile LevelFromJson(const json& node, const LevelProfile& fallback) {
    LevelProfile out = fallback;
    out.level = node.value("Level", fallback.level);
    out.scale = node.value("Scale", fallback.scale);
    out.damageMult = node.value("DamageMult", fallback.damageMult);
    out.speedMult = node.value("SpeedMult", fallback.speedMult);
    out.upgradeCost = node.value("UpgradeCost", fallback.upgradeCost);
    out.currency = node.value("UpgradeCurrency", fallback.currency);
    out.bagSlots = node.value("BagSlots", fallback.bagSlots);
    return out;
}

std::vector<LevelProfile> DefaultLevels() {
    // 最后一列是 BagSlots。**2026-09-22 回滚之后它不再有任何作用**（口袋/背包整套删掉了），
    // 但键仍然原样读写：老配置文件里有它，面板也不该因为一次回滚就把它抹掉。
    // 值保持出厂表不动，行为是"读进来、写回去、谁也不看"。
    return {
        {1, 0.60, 5.0, 1.00, 10000, "Normal", 1},
        {2, 0.70, 7.0, 1.05, 200000, "Normal", 1},
        {3, 0.80, 8.0, 1.10, 300000, "Normal", 1},
        {4, 0.90, 15.0, 1.20, 400000, "Normal", 2},
        {5, 1.00, 20.0, 1.30, 700000, "Normal", 2},
        {6, 1.00, 25.0, 1.40, 1000000, "Normal", 2},
        {7, 1.00, 30.0, 1.50, 1200000, "Normal", 3},
        {8, 1.00, 35.0, 1.60, 1400000, "Normal", 3},
        {9, 1.05, 40.0, 1.70, 2000000, "Normal", 3},
    };
}

json ToJson(const Config& cfg) {
    json levels = json::array();
    for (const auto& level : cfg.levels) levels.push_back(LevelToJson(level));

    json out;
    out["LogLevel"] = cfg.logLevel;
    out["VerboseUeLogging"] = cfg.verboseUeLogging;
    out["StartupDiagnostics"] = cfg.startupDiagnostics;

    out["Permissions"] = {
        {"SuperAdmins", cfg.permissions.superAdmins},
        {"NormalAdmins", cfg.permissions.normalAdmins},
    };

    out["Commands"] = {
        {"Pet", cfg.commands.pet},
        {"PetOff", cfg.commands.petOff},
        {"PetCar", cfg.commands.petCar},
        {"PetUpgrade", cfg.commands.petUpgrade},
        {"PetInfo", cfg.commands.petInfo},
        {"SetPetLevel", cfg.commands.setPetLevel},
        {"SetPlayerPet", cfg.commands.setPlayerPet},
        {"RemovePlayerPet", cfg.commands.removePlayerPet},
        {"PetReload", cfg.commands.petReload},
        {"PetDebug", cfg.commands.petDebug},
        // 2026-09-22 回滚：PetAffection / PetBag / PetBagTake / PetBagGive 四个键不再输出
        // （对应指令已删除）。老配置文件里留着它们的值也不影响任何行为。
        {"PetMode", cfg.commands.petMode},
        {"PetBattlePass", cfg.commands.petBattlePass},
        {"PetClaim", cfg.commands.petClaim},
    };

    out["Pet"] = {
        {"Enable", cfg.pet.enable},
        {"PetClassPath", cfg.pet.petClassPath},
        {"TeamId", cfg.pet.teamId},
        {"MaxPetsPerPlayer", cfg.pet.maxPetsPerPlayer},
        {"SummonCooldownSeconds", cfg.pet.summonCooldownSeconds},
        {"DismissCooldownSeconds", cfg.pet.dismissCooldownSeconds},
        {"TeleportCooldownSeconds", cfg.pet.teleportCooldownSeconds},
        {"GestureTeleportCooldownSeconds", cfg.pet.gestureTeleportCooldownSeconds},
        {"AllowOnVehicle", cfg.pet.allowOnVehicle},
        {"AutoSummonOnLogin", cfg.pet.autoSummonOnLogin},
        {"AutoDismissOnLogout", cfg.pet.autoDismissOnLogout},
        {"FreeUpgrade", cfg.pet.freeUpgrade},
        {"MeleePlayRateMultiplier", cfg.pet.meleePlayRateMultiplier},
        {"AnimClassOverride", cfg.pet.animClassOverride},
        {"MeshOverride", cfg.pet.meshOverride},
        {"SkinMesh", cfg.pet.skinMesh},
        {"SkinMeshSocket", cfg.pet.skinMeshSocket},
        {"OnDemandClassLoad", cfg.pet.onDemandClassLoad},
        {"OnDemandPetClassLoad", cfg.pet.onDemandPetClassLoad},
        {"NeverTargetPlayers", cfg.pet.neverTargetPlayers},
    };

    // 通行证奖励表。整段一起输出，理由与下面 Revive 那段相同：
    // Load 结尾那次 Save() 会把 ToJson 不认识的键全部丢掉。
    //
    // 输出的是**生效值**（Sanitize 之后的 Level/Count），但 Type / Stat 保留原文 ——
    // 不认识的种类要原样留着，否则面板上那一行会在 Mod 保存一次之后消失。
    json bpRewards = json::array();
    for (const auto& reward : cfg.battlePass.rewards) {
        bpRewards.push_back(json{
            {"Level", reward.level},
            {"Type", reward.type},
            {"Stat", reward.stat},
            {"Amount", reward.amount},
            {"ItemClass", reward.itemClass},
            {"Count", reward.count},
            {"Message", reward.message},
        });
    }
    out["BattlePass"] = {
        {"Enable", cfg.battlePass.enable},
        {"RequireClaim", cfg.battlePass.requireClaim},
        {"Rewards", bpRewards},
    };

    // 2026-09-22 回滚：`Affection`（亲密度/投喂）与 `Bag`（口袋/上交/取回/容器携带）两段
    // **不再输出**。老配置文件里如果还有这两段，下次 Save 起就消失 —— 这是有意的（功能本身
    // 已经删掉，留着键会让面板显示一个不存在的旋钮）。

    // 复活（凤凰针）。主人死着的时候敲指令，延迟若干秒之后被拉起来，并从**他手里**拿走
    // 那根针。键名保持不变，语义随回滚改了口径（见 config.h 的 ReviveSettings）。
    out["Revive"] = {
        {"Enabled", cfg.revive.enable},
        {"ItemClassHint", cfg.revive.itemClassHint},
        {"ItemCount", cfg.revive.itemCount},
        {"DelaySeconds", cfg.revive.delaySeconds},
        {"DailyLimit", cfg.revive.dailyLimit},
        {"RequirePetAlive", cfg.revive.requirePetAlive},
    };

    out["Global"] = {
        {"MaxDistance", cfg.tuning.maxDistance},
        {"SightRadius", cfg.tuning.sightRadius},
        {"PeripheralAngle", cfg.tuning.peripheralAngle},
        {"SpawnOffset", cfg.tuning.spawnOffset},
        {"TeleportOffset", cfg.tuning.teleportOffset},
        {"SpawnZOffset", cfg.tuning.spawnZOffset},
        {"RotationRate", cfg.tuning.rotationRate},
        {"TickIntervalMs", cfg.tuning.tickIntervalMs},
        {"LoseTargetDistance", cfg.tuning.loseTargetDistance},
        {"AttackRange", cfg.tuning.attackRange},
        {"NonZombieTargetPenalty", cfg.tuning.nonZombieTargetPenalty},
        {"StuckDistanceTolerance", cfg.tuning.stuckDistanceTolerance},
        {"StuckSecondsBeforeRecall", cfg.tuning.stuckSecondsBeforeRecall},
    };

    // 战斗模式表。写在文件里的永远是**生效值**（Sanitize 之后的），所以运营看到
    // 的就是实际在跑的数字；键名与 pet::pet::mode::Mode 的顺序一一对应：
    // Auto / Guard / Free，也就是 自动 / 护卫 / 自由。
    json modeRows = json::array();
    for (const ModeTuning& mode : cfg.modes.perMode) modeRows.push_back(ModeToJson(mode));
    out["Modes"] = {
        {"_comment",
         "战斗模式。Auto/Guard/Free = 自动/护卫/自由。倍率作用在 Global 段的生效值上；"
         "DisengageMultiplier=0 表示该模式不做距离脱战（Auto 就是 0）。"},
        {"Auto", modeRows.size() > 0 ? modeRows[0] : json::object()},
        {"Guard", modeRows.size() > 1 ? modeRows[1] : json::object()},
        {"Free", modeRows.size() > 2 ? modeRows[2] : json::object()},
    };

    out["Levels"] = levels;
    out["_comment"] =
        "Level rows drive pet scale/damage/speed. UpgradeCost is charged in UpgradeCurrency when a player runs "
        "#pet upgrade (disable with Pet.FreeUpgrade).";
    return out;
}

}  // namespace

bool Permissions::IsSuperAdmin(const std::string& steamId) const {
    return std::find(superAdmins.begin(), superAdmins.end(), steamId) != superAdmins.end();
}

bool Permissions::IsNormalAdmin(const std::string& steamId) const {
    return std::find(normalAdmins.begin(), normalAdmins.end(), steamId) != normalAdmins.end();
}

bool Permissions::IsAnyAdmin(const std::string& steamId) const {
    return IsSuperAdmin(steamId) || IsNormalAdmin(steamId);
}

// --- 战斗模式表 --------------------------------------------------------------
//
// 这两个函数放在匿名命名空间之外，因为 Config::Load / Config::Sanitize 以及
// pet::pet::mode::ResolvePolicy 都要用它们，而表的默认值必须只有一个来源。

const std::vector<ModeTuning>& DefaultModeTuning() { return kDefaultModeTuning; }

const ModeTuning& ModeSettings::For(int modeIndex) const {
    // 越界（配置里少写了行、或者 Mode 的值传坏了）一律回落到 Auto：Auto 是"什么都不改"，
    // 所以这是唯一一个不会因为一次越界就改变宠物行为的答案。
    if (modeIndex < 0 || modeIndex >= static_cast<int>(perMode.size())) {
        return kDefaultModeTuning.front();
    }
    return perMode[static_cast<size_t>(modeIndex)];
}

void ModeSettings::Sanitize() {
    for (size_t index = 0; index < kDefaultModeTuning.size(); ++index) {
        if (index >= perMode.size()) perMode.push_back(kDefaultModeTuning[index]);
    }
    // 多出来的行直接丢掉：模式的数量是编译期定的，多一行只可能是旧文件留下的。
    perMode.resize(kDefaultModeTuning.size());

    for (ModeTuning& mode : perMode) {
        mode.sightRadiusMultiplier = std::clamp(mode.sightRadiusMultiplier, kSightRadiusMultiplierMin,
                                                kSightRadiusMultiplierMax);
        mode.attackRangeMultiplier = std::clamp(mode.attackRangeMultiplier, kAttackRangeMultiplierMin,
                                                kAttackRangeMultiplierMax);
        mode.disengageMultiplier = std::clamp(mode.disengageMultiplier, kDisengageMultiplierMin,
                                              kDisengageMultiplierMax);
        mode.recallDistanceMultiplier = std::clamp(mode.recallDistanceMultiplier,
                                                   kRecallDistanceMultiplierMin,
                                                   kRecallDistanceMultiplierMax);
        mode.giveUpChaseSeconds =
            std::clamp(mode.giveUpChaseSeconds, kGiveUpChaseSecondsMin, kGiveUpChaseSecondsMax);
        mode.stuckSecondsBeforeRecall =
            std::clamp(mode.stuckSecondsBeforeRecall, kStuckSecondsMin, kStuckSecondsMax);
        mode.disengageCooldownSeconds = std::clamp(mode.disengageCooldownSeconds,
                                                   kDisengageCooldownSecondsMin,
                                                   kDisengageCooldownSecondsMax);
    }
}

std::filesystem::path DefaultConfigDirectory() {
    wchar_t buf[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::filesystem::path host(buf);
    // <root>\SCUM\Binaries\Win64\SCUMServer.exe -> <root>\SCUM\Saved\Config\WindowsServer
    return host.parent_path().parent_path().parent_path() / "Saved" / "Config" / "WindowsServer";
}

std::filesystem::path DefaultConfigPath() { return DefaultConfigDirectory() / "PetMod.json"; }

bool Config::Load(const std::filesystem::path& path) {
    sourcePath = path;
    levels = DefaultLevels();
    // 战斗模式的默认表也在这里铺好，原因和 levels / bag.tiers 一样：文件里没有 Modes 段
    // （第一次升级到这个版本）时它不能是空表，否则 ResolvePolicy 会拿到"没有这一行"。
    // 之后 Sanitize 再夹一次，落盘的就是生效值。
    modes.perMode = kDefaultModeTuning;
    // 2026-09-22 回滚：这里原来还要给 `Bag.Tiers` 铺一张默认档位表。口袋/背包整套删掉之后，
    // 没有档位表这回事了 —— 于是也没有"文件里没有这一段"的缝要补。

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        log::Warn("Config not found at {}, writing defaults", ToUtf8(path));
        std::filesystem::create_directories(path.parent_path(), ec);
        // 先 Sanitize 再写。以前这里直接 Save()，于是"第一次启动"和"以后每次启动"落盘的
        // 文件不是同一份东西 —— 比如 Levels[].BagSlots 是 Sanitize 才填上的，那样第一次
        // 写出去的文件里全是 0，重启一次才变成真实档位。同一份配置不该有两种写法。
        Sanitize();
        Save();
        return true;
    }

    std::ifstream file(path);
    if (!file) {
        log::Error("Cannot open config {}", ToUtf8(path));
        return false;
    }

    json root = json::parse(file, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        log::Error("Config {} is not valid JSON; keeping defaults", ToUtf8(path));
        return false;
    }

    logLevel = root.value("LogLevel", logLevel);

    verboseUeLogging = root.value("VerboseUeLogging", verboseUeLogging);
    startupDiagnostics = root.value("StartupDiagnostics", startupDiagnostics);

    if (root.contains("Permissions") && root["Permissions"].is_object()) {
        const auto& perms = root["Permissions"];
        permissions.superAdmins = perms.value("SuperAdmins", permissions.superAdmins);
        permissions.normalAdmins = perms.value("NormalAdmins", permissions.normalAdmins);
    }

    if (root.contains("Commands") && root["Commands"].is_object()) {
        const auto& c = root["Commands"];
        commands.pet = c.value("Pet", commands.pet);
        commands.petOff = c.value("PetOff", commands.petOff);
        commands.petCar = c.value("PetCar", commands.petCar);
        commands.petUpgrade = c.value("PetUpgrade", commands.petUpgrade);
        commands.petInfo = c.value("PetInfo", commands.petInfo);
        commands.setPetLevel = c.value("SetPetLevel", commands.setPetLevel);
        commands.setPlayerPet = c.value("SetPlayerPet", commands.setPlayerPet);
        commands.removePlayerPet = c.value("RemovePlayerPet", commands.removePlayerPet);
        commands.petReload = c.value("PetReload", commands.petReload);
        commands.petDebug = c.value("PetDebug", commands.petDebug);
        // 2026-09-22 回滚：PetAffection / PetBag / PetBagTake / PetBagGive 四个键不再读取
        // ——对应指令已经删除。老配置文件里留着它们的值也不影响任何行为。
        commands.petMode = c.value("PetMode", commands.petMode);
        commands.petBattlePass = c.value("PetBattlePass", commands.petBattlePass);
        commands.petClaim = c.value("PetClaim", commands.petClaim);
    }

    if (root.contains("Pet") && root["Pet"].is_object()) {
        const auto& p = root["Pet"];
        pet.enable = p.value("Enable", pet.enable);
        pet.petClassPath = p.value("PetClassPath", pet.petClassPath);
        pet.teamId = p.value("TeamId", pet.teamId);
        pet.maxPetsPerPlayer = p.value("MaxPetsPerPlayer", pet.maxPetsPerPlayer);
        pet.summonCooldownSeconds = p.value("SummonCooldownSeconds", pet.summonCooldownSeconds);
        pet.dismissCooldownSeconds = p.value("DismissCooldownSeconds", pet.dismissCooldownSeconds);
        pet.teleportCooldownSeconds = p.value("TeleportCooldownSeconds", pet.teleportCooldownSeconds);
        pet.gestureTeleportCooldownSeconds =
            p.value("GestureTeleportCooldownSeconds", pet.gestureTeleportCooldownSeconds);
        pet.allowOnVehicle = p.value("AllowOnVehicle", pet.allowOnVehicle);
        pet.autoSummonOnLogin = p.value("AutoSummonOnLogin", pet.autoSummonOnLogin);
        pet.autoDismissOnLogout = p.value("AutoDismissOnLogout", pet.autoDismissOnLogout);
        pet.freeUpgrade = p.value("FreeUpgrade", pet.freeUpgrade);
        pet.meleePlayRateMultiplier = p.value("MeleePlayRateMultiplier", pet.meleePlayRateMultiplier);
        pet.animClassOverride = p.value("AnimClassOverride", pet.animClassOverride);
        pet.meshOverride = p.value("MeshOverride", pet.meshOverride);
        pet.skinMesh = p.value("SkinMesh", pet.skinMesh);
        pet.skinMeshSocket = p.value("SkinMeshSocket", pet.skinMeshSocket);
        pet.onDemandClassLoad = p.value("OnDemandClassLoad", pet.onDemandClassLoad);
        pet.onDemandPetClassLoad = p.value("OnDemandPetClassLoad", pet.onDemandPetClassLoad);
        pet.neverTargetPlayers = p.value("NeverTargetPlayers", pet.neverTargetPlayers);
    }

    // 2026-09-22 回滚：`Affection`（亲密度/投喂）与 `Bag`（口袋/上交/取回/容器携带）两段
    // **不再读取**。老配置文件里还有这两段，读到这里会被整个忽略，下一次 Save 起不再写出。
    // 这不是"兼容层坏掉了"，而是这两块功能本身已经删掉（见 docs/回滚-20260922-只保留复活.md）。
    // 通行证奖励表。逐字段读，写法与 Bag.Tiers 那一段一致（`!node.is_object()` 就跳过，
    // 不因为一行坏数据把整段配置判死）。缺整段 -> Enable 保持 false。
    if (root.contains("BattlePass") && root["BattlePass"].is_object()) {
        const auto& bp = root["BattlePass"];
        battlePass.enable = bp.value("Enable", battlePass.enable);
        battlePass.requireClaim = bp.value("RequireClaim", battlePass.requireClaim);
        if (bp.contains("Rewards") && bp["Rewards"].is_array()) {
            std::vector<BattlePassReward> parsed;
            for (const auto& node : bp["Rewards"]) {
                if (!node.is_object()) continue;
                BattlePassReward reward;
                reward.level = node.value("Level", reward.level);
                reward.type = node.value("Type", reward.type);
                reward.stat = node.value("Stat", reward.stat);
                reward.amount = node.value("Amount", reward.amount);
                reward.itemClass = node.value("ItemClass", reward.itemClass);
                reward.count = node.value("Count", reward.count);
                reward.message = node.value("Message", reward.message);
                parsed.push_back(std::move(reward));
            }
            battlePass.rewards = std::move(parsed);
        }
    }

    // 2026-09-22 回滚：`Bag`（口袋/上交/取回/容器携带）这一段的读取也删掉了。老配置文件里
    // 还有它，读到这一行会被整个忽略，下一次 Save 起不再写出。

    // 复活（凤凰针）。旧文件里没有这一段 -> 全部走默认值（开启、凤凰针、5 秒、每天 1 次），
    // 与 BattlePass / Bag 那两段同一个写法：缺整段不等于关掉，只等于"用默认"。
    if (root.contains("Revive") && root["Revive"].is_object()) {
        const auto& r = root["Revive"];
        revive.enable = r.value("Enabled", revive.enable);
        revive.itemClassHint = r.value("ItemClassHint", revive.itemClassHint);
        revive.itemCount = r.value("ItemCount", revive.itemCount);
        revive.delaySeconds = r.value("DelaySeconds", revive.delaySeconds);
        revive.dailyLimit = r.value("DailyLimit", revive.dailyLimit);
        revive.requirePetAlive = r.value("RequirePetAlive", revive.requirePetAlive);
    }

    if (root.contains("Global") && root["Global"].is_object()) {
        const auto& g = root["Global"];
        tuning.maxDistance = g.value("MaxDistance", tuning.maxDistance);
        tuning.sightRadius = g.value("SightRadius", tuning.sightRadius);
        tuning.peripheralAngle = g.value("PeripheralAngle", tuning.peripheralAngle);
        tuning.spawnOffset = g.value("SpawnOffset", tuning.spawnOffset);
        tuning.teleportOffset = g.value("TeleportOffset", tuning.teleportOffset);
        tuning.spawnZOffset = g.value("SpawnZOffset", tuning.spawnZOffset);
        tuning.rotationRate = g.value("RotationRate", tuning.rotationRate);
        tuning.tickIntervalMs = g.value("TickIntervalMs", tuning.tickIntervalMs);
        tuning.loseTargetDistance = g.value("LoseTargetDistance", tuning.loseTargetDistance);
        tuning.attackRange = g.value("AttackRange", tuning.attackRange);
        tuning.nonZombieTargetPenalty =
            g.value("NonZombieTargetPenalty", tuning.nonZombieTargetPenalty);
        tuning.stuckDistanceTolerance = g.value("StuckDistanceTolerance", tuning.stuckDistanceTolerance);
        tuning.stuckSecondsBeforeRecall = g.value("StuckSecondsBeforeRecall", tuning.stuckSecondsBeforeRecall);
    }

    // 战斗模式。三行各自独立读取：只写 Modes.Guard 的那份配置不会把 Auto/Free 变成空行
    // —— 缺的键按默认表补，这正是"只调一个模式"应该有的行为。
    if (root.contains("Modes") && root["Modes"].is_object()) {
        const auto& m = root["Modes"];
        modes.Sanitize();  // 先铺满默认表，再逐行覆盖
        static constexpr const char* kModeKeys[3] = {"Auto", "Guard", "Free"};
        for (int index = 0; index < 3 && index < static_cast<int>(modes.perMode.size()); ++index) {
            if (!m.contains(kModeKeys[index])) continue;
            modes.perMode[static_cast<size_t>(index)] =
                ModeFromJson(m[kModeKeys[index]], modes.perMode[static_cast<size_t>(index)]);
        }
    }

    if (root.contains("Levels") && root["Levels"].is_array()) {
        std::vector<LevelProfile> parsed;
        for (const auto& node : root["Levels"]) {
            if (!node.is_object()) continue;
            LevelProfile fallback;
            fallback.level = static_cast<int>(parsed.size()) + 1;
            parsed.push_back(LevelFromJson(node, fallback));
        }
        if (!parsed.empty()) levels = std::move(parsed);
    }

    // Keep the on-disk file in sync so newly added keys become visible.
    Save();
    Sanitize();
    return true;
}

bool Config::Save() const {
    if (sourcePath.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(sourcePath.parent_path(), ec);

    std::ofstream file(sourcePath, std::ios::binary | std::ios::trunc);
    if (!file) {
        log::Error("Cannot write config {}", ToUtf8(sourcePath));
        return false;
    }
    file << ToJson(*this).dump(4);
    return true;
}

void Config::Sanitize() {
    // Level table must be contiguous 1..N
    std::sort(levels.begin(), levels.end(),
              [](const LevelProfile& a, const LevelProfile& b) { return a.level < b.level; });
    for (size_t i = 0; i < levels.size(); ++i) levels[i].level = static_cast<int>(i) + 1;

    for (auto& level : levels) {
        level.scale = std::clamp(level.scale, 0.05, 20.0);
        level.damageMult = std::clamp(level.damageMult, 0.0, 1000.0);
        level.speedMult = std::clamp(level.speedMult, 0.1, 20.0);
        level.upgradeCost = std::max<long long>(0, level.upgradeCost);
        if (level.currency.empty()) level.currency = "Normal";
    }

    tuning.tickIntervalMs = std::clamp(tuning.tickIntervalMs, 50, 5000);
    tuning.maxDistance = std::clamp(tuning.maxDistance, 200.0, 100000.0);
    tuning.teleportOffset = std::clamp(tuning.teleportOffset, 50.0, 5000.0);
    tuning.spawnOffset = std::clamp(tuning.spawnOffset, 50.0, 5000.0);
    tuning.attackRange = std::clamp(tuning.attackRange, 50.0, 2000.0);
    // 15000 or more reproduces the old "zombies only" behaviour exactly: the penalty alone
    // then equals the sight radius, so no non-zombie can ever win the comparison.
    tuning.nonZombieTargetPenalty = std::clamp(tuning.nonZombieTargetPenalty, 0.0, 15000.0);
    tuning.stuckSecondsBeforeRecall = std::clamp(tuning.stuckSecondsBeforeRecall, 2, 120);

    // 战斗模式的倍率。夹在这里而不是在 pet_mode.cpp 里，是为了让 PetMod.json 落盘的
    // 就是生效值：运营写 8.0 的视野倍率时，文件里会自己变成 5.0，他一眼能看到被夹了，
    // 而不是对着一份"看起来生效、实际没生效"的配置怀疑宠物为什么不听话。
    modes.Sanitize();

    pet.maxPetsPerPlayer = std::clamp(pet.maxPetsPerPlayer, 1, 8);
    pet.summonCooldownSeconds = std::clamp(pet.summonCooldownSeconds, 0, 86400);
    pet.dismissCooldownSeconds = std::clamp(pet.dismissCooldownSeconds, 0, 86400);
    pet.teleportCooldownSeconds = std::clamp(pet.teleportCooldownSeconds, 0, 86400);
    // Attack speed. 0 and below means "use the mod's built-in constant", so it is a legal
    // value and not an error; the upper bound keeps a typo (16 for 1.6) from turning the
    // pet's animation into a single frame that nothing can read.
    pet.meleePlayRateMultiplier = std::clamp(pet.meleePlayRateMultiplier, 0.0, 10.0);

    // 2026-09-22 回滚：`Affection`（亲密度/投喂，含分级倍率）与 `Bag`（口袋/上交/取回/容器携带，
    // 含档位表与逐级 BagSlots 的补全）两段 Sanitize 全部删除 —— 那两块功能已经不在代码里了，
    // 没有可夹的数值。`Levels[].BagSlots` 这个键仍然原样读写（老配置文件里有它），但没有任何
    // 代码读它的值。

    // 通行证奖励表。**保留未知行**（面板也允许、只提示），只把能夹的数值夹住：
    // 运营手写的一行 Type=LaterThing 是给以后版本的 Mod 留的，这里删掉它就再也没了。
    //
    // Level 夹到 [1, MaxLevel()]：一份只写了 2 行 Levels 的配置不该让"5 级发东西"变成 2 级
    // 发东西 —— 但奖励表的触发点本来就只在升级路径上，越界的那一行永远不会触发，
    // 所以这里既夹数值（落盘写生效值）也记一条 Warn（让人看得见）。
    for (size_t index = 0; index < battlePass.rewards.size(); ++index) {
        BattlePassReward& reward = battlePass.rewards[index];
        const int rawLevel = reward.level;
        reward.level = std::clamp(reward.level, 1, std::max(1, MaxLevel()));
        if (rawLevel != reward.level) {
            log::Warn("BattlePass.Rewards[{}].Level={} is outside 1..{} -- clamped to {} (this row will then "
                      "fire at that level)",
                      index, rawLevel, std::max(1, MaxLevel()), reward.level);
        }
        reward.count = std::clamp(reward.count, 1, kBattlePassItemCountMax);
        // 面板把 Message 限到 200 字：超长的那一句会被聊天框截断，与其让运营以为发出去了，
        // 不如在这里截断并记一条。
        if (reward.message.size() > kBattlePassMessageMaxChars) {
            log::Warn("BattlePass.Rewards[{}].Message is {} chars (limit {}); truncated",
                      index, reward.message.size(), kBattlePassMessageMaxChars);
            reward.message.resize(kBattlePassMessageMaxChars);
        }
        // Type / Stat 不认识的**保留**，但必须记一条 Warn：一行永远不生效的奖励如果只留在
        // 文件里，运营看到的表和他得到的行为不一致，而日志是唯一能对上账的地方。
        // 判定表与 battle_pass.cpp 共用（IsRewardRowUsable），不在这里另抄一份。
        if (!battle_pass::IsRewardRowUsable(reward)) {
            log::Warn("BattlePass.Rewards[{}] (Level={}, Type='{}', Stat='{}') is not usable and will be "
                      "skipped; the row is kept as written",
                      index, reward.level, reward.type, reward.stat);
        }
    }
    if (battlePass.enable && battlePass.rewards.empty()) {
        log::Info("BattlePass.Enable is true but Rewards is empty -- nothing will be granted");
    }

    // 复活。上限都是"能把服务器搞坏"的那一侧：延迟夹到 5 分钟以内（再长就等于
    // 玩家以为指令没生效，会一直敲），每日次数夹到 0..100（0 = 不限）。
    //
    // 2026-09-22 回滚：这里原来还有一整块 `Bag`（口袋/档位表/逐级 BagSlots）的 Sanitize。
    // 全部删除 —— 那套功能已经不在代码里了。`Levels[].BagSlots` 这个键仍然原样读写，
    // 但没有任何代码读它的值（见 config.h 里 LevelProfile::bagSlots 的注释）。
    //
    // `ItemCount` 现在**恒为 1**：手里的物品是一件 actor，"拿走"销毁的就是那一个整 actor，
    // 所以"要几个"在手这条路上没有意义。配置里写了别的值会被夹回 1 并留下一条 Warn ——
    // 静默夹掉会让运营以为"3 个针"还在生效。
    if (revive.itemCount != 1) {
        log::Warn("Revive.ItemCount={} -- the needle leaves the hand as ONE whole item, so exactly one is "
                  "consumed per rescue; clamped to 1",
                  revive.itemCount);
    }
    revive.itemCount = 1;
    revive.delaySeconds = std::clamp(revive.delaySeconds, 1, 300);
    revive.dailyLimit = std::clamp(revive.dailyLimit, 0, 100);
    if (revive.enable && revive.itemClassHint.empty()) {
        // 认不出该拿哪一种就不该开这条路 —— 否则调用方只能"随便挑一个"或者"不扣"，
        // 两种都不是这条功能该有的样子。默认值非空，所以这只会被"运营把它清空了"触发。
        log::Warn("Revive.Enabled is true but Revive.ItemClassHint is empty -- the rescue will refuse to run "
                  "(it would not know which held item to take)");
    }
}

const LevelProfile& Config::LevelFor(int level) const {
    const int clamped = std::clamp(level, 1, static_cast<int>(levels.size()));
    return levels[static_cast<size_t>(clamped) - 1];
}

int Config::MaxLevel() const { return static_cast<int>(levels.size()); }

bool Config::IsValidLevel(int level) const { return level >= 1 && level <= MaxLevel(); }

Config& Get() { return g_config; }

bool Initialize() {
    g_config = Config{};
    const bool ok = g_config.Load(DefaultConfigPath());
    if (!ok) {
        log::Warn("Falling back to built-in defaults");
        g_config.levels = DefaultLevels();
        g_config.Sanitize();
    }
    log::Info("Config loaded: Pet.Enable={} MaxLevel={} PetClass={}", g_config.pet.enable, g_config.MaxLevel(),
              g_config.pet.petClassPath);
    return ok;
}

void Shutdown() {}

}  // namespace pet::config
