// Pet domain model and manager.
#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/config.h"
#include "game/player.h"
#include "pet/pet_mode.h"
#include "pet/revive.h"
#include "ue4/ue_types.h"

namespace pet::pet {

// UE4 primitives live in the sibling pet::ue4 namespace; pull in the ones the
// pet domain uses directly so call sites stay readable.
using ue4::FName;
using ue4::FString;
using ue4::FVector;
using ue4::FVectorD;

// Level scaling is derived from the game's own Guard tier variants plus the
// Scale column of PetMod.json Level rows.
//
// 通行证的 StatBonus 叠加在**这三个函数里面**（组合方式见 battle_pass.h 顶部的
// "等级表值 + 累计加成"）：伤害、速度、体型三条路上各有一处取值，把它们都改在这里，
// 就意味着不存在"某个角落还在读等级表的原始值"这种事。
double ScaleForLevel(int level);
double DamageMultiplierForLevel(int level);
double SpeedMultiplierForLevel(int level);
int    MaxLevel();
bool   IsValidLevel(int level);

// Global 段的生效值 + 该等级的通行证加成（MaxDistance / SightRadius 两项）。
//
// 为什么是"一份副本"而不是就地改 config：模式倍率按 GlobalSightRadius x 本模式倍率 换算，
// 而配置对象必须保留运营写的原值 —— 就地加会让每次 #重载宠物配置 之后数字又涨一截。
// 所以模式解析拿副本算，配置本身一个字都不动。
//
// 传进 mode::ResolvePolicy 的就是它。没有配通行证时返回的就是 config 里那一份的拷贝，
// 数值与以前完全一致。
[[nodiscard]] config::GlobalTuning EffectiveTuning(int level);

struct PetInstance {
    void*       actor = nullptr;   // spawned Guard pawn
    void*       aiController = nullptr;
    std::string steamId;
    void*       ownerController = nullptr;
    void*       ownerPawn = nullptr;
    int         level = 1;
    int         guardTier = 1;

    uint64_t summonedAtMs = 0;
    uint64_t lastSummonMs = 0;
    uint64_t lastTeleportMs = 0;

    FVectorD lastPosition{};
    uint64_t lastProgressMs = 0;
    double   lastDistanceToOwner = 0.0;

    void*    target = nullptr;
    uint64_t targetAcquiredMs = 0;
    uint64_t lastAttackMs = 0;

    // The pawn's walk speed as it spawned, before any level multiplier. Kept so repeated
    // ApplyLevel calls (summon, upgrade, reconnect) multiply the ORIGINAL value instead of
    // compounding on the last one.
    float baseWalkSpeed = 0.0f;

    // Last value pushed through SetTargetOverride, so the call is only made when
    // it actually changes.
    void* overriddenTarget = nullptr;

    // The pet's own perception component. Its senses are switched off so an idle
    // pet cannot pick its owner as a target; the mod drives the target instead.
    void* perception = nullptr;
    bool  sensesDisabled = false;

    // True once it has been established that this pet's controller has no
    // SetTargetOverride -- i.e. it is an armed NPC the mod cannot drive, so its own AI
    // must be left alone (senses ON) instead of being blinded and pointed nowhere.
    bool  nativeAiReported = false;

    // Same finding as nativeAiReported, but as a permanent fact rather than a
    // one-shot log latch: this controller cannot be pointed at a target, so its
    // own AI owns the walking. The mod must then keep its hands off movement --
    // MoveToActor/StopMovement issued against a navigator that is already
    // running its own state machine is what the operator described as "it slides
    // instead of walking". Damage is still the mod's job.
    bool  nativeAi = false;

    // Last value seen on the pawn's _isInCombatMode, so transitions are logged once rather
    // than every tick. 0xFF means "not read yet".
    uint8_t lastCombatFlag = 0xFF;

    // --- 战斗模式（自动/护卫/自由）------------------------------------------
    //
    // currentMode 是**玩家设置的那个模式**，每次 tick 从状态文件读一次再落到这里。
    // 它不参与任何计算：生效值来自 pet::pet::mode::ResolvePolicy（每 tick 在
    // UpdatePet 里算一次，然后按值传给 AcquireTarget / RunCombat），
    // 这里留着只是为了两件事 —— 模式切换的日志只在真的变了时打一行，
    // 以及脱战日志里能写出是哪个模式把它拽回来的。
    mode::Mode currentMode = mode::kDefaultMode;
    // 已经打印过脱战日志。脱战是一个持续状态（目标还在圈外，每个 tick 都会被判"该松手"），
    // 所以用锁存而不是节流：重新选到目标、或者模式变了，才允许再打一条。
    bool     modeDisengaged = false;
    uint64_t modeDisengagedAtMs = 0;

    // The rifle the guard attaches to its own mesh a few seconds after spawning, and the
    // muzzle-smoke particle that comes with it. Hidden by SuppressAttachedWeapon, which
    // runs on a timer because the rifle does not exist yet at summon time.
    std::unordered_set<void*> hiddenWeaponComponents;
    uint64_t lastWeaponHideMs = 0;

    // Liveness, without needing a health field name on a class the mod has never seen.
    // Counts landed hits on the current target; a target that is still standing after
    // kFutileHitsBeforeGivingUp hits is treated as a corpse and put in ignoredTargets
    // (pointer -> expiry in ms) until it expires.
    int hitsOnTarget = 0;
    // Which target that count belongs to. Kept separately so re-acquiring the SAME target does
    // not restart the count -- that reset is what turned the liveness test into a
    // drop-and-reacquire loop.
    void* lastHitTarget = nullptr;
    std::unordered_map<void*, uint64_t> ignoredTargets;

    // --- taking over the guard's AI state machine ---------------------------
    //
    // The reference mod hooks NPCControllerStateGuardCombat and
    // NPCControllerStateGuardInvestigateLocation -- it does not ask the guard's brain to
    // fight, it puts the brain INTO its combat state. That is the one thing this mod has
    // never done, and it is why the pet kills things without ever appearing to swing.
    //
    // Rather than three more inline hooks into game code, this is driven through the same
    // UObject::ProcessEvent hook the mod already owns, at property level: find the
    // controller's state table, find the combat state object in it, and select it.
    uint64_t lastStateDriveMs = 0;
    bool     stateSurfaceLogged = false;
    void*    combatStateObject = nullptr;
    int32_t  combatStateIndex = -1;
    // Resolved once, from the property dump: how the controller stores "which state am I in".
    void*    currentStateAddress = nullptr;
    std::string currentStateName;
    int32_t  currentStateSize = 0;
    std::string statesName;
    bool     stateDriveReported = false;
    bool     stateFunctionsLogged = false;
    // `_statesByEnum` is an 8-byte field, so it holds a pointer rather than a TMap; this is
    // the object it points at, and the state objects collected out of it.
    void*    statesHolder = nullptr;
    std::vector<void*> stateObjects;
    bool     legacyTableReadDone = false;

