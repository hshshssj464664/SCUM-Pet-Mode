// Runtime configuration, loaded from
//   <SCUM>\Saved\Config\WindowsServer\PetMod.json
// A default file is written when none exists.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace pet::config {

struct LevelProfile {
    int         level = 1;
    double      scale = 1.0;
    double      damageMult = 1.0;
    double      speedMult = 1.0;
    long long   upgradeCost = 0;
    std::string currency = "Normal";

    // 背包容量档位（`BagSlots`）。**2026-09-22 回滚之后这个字段不再有任何作用** —— 背包/口袋
    // 整套已经删掉，没有"能背几种"这回事了。字段本身留着不删，是因为它是**老配置文件和面板
    // 里已经存在的键**：删掉它就要同时处理"读进来怎么办、写出去还写不写"，而它现在的行为
    // 是"读进来不动、原样写回去"，最省事也最不容易出错。面板上对应的输入框已经移除。
    int         bagSlots = 0;
};

struct PetSettings {
    bool        enable = true;
    std::string petClassPath =
        "/Game/ConZ_Files/Characters/NPCs/Armed_NPCs/Blueprint/Guard/BP_Guard_Lvl_5_Radiation."
        "BP_Guard_Lvl_5_Radiation_C";
    int         teamId = 1023;
    int         maxPetsPerPlayer = 1;
    int         summonCooldownSeconds = 60;
    int         dismissCooldownSeconds = 10;
    int         teleportCooldownSeconds = 30;
    int         gestureTeleportCooldownSeconds = 5;
    bool        allowOnVehicle = true;
    bool        autoSummonOnLogin = false;
    bool        autoDismissOnLogout = true;
    bool        freeUpgrade = false;  // if true, #宠物升级 needs no currency

    // Attack speed: how much faster the pet plays its melee animation.
    //
    // The operator's ask was "整体1-9级的攻击速度加快", and the only value the engine actually
    // reads for that is the PlayRate (float, +16) inside the melee action the pet swings, so
    // this multiplies exactly that. It applies to every level with one number, which is what
    // "整体" asked for -- it is not a per-level knob.
    //
    // 1.0 leaves the animation at the speed the game gave it. 0 (or any value <= 0) means
    // "use the mod's own built-in constant", which is how the behaviour this mod shipped with
    // before the key existed stays reachable without remembering what the number was.
    //
    // This is a live value read at each swing, so changing it and running #重载宠物配置 takes
    // effect on the pet's next swing with no restart -- and the log says so, once, with the
    // numbers, because an attack-speed change that lands silently is exactly the bug this key
    // was added to end.
    double meleePlayRateMultiplier = 1.6;

    // Animation Blueprint to run on the pet's mesh, leaving the mesh asset and its
    // materials untouched -- so the pet can keep the zombie's skin while standing,
    // walking and idling like a human.
    //
    // Empty (the default) leaves the engine's own choice alone.
    //
    // This works because the hazmat zombie is drawn on the shared 'Prisoner3'
    // skeleton, the same one the prisoners and NPCs use. It has to be a class the
    // engine has already loaded; the mod never force-loads one (see LoadClassByPath).
    // Applies live: change it and run #重载宠物配置 -- no restart, and clearing it
    // puts the engine's own animation back the same way.
    std::string animClassOverride;

    // Skeletal mesh to put on the pet, leaving everything else alone. Empty keeps
    // the engine's own choice.
    //
    // Two reasons this exists. It is a reskin knob, and it is the test of the one
    // premise that decides whether "human animation on a zombie skin" is reachable
    // at all: in UE4 SkeletalMesh IS a replicated property while AnimClass is not,
    // so a server-side MESH change should reach the player's screen even though a
    // server-side animation change provably does not. Point it at an obviously
    // different loaded mesh (the MeshOverride lines in the log list the exact names)
    // and see whether the player's view follows.
    std::string meshOverride;

    // Cosmetic skin, worn as a SEPARATE ACTOR attached to the pet's mesh.
    //
    // Why a spawned actor and not another mesh write: replacing the pet's own
    // SkeletalMesh was measured to succeed on the server and to reach no client,
    // while an actor the mod spawns and attaches IS visible to clients -- that is
    // how the katana in the pet's hand works. So the skin is spawned as its own
    // SkeletalMeshActor, attached at a socket and master-posed to the pet's mesh.
    // The pet's own CharacterMesh0 is never written to, and nothing else in the
    // world can be affected by it: only a client that has the asset installed
    // renders anything different.
    //
    // Named either by full path or by short name:
    //   /Game/PetSkin/SK_LunaS5.SK_LunaS5   or   SK_LunaS5
    //
    // It has to be an asset the engine has ALREADY loaded -- the mod never
    // force-loads one, the same rule MeshOverride follows.
    //
    // Empty (the default) leaves the pet exactly as the engine made it.
    std::string skinMesh;

