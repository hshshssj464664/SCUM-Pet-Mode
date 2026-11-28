// Durable pet ownership state.
//
// Deliberately dependency-free: the whole dataset is a few hundred rows, so an
// atomically-replaced JSON document is simpler and safer to deploy than linking
// a SQLite runtime into the game server. Swapping in SQLite later only requires
// reimplementing this interface.
#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace pet::store {

struct PetRecord {
    std::string steamId;
    int         level = 1;
    std::string name;
    bool        owned = false;   // set once the pet has been granted
    int64_t     purchasedAt = 0; // unix seconds
    int64_t     lastSeenAt = 0;

    // Last known whereabouts of this player's pet.
    //
    // SCUM saves spawned NPCs, so a pet that was never despawned -- a hard server
    // restart kills the process without running the logout path -- comes back on
    // the next boot as a wild zombie standing exactly where it was left. The mod
    // has no way to recognise it by class alone, so it records the class and the
    // position while the pet is alive and sweeps for it once at startup.
    std::string petClass;
    double      petX = 0.0;
    double      petY = 0.0;
    double      petZ = 0.0;
    // Which server process wrote this. A record stamped with an earlier session
    // describes a pet the current process has inherited; one stamped with the
    // current session describes a pet this process is driving right now. That
    // distinction is what keeps the startup sweep away from live pets without
    // having to guess from positions or counts.
    uint64_t    petSession = 0;
    bool        petActive = false;


    // 2026-09-22 回滚：这里原来有亲密度（Affection/AffectionToday/AffectionDay）、
    // 口袋（BagItems/BagItem*/BagGiveClass/BagState/BagUpdatedAt）与容器（BagActor* 九个键）
    // 三组字段。它们服务的功能（亲密度/投喂、口袋/上交/取回、背包与箱子）整体删掉了，
    // 所以字段也一起删 —— 老状态文件里那些键读进来会被忽略，下一次写入起不再出现。
    // 线上回滚时的实际数据是：三条宠物记录、口袋全空、没有携带容器、亲密度 0，所以
    // 这一次删除没有丢掉任何人的东西。

    // 复活（凤凰针）：**每日次数**的持久化。
    //
    // 为什么必须落盘：现存的冷却（召唤/传送/喂食）全是内存态，重启就清零 —— 那对一个
    // "每天 N 次"的额度是不行的，重启服务器就能刷新额度等于没有限制。所以这里记
    // "哪一天" + "那天用了几次"，与亲密度那三个键同一套做法（同一天判断用本地时间 YYYYMMDD）。
    //
    // 又及：这两个键也必须同时出现在 Load 和 Save 里。
    int         rescueUsedToday = 0;    // 当天已经成功复活过几次
    int         rescueDay = 0;          // 上面那个数字属于哪一天

    // 战斗模式（自动/护卫/自由），"auto" / "guard" / "free"。
    //
    // 存字符串而不是枚举：状态文件是能被手改、也会被别的版本读的，
    // 字符串至少肉眼可读、写坏了也只是回落到默认模式；枚举的整数值一旦因为
    // 加模式而重排，旧文件里的 1 会静默变成另一个模式。
    //
    // 空串 = 这个玩家从来没设置过，按默认模式（自动）处理 —— 与旧文件兼容，
    // 不需要迁移脚本。解析在 pet::pet::mode::ParseOr，这里不做判断。
    std::string combatMode;

    // 通行证（BattlePass）。
    //
    // 两个数组都是**等级数字**，不是"发了什么"：奖励表是配置，改一次就变，记等级才能
    // 回答唯一重要的那个问题 —— "这一级发过没有"。
    //
    //   battlePassClaimed  已经发出去的等级。同一级只发一次的凭据就是它。
    //   battlePassPending  RequireClaim=true 时排队的等级（升级只记，玩家用 #宠物领取 领）。
    //
    // 分成两个而不是一个带状态的列表：领取失败（类没加载、生成失败）时那一级必须留在
    // pending，而"发过"必须在生成成功之后才写进 claimed —— 两者是不同时刻的事实。
    //
    // 又及：这两个键必须同时出现在 Load 和 Save 里。Save 写的是固定键集合，漏一处不会
    // 报错，只会让玩家重启之后**重新领一遍**，而那正是复制事故的形状。
    std::vector<int> battlePassClaimed;
    std::vector<int> battlePassPending;
};


// 2026-09-22 回滚：`AffectionState` / `AffectionChange` 与它们的读写方法一起删除
// （亲密度那一整套功能已经不在了）。留下的接口是"别的功能在用的"那一部分：等级、模式、
// 通行证、复活额度、宠物位置。
class StateStore {
public:
    bool Load(const std::filesystem::path& path);
    bool Save();
    // Saves only when something changed and at most once every `seconds`.
    void MaybeAutosave(int seconds);

    // Returns nullptr when the player has no record.
    bool TryGet(const std::string& steamId, PetRecord& out) const;

    // Inserts a default record if absent and returns a copy.
    PetRecord Ensure(const std::string& steamId);

    bool SetOwned(const std::string& steamId, bool owned, const std::string& name = {});
    bool SetLevel(const std::string& steamId, int level);
    bool Remove(const std::string& steamId);