    // --- making the pet actually swing --------------------------------------
    void*    meleeComponent = nullptr;
    bool     meleeSurfaceLogged = false;
    uint64_t lastMeleeMs = 0;
    bool     meleeAttemptLogged = false;
    bool     meleeActionTypeLogged = false;
    // Where the replayed action came from the last time it was logged. "a live blade" and
    // "the template saved by the previous run" are the same animation and not the same fact.
    std::string loggedMeleeOrigin;
    // When the sense-config affiliation filter was last re-asserted.
    uint64_t lastAffiliationFixMs = 0;
    // When the "am I aiming at a person?" check last ran.
    uint64_t lastPlayerTargetCheckMs = 0;
    // The last pawn whose refusal as a target was printed by TargetFilter. The FIRST refusal of
    // each distinct pawn is always logged; only repeats are throttled, so a pet following its
    // owner cannot flood the log while a new offender is still reported immediately.
    void*    lastLoggedPlayerTarget = nullptr;
    // When the "who is standing on the pet" list was last printed.
    uint64_t lastNearbyDumpMs = 0;
    // How many swings this pet has replayed, and when that was last logged. The operator's
    // complaint is a question about frequency ("it only swings when I swing"), so the count is
    // reported rather than suppressed after the first line.
    uint64_t meleeReplayCount = 0;
    uint64_t lastMeleeLogMs = 0;

    // The reference pak gives the guard a melee weapon of its own and fixes the melee that
    // goes with it. When that weapon is present, the mod's synthetic damage must NOT fire
    // first: 400 damage kills a hospital zombie outright, so the target dies before the pet's
    // own swing can land -- which is precisely the operator's report, "no attack animation,
    // the zombie simply dies". The mod's damage is therefore held back while the pet has a
    // weapon of its own, and only used as a fallback if the target is still standing after
    // this long, so a pet whose native melee does not register is not left harmless.
    bool     petCarriesOwnWeapon = false;
    bool     aimSurfaceLogged = false;
    bool     aimReported = false;
    uint64_t lastDupSweepMs = 0;
    uint64_t lastRetargetMs = 0;

    // Liveness by movement, not by counting our own hits.
    //
    // Counting hits says nothing about the target: the counter fires whether it died on the
    // first hit or not at all, so a LIVING creature that survived two hits was written off as a
    // corpse. "Has it moved" cannot be faked by a body.
    FVectorD targetStillAnchor{};
    uint64_t targetStillSinceMs = 0;
    // Chase progress: how close the pet has managed to get, and since when.
    double   bestChaseDistance = 1.0e9;
    uint64_t chaseStartedMs = 0;
    // Handing the state machine back when the pet is only travelling.
    void*    originalStateObject = nullptr;
    bool     forcedCombatState = false;
    // A state whose animation is locomotion, used while travelling.
    void*    travelStateObject = nullptr;
    // The plain standing state, and the fidgeting one the operator wants gone.
    void*    idleStateObject = nullptr;
    void*    playIdleStateObject = nullptr;
    uint64_t inRangeSinceMs = 0;

    int consecutiveSpawnFailures = 0;

    // The melee weapon the owner handed over. SCUM items are actors, so this is a
    // copy of whatever the owner was holding, spawned and attached to the pet's
    // hand_r socket.
    void* weapon = nullptr;
    std::string weaponClass;
    // The item's class, kept so the weapon can be re-created when the pet is
    // dismissed. The actor in the pet's hand cannot be trusted to survive the
    // hand-back: TakeItemInHands reports success without necessarily accepting it.
    void* weaponItemClass = nullptr;

    // --- "the katana disappeared after swinging for a while" -------------------------------
    //
    // The operator's report. Every path that destroys the copy used to be either silent or
    // anonymous, so a vanished weapon and a weapon the mod never had looked identical in
    // the log -- exactly the state this bug was reported in. Two things fix that:
    //
    //   * weaponLostMs is set the moment the copy is really gone, and the next tick prints
    //     one line naming what happened and which state the actor was in when it happened;
    //   * the orphan sweep no longer destroys on ONE bad reading. A weapon that is attached
    //     to the pet's hand is at the socket, so a distance past 400 cm means "no longer in
    //     the hand" -- but a single frame's reading is not evidence (a swing, a mesh or
    //     asset reload, an AI-disabled hitch, a teleport), and destroying on it is how a
    //     weapon that survived the fight died to the watchdog instead. Only a distance that
    //     PERSISTS for kWeaponDriftGraceMs is treated as abandoned.
    uint64_t weaponLostMs = 0;
    uint64_t weaponDriftSinceMs = 0;

    // --- 宠物"自己的"那把武器（pak 给守卫的）---------------------------------------
    //
    // 必须和上面的 `weapon` 分清楚，它们是两件完全不同的东西：
    //   * `weapon`   = mod 生成的副本，只有 GiveWeapon 才会创建；
    //   * 这一组     = pak 挂在守卫骨骼上的网格组件（线上实测：组件名 'ItemMesh0'，
    //                  资产 .../Melee_Weapons/Blades/Katana/SM_KatanaSpecial）。
    //
    // **操作者报的"武士刀砍一会还是消失"看的就是这一把，而 mod 此前对它彻底失明。**
    // 2026-09-21 23:46 那次会话是证据：mod 的压制与销毁路径一行日志都没打（`guard's own
    // weapon` / `destroy attempt` / `WEAPON-DESTROY` 全部 0 命中），宠物自己的 `_itemInHands`
    // 也确实是 `2H_Katana1_CP`，而 23:52:59 起引擎把出招蒙太奇从 `2H_Sword_MeleeSwing*`
    // 换成了 `Boxing_L3_*` 再没换回来。看不见的东西修不了，所以先把它在不在记下来。
    bool        ownWeaponSeen = false;   // 本次召唤里见过它吗
    void*       ownWeaponComponent = nullptr;
    std::string ownWeaponComponentName;
    std::string ownWeaponAsset;          // 资产全名，用于日志
    bool        ownWeaponLostLogged = false;
    uint64_t    ownWeaponLastSeenMs = 0;