    // Socket on the pet's mesh the skin actor is hung from.
    //
    // 'pelvis' is the bone at the skeleton root, which is what makes an attached,
    // master-posed copy line up with the pet's own body. When that socket is not on
    // the pet's mesh the mod falls back to "root" and then to the mesh component
    // itself, and logs which of the three it used.
    std::string skinMeshSocket = "pelvis";

    // Allow the mod to load the configured pet class itself, on demand, when the
    // engine has not streamed it in.
    //
    // OFF by default, and deliberately so: four earlier revisions of that loader
    // crashed the live server, so it ships inert and is switched on as a separate,
    // deliberate step rather than riding along with a normal update. See
    // game::LoadClassByPath for what changed and why the crash site is now avoided
    // rather than repaired.
    bool onDemandClassLoad = false;

    // Allow the mod to load ONLY the pet class -- the one asset PetClassPath names --
    // on demand, without arming anything else that switch guards.
    //
    // Why this exists as a separate key. `OnDemandClassLoad` is one flag in front of
    // two different loaders with two different risk records:
    //
    //   * LoadClassByPath (the pet class) -- the mechanism that has actually served
    //     this server. It is driven from the game thread, and the note on it in
    //     pet_ai.cpp names it as "the one on-demand loader this mod has ever used
    //     successfully".
    //   * LoadObjectByPath (Pet.SkinMesh) -- crashed the process outright when called
    //     from the skin-resolve thread, twice, at exactly one log line. A blocking
    //     load issued from that thread is what the process does not survive.
    //
    // Turning on the single shared switch to get the first one also arms the second
    // for whoever fills in Pet.SkinMesh later. That is a crash waiting for a cosmetic
    // config value, and the operator's next complaint would be a dead server rather
    // than a slow summon. This key arms the pet class alone; SkinMesh still needs
    // OnDemandClassLoad, which is the switch whose own comment documents the crash.
    //
    // Turning this on shortens the post-restart summon enormously. Measured on the
    // live server (2026-09-20, log PetMod_20260920_180135.log): with both switches
    // off, the first #宠物 after the class left memory was refused at 22:08:31 and the
    // pet only existed at 22:09:48 -- 77 s -- because the only route left was SCUM's
    // own admin spawn command, whose zombie has to spawn and then be found by a
    // ~15 s object-array walk. The direct loader removes that whole round trip.
    bool onDemandPetClassLoad = false;

    // NEVER TARGET PLAYERS. On (the default) the pet attacks creatures only.
    //
    // Why this exists at all: with its team id set to the owner's, the game's own guard
    // brain does the fighting, and that brain picks its own target. The operator's report is
    // "还是追着主人砍" -- and the live log shows it: a 'BP_Prisoner_C' standing 79 cm from
    // the pet for minutes on end while the pet swings its katana (PetMod_20260920_180135.log,
    // 21:20:05 onwards, NEARBY and MELEE-WATCH interleaved).
    //
    // A guard is FOR the owner; it must never be able to pick him, or any other player, no
    // matter who walks in front of it or hits it. So every pawn is classified (see
    // game/target_rules.h and game::ClassifyPawn) and only Creature may be attacked:
    //
    //   * in SELECTION, a player is never chosen as the pet's target;
    //   * in CONTAINMENT, if the pet's own brain is nonetheless aiming at a player -- which
    //     it can decide on its own, because the mod does not own that state machine -- the
    //     aim is cleared and a creature is re-acquired.
    //
    // Off restores the old behaviour exactly (players are only excluded by the owner/pet
    // list), which is what to set if the containment ever misfires on a live server.
    bool neverTargetPlayers = true;
};

// 亲密度（Affection）—— **2026-09-22 回滚时整段删除**。
//
// 「亲密投喂」和「宠物口袋 / 上交 / 取回 / 容器携带」是同一批新功能，运营要求回到新项目之前的
// 功能集、只保留复活，所以 `AffectionSettings` 与 `BagSettings` 两节连配置键一起删掉了。
// 面板上的「亲密度」「背包」两个板块也已经同步删除。
//
// 留这段说明而不是留空：老配置文件里还有 `Affection` / `Bag` 两段，读的时候会被忽略、
// 下一次 Save 起就不再写出 —— 看到"配置里少了这两节"的人需要知道那是**有意的**。

