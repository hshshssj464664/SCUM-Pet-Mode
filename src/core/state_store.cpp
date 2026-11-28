#include "core/state_store.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <fstream>
#include <string>
#include <utility>

#include "core/log.h"
#include "json.hpp"
#include "pet/battle_pass.h"

namespace pet::store {
namespace {

using nlohmann::json;

StateStore g_store;

int64_t NowUnixSeconds() { return static_cast<int64_t>(::time(nullptr)); }

// 服务器本地日历日，YYYYMMDD。
//
// 用本地时间而不是 UTC：每日上限是给运营看的"今天"，服务器所在时区的日历日才是
// 玩家和运营共同理解的那一天。
int TodayKey() {
    ::SYSTEMTIME now{};
    ::GetLocalTime(&now);
    return static_cast<int>(now.wYear) * 10000 + static_cast<int>(now.wMonth) * 100 +
           static_cast<int>(now.wDay);
}

// 读一个整数键，任何不像整数的值（null、字符串、小数、越界）都退回 `fallback`。
//
// 这里刻意不用 json::value<int>：它内部是 get<int>()，遇到错误类型会抛异常，
// 而抛在 Load 里就等于整份状态文件读不出来 —— 一份写坏的亲密度值绝不能连累
// 宠物记录。手写一遍比较啰嗦，但失败路径是"这一个字段用默认值"。
//
// 浮点值是明确拒绝的，不是截断：12.5 变成 12，等于把一个写坏的数字当成有效数据
// 悄悄收下 —— 这几个字段只可能是我们自己写出去的整数（测试里正是这条抓出来的）。
int IntOr(const json& node, const char* key, int fallback) {
    if (!node.is_object() || !node.contains(key)) return fallback;
    const json& field = node[key];
    if (!field.is_number_integer() && !field.is_number_unsigned()) return fallback;

    const int64_t raw = field.get<int64_t>();
    if (raw < INT32_MIN || raw > INT32_MAX) return fallback;
    return static_cast<int>(raw);
}

bool ReplaceFileAtomically(const std::filesystem::path& target, const std::string& contents) {
    const std::filesystem::path temp = target.wstring() + L".tmp";

    {
        std::ofstream file(temp, std::ios::binary | std::ios::trunc);
        if (!file) return false;
        file << contents;
        file.flush();
        if (!file) return false;
    }

    if (::MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
        log::Error("MoveFileEx failed for {} (GetLastError={})", target.string(), ::GetLastError());
        std::error_code ec;
        std::filesystem::remove(temp, ec);
        return false;
    }
    return true;
}

}  // namespace

std::string NormalizeSteamId(std::string steamId) {
    // 去掉**所有** NUL（不只是结尾的）和首尾空白。
    //
    // 只去结尾会漏掉转换过程中夹在中间的 NUL，而"所有 NUL 都不属于 steamId"是这里唯一
    // 需要成立的前提 —— steamId 是纯数字，一个 NUL 都不该有。去掉全部是安全的，而且是
    // 幂等的，所以调用方可以放心地对已经归一化过的字符串再调一次。
    std::string out;
    out.reserve(steamId.size());
    for (const char c : steamId) {
        if (c != '\0') out.push_back(c);
    }

    size_t begin = 0;
    size_t end = out.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(out[begin])) != 0) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(out[end - 1])) != 0) --end;
    return out.substr(begin, end - begin);
}