    // 宠物的 `_itemInHands` —— 这把刀的**另一半**，而且很可能是真正驱动动画的那一半。
    //
    // 为什么要连它一起看：2026-09-21 那次会话的证据把范围缩到了这里 ——
    //   * 模组**从未回放过任何挥砍**（`MELEE '…': swing #N replayed through …` 0 命中），
    //     宠物全程 `no target`；所以那 135 次挥砍和 23:52:59 的动画切换都是**引擎自己的**；
    //   * `_isInCombatMode` 从 23:52:10 起一直是 1，**并未**在切换那一刻变化，所以不是它；
    //   * 于是引擎"拿什么构造这次出招"的输入只剩两条：挂着的网格组件（上面那组），
    //     和这个字段。引擎的 MeleeCombatComponent 按手持物生成动作，字段一变，
    //     montage 就从 `2H_Sword_MeleeSwing*` 变成 `Boxing_L3_*`。
    //
    // 只读；只在**变化时**记一行（与 `_isInCombatMode` 同一套做法），不刷屏。
    std::string ownHeldItemSeen;         // 上一次看到的 `_itemInHands`（短名，空=还没看过）
    bool        ownHeldItemEverSeen = false;

    // 自开接口（问题 4）：引擎把 `_itemInHands` 清掉时，把**它自己刚才给的那一件**放回去。
    //
    // 这是这个问题上唯一既可行又安全的自开接口：
    //   * 不复刻任何东西、不按路径加载类（那条路有崩溃史）—— 用的就是引擎自己的物品 actor，
    //     而它本来就复制到客户端（模组自己的实测：自己拼的网格 actor "the player saw nothing"）；
    //   * 而且它**不是造新东西**，是恢复引擎自己的状态，所以不存在"多出一把刀"的形状。
    //
    // 次数是**硬的**：每个宠物一次。写回去之后引擎如果再清掉它，继续写就是和引擎打架 ——
    // 那时候要做的是把证据交出去，不是加大力度。
    void*       ownHeldItemPtr = nullptr;      // 上一次看到的那一个 actor
    uint64_t    ownHeldItemMissingSinceMs = 0; // 从什么时候起连续看不到它（宽限用）
    bool        ownHeldRestoreTried = false;

    // --- 零参数调用路径的自动探针（每个宠物一次）-----------------------------------
    //
    // 2026-09-22 修的那个缺陷（`Params` 把 ParmsSize 0 判成"建不出参数块"，于是所有无参
    // UFunction 被静默跳过 → `#宠物上交` 与 `#宠物复活` 双双失效）里，**引擎那一半没法做单测**：
    // 判据 `DescribesZeroArgumentFunction` 是纯函数、有真值表，但"拿一个真实的 UFunction 去建
    // 参数块，它到底 Valid 不 Valid"必须有一台跑着的服务器才能回答。
    //
    // 所以这里在游戏线程上只解析、只建块、**绝不调用**，把结果写进日志。它跑在宠物存在时，
    // 不需要主人敲任何指令 —— 主人的下一次召唤就会给出答案。
    bool zeroArgProbeDone = false;

    // Pet.SkinMesh: the cosmetic skin, a spawned actor of its own carrying a
    // SkeletalMeshComponent, attached to the pet's mesh and master-posed to it.
    //
    // It is a separate actor for exactly the reason the weapon above is one: a mesh
    // written onto the pet's own CharacterMesh0 was measured to succeed on the server
    // and to reach no client, while an actor the mod spawns and attaches does. Nothing
    // in this feature ever writes to the pet, so a failure here leaves the pet as the
    // engine made it.
    void* skinActor = nullptr;          // the spawned cosmetic actor
    void* skinMeshComponent = nullptr;  // its skeletal mesh component, for the pose
    void* skinAsset = nullptr;          // the mesh asset it was built from
    // Which pet actor the skin belongs to, so a re-summoned pet gets a new one and the
    // body left on the old one is taken down with it.
    void* skinForActor = nullptr;

    // Short class name of the spawned pawn, recorded so a pet stranded by a hard
    // restart can be found and removed on the next boot.
    std::string petClassName;

    // Pet.AnimClassOverride bookkeeping.
    //
    // Read and written ONLY from the game thread, inside UpdatePet: the worker
    // thread resolves the target class but must never touch a PetInstance, because
    // the game thread is walking the same map at the same time.
    bool  animOverrideApplied = false;
    // Which actor the swap was made on, so a replacement pet is switched too.
    void* animOverrideActor = nullptr;
    // The class that was pushed, so a config change re-applies instead of being
    // skipped.
    void* animOverrideClass = nullptr;
    // What the engine had before the mod touched it, so clearing the config puts
    // the original animation back rather than freezing the pet on the override.
    void* animOverrideOriginal = nullptr;

    // Pet.MeshOverride bookkeeping. Game thread only, same rules as above.
    //
    // This exists to answer one question that decides whether the "human animation
    // on a zombie skin" idea is reachable at all: in UE4 SkeletalMesh is a
    // replicated property (UPROPERTY(ReplicatedUsing=OnRep_SkeletalMesh)) while
    // AnimClass is not, so a server-side MESH change should reach the player's
    // screen even though the server-side animation change provably does not.
    bool  meshOverrideApplied = false;
    void* meshOverrideActor = nullptr;
    void* meshOverrideAsset = nullptr;
    void* meshOverrideOriginal = nullptr;
};

class PetManager {
public:
    // One pass over every loaded Guard/Zombie/NPC class: the skeletal mesh each one uses and how
    // many classes share it. Worker thread only.
    void SurveyAppearanceClasses();

    static PetManager& Instance();    // Resolves the pet class, the GameplayStatics CDO and reflection plumbing.
    bool Initialize();
    void Shutdown();

    // Called from the ProcessEvent detour. Rate limited internally, so it is
    // safe to invoke on every single engine event.
    void OnGameTick();

    // Rebuilds the cached pawn list. MUST be called from the worker thread:
    // FindAllOfClass walks the whole 1.6M-entry object array (~8 seconds here),
    // and doing that on the game thread inside the ProcessEvent detour starved
    // the engine until its hang detector killed the server.
    void RefreshCandidates();

    // The cheap half of the same job: walks only the object-array slots created since the last
    // pass and appends the pawns among them. Runs every worker pass (about once a second), so a
    // zombie that spawns in front of the owner is a candidate almost immediately instead of
    // after the next full rebuild. See pet_ai.cpp for the log lines that motivated it.
    void RefreshCandidatesIncremental();

    // One-shot report of the classes the live pawns in this world actually use.
    // /Script/SCUM.NPCGuard is a bare C++ base with no mesh, so the pet has to be
    // a class the engine already knows how to render -- and the pawns standing in
    // the world are exactly that. Worker thread only (full object-array scan).
    void LogPawnClasses();