// 通行证（BattlePass）：宠物升级时给主人的奖励表。
//
// 需求："宠物升级时给主人发奖励（物品 / 宠物属性加成），整张奖励表要由管理员在面板上调整"。
//
// 这里只有**数据**：一行一行照读照写。判定（哪些行生效、某个等级该发什么、加成怎么叠加）
// 全在 pet/battle_pass.h 里，而且是纯函数 —— 那份逻辑才是会算错的地方，所以它必须能进
// tests\，不能长在 pet_manager 里。
//
// 与老配置的兼容性：缺 BattlePass 整段 = Enable false = 什么都不改；缺 Rewards = 没有奖励。
// 两边的默认值都是"不改变任何现有行为"，所以升级到这一版不需要迁移脚本。
struct BattlePassReward {
    // 面板写下来的原始字符串。**刻意不在读取时转成枚举**：不认识的 Type / Stat 要原样
    // 保留并落盘（面板也允许、只提示），否则一次保存就会把运营手写的、Mod 以后才支持的行
    // 静默删掉。转换发生在 battle_pass.cpp，而且只影响"这一行发不发"，不影响它存不存在。
    int         level = 1;        // 触发等级，1..MaxLevel()
    std::string type;             // StatBonus / Item（大小写敏感）
    std::string stat;             // 仅 StatBonus：DamageMult / SpeedMult / Scale / MaxDistance / SightRadius
    double      amount = 0.0;     // StatBonus：倍率增量或厘米增量
    std::string itemClass;        // 仅 Item：**精确**类名（不是子串匹配，与 PreferFoods 不同）
    int         count = 1;        // 仅 Item：1..10000
    std::string message;          // 可选，玩家看到的那句话；留空用 Mod 默认文案
};

struct BattlePassSettings {
    // 默认 false："什么都不改"。一份没有这一段的配置必须让服务器行为和以前完全一样。
    bool enable = false;

    // true = 升级时只记一条待领取，玩家用 #宠物领取 领；false = 升级当场发。
    //
    // 扣住的只是**物品与亲密度**那两类：StatBonus 描述的是"该等级起宠物属性是多少"，
    // 它属于等级本身，升级即生效（见 battle_pass.h 顶部的说明）。
    bool requireClaim = false;

    std::vector<BattlePassReward> rewards;
};


// 背包与箱子（虚拟背包）—— **2026-09-22 回滚时整段删除**（见上面 Affection 那一段的说明）。
// 现在的取针路径只做一件事：复活验证成功之后，从主人**手里**拿走那根凤凰针并销毁
// （game/player_item.cpp 的 ConsumeHeldItem，判据在 game/item_rules.*）。
// 生成物品的能力还在（通行证发奖用），同样在 game/player_item.cpp 里。

// ===========================================================================
// 复活（凤凰针）
// ===========================================================================
//
// 主人死着或昏着的时候（宠物还活着），在聊天里敲 `#宠物复活`，延迟若干秒之后被拉起来，
// 并从**主人手里**拿走 1 个配置的复活物品（默认凤凰针）。每天每个玩家有次数上限。
//
// 为什么"取针"必须发生在**确认复活成功之后**：取针是不可逆的（那一个实体会被销毁）。
// 如果先取、复活又没成，主人就白丢一个凤凰针 —— 而"没成"的最常见原因恰恰是引擎那条路
// 在这台服务器上不工作。所以顺序永远是：动作 → 验证（玩家确实活了）→ 取针 → 落盘。
//
// 这条路的安全论证（2026-09-22 回滚之后）：走的是 `game::ConsumeHeldItem`
// （src/game/player_item.cpp），它**只走掉落路径**——绝不调用枪套路径（RemoveItemFromHands
// 那种会把东西写进 SCUM 存档并在下次登录重建，是三次复制事故的成因），销毁之前先确认
// "东西真的离开了他手里"，判据在 game/item_rules.h（纯函数，有单测）。
//
// **已知边界**：取针要求主人此刻**有角色实体并且手上拿着针**。SCUM 里被打倒（昏迷）时
// 角色实体还在、手也还在，所以主战场是那一种情形；彻底死亡（pawn 被回收）时手里没有东西，
// 这条路会明确拒绝并告诉玩家（而不是假装救了一次）—— 见回滚文档里的"未验证项"。
struct ReviveSettings {
    // 总开关。关掉之后 `#宠物复活` 会被拒绝并说明。
    bool enable = true;