bool StateStore::Load(const std::filesystem::path& path) {
    std::scoped_lock lock(mutex_);
    path_ = path;
    records_.clear();
    dirty_ = false;

    std::error_code ec;
    if (!std::filesystem::exists(path_, ec)) {
        log::Info("No existing state file at {}; starting empty", path_.string());
        return true;
    }

    std::ifstream file(path_);
    if (!file) {
        log::Error("Cannot open state file {}", path_.string());
        return false;
    }

    json root = json::parse(file, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        log::Error("State file {} is corrupt; starting empty (old file preserved)", path_.string());
        return false;
    }

    const auto& pets = root.contains("Pets") ? root["Pets"] : json::object();
    if (pets.is_object()) {
        for (auto it = pets.begin(); it != pets.end(); ++it) {
            if (!it.value().is_object()) continue;
            PetRecord record;
            record.steamId = it.key();
            record.level = it.value().value("Level", 1);
            record.name = it.value().value("Name", std::string{});
            record.owned = it.value().value("Owned", false);
            record.purchasedAt = it.value().value("PurchasedAt", static_cast<int64_t>(0));
            record.lastSeenAt = it.value().value("LastSeenAt", static_cast<int64_t>(0));
            record.petClass = it.value().value("PetClass", std::string{});
            record.petX = it.value().value("PetX", 0.0);
            record.petY = it.value().value("PetY", 0.0);
            record.petZ = it.value().value("PetZ", 0.0);
            record.petActive = it.value().value("PetActive", false);
            record.petSession = it.value().value("PetSession", static_cast<uint64_t>(0));
            // 2026-09-22 回滚：这里原来读亲密度（Affection/AffectionToday/AffectionDay）、
            // 口袋（BagItems / BagItem* / BagGive* / BagState / BagUpdatedAt）与容器
            // （BagActor* 九个键）三组字段。那三组功能整体删掉了，所以这里也不再读它们 ——
            // 老文件里那些键会被忽略，下一次 Save 起不再出现。
            // 复活的每日额度。旧文件没有这两个键 -> 0 次 + 第 0 天，也就是"今天还没用过"。
            record.rescueUsedToday = IntOr(it.value(), "RescueUsedToday", 0);
            record.rescueDay = IntOr(it.value(), "RescueDay", 0);
            // 战斗模式。旧文件没有这个键 -> 空串 = 默认模式（自动），不需要迁移脚本。
            record.combatMode = it.value().value("CombatMode", std::string{});
            // 通行证。旧文件没有这两个键 -> 空数组 = 什么都没发过，不需要迁移脚本。
            // 读进来的等级数组先规范化（去重、升序、只留正数）：一份手改坏的文件不能让
            // "这一级发过没有"的判断出错，那会直接变成重复发放。
            const json& row = it.value();
            if (row.contains("BattlePassClaimed") && row["BattlePassClaimed"].is_array()) {
                for (const auto& node : row["BattlePassClaimed"]) {
                    if (node.is_number_integer()) record.battlePassClaimed.push_back(node.get<int>());
                }
            }
            if (row.contains("BattlePassPending") && row["BattlePassPending"].is_array()) {
                for (const auto& node : row["BattlePassPending"]) {
                    if (node.is_number_integer()) record.battlePassPending.push_back(node.get<int>());
                }
            }
            record.battlePassClaimed = battle_pass::NormalizeLevels(std::move(record.battlePassClaimed));
            record.battlePassPending = battle_pass::NormalizeLevels(std::move(record.battlePassPending));
            records_.emplace(record.steamId, std::move(record));
        }
    }

    log::Info("Loaded {} pet record(s) from {}", records_.size(), path_.string());
    return true;
}

bool StateStore::Save() {
    std::scoped_lock lock(mutex_);

    json pets = json::object();
    for (const auto& [steamId, record] : records_) {
        // 2026-09-22 回滚：这里原来还要序列化亲密度、口袋（BagItems 数组 + 三个单槽旧键）
        // 与容器（BagActor* 九个键）三组字段。功能删掉之后字段也删了，所以这里只剩
        // "等级 / 宠物 / 模式 / 通行证 / 复活额度"这些还在用的键。
        pets[steamId] = json{
            {"Level", record.level},
            {"Name", record.name},
            {"Owned", record.owned},
            {"PurchasedAt", record.purchasedAt},
            {"LastSeenAt", record.lastSeenAt},
            {"PetClass", record.petClass},
            {"PetX", record.petX},
            {"PetY", record.petY},
            {"PetZ", record.petZ},
            {"PetActive", record.petActive},
            {"PetSession", record.petSession},
            // 复活的每日额度。与 Load 一一对应 —— 这两个键漏掉的后果是"重启就可以无限复活"。
            {"RescueUsedToday", record.rescueUsedToday},
            {"RescueDay", record.rescueDay},
            // 战斗模式。与 Load 一一对应 —— Save 写的是固定键集合，这里漏一个键
            // 就等于那个字段在下一次重启时凭空消失（静默，不报错）。
            {"CombatMode", record.combatMode},
            // 通行证。与 Load 一一对应，而且这两个键漏掉的后果比"字段消失"严重得多：
            // claimed 丢了 = 玩家重启之后把每一级奖励**再领一遍**（复制），pending 丢了
            // = 已经排好的待领取凭空消失。两处必须同时登记。
            {"BattlePassClaimed", record.battlePassClaimed},
            {"BattlePassPending", record.battlePassPending},
        };
    }

    json root;
    // 版本号的历史（每一版都只是"给读的人留个记号"：读侧对缺键一律有默认值）。
    //   3: BagItemClass / BagItemLabel / BagItemCount / BagState / BagGiveDeadline / BagUpdatedAt
    //   4: BagActorName / BagActorClass / BagActorLabel / BagActorSocket / BagActorState /
    //      BagActorX / BagActorY / BagActorZ / BagActorUpdatedAt（容器真 actor 记录）
    //   5: BagItems 数组 + BagGiveClass + 复活的每日额度 RescueUsedToday / RescueDay
    //   6: **2026-09-22 回滚** —— 上面 3/4/5 里跟亲密度、口袋、容器有关的键全部不再写出。
    //      提到 6 是为了让"这一行是回滚之后写的"在文件里一眼可辨；读侧对老版本照旧全部
    //      能读（缺键有默认值），只是那三组字段读进来也不再有人使用。
    root["Version"] = 6;
    root["SavedAt"] = NowUnixSeconds();
    root["Pets"] = pets;

    if (path_.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);

    if (!ReplaceFileAtomically(path_, root.dump(2))) {
        log::Error("Failed to persist state to {}", path_.string());
        return false;
    }
    dirty_ = false;
    lastSaveTick_ = static_cast<int64_t>(::GetTickCount64());
    return true;
}