    // Searches EVERY loaded UClass for a name fragment, not just the classes of
    // pawns that happen to be spawned. A class can exist in the .pak and still
    // never be loaded, which is exactly the case for radiation-zone zombies on a
    // server where none have spawned. Worker thread only.
    void LogClassesMatching(std::string_view fragment);

    // Lists the team/aggro/perception functions that exist on a spawned pet and
    // its AIController. SetGenericTeamId is not a UFunction on this build, so the
    // team override was skipped and the pet kept its default faction -- which is
    // why it attacked its own owner. This reports the levers that DO exist.
    void LogControlSurface(void* actor);

    // --- player-facing actions ---------------------------------------------
    bool Summon(const game::PlayerRef& player, std::string* message);
    bool Dismiss(const game::PlayerRef& player, std::string* message);
    bool TeleportToOwner(const game::PlayerRef& player, std::string* message);

    // Server-side equivalent of the original mod's F7 "fix follow": drop the
    // target, release the AI override, cancel the movement order and recall the
    // pet next to its owner.
    bool FixFollow(const game::PlayerRef& player, std::string* message);
    bool Upgrade(const game::PlayerRef& player, std::string* message);
    bool Describe(const game::PlayerRef& player, std::string* message);

    // 战斗模式：设置（`modeArgument` 是玩家原文，解析失败会明确回绝，不静默回落）
    // 与查询。两者都只碰状态文件 + 已经存在的宠物实例，没有宠物也能用。
    //
    // 设置会立刻作用到当前已召唤的宠物：丢弃与新模式不符的目标，并按新模式的回召半径
    // 判断要不要把它收回来。这样"切到护卫"是当下就生效的，而不是等它下一次自己选目标。
    bool SetMode(const game::PlayerRef& player, const std::string& modeArgument, std::string* message);
    bool QueryMode(const game::PlayerRef& player, std::string* message);

    // 通行证（BattlePass）两条指令。实现只有一行转发（pet/battle_pass.cpp），
    // 放在这里是为了让命令层的调用形状与其他指令完全一致 —— 路由不需要知道
    // 通行证那套逻辑住在哪个模块里。
    //
    // 发放本身不在这里：它挂在 Upgrade() 里（升级那一刻），这两个只是玩家侧的入口。
    bool ListBattlePass(const game::PlayerRef& player, std::string* message);
    bool ClaimBattlePass(const game::PlayerRef& player, std::string* message);

    // 复活（凤凰针）。`#宠物复活` 的入口。
    //
    // 三种用法：
    //   不带参数  -> 只读回显（还剩几次、口袋里几个、下一步敲什么）；
    //   带 "取消" -> 取消一次进行中的救援（什么都没扣，所以随时可以取消）；
    //   不带参数的第一次调用在人**死着**的时候 -> 开始一次救援（延迟 N 秒后执行）。
    //
    // 判定全部在 pet/revive.cpp（纯逻辑、可测），动作在 pet/revive_exec.cpp（引擎），
    // 这个方法只负责把它们按顺序串起来 —— 顺序就是 revive.h 顶部那五步：
    // 意图 -> 延迟 -> 动作 -> **验证** -> 才扣物品。
    bool RequestRescue(const game::PlayerRef& player, std::string* message);

    // 游戏线程每个 tick：推进进行中的救援（到点执行 / 情况变了就取消）。
    // 没有进行中的救援时是一次 empty 判断。
    void TickRescue();

    // Dumps everything about how the summoned pet is put together -- every
    // skeletal mesh with its asset, every attached child object, every
    // component-ish object property, and whatever pawn stands inside it.
    //
    // This exists because "the pet shows two characters" cannot be settled from a
    // screenshot or from the blueprint, and the summon-time dump only fires once
    // per summon: the operator can ask for it again at any moment instead.
    bool AuditAppearance(const game::PlayerRef& player, std::string* message);

    // Server-side equivalent of handing the pet a weapon: reads whatever the
    // owner is currently holding, spawns a copy of that class and attaches it to
    // the pet's hand_r socket. Purely cosmetic -- the pet's damage comes from
    // ApplyDamage, so an unarmed pet still hits exactly as hard.
    bool GiveWeapon(const game::PlayerRef& player, std::string* message);
    bool RemoveWeapon(const game::PlayerRef& player, std::string* message);

    // 生成一件真实物品（主人身前），供通行证发奖用。
    //
    // 只是 SpawnPetActor 的一个公开出口：`game::SpawnItemOnGround`（src/game/player_item.cpp）
    // 需要和宠物武器完全相同的生成路径（BeginDeferredActorSpawnFromClass + FinishSpawningActor），
    // 但它不该为此把 PetManager 的私有实现拉进来。Owner 由调用方随后指定给主人。
    void* SpawnCarriedItem(void* worldContext, void* itemClass, const FVectorD& location) const;

    // 这只玩家现在有没有一只活着的宠物，有就把它的 pawn 写进 `out`。
    //
    // 与 IsLivePet 的区别：那个回答"这个 actor 是不是本进程养的宠物之一"（需要先跑过
    // PublishLivePets），这个回答"这个玩家此刻有没有宠物"。投喂的表现层要在 tick 里问
    // 后者 —— 挂件的孤儿清扫只关心"它的宠物还在不在"。
    [[nodiscard]] bool IsLivePetActor(const std::string& steamId, void** out) const;

    // 按 steamId 找那一行宠物实例。**原文（可能带尾随 NUL）与归一化后的 id 都能命中** ——
    // pets_ 的键是召唤那一刻的原文，而背包/投喂拿到的常常是归一化之后的 id。找不到返回
    // nullptr。只读，游戏线程。
    [[nodiscard]] const PetInstance* FindPetBySteamId(const std::string& steamId) const;
    // 这只宠物此刻挂在手上的**外观** actor（mod 生成的复制体，正常情况下就是那把武士刀），
    // 没有则返回 nullptr，并把它的类名写进 `classOut`（用于日志）。
    //
    // 只读出口。投喂要"原地替换"手上那件外观：先藏起来、吃完再恢复 —— 这条需求需要一个
    // 读当前武器指针的入口，而 pets_ 在别处不可见。它**不修改**任何状态，也不参与武器
    // 看门狗那条路径（那条路径由别人负责，两边不要同时改同一处）。
    [[nodiscard]] void* PetWeaponOf(const std::string& steamId, std::string* classOut) const;

    // Removes a pet that survived a server restart. Worker thread only (full
    // object-array scan); run once per session.
    void CleanupStrayPets();

    // Publishes the set of live pet actors for the worker thread to consult, and
    // answers whether an actor is one of them.
    void PublishLivePets();
    [[nodiscard]] bool IsLivePet(void* actor) const;