    // 复活时要**从主人手里**拿走的那一种（2026-09-22 回滚：原来是"从宠物口袋里扣"，
    // 口袋/上交整套删掉之后，针只能拿在手上）。**子串匹配**，比的是那一件的完整对象路径、
    // 短名、以及类名 —— 三种写法都认，大小写不敏感。
    //
    // 出厂值写成游戏里**真实**的那个类名。线上实测（2026-09-22 那次会话）：
    //
    //     spawnitem Phoenix_Tears 1  ->  GAME-CHAT: Spawned Phoenix_Tears.
    //     Bag: ... intent recorded -- +1 'Phoenix_Tears_C' -> pocket [Phoenix_Tears_C×1]
    //
    // 也就是玩家和指令用的是 `Phoenix_Tears`，而游戏里的短名是 **`Phoenix_Tears_C`**。
    // 旧出厂值只写 "Phoenix"，子串匹配虽然**碰巧**也能命中它，但有两处会读起来像"配错了"：
    // 失败时的提示会打印配置原文（"手里没有 Phoenix"），而运营对着它改配置时不知道该写哪个；
    // 而且任何名字里带 Phoenix 的其它物品（Phoenix_Feather 之类）都会一起被认成复活针。
    // 所以写成完整的 `Phoenix_Tears`：既命中真实短名，又不会误伤同前缀的别的物品。
    std::string itemClassHint = "Phoenix_Tears";

    // 需要几个。**恒为 1**：手里的物品是一件 actor，而"拿走"这个动作销毁的就是那一整个 actor，
    // 所以"要几个"在手这条路上没有意义（配置写了别的值也会被夹回 1 并记一条 Warn）。
    // 留成字段是为了兼容老配置文件的键名，不为以后留口子。
    int itemCount = 1;

    // 从敲指令到真正复活之间的延迟（秒）。给玩家一个"有人来救我了"的窗口，
    // 也顺便让这条路上的引擎动作不在收到聊天的同一帧上做。夹到 [1, 300]。
    int delaySeconds = 5;

    // 每个玩家**每天**能用几次。0 = 无限制（那就只剩"手里有没有针"是闸门）。
    int dailyLimit = 1;

    // 延迟期间宠物必须活着而且在场吗？默认要 —— "宠物来救主人"是这条功能的设定，
    // 宠物不在场就不该有救援。关掉之后只要手里还有针就能自救。
    bool requirePetAlive = true;
};

// 通行证（BattlePass）的两个上限，量与面板一一对应：Count 1..10000、Message 200 字。
// 放在 config.h 而不是 battle_pass.h，是因为**夹取与落盘属于配置层**（Sanitize 写的是
// 生效值），battle_pass 只负责算"这一行能不能发、发多少"。
inline constexpr int kBattlePassItemCountMax = 10000;
inline constexpr size_t kBattlePassMessageMaxChars = 200;

struct GlobalTuning {
    double maxDistance = 3500.0;    // beyond this the pet is recalled to the owner
    double sightRadius = 12000.0;   // perception radius
    double peripheralAngle = 90.0;  // half-angle of the perception cone
    double spawnOffset = 300.0;     // distance in front of the owner on summon
    double teleportOffset = 500.0;  // distance in front on teleport
    double spawnZOffset = 50.0;
    double rotationRate = 720.0;
    int    tickIntervalMs = 300;
    double loseTargetDistance = 5000.0;
    double attackRange = 200.0;
    // Score handicap (cm) added to every candidate that is neither a zombie nor a puppet.
    // A non-zombie is chosen only when its distance plus this handicap still beats the best
    // zombie, so it is a preference, not a filter -- see the note in pet_ai.cpp. 15000 (the
    // old hardcoded value) made the comparison arithmetically impossible, which is what froze
    // the pet next to a crowd of armed NPCs after it had killed the only zombie in it.
    double nonZombieTargetPenalty = 2000.0;
    double stuckDistanceTolerance = 50.0;
    int    stuckSecondsBeforeRecall = 8;
};