void StateStore::MaybeAutosave(int seconds) {
    {
        std::scoped_lock lock(mutex_);
        if (!dirty_) return;
        const int64_t now = static_cast<int64_t>(::GetTickCount64());
        if (lastSaveTick_ != 0 && (now - lastSaveTick_) < static_cast<int64_t>(seconds) * 1000) return;
    }
    Save();
}

bool StateStore::TryGet(const std::string& steamId, PetRecord& out) const {
    std::scoped_lock lock(mutex_);

    // 归一化查找，而不是一次裸 find。
    //
    // 线上状态文件里真的存在一条 NUL 结尾的脏 key "76561198000000000\u0000"（Level 1、
    // Owned false、全零），和正常的 "76561198000000000"（Level 9、player）并存。裸 find
    // 会把同一个玩家劈成两条记录：一条写、另一条读，表现就是"背包里的东西没了"、
    // "等级变回 1 了"。这里只保证**查找**不会分裂；脏记录本身不动，不重写整个状态文件。
    const std::string query = NormalizeSteamId(steamId);
    if (query.empty()) return false;
    for (const auto& [key, record] : records_) {
        if (NormalizeSteamId(key) == query) {
            out = record;
            return true;
        }
    }
    return false;
}

PetRecord StateStore::Ensure(const std::string& steamId) {
    // 归一化之后才建行。
    //
    // 这是脏 key 唯一真正会造成**新**问题的入口：状态文件里已经有一条 NUL 结尾的
    // "76561198000000000\u0000"，如果 Ensure 拿一个带 NUL 的 id 去 try_emplace，会建出
    // **第三条**记录，然后等级写一条、背包查另一条，表现就是物品凭空消失。
    // 原则是"只建不分裂"：已存在的行原样返回（键保持它在文件里的写法），不存在才按
    // 归一化后的 id 新建。踩到 NUL 的 id 现在不可能再制造第二条记录。
    const std::string key = NormalizeSteamId(steamId);
    if (key.empty()) return PetRecord{};

    std::scoped_lock lock(mutex_);
    for (auto& [existingKey, existing] : records_) {
        if (NormalizeSteamId(existingKey) == key) return existing;
    }

    auto [it, inserted] = records_.try_emplace(key);
    if (inserted) {
        it->second.steamId = key;
        it->second.lastSeenAt = NowUnixSeconds();
        dirty_ = true;
    }
    return it->second;
}

// 2026-09-22 回滚：GetAffection / AddAffection / SetAffection 三个实现连同头文件里的声明
// 一起删除 —— 亲密度那一整套功能（含喂食、升级奖励里的 AffectionBonus）已经不在了。
// `FindNormalizedLocked` 留着：模式、通行证、复活额度、宠物位置都还在用它。

PetRecord* StateStore::FindNormalizedLocked(const std::string& steamId, bool create) {
    const std::string key = NormalizeSteamId(steamId);
    if (key.empty()) return nullptr;

    for (auto& [existingKey, existing] : records_) {
        if (NormalizeSteamId(existingKey) == key) return &existing;
    }
    if (!create) return nullptr;

    auto [it, inserted] = records_.try_emplace(key);
    if (inserted) {
        it->second.steamId = key;
        it->second.lastSeenAt = NowUnixSeconds();
    }
    return &it->second;
}