    // Destroys strays the sweep queued. Game thread only -- see the note on
    // pendingStrayKills_.
    void DrainStrayKills();

    // Takes over the zombie SCUM's spawner left behind and turns it into the class
    // keeper, instead of destroying it. Game thread.
    void AdoptKeeperCandidates();

    // Finishes a summon that was refused only because the class had not loaded yet.
    void SettlePendingSummon();

    // Finds the loader zombie by scanning only the objects created since the command was issued.
    void ScanNewObjectsForKeeper();

    // Deletes the loader zombie once the class is held by the mod's own keeper.
    void IssueLoaderCleanup(const game::PlayerRef& player);

    // Starts the class load as soon as the player is reachable, before any summon.
    void PreludeClassLoad(const game::PlayerRef& player);

    // Publishes every PlayerRpcChannel in the world (worker thread) and hands the right
    // one to a controller (game thread).
    void PublishChatChannels();
    [[nodiscard]] void* ChannelForController(void* controller) const;

    // Called at login: issues the loader command the moment the channel is known, without
    // waiting for the player to type anything.
    void OnPlayerLoggedInEarly(void* controller);

    // Leaves the pet's weapon in the world where it is, re-created, instead of
    // letting it die with the pet. Used by both dismiss and logout.
    void ReturnWeaponNearby(PetInstance& instance, const char* why);

    // Destroys a cosmetic weapon that has left the pet's hand, so it cannot be farmed.
    void DestroyOrphanedWeapons();

    // THE single exit for the pet's weapon actor. Every destroy path funnels through here so
    // that each removal leaves one line naming the caller, the reason and the state the actor
    // was in. It clears the instance's weapon fields, destroys with verification, and queues
    // a survivor for retries. Declared before DestroyOrphanedWeapons only for readability --
    // both are member functions, so the order does not matter to the compiler.
    void DestroyOrphanedWeapon(PetInstance& owner, void* actor, const char* why, const char* caller);

    // Keeps one inert instance of the pet class alive so UE4's GC cannot collect it
    // once the pet is gone. Game thread; worldContext only supplies a UWorld.
    void EnsureClassKeeper(void* worldContext, void* petClass);

    // Makes an actor inert: no collision, no tick, hidden, parked off the map.
    static void ApplyInert(void* actor);

    // --- admin actions ------------------------------------------------------
    bool Grant(const std::string& steamId, std::string* message);
    bool Revoke(const std::string& steamId, std::string* message);
    bool ForceLevel(const std::string& steamId, int level, std::string* message);
    bool Reload(std::string* message);

    [[nodiscard]] bool IsOwner(const std::string& steamId) const;
    [[nodiscard]] int  LevelOf(const std::string& steamId) const;

    void OnPlayerLoggedIn(const game::PlayerRef& player);
    void OnPlayerLoggedOut(void* controller);

    // Issues SCUM's own zombie-spawn command once per session, on the logging-in
    // player's channel, so the engine loads the configured pet class. Without it
    // the operator has to type that command after every restart.
    void IssueLoaderCommandOnce(const game::PlayerRef& player);

    // 把一条文本命令交给 **SCUM 自己的管理指令处理器** —— 也就是"自开接口"的那条路。
    //
    // 走的是玩家自己的 RPC 通道上的 `Chat_Server_ProcessAdminCommand`，和下面那条加载宠物
    // 类别的通道**是同一条**，而那条已经在这台服务器上被证明可用（线上日志：指令发出 →
    // same-scan 里看到僵尸 → 收养成 keeper → 22 秒后宠物召唤成功）。
    //
    // 于是当某个能力在引擎里"没有可调用的入口、或者有但效果不好"时，模组不必依赖它：
    // 游戏自己带的管理指令（`/Game/ConZ_Files/AdminCommands/**`，含
    // `Developer/Prisoner/{RemoveBodyEffect,ListBodyEffects,DisableBodyEffects,SetAttributes,
    // SetImmortality}`）可以承担这件事，而它们同样是游戏自己的代码，不是我们在猜偏移。
    //
    // 返回 true **只表示指令发出去了**，不表示 SCUM 接受它 —— 后者由游戏用聊天回答，
    // 而那条回答现在会被 `GAME-CHAT` 那一行记进日志（见 command_router 的
    // IsOutgoingChatFunction）。调用点必须把"发出"和"生效"分开写，别把前者当后者。
    bool SendAdminCommand(const game::PlayerRef& player, const std::string& text, const char* why);

    // "自开接口"那条路的异步宽限。
    //
    // SCUM 处理一条管理指令要花几帧，所以**发出之后不能在同一 tick 就宣布失败** —— 否则
    // 那条路永远不可能成功，日志里只会看到"指令发了、也失败了"。每个玩家一个截止时刻：
    // 宽限内失败就不下结论、下个 tick 再观测一次；到点仍没成功才按失败收场（**有界**，
    // 不会一直挂着）。
    std::unordered_map<std::string, uint64_t> rescueAdminDeadlineMs_;
    // ListBodyEffects 只发一次：它是诊断，不是动作。
    bool rescueAdminProbeSent_ = false;

    void LogStatus();

    // Rebuilds the tier -> class table. WORKER THREAD ONLY: it performs a full
    // object-array scan (~8 seconds here), and running that from the chat handler
    // -- which is the game thread inside the ProcessEvent detour -- is what made
    // summoning take tens of seconds and once killed the server outright.
    void RebuildClassTable();

private:
    void UpdatePet(PetInstance& instance, double deltaSeconds);
    void Despawn(PetInstance& instance, const char* reason);
    void ApplyLevel(PetInstance& instance);
    void RecallNearOwner(PetInstance& instance, const FVectorD& ownerLocation);

    // 战斗模式：生效值**按值传参**，不在函数里读配置、也不存在 PetInstance 上。
    //
    // 为什么这么做：一个 tick 里如果两次取值之间 #重载宠物配置 恰好改掉了倍率，
    // 目标搜索用旧值、战斗用新值，宠物就会出现"选了个够不着的目标"这种怪状态。
    // 传值让"这一个 tick 用哪一组数"是唯一的一份，也顺便让这两个函数保持无状态、可读。
    bool AcquireTarget(PetInstance& instance, const FVectorD& ownerLocation,
                       const mode::ModePolicy& policy);
    void RunCombat(PetInstance& instance, double deltaSeconds, const mode::ModePolicy& policy);

    // 每 tick 从状态文件读一次设置并落到 instance.currentMode；只记录模式切换那一行日志。
    mode::Mode ResolveMode(PetInstance& instance);