// ---------------------------------------------------------------------------
// 战斗模式（Combat mode）：自动 / 护卫 / 自由。
//
// 需求："支持自动、护卫、自由三种战斗模式，按需要切换。"
//
// 模式本身是 pet/pet_mode.h 里的 pet::pet::mode::Mode；这一节只是它在配置里的那张表。
// 拆分的原因很实际：模式不是一套新的 AI，而是**现有旋钮的一组取值**，所以这里存的是
// 倍率而不是绝对距离 —— 运营改 Global.SightRadius 时三种模式一起跟着动，
// 不会出现"改了配置但护卫模式还是老数值"这种事。
//
// 生效值 = Global 的生效值 x 本模式倍率，再由 pet::pet::mode::ResolvePolicy 夹到
// Global 允许的同一个区间内。全部可在 PetMod.json 里改，改完 #重载宠物配置 即生效。
// ---------------------------------------------------------------------------
struct ModeTuning {
    // 目标搜索的半径倍率（作用在 Global.SightRadius 上，搜索本来就是以主人为圆心）。
    double sightRadiusMultiplier = 1.0;
    // 攻击距离倍率（作用在 Global.AttackRange 上）。
    double attackRangeMultiplier = 1.0;
    // 「目标离主人超过这个距离就松手」的倍率，作用在 Global.LoseTargetDistance 上。
    // 0 = 这个模式不做距离松手（Auto 就是 0：今天的行为里没有这一条）。
    double disengageMultiplier = 0.0;
    // 回召半径倍率（作用在 Global.MaxDistance 上）。宠物离主人超过它就被拉回身边。
    double recallDistanceMultiplier = 1.0;
    // 追不上多久算追不上（秒）。Global 里那个 10 秒是硬编码的（kGiveUpChaseMs），
    // 护卫模式要更早认输，所以它在这里按模式可配。
    int giveUpChaseSeconds = 10;
    // 多久没前进就判定卡住并召回到主人身边（秒），对应 Global.StuckSecondsBeforeRecall。
    int stuckSecondsBeforeRecall = 8;
    // 同一次脱战日志的最小间隔（秒）。0 不合法（会变成每 tick 一行），下限 1。
    int disengageCooldownSeconds = 30;
};

// 模式表的顺序必须与 pet::pet::mode::Mode 一致（0 自动 / 1 护卫 / 2 自由）。
struct ModeSettings {
    // index = static_cast<int>(Mode)。Sanitize 会填上默认值，所以这里可以留空。
    std::vector<ModeTuning> perMode;

    [[nodiscard]] const ModeTuning& For(int modeIndex) const;
    // 生效值落盘用：把每个模式的倍率夹到下面的区间，并补齐缺的行。
    void Sanitize();
};

// 倍率与时间的夹取区间。夹取的权威在这里，pet_mode.cpp 只引用这些常量，
// 所以"配置写坏了会怎样"只有一个答案，不会两处各夹一套。
inline constexpr double kSightRadiusMultiplierMin = 0.05;
inline constexpr double kSightRadiusMultiplierMax = 5.0;
inline constexpr double kAttackRangeMultiplierMin = 0.25;
inline constexpr double kAttackRangeMultiplierMax = 3.0;
inline constexpr double kDisengageMultiplierMin = 0.0;
inline constexpr double kDisengageMultiplierMax = 10.0;
inline constexpr double kRecallDistanceMultiplierMin = 0.1;
inline constexpr double kRecallDistanceMultiplierMax = 10.0;
inline constexpr int    kGiveUpChaseSecondsMin = 1;
inline constexpr int    kGiveUpChaseSecondsMax = 600;
inline constexpr int    kStuckSecondsMin = 2;
inline constexpr int    kStuckSecondsMax = 120;
inline constexpr int    kDisengageCooldownSecondsMin = 1;
inline constexpr int    kDisengageCooldownSecondsMax = 600;

// 换算之后的**生效值**区间（厘米）。倍率夹完还要再夹一次生效值：两者管的不是一回事 ——
// 倍率的上限防止"配置写了个荒谬的倍数"，生效值的上限防止"Global 本身就填得很大，
// 再乘一倍就出了地图"。两个上限都取得比默认值宽得多，正常运营不会碰到它们。
inline constexpr double kEffectiveSightRadiusMin = 100.0;
inline constexpr double kEffectiveSightRadiusMax = 60000.0;
inline constexpr double kEffectiveRecallDistanceMin = 200.0;
inline constexpr double kEffectiveRecallDistanceMax = 100000.0;
// 脱战距离没有"下限 100 cm"这种东西：0 = 这个模式不做距离脱战，是合法值。
// 下面的下限只在倍率 > 0（即该模式真的要脱战）时才适用。
inline constexpr double kEffectiveDisengageMin = 100.0;
inline constexpr double kEffectiveDisengageMax = 30000.0;