bool StateStore::SetOwned(const std::string& steamId, bool owned, const std::string& name) {
    std::scoped_lock lock(mutex_);
    auto& record = records_[steamId];
    record.steamId = steamId;
    record.owned = owned;
    if (!name.empty()) record.name = name;
    if (owned && record.purchasedAt == 0) record.purchasedAt = NowUnixSeconds();
    record.lastSeenAt = NowUnixSeconds();
    dirty_ = true;
    return true;
}

bool StateStore::SetLevel(const std::string& steamId, int level) {
    std::scoped_lock lock(mutex_);
    auto& record = records_[steamId];
    record.steamId = steamId;
    record.level = level;
    record.lastSeenAt = NowUnixSeconds();
    dirty_ = true;
    return true;
}

bool StateStore::Remove(const std::string& steamId) {
    std::scoped_lock lock(mutex_);
    // 归一化之后删：传进来带 NUL 的 id 也必须删掉真的那一条，否则 #移除宠物 会"成功"
    // 而玩家的记录原封不动 —— 脏 key 那条空记录反而留了下来。
    const std::string query = NormalizeSteamId(steamId);
    bool erased = false;
    for (auto it = records_.begin(); it != records_.end();) {
        if (NormalizeSteamId(it->first) == query) {
            it = records_.erase(it);
            erased = true;
        } else {
            ++it;
        }
    }
    if (erased) dirty_ = true;
    return erased;
}

// 2026-09-22 回滚：这里原来有 `TryGetBag` 与 `SetBag` 两个实现（口袋的读侧结构校验 +
// 整袋写入）。口袋/上交/取回那一整套功能删掉了，所以这两个方法连同头文件里的声明一起删除。
// 头文件里那段"读路径先归一化 steamId，否则同一个玩家会被脏 key 劈成两条"的规则**没有丢** ——
// 它现在由 `FindNormalizedLocked`、`TryGet`、模式/通行证/复活额度那几对读写方法继续执行。

int StateStore::GetRescueUsedToday(const std::string& steamId, int dayKey) const {
    PetRecord record;
    if (!TryGet(steamId, record)) return 0;
    // 不是今天就等于没用过。读路径**不改文件** —— 与其他读路径同一约定：查询不该有副作用，
    // 否则"看一眼还剩几次"会把状态文件改脏。
    if (record.rescueDay != dayKey) return 0;
    return std::max(0, record.rescueUsedToday);
}

bool StateStore::SetRescueUsedToday(const std::string& steamId, int dayKey, int used) {
    const std::string query = NormalizeSteamId(steamId);
    if (query.empty()) return false;

    std::scoped_lock lock(mutex_);

    PetRecord* record = nullptr;
    for (auto& [key, existing] : records_) {
        if (NormalizeSteamId(key) == query) {
            record = &existing;
            break;
        }
    }
    if (record == nullptr) {
        auto [it, inserted] = records_.try_emplace(query);
        it->second.steamId = query;
        record = &it->second;
    }

    record->rescueDay = dayKey;
    record->rescueUsedToday = std::max(0, used);
    record->lastSeenAt = NowUnixSeconds();
    dirty_ = true;
    // 只标脏，**不落盘**。复活这条路上调用方必须自己 Flush ——
    // 额度没落盘的后果是"重启就能多复活一次"，那是能被玩家利用的。
    return true;
}

// 2026-09-22 回滚：这里原来有 `TryGetContainerCarry` / `SetContainerCarry` 两个实现
// （容器真 actor 携带那一格的读侧校验 + 整格写入）。容器/背包/箱子整套功能删掉了，
// 所以它们连同头文件里的声明一起删除。

std::string StateStore::GetCombatMode(const std::string& steamId) const {
    std::scoped_lock lock(mutex_);
    // 归一化查找（FindNormalizedLocked 的 const 版）：线上状态文件里
    // 真的存在一条 NUL 结尾的脏 key，裸 find 会把同一个玩家劈成两条 —— 那样表现为
    // "设置显示成功、重启后又变回默认"。
    const std::string query = NormalizeSteamId(steamId);
    if (query.empty()) return {};

    for (const auto& [key, record] : records_) {
        if (NormalizeSteamId(key) == query) return record.combatMode;
    }
    // 只读：不建行、不动 lastSeenAt、不标脏。宠物 tick 每个 tick 都会来这里问一次，
    // 一次读就让状态文件变脏的话，节流自动保存会变成"每 30 秒重写一次文件"。
    return {};
}