    // 模式要求松手时清掉目标并把宠物收回身边，每个脱战事件只打一行日志。
    void DisengageForMode(PetInstance& instance, const FVectorD& ownerLocation,
                          mode::DisengageReason reason, double metric);

    // Hides any second pawn of the pet's own class standing next to the pet.
    void SweepDuplicatePets(PetInstance& instance);

    // Turns the pet toward its target before it swings.
    void AimAtTarget(PetInstance& instance);
    void RunFollow(PetInstance& instance, const FVectorD& ownerLocation, double distance,
                   const mode::ModePolicy& policy);
    void DetectStuck(PetInstance& instance, const FVectorD& ownerLocation,
                     const mode::ModePolicy& policy);
    void ForgetFor(void* controller);

    // Drives ZombieAIController2::SetTargetOverride. Passing nullptr hands the
    // zombie back to its own brain.
    void ApplyTargetOverride(PetInstance& instance, void* target);

    // Switches the pet's senses off, once. A zombie that cannot perceive anything
    // cannot choose its owner as a target on its own; every target it acts on
    // then comes from SetTargetOverride.
    void NeutralizePerception(PetInstance& instance);

    // Lands one hit on the current target through UGameplayStatics::ApplyDamage.
    // SCUM will not let a zombie damage a zombie, so the pet's own attack can
    // never kill anything; this is the mod's own damage channel.
    void DealDamage(PetInstance& instance);

    // Dumps the health-bearing properties of an actor's class chain, with offsets.
    // Groundwork for the mod's own attack channel.
    void LogVitals(void* actor);

    // Reports the mesh and material asset paths a zombie uses, read off the live
    // object through the calibrated property offsets. Needs no pak decryption key
    // and no UE editor -- it is the input a client-side retexture requires.
    void LogAppearance(void* actor);

    // Lists the skeletal mesh's attach sockets. A weapon has to be hung on a real
    // socket name; a wrong one attaches silently at the actor root instead.
    void LogSockets(void* meshComponent);

    // Pet.AnimClassOverride: swaps the Animation Blueprint the pet's mesh runs.
    // The mesh asset and every material stay exactly as they are, so the pet keeps
    // the zombie's skin and only its animation set changes.
    //
    // ResolveAnimOverride scans the object array for the configured UClass, so it
    // is WORKER THREAD ONLY. ApplyAnimOverride is called per pet from the game
    // thread and costs one cached UFunction lookup.
    void ResolveAnimOverride();
    void ApplyAnimOverride(PetInstance& instance);

    // Pet.MeshOverride: swaps the skeletal mesh asset on the pet's mesh component.
    // Same worker-resolves / game-thread-applies split as the animation override,
    // and reversible the same way.
    void ResolveMeshOverride();
    void ApplyMeshOverride(PetInstance& instance);

    // Pet.SkinMesh: a cosmetic skin actor attached to the pet's mesh and master-posed
    // to it, so clients that have the asset render a custom skin over the pet.
    //
    // Same worker-resolves / game-thread-applies split as the two overrides above --
    // ResolveSkinMesh walks the whole object array (asset, then actor class) -- but unlike
    // them this one never touches the pet: it spawns its own actor, hangs it on the pet's
    // mesh and destroys it again with the pet.
    //
    // It is also the ONE place that loads an asset on demand: when the walk finds nothing,
    // it asks game::LoadObjectByPath for the configured path, because a skin that lives in a
    // client pak is referenced by nothing on the server and so is never loaded by anyone.
    // That loader is deliberately not gated by Pet.OnDemandClassLoad -- see the note on it in
    // game/actor.h -- and it is attempted at most once per resolve pass, inside the same
    // bounded retry window as the walk.
    void ResolveSkinMesh();
    void ApplySkinAttachment(PetInstance& instance);
    // Takes the skin actor down, with verification, and clears the instance's record of
    // it. Safe to call when there is no skin.
    void DestroySkinAttachment(PetInstance& instance, const char* why);
    // Game thread, from the pet tick: destroys a skin whose pet has gone. Mirrors
    // DestroyOrphanedWeapons for the same reason -- an actor that outlives its pet is
    // a second body standing in the world.
    void DestroyOrphanedSkins();

    // Holds the armed-NPC pet out of its own combat state.
    //
    // An armed NPC's AI is native and exposes no BlueprintCallable lever: the log shows
    // SetTargetOverride missing from its controller and SetGenericTeamId missing
    // everywhere. What it DOES have is replicated state -- OnRep_IsInCombatMode and
    // OnRep_MeleeTarget on ArmedNPCBase are the notify functions, which means
    // bIsInCombatMode and MeleeTarget are writable properties. Writing them is the same
    // route that ended the "pet attacks its owner" behaviour, and it is what stops the
    // pet drawing its weapon and walking in a combat pose.
    void SuppressNativeCombat(PetInstance& instance);

    // Hides the rifle the armed NPC attaches to its own mesh a few seconds after it
    // spawns. Runs every tick (throttled to 1 s) because the component does not exist
    // at summon time; the owner's handed-over weapon is excluded.
    void SuppressAttachedWeapon(PetInstance& instance);

    // Watches the pet's OWN (pak-given) weapon -- the mesh component the operator can see --
    // and records the moment it goes away.
    //
    // This is the half of "武士刀砍一会还是消失" that the mod was missing: its weapon
    // bookkeeping only ever knew about the copy GiveWeapon creates, so a katana that vanished
    // from the pak's own component left no trace anywhere. A read-only pass plus one Warn on
    // the transition; it calls nothing on the component and destroys nothing.
    void WatchOwnWeapon(PetInstance& instance, void* mesh);

    // Resolves a few functions on `pawn`, builds their parameter blocks, and logs whether that
    // worked -- WITHOUT calling anything. Read-only; safe to run on anything.
    //
    // Why this exists: the zero-argument defect fixed on 2026-09-22 is the reason `#宠物上交` and
    // `#宠物复活` did nothing. Its decision rule is unit-tested, but its engine half ("does a real
    // UFunction with ParmsSize 0 now yield a usable parameter block?") can only be answered by a
    // running server. This probe is that answer.
    //
    // `source` just labels where the pawn came from in the log. It is called on the pet when one
    // exists AND on the class keeper, because the keeper appears at startup with no player
    // involved -- so the question gets answered by simply restarting the server, instead of
    // waiting for someone to log in and type a command.
    void ProbeZeroArgumentCallPath(void* pawn, const char* source);

    // Finds the armed NPC's AI state machine and selects its combat state, which is what
    // the reference mod does by hooking NPCControllerStateGuardCombat. Called every tick
    // (throttled) while the pet has a target.
    void DriveGuardAiState(PetInstance& instance);