// 模式的默认表。放在 config 里而不是 pet_mode.cpp 里，是因为 PetMod.json 的默认值
// 和"运行时的默认值"必须是同一份 —— 两份默认值迟早会漂开，而漂开的那一天表现是
// "文档上写护卫 800，实际跑的是 1200"。
//
// 20 行、约 8 秒读一眼值得单独说明：它们不是四个凑出来的数字，每个都能指着一条需求。
//
//   Auto   全部 1.0 / 0：**今天的行为，一个数都不变**。默认值必须是它 ——
//          没有设置过模式的玩家不该因为这次改动被改变任何行为。
//   护卫   sight 0.5 -> 6000 cm；disengage 0.2 -> 目标离主人 1000 cm 就松手；
//          recall 0.6 -> 宠物离主人 2100 cm 就被收回；attack 1.0（**刻意不动**，
//          需求要的是"打谁、走多远"变，不是"打得多远"变）；give-up 4 s、卡住 4 s。
//   自由   sight 1.6 -> 19200 cm；disengage 1.4 -> 7000 cm；recall 2.0 -> 7000 cm；
//          attack 1.5 -> 300 cm；give-up 20 s、卡住 12 s。是"更大"的圈，不是无限。
const std::vector<ModeTuning>& DefaultModeTuning();

struct Permissions {
    std::vector<std::string> superAdmins;
    std::vector<std::string> normalAdmins;

    [[nodiscard]] bool IsSuperAdmin(const std::string& steamId) const;
    [[nodiscard]] bool IsNormalAdmin(const std::string& steamId) const;
    [[nodiscard]] bool IsAnyAdmin(const std::string& steamId) const;
};

struct Commands {
    bool pet = true;
    bool petOff = true;
    bool petCar = true;
    bool petUpgrade = true;
    bool petInfo = true;
    bool setPetLevel = true;
    bool setPlayerPet = true;
    bool removePlayerPet = true;
    bool petReload = true;
    bool petDebug = true;
    // 背包三条指令（查看 / 上交 / 取回）与 #宠物亲密度：**2026-09-22 回滚时随功能一起删除**，
    // 所以这里也没有对应的开关了 —— 留着开关却没有指令，面板上就会出现一个假的旋钮。
    // #宠物模式（切换自动/护卫/自由，或者查询当前模式）。与邻居一样，关掉之后指令会回
    // 一句"已被管理员关闭"，而不是装成不认识这条命令。设置本身仍然存在状态文件里，
    // 关掉这条指令只是让玩家暂时改不了它。
    bool petMode = true;
    // 通行证两条指令：#宠物通行证 列待领取（只读），#宠物领取 真的发东西。
    // 两个开关分开，理由与以前背包那三条相同 —— 查看是只读的，领取会生成物品。
    bool petBattlePass = true;
    bool petClaim = true;
};

struct Config {
    std::string  logLevel = "Info";
    bool         verboseUeLogging = false;

    // One-shot startup surveys: the UFunction chat/command dump and the
    // PAWNCLASS/CLASSMATCH class dumps. Between them they were 84% of a normal
    // session's log (356 of 422 lines, of which 137 were the only ERROR-level
    // lines in the file), so a real error had nowhere to stand out. They cost
    // four full object-array walks per start as well. Off by default; turn it
    // on when a class actually needs to be identified from names.
    bool         startupDiagnostics = false;

    PetSettings  pet;
    BattlePassSettings battlePass;
    ReviveSettings revive;
    GlobalTuning tuning;
    ModeSettings modes;
    Permissions  permissions;
    Commands     commands;
    std::vector<LevelProfile> levels;

    // Absolute path the config was loaded from / written to.
    std::filesystem::path sourcePath;

    // Loads from `path`. If the file is missing, defaults are written first.
    // Returns false if the file exists but could not be parsed.
    bool Load(const std::filesystem::path& path);
    bool Save() const;

    // Clamps/validates fields; never throws.
    void Sanitize();

    [[nodiscard]] const LevelProfile& LevelFor(int level) const;
    [[nodiscard]] int MaxLevel() const;
    [[nodiscard]] bool IsValidLevel(int level) const;
};

// Default config directory for the running server:
//   <SCUMServer.exe dir>\..\..\Saved\Config\WindowsServer
std::filesystem::path DefaultConfigDirectory();
std::filesystem::path DefaultConfigPath();

// The in-process singleton.
Config& Get();
bool    Initialize();
void    Shutdown();

}  // namespace pet::config