    // --- 背包 / 口袋 -----------------------------------------------------------
    //
    // 读：先归一化 steamId，再按 `dayKey`（本地时间 YYYYMMDD）判断那一行还算不算数 ——
    // 不是今天就返回 0，也就是"新的一天从零开始"。**不改文件**（读路径不写盘，与
    // 其他读路径同一约定）。
    //
    // 写：整组一起写（当天次数 + 哪一天）并标脏。与通行证那组一样**不落盘**。
    // `dayKey` 由调用方算好传进来（纯逻辑那边可测），这一层不认识日期。
    [[nodiscard]] int  GetRescueUsedToday(const std::string& steamId, int dayKey) const;
    bool SetRescueUsedToday(const std::string& steamId, int dayKey, int used);

    // Records where this player's pet currently is, so a stranded copy can be
    // found after a restart. Cheap enough to call from the pet tick.
    void NotePet(const std::string& steamId, const std::string& petClass, double x, double y, double z);
    // Forgets the pet once the startup sweep has dealt with it.
    void ClearPet(const std::string& steamId);

    // --- 战斗模式 --------------------------------------------------------------
    //
    // 一个玩家一行、就是一个字符串，所以单独开一对读写方法，而"+1 个参数"不塞进
    // 需要落盘的状态：模式只是一个
    // 偏好，跟着常规的节流自动保存走就够了。两者混在一起会让语义变模糊。
    //
    // 读：没有记录或者键为空都返回空串，调用方按默认模式处理。读路径不改脏。
    [[nodiscard]] std::string GetCombatMode(const std::string& steamId) const;

    // 写：命中已存在的行就写它，没有就建一行（与亲密度/背包同一套定位规则，
    // 不能让同一个玩家被脏 key 劈成两条）。返回实际写入的值。
    // `modeName` 应当是 pet::pet::mode::InternalName 的返回值（"auto"/"guard"/"free"）；
    // 这里不做校验 —— 校验是纯逻辑，归 pet_mode 那一层，存储只负责保存和取回。
    std::string SetCombatMode(const std::string& steamId, const std::string& modeName);

    // --- 通行证 ---------------------------------------------------------------
    //
    // 读：没有记录就返回两个空数组（= 什么都没发过、什么都没排队），读路径不改脏。
    // 拿到的两个数组都已经被 battle_pass::NormalizeLevels 整理过（去重、升序、只留正数），
    // 所以调用方不需要自己防一份写坏的状态文件。
    struct BattlePassState {
        std::vector<int> claimed;
        std::vector<int> pending;
    };
    [[nodiscard]] BattlePassState GetBattlePass(const std::string& steamId) const;

    // 写：整组一起写（两个数组），并标脏。**不落盘** —— 与复活额度同一约定，调用方必须
    // 自己 store::Flush()。
    //
    // 两个数组一起写是有意的：它们描述的是同一次发放的两个时刻，"claimed 更新了但
    // pending 还是旧的"就是一次重复发放。给一个接口、一次临界区，比两个 setter 安全。
    bool SetBattlePass(const std::string& steamId, const std::vector<int>& claimed,
                       const std::vector<int>& pending);

    // Identity of this server process. Records written under a different id are
    // leftovers from a previous run.
    [[nodiscard]] uint64_t SessionId() const { return sessionId_; }
    void SetSessionId(uint64_t id) { sessionId_ = id; }

    std::vector<PetRecord> Snapshot() const;
    size_t                 Count() const;

private:
    // 按归一化后的 steamId 找那一行。
    //
    // 亲密度和背包都必须走这里，不能对 records_ 直接 find/operator[]：线上状态文件里真的
    // 存在一条 NUL 结尾的脏 key "76561198000000000\u0000"，与正常的同 ID 并存，而 steamId
    // 是直接从 FString 转过来的（command_router.cpp 的 Trim 注释记录了同一个现象 —— 转换
    // 会把字符串终结符一起带出来）。裸查找会把同一个玩家劈成两条：宠物等级读正常那条、
    // 亲密度写脏那条，表现就是"数值明明加过，查询却是 0"。
    //
    // 命中已存在的行就返回它本身，键保持文件里的写法；没有命中且 `create` 为真时，按
    // 归一化后的 id 新建一行。锁由调用方持有（它必须和后续的读写同属一次临界区）。
    PetRecord* FindNormalizedLocked(const std::string& steamId, bool create);

    mutable std::mutex                        mutex_;
    std::unordered_map<std::string, PetRecord> records_;
    std::filesystem::path                     path_;
    uint64_t                                  sessionId_ = 0;
    bool                                      dirty_ = false;
    int64_t                                   lastSaveTick_ = 0;
};

StateStore& Get();

// steamId 的归一化形式：去掉结尾的 NUL 和首尾空白。
//
// 读路径全部走这个函数（TryGet / Ensure / Remove / 背包的读写），因为线上状态文件里真的
// 存在一个脏 key "76561198000000000\u0000"，它和正常的 "76561198000000000" 指向同一个
// 玩家。成因是 FString -> std::string 转换把字符串终结符一起带了出来（command_router.cpp
// 里 Trim 的注释记录了同一现象）。脏记录本身不动 —— 不重写整个状态文件去"修"它，
// 只保证任何一次查找都不会被它劈成两条。
std::string NormalizeSteamId(std::string steamId);

// <config dir>\PetModState.json
void Initialize(const std::filesystem::path& directory);
void Flush();

}  // namespace pet::store