    // Turns off the pet's ability to PERCEIVE friendlies and neutrals (one bit each in each
    // sense config's DetectionByAffiliation), so its own brain cannot choose the owner as a
    // target -- while enemies, i.e. zombies, stay visible and the pet keeps fighting by itself.
    void MakeBlindToOwner(PetInstance& instance);


    // The last layer: asks the pawn, the controller and finally the pet's own perception
    // component who the pet is aiming at, and if the answer is a PLAYER, drops that aim on
    // every surface and lets the next tick re-acquire a creature.
    //
    // Selection (AcquireTarget) alone is not enough, because the guard's own brain picks its
    // own target; this is the half that defeats that choice. Renamed from ClearPlayerTarget
    // when it grew the perception source -- the old name described only the melee-target half.
    void ContainPlayerTargets(PetInstance& instance);

    // The per-source half of the above: returns true when `target` is a player, having cleared
    // the aim, dropped the perception memory and logged the refusal with its evidence.
    bool ContainIfPlayer(PetInstance& instance, void* target, const char* source);

    // Is any player (including the owner) within Pet.Global.SightRadius of the pet? Read from
    // the worker thread's pawn snapshot -- never a fresh object-array walk. Guards the
    // perception probe, which is the only expensive part of the containment.
    bool PlayerWithinSightOf(PetInstance& instance);

    // 同一个查询，半径可控。近战那条判据要的是"玩家就站在刀能碰到的地方"，而不是"玩家在
    // 视野里" —— 12000 cm 太远，会把正常打僵尸的挥砍也一起吞掉。
    bool PlayerWithinRadiusOf(PetInstance& instance, double radius);

    // Pawn-side `SetMeleeTarget(nullptr)`, the replicated "what I am about to hit" the guard
    // brain writes. Declared on Prisoner and ArmedNPCBase (see the CONTROL-SURFACE dump in
    // PetMod_20260920_180135.log).
    bool ClearPawnMeleeTarget(void* pawn);

    // UAIPerceptionComponent::RequestStimuliListenerUpdate, called after ForgetAll so the pet
    // re-runs its affiliation checks instead of staying blind to what it forgot.
    bool RequestStimuliListenerUpdate(void* perception);

    // Asks the pet's own melee component to run a melee action, which is the half of the
    // reference mod's "2.0 修复空拳" that makes the pet SWING rather than merely deal damage:
    // its hook list contains MeleeCombatComponent::NetMulticast_ExecuteMeleeAction and
    // ConZCharacter::NetMulticast_HandleMeleeAttackCapsuleHit. Both are UFunctions, so the
    // mod's existing ProcessEvent ownership already reaches them.
    void PlayMeleeAction(PetInstance& instance);

    // Dumps the UFunctions on an object's class chain whose name contains a keyword.
    // Diagnostic of last resort when a reflection lookup fails: it turns "the
    // function is not there" into "here is what IS there".
    void LogFunctionsMatching(void* object, std::string_view keyword);

    // Lists every blueprint component on the actor with its class and, for skeletal
    // meshes, the asset it draws. Answers "is there a second model on this pawn".
    void LogComponents(void* actor);

    // Lists every candidate pawn within 500cm of the actor. Answers "what else is standing
    // inside my pet", which is what reported clipping points at once the pawn's own mesh
    // count comes back singular.
    void LogOverlappingPawns(void* actor);

    // Attach points live on the shared USkeleton in this game, not on the mesh, so
    // the mesh-level socket array comes back empty.
    void LogSkeletonSockets(void* mesh);

    // Lists the properties that could hold "the item this pawn is holding". The
    // control surface only exposes setters for it.
    void LogItemFields(void* actor);

    // `allowOnDemandLoad` decides whether an unresolved tier may pull the configured
    // class in through the game-thread class loader.
    //
    // It is a parameter rather than a config read because the two call sites run at very
    // different points in the server's life, and only one of them may load:
    //
    //   * Initialize (dllmain's startup thread, while the engine is still coming up --
    //     it retries for up to 300 s) passes FALSE. A blocking class load issued at that
    //     moment is exactly the shape of call that has killed this server before, and
    //     nothing needs the class yet: the world has not spawned its NPCs.
    //   * RebuildClassTable (worker thread, once the world is populated) passes TRUE.
    //     That is where the load belongs, and where a success removes the need for SCUM's
    //     admin spawn command entirely.
    void* ResolvePetClassForTier(int tier, bool allowOnDemandLoad) const;
    void* SpawnPetActor(void* worldContext, void* actorClass, const FVectorD& location, double scale) const;

    std::unordered_map<std::string, PetInstance> pets_;
    std::unordered_map<int, void*>               petClassesByTier_;
    void*    gameplayStaticsCdo_ = nullptr;
    uint64_t lastTickMs_ = 0;
    uint64_t lastAutosaveMs_ = 0;
    bool     ready_ = false;

    // Circuit breaker. The tick runs on the game thread; if it stays expensive
    // the engine starves and UE4's hang detector kills the server. Better to
    // stop driving the pet than to take the whole server down with it.
    int  slowTickStreak_ = 0;
    bool aiDisabledByWatchdog_ = false;
    bool classTableResolvedAtUse_ = false;
    bool loaderCommandIssued_ = false;
    bool loaderCleanupIssued_ = false;
    int  loaderAttempts_ = 0;
    int32_t loaderScanFromIndex_ = 0;
    // When the loader command last ran. It spawns a real zombie, so it is rate limited.
    uint64_t lastLoaderCommandMs_ = 0;

    // A summon that was refused only because the pet class had not finished loading.
    // The mod finishes it by itself once the class resolves, so the player types #宠物
    // once instead of watching for the right moment to type it again.
    std::string pendingSummonSteamId;
    void*       pendingSummonController = nullptr;
    void*       pendingSummonChannel = nullptr;
    uint64_t    pendingSummonAtMs = 0;
    uint64_t    lastPendingNudgeMs_ = 0;
    uint64_t    lastChannelPublishMs_ = 0;
    uint64_t    pendingSummonNextTryMs = 0;
    uint64_t    lastCandidateRefreshMs_ = 0;
    int         pendingSummonTries = 0;

    // The loader command spawns a real zombie. These remember where, so the worker
    // sweep can find that zombie and remove it -- which lets the command stay
    // available for recovering a class the GC collected, without leaving a zombie
    // behind every time it fires.
    double loaderWatchX = 0.0;
    double loaderWatchY = 0.0;
    double loaderWatchZ = 0.0;
    int    loaderWatchPasses = 0;
    bool configuredClassResolved_ = false;
    int  classWaitRetries_ = 0;

