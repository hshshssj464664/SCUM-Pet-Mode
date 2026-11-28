# SCUM Pet Mod (ScumPetMod)

**给 SCUM 专用服务器加一只"自己的"宠物**：把游戏自带的辐射区 Guard NPC 改派到玩家一方，
跟随、索敌、参与战斗，带 1–9 级成长、三种战斗模式、可选的通行证奖励和一套"宠物把你救起来"的复活机制。

- **仓库**：<https://github.com/hshshssj464664/SCUM-Pet-Mode>
- **问题反馈 / 功能建议**：<https://github.com/hshshssj464664/SCUM-Pet-Mode/issues>
- **许可**：[PolyForm Noncommercial 1.0.0](LICENSE)（**仅限非商业用途**）

面向 **SCUM 专用服务器**（Unreal Engine 4.27，`SCUMServer.exe`，x64）。这是**服务端** Mod：
玩家不需要安装任何客户端组件，也不需要额外的运行库。

> 本项目从零编写，**不含任何授权 / 联网校验 / 反篡改代码**（早期版本有，已于 2026-10 移除）。
> 所有能力都在服务器进程内离屏完成。

---

## 目录

- [特性](#特性)
- [当前状态](#当前状态)
- [目录结构](#目录结构)
- [架构](#架构)
- [编译](#编译)
- [测试](#测试)
- [安装](#安装)
- [配置说明](#配置说明)
- [游戏内指令](#游戏内指令)
- [首次运行与排错](#首次运行与排错)
- [游戏更新后的固定取值流程](#游戏更新后的固定取值流程)
- [已知限制](#已知限制)
- [开发笔记](#开发笔记)
- [许可](#许可)
- [免责声明](#免责声明)

---

## 特性

| 能力 | 说明 |
|---|---|
| **等级成长（1–9 级）** | 由 `Levels` 表驱动：每级独立配置体型 `Scale`、伤害 `DamageMult`、速度 `SpeedMult`、升级费用。等级同时映射到游戏自带的 Guard 档位（1–6 级用不同档位蓝图，7–9 级复用最高档并叠加更高倍率） |
| **召唤 / 解散 / 传送 / 修复** | 召唤在玩家正前方生成；卡住或超出 `Global.MaxDistance` 自动召回；`#宠物修复` 重置跟随；`#宠物传送` 瞬移到身边 |
| **感知与索敌** | 以 `Global.SightRadius` 搜索目标、`LoseTargetDistance` 丢目标、`AttackRange` 内攻击；分类器区分玩家 / 动物 / 僵尸，**默认不攻击玩家**（`Pet.NeverTargetPlayers`） |
| **三种战斗模式** | `自动` / `护卫` / `自由`（`#宠物模式`），每个模式对视野、脱离距离、追击时长、卡住召回各有倍率，配置在 `Modes` 段 |
| **复活（凤凰针）** | 玩家死亡 / 昏迷时输入 `#宠物复活`，宠物延迟若干秒后尝试把他拉起来。**从玩家手里拿走一根凤凰针**，且只在"验证他真的活了"之后才拿；任何一步不成立都不扣物品。每人每日限次并落盘（重启不能刷新额度） |
| **通行证奖励** | 宠物升级时可发奖励（宠物属性加成 / 真实物品）。物品只在类**已加载**时生成、逐件校验，`RequireClaim` 打开时由玩家用 `#宠物领取` 领 |
| **外观** | `Pet.SkinMesh` / `MeshOverride` / `AnimClassOverride` 可换宠物外观；手持武器外观来自服务端 pak |
| **权限分级** | `Permissions.SuperAdmins` / `NormalAdmins`（SteamID 精确匹配），管理员指令两类都可用 |
| **持久化** | 按 SteamID 记录等级 / 归属 / 模式 / 通行证 / 复活额度，写入 `PetModState.json`；原子替换（先写 `.tmp` 再替换），刻意不依赖 SQLite |
| **单点 Hook** | 只挂钩 `UObject::ProcessEvent` 这一个引擎咽喉点，同时获得"游戏线程节拍"和"聊天 / 登录 / 登出事件可见性" |
| **免配置的版本适配** | `GNames` / `GUObjectArray` 用结构校验自动发现，`ProcessEvent` 用调用点直方图启发式发现，`FField` / `FProperty` 偏移在运行时标定；全部可被 `PetOffsets.json` 覆盖 |
| **构建期不需要游戏二进制** | 编译期不读取、不链接任何 SCUM / UE4 文件，所有信息运行时解析 |

### 当前状态（重要）

2026-10-12 做了一次**功能回滚**：删掉"宠物口袋 / 上交 / 取回 / 容器携带"和"亲密度 / 喂食"两整套，
只保留复活。所以：

- **有**：召唤、等级、跟随、传送、修复、三种战斗模式、复活、通行证、外观、权限、持久化；
- **没有**：`#宠物背包`、`#宠物上交`、`#宠物取回`、`#宠物亲密度`、`#宠物喂食`、容器携带；
- `#宠物武器` / `#宠物卸下武器` 仍被识别，但只回一句"该功能已移除"。

细节与原因见 [`docs/回滚-20261012-只保留复活.md`](docs/回滚-20261012-只保留复活.md)。

---

## 目录结构

```
src/
  core/       log / config / state_store / memory / hook —— 与引擎无关的地基
  ue4/        UE4 运行时解析：offsets(布局+PetOffsets.json) / discovery(自动发现) /
              fname_pool / object_array / reflection(UFunction 调用) / ue_types / dump
  game/       hooks(ProcessEvent detach) / player / actor / target_rules /
              melee_template / melee_play_rate / item_rules(纯规则) / player_item(真物品原语)
  pet/        pet.h(pet_manager / pet_ai / pet_levels) / pet_mode / revive / revive_exec /
              battle_pass / battle_pass_grant
  commands/   command_router —— 聊天指令解析与事件路由
  dllmain.cpp 入口：工作线程内初始化、等待引擎、写报告、装 Hook
loader/       version.dll 代理（AheadLib 风格）与导出表定义
tests/        4 套离线单测（不需要游戏、不需要网络）
config/       PetMod.example.json / PetOffsets.example.json
docs/         设计、实测、回滚与排错文档
tools/        打包与 pak / 资源检查脚本
third_party/  MinHook（已 vendored）
```

> `CMakeLists.txt` 使用**显式源文件列表（非 `GLOB`）**：新增 `.cpp` 必须手工登记，否则不参与编译。

---

## 架构

### 加载链

```
SCUMServer.exe  (x64, UE4.27)
  │  启动时从自身目录 <root>\SCUM\Binaries\Win64\ 加载 version.dll
  ▼
version.dll                       AheadLib 风格代理（loader/version_proxy.cpp + loader/version.def）
  ├─ ① 把所有真实导出转发到 %System32%\version.dll，宿主行为不变
  └─ ② 载入 SCUMPetMod.dll
  ▼
SCUMPetMod.dll                    src/dllmain.cpp
  └─ DllMain 只在 DLL_PROCESS_ATTACH 起一个工作线程（绝不占用加载器锁）
       └─ Worker：读配置 → 初始化状态 → 等引擎 → 解析 UE4 运行时 → 标定反射 → 装 Hook
```

**为什么用代理 DLL 而不是注入器**：不需要外部工具、不需要改启动参数，进程一起来 Mod 就在。

### 运行期模块分工

| 模块 | 职责 |
|---|---|
| `ue4::offsets` | 解析结果的唯一来源：读 `PetOffsets.json`、校验、写 `PetOffsets.report.txt` |
| `ue4::discovery` | `GNames` / `GObjects` / `ProcessEvent` 的自动发现（结构校验 + 启发式） |
| `ue4::reflection` | UFunction 查找、参数块构建、`ProcessEvent` 调用、属性布局标定 |
| `game::hooks` | `ProcessEvent` detach；引擎事件计数与"这个函数是不是 UFunction"的判定 |
| `pet::PetManager` | 宠物实例、召唤 / 解散、等级、模式、复活推进、通行证发放 |
| `pet::PetManager`（AI） | 每 tick 的目标选择、跟随、卡住恢复、武器看护 |
| `commands::command_router` | 聊天解析 → 玩家 / 管理员指令路由 |
| `game::player_item` | 两个"真物品 actor"原语：生成一件（通行证发奖）、从手里拿走并销毁一件（复活取针） |

### 三层版本韧性

游戏一更新，写死的地址一定失效。这个项目用三层来扛：

1. **自动发现**：`GNames` 用"块内条目解码后 entry0 == `None`"这类结构判据验证；`GObjects` 用
   `NumElements` / `MaxChunks` 的自洽性验证；`ProcessEvent` 用"同一个虚表槽在多个类的多段代码里
   被调用"的直方图挑候选。
2. **运行期标定**：`FField` / `FProperty` 的偏移不是写死的，而是在活着的对象上逐个属性比对得出
   （日志会打印 `Property layout calibrated: ...`）。
3. **手工逃生通道**：`PetOffsets.json` 可以钉死任何一项，自动发现失败时用它接管。

### 逃逸通道：`PetOffsets.json`

解析成功后 `dllmain` 会写 `PetOffsets.report.txt`（各地址的绝对值 + RVA + 实际布局参数 + 对象数组规模）。
把报告里的 RVA 抄进 `PetOffsets.json`，下次启动就直接用钉住的值：

- 所有地址都是**相对 `SCUMServer.exe` 模块基址的 RVA**；
- 支持键：`GNames`、`GNamesIsPointer`、`GObjects`、`ProcessEvent`、`WorldTick`，以及嵌套 `Layout`
  （键名与 `Layout` 字段一一对应，见 `config/PetOffsets.example.json`）；
- 文件里的值**优先于**自动发现，但**同样要过校验**：无效值会被拒绝并回落到自动发现（日志写明哪个键失败）。

> **坑位提醒**：报告里的 `GNames` 打印的是**已解析的池地址**，而 `PetOffsets.json` 的 `GNames`
> 期望"持有池的全局地址"。抄 RVA 时必须配 `"GNamesIsPointer": false`；填 `true` 会再解一次引用，
> 校验必然失败并回落到自动发现。

---

## 编译

**工具链**

| 组件 | 要求 |
|---|---|
| 系统 | Windows 10/11 x64 |
| 编译器 | Visual Studio 2022（BuildTools 即可），MSVC v143 |
| CMake | ≥ 3.20 |
| 语言标准 | C++20（扩展关闭） |
| 目标平台 | **必须 x64**（32 位配置直接 `FATAL_ERROR`） |
| 运行时 | 静态链接（`MultiThreaded`），服务器无需安装 VC++ 运行库 |

**步骤**

```powershell
git clone https://github.com/hshshssj464664/SCUM-Pet-Mode.git
cd SCUM-Pet-Mode

# 1. 生成工程（x64）
cmake -S . -B build -G "Visual Studio 17 2022" -A x64

# 2. 构建 Release
cmake --build build --config Release
```

若 CMake 找不到 BuildTools 实例，显式指定：

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 `
  -DCMAKE_GENERATOR_INSTANCE="C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
```

MinHook 已 vendored 在 `third_party/minhook`；只有该目录缺失时 CMake 才会报
`MinHook not found ... Run: git clone ...`。

**产物**（默认 `build/out/`）

| 文件 | 说明 |
|---|---|
| `version.dll` | 代理加载器：转发导出 + 载入 Mod |
| `SCUMPetMod.dll` | Mod 本体 |

版本字符串通过缓存变量 `PET_MOD_VERSION` 注入（默认 `1.0.0`），出现在日志首行，也可通过导出的
`SCUMPetMod_Version()` 查询。

---

## 测试

4 套**离线**单测：不需要游戏、不需要网络、不需要状态文件。会算错的部分（判据真值表、状态机、
奖励选行 / 排队差集、配置往返）全部钉在这里：

```powershell
ctest --test-dir build -C Release --output-on-failure

# 或者直接跑可执行文件（产物在 build/out/）
.\build\out\PetModTests.exe            # 引擎解析 + 物品判据 + 状态往返 + 配置段
.\build\out\PetModModeTests.exe        # 战斗模式换算与判定表
.\build\out\PetModBattlePassTests.exe  # 通行证选行、排队差集、配置往返
.\build\out\PetModReviveTests.exe      # 复活状态机、每日额度、回显文案
```

| 测试 | 覆盖什么 |
|---|---|
| `PetModTests` | FName 池句柄算法与解码、发现流程与近失拒绝、`ProcessEvent` 候选、攻击速度换算、砍刀判据、**物品判据真值表**、状态文件写→重启→回读（含 NUL 脏 key）、配置段该留的留该删的删 |
| `PetModModeTests` | 三种模式 × `Global` 的取值换算与夹取、脱战 / 召回判定表边界 |
| `PetModBattlePassTests` | 奖励行解析与可用性、加成累计（"该等级及以上"）、`RequireClaim` 排队差集、配置往返 |
| `PetModReviveTests` | 日界与每日额度、`Wait` / `Execute` / 四种取消、玩家可见文案 |

---

## 安装

把 `build/out/` 里的文件按下面位置摆放（`<服务端根目录>` = 含 `SCUM` 子目录的那一层）：

| 文件 | 目标位置 | 说明 |
|---|---|---|
| `version.dll` | `<服务端根目录>\SCUM\Binaries\Win64\` | 与 `SCUMServer.exe` **同目录** |
| `SCUMPetMod.dll` | 同上 | 与 `SCUMServer.exe` 同目录 |
| `PetMod.json` | `<服务端根目录>\SCUM\Saved\Config\WindowsServer\` | 首次运行自动创建（含默认值） |
| `PetOffsets.json` | 同上 | **可选**，仅需固定偏移时创建 |
| `PetOffsets.report.txt` | 同上 | 自动生成，诊断用 |
| `PetModState.json` | 同上 | 自动生成；删掉等于清空所有玩家的宠物记录 |
| `PetModLogs\` | `<服务端根目录>\SCUM\Binaries\Win64\` | 自动生成的日志目录 |

目录不存在时 Mod 自行创建；除两个 DLL 外都不需要预先手工建立。

> ⚠️ **`version.dll` 同时只能有一个赢家**
>
> 如果你的服务器**已经**在用另一个自带 `version.dll` 的 Mod（或任何代理式加载方案），两者会直接冲突：
> 谁先被加载谁生效，另一个静默失效甚至让服务器启动异常。请二选一，或把两边的加载逻辑合并到同一个
> 代理里依次载入各自的 DLL。不要在同一目录放两份 —— 同名文件后放的会覆盖先放的。

---

## 配置说明

配置文件：`<服务端根目录>\SCUM\Saved\Config\WindowsServer\PetMod.json`，首次运行按默认值自动写入。
**权威参考是 [`config/PetMod.example.json`](config/PetMod.example.json)** —— 它由当前代码的实际输出生成，
键名与默认值一致。

**通用注意**

- 配置文件在**每次启动时都会被重写**（`Config::Load()` 成功后调用 `Save()`）：注释和自定义键不会保留，
  新增键会在首次启动后自动出现。
- 启动时还会做一次钳制（`Config::Sanitize()`）：超范围的值被改成边界值，并尽量留一条日志。
- `Levels` 表按 `Level` 排序后统一重编号为 `1..N`：**级数就是行数**，行的顺序无所谓。

### 顶层

| 键 | 默认 | 含义 |
|---|---|---|
| `LogLevel` | `"Info"` | `Trace` / `Debug` / `Info` / `Warn` / `Error`（其它值保持默认） |
| `VerboseUeLogging` | `false` | 看门狗每 30 秒一行 `Debug` 事件计数（需 `LogLevel` 至少 `Debug`） |
| `StartupDiagnostics` | `false` | 一次性打印 UFunction 普查与类清单转储；非常吵、每次启动多走四趟对象数组，默认关 |
| `_comment` / `_deploy` | 由程序写入 | 纯说明，加载时忽略 |

### `Permissions`

| 键 | 默认 | 含义 |
|---|---|---|
| `SuperAdmins` | `[]` | 超级管理员 SteamID 列表（字符串、精确匹配） |
| `NormalAdmins` | `[]` | 普通管理员列表；两类都能用全部管理员指令 |

### `Commands`

每个键是布尔开关（默认全 `true`）。键与指令的对应见 [`docs/指令表.md`](docs/指令表.md)；
`PetCar` 为历史预留键，当前代码未读取。

### `Pet`

| 键 | 默认 | 含义 |
|---|---|---|
| `Enable` | `true` | 总开关 |
| `PetClassPath` | 辐射区 Guard 蓝图路径 | 宠物用的类；换服务器 / 换 pak 时可改 |
| `TeamId` | `1023` | 宠物作为 pawn 的队伍号 |
| `MaxPetsPerPlayer` | `1` | 每人最多几只 |
| `SummonCooldownSeconds` / `DismissCooldownSeconds` / `TeleportCooldownSeconds` | `60` / `10` / `30` | 冷却 |
| `AutoSummonOnLogin` / `AutoDismissOnLogout` | `false` / `true` | 上下线自动召唤 / 解散 |
| `FreeUpgrade` | `false` | 免费升级（**货币扣除尚未实现**，见已知限制） |
| `MeleePlayRateMultiplier` | `1.6` | 近战动画播放速率（影响挥砍观感） |
| `NeverTargetPlayers` | `true` | 宠物不把玩家当作目标 |
| `SkinMesh` / `SkinMeshSocket` | `""` / `"pelvis"` | 外观网格与挂点（留空 = 原版外观） |
| `MeshOverride` / `AnimClassOverride` | `""` | 骨骼网格 / 动画蓝图覆盖（需引擎已加载） |
| `OnDemandClassLoad` / `OnDemandPetClassLoad` | `false` | 按需加载类（**有崩溃史**，默认关；后者只放开宠物类，安全得多） |

### `Global`

感知与移动的全局参数：`SightRadius`（12000）、`PeripheralAngle`（90）、`MaxDistance`（3500）、
`LoseTargetDistance`（5000）、`AttackRange`（200）、`RotationRate`（720）、`SpawnOffset`（300）、
`SpawnZOffset`（50）、`TeleportOffset`（500）、`StuckDistanceTolerance`（50）、
`StuckSecondsBeforeRecall`（8）、`NonZombieTargetPenalty`（2000）、`TickIntervalMs`（300）。

### `Levels[]`

| 字段 | 范围 | 说明 |
|---|---|---|
| `Level` | 重编号为 1..N | 等级序号 |
| `Scale` | 0.05–20 | 体型 |
| `DamageMult` | 0–1000 | 伤害倍率 |
| `SpeedMult` | 0.1–20 | 速度倍率 |
| `UpgradeCost` / `UpgradeCurrency` | ≥ 0 / 空回退 `Normal` | 升级费用（当前不扣） |
| `BagSlots` | 遗留键 | **已无任何代码读取**，保留只为老文件原样往返 |

默认表（9 级）见 `config/PetMod.example.json`。

### `Modes`

`Auto` / `Guard` / `Free` 三段，每段七个倍率：`SightRadiusMultiplier`、`AttackRangeMultiplier`、
`RecallDistanceMultiplier`、`DisengageMultiplier`、`DisengageCooldownSeconds`、`GiveUpChaseSeconds`、
`StuckSecondsBeforeRecall`。倍率作用在 `Global` 的生效值上；`DisengageMultiplier = 0` 表示该模式
不按距离脱战（`Auto` 就是 0）。

### `Revive`

| 键 | 默认 | 含义 |
|---|---|---|
| `Enabled` | `true` | 总开关 |
| `ItemClassHint` | `"Phoenix_Tears"` | 要拿走的物品：**子串匹配**（类路径 / 短名 / 类名，大小写不敏感）。写完整短名可避免误命中同前缀物品 |
| `ItemCount` | `1` | **恒为 1**：手里是一件 item actor，拿走就是拿走那一个整件；填别的会被夹回 1 并记 Warn |
| `DelaySeconds` | `5` | 从敲指令到执行之间的延迟（期间每个 tick 复查：还死着吗、宠物还在吗、针还在手里吗） |
| `DailyLimit` | `1` | 每人每日次数（0 = 不限），落盘，重启不刷新 |
| `RequirePetAlive` | `true` | 救援期间宠物必须在场 |

### `BattlePass`

| 键 | 默认 | 含义 |
|---|---|---|
| `Enable` | `false` | 关掉 = 什么都不改 |
| `RequireClaim` | `false` | `true` = 升级只排队，玩家用 `#宠物领取` 领 |
| `Rewards[]` | `[]` | 奖励行，见下 |

奖励行字段：`Level`（触发等级）、`Type`（`StatBonus` / `Item`，**大小写敏感**）、
`Stat`（仅 `StatBonus`：`DamageMult` / `SpeedMult` / `Scale` / `MaxDistance` / `SightRadius`）、
`Amount`（前三个是**倍率增量**，后两个是**厘米**）、`ItemClass`（仅 `Item`：**精确类名**）、
`Count`（仅 `Item`：1–10000）、`Message`（可选，玩家看到的那句话）。

语义要点：`StatBonus` 是**常驻加成**（该等级及以上累加、升级即生效），`Item` 是**可领取**的
（`RequireClaim = true` 时排队）。不认识的 `Type` / `Stat` 原样保留、只记 Warn、不生效。

---

## 游戏内指令

前缀 `#` 或 `/` 都行，指令词不区分大小写，中文与英文别名等价。完整表格见
[`docs/指令表.md`](docs/指令表.md)，这里只列常用项：

**玩家**：`#宠物`、`#解散宠物`、`#宠物升级`、`#宠物信息`、`#宠物修复`、`#宠物传送`、
`#宠物模式 [自动|护卫|自由]`、`#宠物复活`、`#宠物通行证`、`#宠物领取`

**管理员**：`#赠送宠物 <steamid>`、`#移除宠物 <steamid>`、`#设置宠物等级 <steamid> <等级>`、
`#重载宠物配置`、`#宠物调试 [关键字|外观|复活]`

---

## 首次运行与排错

### 1. 看日志

`<服务端根目录>\SCUM\Binaries\Win64\PetModLogs\PetMod_<yyyyMMdd_HHmmss>.log`（每次启动一个新文件）。
行格式固定：

```
22:03:41.512 [+     0s] [INFO ] === SCUM Pet Mod 1.0.0 session start ===
22:03:41.512 [+     0s] [INFO ] log file: <完整路径>
```

级别名是等宽字符串：`TRACE` / `DEBUG` / `INFO ` / `WARN ` / `ERROR`。

### 2. 正常启动应该看到什么

```
[INFO ] === SCUM Pet Mod 1.0.0 session start ===
[INFO ] SCUMPetMod starting (loaded via the version.dll proxy)
[INFO ] Config loaded: Pet.Enable=true MaxLevel=9 PetClass=/Game/...
[INFO ] Host module: SCUMServer.exe base=0x... size=0x...
[INFO ] Name pool from PetOffsets.json at 0x... (entry0='None')        ← 或 Name pool discovered: ...
[INFO ] Object array from PetOffsets.json at 0x... (... objects)        ← 或 Object array discovered ...
[INFO ] ProcessEvent discovered: vtable[0x..] = ...
[INFO ] Wrote offset report to ...
[INFO ] MinHook initialised
[INFO ] Hooked '...' target=... trampoline=...
[INFO ] SCUMPetMod is online
[INFO ] Property layout calibrated: ... (512/512 functions, 100%)
```

引擎还没起来时会反复出现 `Engine not ready yet; retrying in 5s`，这是正常的（初始化最多重试 600 秒）。

### 3. 失败信息对照表

| 日志 | 含义与处理 |
|---|---|
| `Config not found at ..., writing defaults` | 正常：首次运行自动写默认 `PetMod.json` |
| `Name pool at 0x... is not populated yet (attempt N)` | 钉住的 `GNames` 还没被引擎初始化；等它重试完 |
| `GNames from PetOffsets.json ... failed validation ... falling back to discovery` | 钉住的地址与当前游戏版本不符；自动发现接手 |
| `Name pool not found. FName decoding is unavailable, so the mod stays dormant.` | 自动发现也失败：整个 Mod 休眠。需要重新固定取值（见下一节） |
| `Gave up resolving the UE4 runtime after 600s` | 同上，已彻底放弃本次启动 |
| `ProcessEvent not resolved. Reflection calls are disabled` | 反射不可用，宠物指令不会有反应；在 `PetOffsets.json` 里补 `ProcessEvent` |
| `the configured pet class could not be resolved` | 启动早期类还没流送进内存；首次 `#宠物` 会自动触发加载并等待（约 8–10 秒） |
| `loader/version_proxy.cpp is missing; only SCUMPetMod.dll will be built` | 配置阶段警告：没有 `version.dll` 就没有加载器 |

### 4. 游戏更新后的固定取值流程

1. 正常启动，等日志里出现 `Wrote offset report to ...`；
2. 打开 `PetOffsets.report.txt`，里面有 `GNames` / `GObjects` / `ProcessEvent` / `WorldTick` 的绝对地址与 **RVA**；
3. 把 RVA 抄进 `PetOffsets.json`（只填需要的键），`Layout` 按报告里的值填写；
4. 重启，确认日志变成 `... from PetOffsets.json at ...` 且没有 `failed validation`。

⚠️ `GNames` 那一行打印的是**池地址**：抄进 `PetOffsets.json` 时配 `"GNamesIsPointer": false`。
`GObjects` / `ProcessEvent` / `WorldTick` 可直接照抄。

> 如果**报告本身写不出来**（`Name pool not found`），说明自动发现也失败了。此时的出路是离线分析：
> 一份新内存转储 + 结构特征比对，或者在 `PetOffsets.json` 里逐项试钉。这类经验写在
> [`docs/四个实测问题-根因与修复-20260922.md`](docs/四个实测问题-根因与修复-20260922.md) 与
> [`docs/回滚-20261012-只保留复活.md`](docs/回滚-20261012-只保留复活.md) 里。

---

## 已知限制

| 项 | 状态 |
|---|---|
| 首次召唤 5~10 秒 | 受 SCUM 生成与引擎扫描限制，做不到 0 秒 |
| 升级不扣货币 | `UpgradeCost` / `UpgradeCurrency` 只进日志，扣除未实现 |
| 宠物打僵尸收益低 | SCUM 自身规则（僵尸近战对僵尸收益很低），不是 Mod 的 bug |
| 武器只是外观 | 伤害按 `Levels[].DamageMult` 算，递什么武器都不改变伤害 |
| 复活要求"手里拿着针" | 昏迷时可以；彻底死亡（角色被回收）时手里没有东西，会明确拒绝 |
| 游戏更新后的运行时解析 | 自动发现不一定成功，必要时按上一节固定取值 |
| `#宠物上车` | 配置项 `Commands.PetCar` 存在，功能未实现 |

---

## 开发笔记

这个项目的绝大部分设计决定都是被线上日志逼出来的，写在 `docs/` 里：

| 文档 | 内容 |
|---|---|
| [`四个实测问题-根因与修复`](docs/四个实测问题-根因与修复-20260922.md) | 四个"看起来像四个 bug"的问题其实是两个同源缺陷 + 一个引擎行为 + 一次修错对象；含逐条日志证据 |
| [`维护与游戏更新`](docs/dev/维护与游戏更新.md) | 运维手册：怎么看日志判断偏移被游戏更新搞坏、怎么一步步固定取值、`Layout` 每个字段对应什么症状 |
| [`回滚-只保留复活`](docs/回滚-20261012-只保留复活.md) | 删掉两整套功能时改了什么、复活的取针为什么改成"从手里拿"，以及一次真实的"游戏更新导致模组休眠"全过程 |
| [`外观路线`](docs/外观路线-实测结论与下一步.md) | 外观 / 皮肤线的实测结论 |
| [`宠物口袋与复活-交接`](docs/宠物口袋与复活-交接.md) | 历史文档：口袋（已删除）与复活的原始设计推理 |
| [`新功能-可行性评估`](docs/新功能-可行性评估.md) | 历史文档：四个新功能的可行性评估（其中三个已回滚） |
| [`指令表`](docs/指令表.md) / [`功能测试表`](docs/功能测试表.md) | 指令与验收清单 |

几条贯穿整个项目的纪律，接手前值得先读：

- **先验证、后不可逆**：任何"扣物品 / 销毁 actor"都排在"确认结果是真的"之后。
- **绝不调用会写存档的接口**：`RemoveItemFromHands` 会把东西收进枪套，SCUM 会持久化并在下次登录
  重建 —— 本项目三次复制事故都源于它。只走掉落路径。
- **"一次读数不是证据"**：会抖的量（距离、可见性、引用有效性）都要有宽限窗口再下结论。
- **说不清楚的功能等于坏了的功能**：玩家看到的每句话都必须和日志一致。

---

## 许可

本项目以 **[PolyForm Noncommercial License 1.0.0](LICENSE)** 发布 —— **仅限非商业用途**。

简单说（**以 `LICENSE` 全文为准**）：

- **可以用**：个人游玩、私人服务器、学习研究、改代码、二次发布（需带上同样的许可与 `Required Notice` 行）；
- **不可以**：任何商业用途 —— 包括但不限于收费服务器、以本项目或其衍生作品作为付费商品/服务的一部分、
  或为营利公司内部业务使用；
- 商业授权需另行联系作者。

> 这不是 OSI 认可的开源许可，GitHub 上的 license 徽章会显示为 “Other”。

第三方组件各自保留原许可，不因本项目换许可而改变：

- `third_party/minhook`：[MinHook](https://github.com/TsudaKageyu/minhook)，BSD 2-Clause
  （全文见 `third_party/minhook/LICENSE.txt`）；
- `third_party/json.hpp`：[JSON for Modern C++](https://github.com/nlohmann/json) 3.11.3，MIT
  （其中少量代码源自 Abseil，Apache-2.0，文件内已注明）。

---

## 免责声明

- 这是**服务端** Mod，只在服务器进程内运行，玩家无需安装任何客户端组件。
- 使用风险由服务器运营者自行承担：请先在**私有测试服**验证，确认稳定后再用于正式服务器，
  并自行做好配置与存档备份。
- 游戏更新可能、也必然会改动 Hook 目标（全局对象位置、`ProcessEvent` 地址、结构体布局）。
  更新后请按「首次运行与排错」检查日志，必要时重新固定偏移；本项目留了自动发现与覆盖通道，
  但不保证对任何未来版本开箱即用。
- 本项目按"现状"提供，不对因使用导致的服务器异常、数据丢失或其他后果承担责任。
  请遵守游戏服务条款与所在地区的相关规定。