std::string StateStore::SetCombatMode(const std::string& steamId, const std::string& modeName) {
    const std::string query = NormalizeSteamId(steamId);
    if (query.empty()) return {};

    std::scoped_lock lock(mutex_);
    // 与亲密度/背包同一条规则：命中已存在的行（哪怕是 NUL 结尾那条脏 key）就写它，
    // 没有才按归一化后的 id 新建。三条写路径必须一致，否则同一个人会被劈成两行。
    // create=true，而不是"没记录就静默无操作"：还没被 #赠送宠物 发过宠物的玩家
    // 也能先选好模式，等宠物到手时直接生效。
    PetRecord* record = FindNormalizedLocked(query, /*create=*/true);
    if (record == nullptr) return {};
    record->combatMode = modeName;
    record->lastSeenAt = NowUnixSeconds();
    dirty_ = true;
    return record->combatMode;
}

StateStore::BattlePassState StateStore::GetBattlePass(const std::string& steamId) const {
    std::scoped_lock lock(mutex_);
    const std::string query = NormalizeSteamId(steamId);
    if (query.empty()) return {};

    for (const auto& [key, record] : records_) {
        if (NormalizeSteamId(key) != query) continue;
        BattlePassState state;
        // 再规范化一次：写路径已经保证过一次，但这份数组也会被手改的文件、被更老的版本
        // 写进来，"发过没有"的判断不该依赖上游的善意。
        state.claimed = battle_pass::NormalizeLevels(record.battlePassClaimed);
        state.pending = battle_pass::NormalizeLevels(record.battlePassPending);
        return state;
    }
    // 只读：不建行、不标脏。#宠物通行证 每次敲都会来这里问一次。
    return {};
}

bool StateStore::SetBattlePass(const std::string& steamId, const std::vector<int>& claimed,
                               const std::vector<int>& pending) {
    const std::string query = NormalizeSteamId(steamId);
    if (query.empty()) return false;

    std::scoped_lock lock(mutex_);
    // 与亲密度/背包/模式同一条规则：命中已存在的行（哪怕是 NUL 结尾那条脏 key）就写它，
    // 没有才按归一化后的 id 新建 —— 否则同一个人会被劈成两行，而这里被劈开的后果是
    // "领过的等级记在另一行上"，也就是重复发放。
    PetRecord* record = FindNormalizedLocked(query, /*create=*/true);
    if (record == nullptr) return false;

    record->battlePassClaimed = battle_pass::NormalizeLevels(claimed);
    record->battlePassPending = battle_pass::NormalizeLevels(pending);
    dirty_ = true;
    return true;
}

void StateStore::NotePet(const std::string& steamId, const std::string& petClass, double x, double y, double z) {
    std::scoped_lock lock(mutex_);
    auto& record = records_[steamId];
    record.steamId = steamId;

    // Only flag a change when the pet actually moved: this is called from the pet
    // tick, and marking the store dirty every tick would rewrite the file
    // constantly for nothing.
    const bool moved = std::abs(record.petX - x) > 50.0 || std::abs(record.petY - y) > 50.0 ||
                       std::abs(record.petZ - z) > 50.0;
    if (record.petClass != petClass || moved || !record.petActive ||
        record.petSession != sessionId_) {
        record.petClass = petClass;
        record.petX = x;
        record.petY = y;
        record.petZ = z;
        record.petActive = true;
        record.petSession = sessionId_;
        dirty_ = true;
    }
}

void StateStore::ClearPet(const std::string& steamId) {
    std::scoped_lock lock(mutex_);
    const auto it = records_.find(steamId);
    if (it == records_.end() || !it->second.petActive) return;
    it->second.petActive = false;
    it->second.petClass.clear();
    dirty_ = true;
}

std::vector<PetRecord> StateStore::Snapshot() const {
    std::scoped_lock lock(mutex_);
    std::vector<PetRecord> out;
    out.reserve(records_.size());
    for (const auto& [steamId, record] : records_) out.push_back(record);
    return out;
}

size_t StateStore::Count() const {
    std::scoped_lock lock(mutex_);
    return records_.size();
}

StateStore& Get() { return g_store; }

void Initialize(const std::filesystem::path& directory) {
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);

    // Stamp this process. Any pet record carrying a different stamp was written
    // by an earlier run of the server and therefore describes a leftover.
    g_store.SetSessionId(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count()));

    g_store.Load(directory / "PetModState.json");
    log::Info("State session id {}", g_store.SessionId());
}

void Flush() { g_store.Save(); }

}  // namespace pet::store