    // How many startup passes look for a pet left behind by a hard restart.
    static constexpr int kStraySweepAttempts = 6;
    int      straySweepAttempts_ = 0;
    uint64_t lastStraySweepMs_ = 0;

    // Actors the mod is currently driving, published from the game thread every
    // tick so the worker-thread sweep can never destroy a live pet. Leaving this
    // out is what let pass 3 of the sweep delete the pet the player had just
    // summoned -- the recorded position is refreshed BY that pet, so it always
    // sits right on top of it.
    mutable std::mutex livePetsMutex_;
    std::vector<void*> livePets_;

    // Recovered by the worker thread, destroyed by the game thread.
    //
    // The sweep runs off the game thread because FindAllOfClass walks the whole
    // object array (~8 s). DestroyActor is a ProcessEvent call, though, and UE4
    // object destruction is game-thread only: doing it from the worker crashed the
    // server the first time a stray was actually found -- the mod log simply stops
    // on the "destroying it" line. So the sweep only collects pointers here and the
    // pet tick does the destroying.
    std::vector<void*> pendingStrayKills_;

    // 进行中的救援（复活）。按 steamId 索引，每个玩家同时只能有一次 ——
    // 两次救援叠在一起会让"验证成功之后扣一个针"变成"扣了两个却只救了一次"。
    //
    // **只在内存里**是刻意的（见 revive.h 里 Pending 的注释）：延迟只有几秒，跨重启保留
    // 一个"正在救援"没有任何意义，而留着它会多一条"重启后该不该扣针"的模糊状态。
    std::map<std::string, revive::Pending> rescuePending_;

    // The class keeper instance. Never destroyed -- see EnsureClassKeeper.
    void* keeperActor_ = nullptr;

    // Set once the zero-argument probe has run against the keeper. See
    // ProbeZeroArgumentCallPath: the keeper exists at startup, so this is the copy that gets
    // answered without anyone logging in.
    bool zeroArgProbeOnKeeperDone_ = false;

    // The loader command's zombie, waiting to be adopted as the keeper. Destroying
    // it -- which is what the first version did -- freed the very class reference it
    // was holding, so summoning kept failing.
    // Mutable so the class-table scan can fill it from its own const traversal.
    mutable std::vector<void*> pendingKeeperCandidates_;

    // Every PlayerRpcChannel found by the worker, so a login can reach one without the
    // player having to speak first. ResolveChannel() used to guess getter names and came
    // back null on this server, which is why the loader command was deferred to the first
    // summon -- that was a workaround, not a fix.
    mutable std::mutex chatChannelsMutex_;
    std::vector<void*> chatChannels_;

    // Weapon copies that survived DestroyActor and are retried until they are gone.
    std::vector<void*> pendingWeaponPurge_;

    // The same queue for the Pet.SkinMesh actor. Kept separate so the log lines say
    // which of the two survived.
    std::vector<void*> pendingSkinPurge_;

    // Pet.AnimClassOverride, resolved on the worker thread by ResolveAnimOverride.
    // nullptr means "leave the engine's own AnimClass alone".
    void*       animOverrideClass_ = nullptr;
    std::string animOverrideSource_;    // the config value this was resolved from
    bool        animOverrideResolved_ = false;
    bool        animOverrideReported_ = false;

    // Pet.MeshOverride, resolved the same way and on the same thread.
    void*       meshOverrideAsset_ = nullptr;
    std::string meshOverrideSource_;
    bool        meshOverrideResolved_ = false;
    bool        meshOverrideReported_ = false;

    // Pet.SkinMesh, resolved the same way and on the same thread. Two lookups live
    // here because the feature needs both halves: the mesh asset to put on the skin and
    // a class to spawn that can carry one.
    void*       skinMeshAsset_ = nullptr;
    void*       skinActorClass_ = nullptr;   // SkeletalMeshActor, or a loaded stand-in
    std::string skinSource_;                 // the config value this was resolved from
    bool        skinResolved_ = false;
    bool        skinReported_ = false;       // the one-time "the skin is on" line
    bool        skinStalled_ = false;        // a step failed; stop re-spawning each tick
    // The startup resolve runs before the world has loaded the pet's own body mesh, so it
    // misses on a path that will be in memory a minute later -- measured: the 02:56 boot
    // logged "找不到 .../RootMeshV3.RootMeshV3" while the pet itself uses exactly that
    // asset. These two members buy a bounded retry window once a pet exists, throttled
    // because the walk costs seconds and it runs from the AI tick.
    int                                skinResolveAttempts_ = 0;
    std::chrono::steady_clock::time_point skinNextResolveAt_{};

    // The configured path the on-demand loader has already been tried for. One
    // attempt per distinct value, never retried: a failed load must not turn into a
    // loop against the engine, and four earlier revisions of that call crashed the
    // server, so it gets exactly one shot.
    //
    // Mutable because ResolvePetClassForTier -- which owns the only two call sites --
    // is const.
    mutable std::string onDemandLoadTriedFor_;
};

// Asks the worker thread to re-scan the loaded class list and write it to the
// log. It MUST be deferred: the scan walks 1.6M objects (~8 s), and running that
// from the chat handler would starve the game thread the same way the old
// FindAllOfClass tick did. Call RequestClassSearch() from anywhere; the worker
// thread picks it up on its next pass.
//
// `fragment` narrows the report to class names containing that substring, which
// is how the Animation Blueprints get found: the startup survey only looks for
// "Nuclear" and "Zombie" by design, and an AnimBP is neither. Empty means the
// built-in pair.
//
// `force` bypasses the throttle. It exists for the two callers whose request must
// not be dropped: an operator's typed command (carries a fragment, so it is never
// throttled anyway) and #重载宠物配置, which has to re-resolve Pet.AnimClassOverride
// on the spot -- a throttled reload would silently leave a changed animation
// setting un-applied, which is exactly what the manual promises will not happen.
void RequestClassSearch(std::string fragment = {}, bool force = false);

// Worker-thread side: true once per request.
bool ConsumeClassSearchRequest();

// Worker-thread side: the fragments asked for since the last drain. An empty
// list means "the built-in default pair".
std::vector<std::string> TakeClassSearchFragments();

// Finds a UFunction on an object, trying the strict lookup first and the permissive one
// second. Shared by both translation units because the strict lookup has now hidden three
// real functions on this build -- TakeItemInHands on a pet pawn, MakeSoftClassPath on
// KismetSystemLibrary, and the armed-NPC team setter -- so every takeover call goes
// through this instead of ue4::FindFunctionOnObject directly.
void* FindFunctionAnyWay(void* object, std::string_view name);

}  // namespace pet::pet
