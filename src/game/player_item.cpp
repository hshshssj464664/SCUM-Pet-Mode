// 见 player_item.h 顶部的纪律说明。本文件里的每一条日志前缀都是 `Item:`，方便和回滚前的
// `Bag:` 日志区分开 —— 运营在真机上看到 `Item:` 就知道是回滚之后的那条路。
#include "game/player_item.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <string_view>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "game/actor.h"
#include "game/item_rules.h"
#include "pet/pet.h"
#include "ue4/object_array.h"
#include "ue4/reflection.h"

namespace pet::game {
namespace {

// 一个玩家身上挂着一堆场景组件/子物体 = 它很可能**装着东西**（容器）。这个闸门的方向是刻意
// 的：只可能让"少销毁"发生，不可能让"多销毁"发生。数字来自实测（普通单件是一两个 mesh/物理
// 组件，装了东西的背包在这之上还有里面那些东西的组件），而且每次判定都会把实测值打进日志。
constexpr int kContainerChildThreshold = 4;

// 外部接口销毁的半径。按半径删，半径越大越可能带走玩家脚边别的东西，所以取小：
// 掉落物本来就落在主人脚边这个量级的地方。
constexpr double kExternalDestroyRadiusCm = 150.0;

// 生成/寻找掉落物的距离半径。这两个数字原先来自 `Bag.DropDistance` / `Bag.LocateRadius`；
// 回滚把整段 `Bag` 配置删掉了，所以它们在这里成为**常量**（值就是原本的出厂值）。
constexpr double kDropDistanceCm = 150.0;
constexpr double kLocateRadiusCm = 400.0;

// 一次"已经离开手、但还没确认销毁"的记录。超期还没确认就在日志里报 ERROR（绝不静默）。
constexpr int64_t kPendingDestroySeconds = 20;

int64_t NowUnixSeconds() { return static_cast<int64_t>(::time(nullptr)); }

bool IsValid(void* object) { return object != nullptr && ue4::IsValidObject(object); }

// 读一个对象属性的字节偏移，走 SuperStruct 链。**只读**使用：属性名来自我们自己写的常量，
// 而且外面还会用 `game::ObjectPropertySize` 核对尺寸是不是 4 字节。
int32_t OffsetOfProperty(void* object, std::string_view name) {
    if (object == nullptr) return -1;
    const ue4::Layout& layout = ue4::Get().layout;
    const ue4::PropertyLayout& props = ue4::Properties();

    for (void* cls = ue4::ClassOf(object); cls != nullptr;) {
        void* property = ue4::ReadAt<void*>(
            reinterpret_cast<uintptr_t>(cls) + layout.ustructChildProperties, nullptr);
        for (int guard = 0; property != nullptr && guard < 4096; ++guard) {
            const std::string text = ue4::NameToString(ue4::ReadAt<ue4::FName>(
                reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.fieldName)));
            if (text == name) {
                return ue4::ReadAt<int32_t>(
                    reinterpret_cast<uintptr_t>(property) + static_cast<uintptr_t>(props.propertyOffset), -1);
            }
            property = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(property) + props.fieldNext, nullptr);
        }
        void* next = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(cls) + layout.ustructSuper, nullptr);
        if (next == cls) break;
        cls = next;
    }
    return -1;
}

ue4::FVectorD InFrontOf(const PlayerRef& player, double distance) {
    ue4::FVectorD where = GetActorLocation(player.pawn);
    const double yaw = GetActorYaw(player.pawn) * 3.14159265358979 / 180.0;
    where.x += std::cos(yaw) * distance;
    where.y += std::sin(yaw) * distance;
    return where;
}

std::string Where(const ue4::FVectorD& location) {
    return std::format("({:.0f}, {:.0f}, {:.0f})", location.x, location.y, location.z);
}

bool SetActorOwnerViaReflection(void* actor, void* owner) {
    if (!IsValid(actor)) return false;
    void* function = ue4::FindFunctionOnObject(actor, "SetOwner");
    if (function == nullptr) return false;
    ue4::Params params(function);
    if (!params.Valid()) return false;
    for (const std::string& name : params.ParameterNames()) {
        if (name == "ReturnValue") continue;
        if (params.SetObject(name, owner)) break;
    }
    return ue4::Invoke(actor, function, params);
}

std::string ActorNameOf(void* actor) {
    if (!IsValid(actor)) return {};
    return ue4::NameToString(ue4::NameOf(actor));
}

std::string ClassLabelOf(void* object) {
    if (!IsValid(object)) return {};
    return LabelOfPath(ue4::FullNameOf(ue4::ClassOf(object)));
}

bool SameCaseInsensitive(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] + 32) : a[i];
        const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] + 32) : b[i];
        if (ca != cb) return false;
    }
    return true;
}

bool ContainsCaseInsensitive(const std::string& haystack, const std::string& needle) {
    if (needle.empty() || needle.size() > haystack.size()) return false;
    const size_t last = haystack.size() - needle.size();
    for (size_t start = 0; start <= last; ++start) {
        if (SameCaseInsensitive(haystack.substr(start, needle.size()), needle)) return true;
    }
    return false;
}

// 一个 ItemClass 的短名，用于在新对象槽位里比对"是不是同一类"。
bool ObjectIsClassLabel(void* object, const std::string& label) {
    if (object == nullptr || label.empty()) return false;
    void* cls = ue4::ClassOf(object);
    if (!IsValid(cls)) return false;
    const std::string full = ue4::FullNameOf(cls);
    return full.size() >= label.size() &&
           full.compare(full.size() - label.size(), label.size(), label) == 0;
}

// 销毁一个容器会把里面装的东西一起弄没。判定用**词表**而不是精确类名，方向偏安全：
// 误判成容器只是"这次不销毁"（主人自己捡回去），误判成普通物品是内容消失。
bool LooksLikeContainer(const std::string& itemClass, const std::string& itemLabel) {
    static constexpr const char* kWords[] = {"backpack", "背包",  "bag",      "box",       "箱子",
                                             "crate",    "case",  "chest",    "trunk",     "duffle",
                                             "suitcase", "container", "pouch", "satchel"};
    for (const char* word : kWords) {
        if (ContainsCaseInsensitive(itemClass, word)) return true;
        if (ContainsCaseInsensitive(itemLabel, word)) return true;
    }
    return false;
}

bool ReadItemInHandsField(void* pawn, void** out) {
    if (out != nullptr) *out = nullptr;
    if (pawn == nullptr || !IsValid(pawn)) return false;
    const int32_t offset = OffsetOfProperty(pawn, "_itemInHands");
    if (offset < 0 || offset > 0x4000) return false;
    if (out != nullptr) {
        *out = ue4::ReadAt<void*>(reinterpret_cast<uintptr_t>(pawn) + static_cast<uintptr_t>(offset), nullptr);
    }
    return true;
}

void* ItemInHands(void* pawn) {
    if (pawn == nullptr) return nullptr;
    if (void* held = CallReturnObject(pawn, "GetItemInHands")) return held;
    void* viaField = nullptr;
    ReadItemInHandsField(pawn, &viaField);
    return viaField;
}

// 手里那一叠有几个单位。
//
// 为什么必须问这一句：`ConsumeHeldItem` 销毁的是**整个 actor**。SCUM 里叠在一起的物品就是
// 一个 actor，所以"手里那一叠有 5 个针"时直接销毁会一次拿走 5 个 —— 玩家会认为东西被吞了。
// 读法两种，都按名字、都带尺寸检查：先问 UFunction（返回 4 字节才认），再在属性链上找
// 4 字节的同名属性。两条都不成立时返回 1 并且 `readable = false` —— 调用方据此在日志里
// 记一条 Warn（**不静默**），而不是假装知道。
struct StackRead {
    int  count = 1;
    bool readable = false;
    std::string source;
};

StackRead ReadHandStackSize(void* held) {
    StackRead out;
    if (!IsValid(held)) return out;

    static constexpr const char* kFunctions[] = {"GetItemCount", "GetStackCount", "GetCount", "GetAmount"};
    for (const char* name : kFunctions) {
        void* function = ue4::FindFunctionOnObject(held, name);
        if (function == nullptr) continue;
        ue4::Params params(function);
        if (!params.Valid()) continue;
        if (!ue4::Invoke(held, function, params)) continue;
        if (params.ParameterSize("ReturnValue") != 4) continue;
        out.count = params.GetInt32("ReturnValue", 1);
        out.readable = true;
        out.source = std::format("UFunction {}()", name);
        return out;
    }

    static constexpr const char* kProperties[] = {"_itemCount", "ItemCount", "_stackCount", "StackCount",
                                                  "_count", "_amount", "Amount"};
    for (const char* name : kProperties) {
        int32_t size = -1;
        if (!ObjectPropertySize(held, name, &size) || size != 4) continue;
        const int32_t offset = OffsetOfProperty(held, name);
        if (offset <= 0 || offset > 0x4000) continue;
        out.count = ue4::ReadAt<int32_t>(
            reinterpret_cast<uintptr_t>(held) + static_cast<uintptr_t>(offset), 1);
        out.readable = true;
        out.source = std::format("property '{}' ({} bytes)", name, size);
        return out;
    }
    return out;
}

// 掉落入口。三个结局各说各的：不存在 / 存在但参数块建不起来 / 已调用。
bool InvokeDropFromHands(void* pawn, std::string* functionUsed) {
    if (pawn == nullptr || !IsValid(pawn)) {
        log::Warn("Item: no drop attempted -- the owner's pawn pointer is {}; nothing was moved",
                  pawn == nullptr ? "null" : "stale");
        return false;
    }

    static constexpr const char* kNames[] = {"Server_DropItemFromHands", "DropItemFromHands"};
    int found = 0;
    for (const char* name : kNames) {
        void* function = ue4::FindFunctionOnObject(pawn, name);
        if (function == nullptr) {
            log::Info("Item: drop candidate '{}' is not declared on '{}'", name, ClassNameOf(pawn));
            continue;
        }
        ++found;

        // 全零参数块是刻意的：这两个函数的签名从没被转储过，全零对"把东西从手里去掉"是安全的
        // （不传位置时引擎原地处理），而猜一个非零参数才可能让引擎去解引用垃圾指针。
        // 它们都是无参函数（ParmsSize 0），走的是零参数那一支（见 ue4/reflection.cpp 顶部）。
        ue4::Params params(function);
        if (!params.Valid()) {
            log::Warn("Item: drop candidate '{}' exists on '{}' but its parameter block could not be built "
                      "(ParmsSize {}); skipped -- nothing was moved",
                      name, ClassNameOf(pawn), ue4::ParmsSizeOf(function));
            continue;
        }

        const bool invoked = ue4::Invoke(pawn, function, params);
        if (functionUsed != nullptr) *functionUsed = name;
        log::Info("Item: invoked '{}' on '{}' with a zeroed {} byte parameter block (returned {})", name,
                  ClassNameOf(pawn), params.Size(), invoked ? "true" : "false");
        return true;
    }

    log::Warn("Item: no usable drop entry point on '{}' -- {} of {} candidate name(s) are declared; "
              "nothing was moved",
              ClassNameOf(pawn), found, static_cast<int>(sizeof(kNames) / sizeof(kNames[0])));
    return false;
}

int AttachedObjectCount(void* actor) {
    if (!IsValid(actor)) return -1;
    const size_t scene = CollectSceneComponents(actor).size();
    const size_t components = CollectActorComponents(actor).size();
    return static_cast<int>(std::max(scene, components));
}

// 认出掉落的那**一个** actor。判据全部廉价（只有第二种会扫新出现的槽位），认出唯一一个才算数。
void* LocateDropped(void* heldBefore, const std::string& actorNameBefore, int32_t objectCountBefore,
                    const std::string& classLabel, const ue4::FVectorD& anchor, double radius,
                    double* outDistance, std::string* how) {
    if (heldBefore != nullptr && IsValid(heldBefore)) {
        const std::string name = ActorNameOf(heldBefore);
        const bool sameName = actorNameBefore.empty() || name == actorNameBefore;
        if (sameName && ObjectIsClassLabel(heldBefore, classLabel)) {
            const double distance = Distance(GetActorLocation(heldBefore), anchor);
            if (distance <= radius) {
                if (outDistance != nullptr) *outDistance = distance;
                if (how != nullptr) {
                    *how = "identity: the actor read from the owner's hands before the drop (" + name + ")";
                }
                return heldBefore;
            }
            if (how != nullptr) {
                *how = std::format("identity rejected: '{}' is {:.0f} cm away (> {:.0f} cm)", name, distance,
                                   radius);
            }
        } else if (how != nullptr) {
            *how = std::format("identity rejected: name '{}' (expected '{}')", name, actorNameBefore);
        }
    } else if (how != nullptr) {
        *how = "identity rejected: the pre-drop actor is no longer valid";
    }

    const int32_t count = ue4::ObjectCount();
    void* unique = nullptr;
    double uniqueDistance = 0.0;
    int matches = 0;
    for (int32_t index = objectCountBefore; index < count; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr || object == heldBefore) continue;
        if (!ObjectIsClassLabel(object, classLabel)) continue;
        const double distance = Distance(GetActorLocation(object), anchor);
        if (distance > radius) continue;
        ++matches;
        if (unique == nullptr) {
            unique = object;
            uniqueDistance = distance;
        }
    }

    if (matches == 1 && unique != nullptr) {
        if (outDistance != nullptr) *outDistance = uniqueDistance;
        if (how != nullptr) {
            *how = std::format("new-slot scan: exactly one new '{}' within {:.0f} cm (slot {}..{})", classLabel,
                               radius, objectCountBefore, count);
        }
        return unique;
    }
    if (how != nullptr && matches > 1) {
        *how = std::format("new-slot scan: {} candidates within {:.0f} cm -- ambiguous, refusing to guess",
                           matches, radius);
    } else if (how != nullptr) {
        *how = std::format("new-slot scan: 0 new '{}' in slots {}..{}", classLabel, objectCountBefore, count);
    }
    return nullptr;
}

// 外部接口销毁：引擎的销毁读数说不清时，用游戏自己的管理指令把那一件删掉。
bool DestroyItemExternally(const std::string& steamId, void* actor, std::string* how) {
    if (how != nullptr) how->clear();
    if (!IsValid(actor)) {
        if (how != nullptr) *how = "actor 已经无效了,不需要外部销毁";
        return false;
    }
    const PlayerRef player = FindPlayerBySteamId(steamId);
    if (player.channel == nullptr) {
        if (how != nullptr) *how = "主人没有可用的 RPC 通道(不在线?),外部指令发不出去";
        return false;
    }
    const ue4::FVectorD where = GetActorLocation(actor);
    const std::string command =
        std::format("DestroyAllItemsWithinRadius {:.0f} \"X={:.3f} Y={:.3f} Z={:.3f}\"",
                    kExternalDestroyRadiusCm, where.x, where.y, where.z);
    const bool sent = ::pet::pet::PetManager::Instance().SendAdminCommand(
        player, command, "destroy a dropped item that the engine's destroy call left unverifiable");
    if (how != nullptr) *how = command;
    log::Warn("Item: external destroy for '{}' at {} -- issued SCUM's own '{}' (sent={}); NOTE this deletes "
              "every item within {:.0f} cm of that point, which is why the radius is kept this small",
              ActorNameOf(actor), Where(where), command, sent ? "yes" : "no", kExternalDestroyRadiusCm);
    return sent;
}

// 一次"已经离开手、但销毁还没确认"的记录。游戏线程独占（只有一个线程读写）。
struct PendingDestroy {
    std::string steamId;
    std::string label;
    void*       actor = nullptr;          // 已经认准的那一个（nullptr = 还没认准）
    void*       actorBefore = nullptr;    // 掉落前从主人手里读到的那一个
    std::string actorNameBefore;
    int32_t     objectCountBefore = 0;
    ue4::FVectorD anchor{};
    int64_t     deadlineUnix = 0;
    bool        externalTried = false;
    bool        spendOnSuccess = false;   // true = 这是一次"付账"（复活的针），完成/失败都要说清
};

std::vector<PendingDestroy> g_pending;

// 销毁并判定。返回 true = 已经确认不在世界里了。
bool DestroyAndVerify(void* actor, PendingDestroy& pending) {
    ::pet::game::DestroyActor(actor);
    if (!IsValid(actor)) return true;
    // 读数不可信 —— 每个记录只发一次外部指令，发多了就是在同一个点反复跑同一条半径指令。
    if (!pending.externalTried) {
        pending.externalTried = true;
        std::string command;
        const bool sent = DestroyItemExternally(pending.steamId, actor, &command);
        log::Warn("Item: the engine's destroy could not be verified for '{}' (its 'is it gone' reading cannot "
                  "tell the two cases apart on this build); external destroy {} -- '{}'",
                  pending.label, sent ? "issued" : "NOT issued", command);
    }
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// 生成物品（通行证发奖）
// ---------------------------------------------------------------------------

int SpawnItemOnGround(const PlayerRef& player, const std::string& itemClass, int count,
                      const std::string& reason) {
    if (itemClass.empty() || count <= 0) return 0;
    if (!IsValid(player.pawn)) {
        log::Warn("{}: cannot give '{}' x{} -- the owner has no valid pawn in this context; skipped", reason,
                  itemClass, count);
        return 0;
    }

    // 一、类必须在内存里。**只认已经加载过的类**，不做任何按需加载尝试
    // （LoadObjectByPath 在 worker 线程上崩过两次，见 config.h 的说明）。
    void* cls = ue4::FindClass(LabelOfPath(itemClass));
    if (!IsValid(cls)) {
        log::Warn("{}: class '{}' is not loaded in this process -- {} item(s) skipped (nothing was created)",
                  reason, itemClass, count);
        return 0;
    }

    // 二、逐个生成、逐个校验。位置每次现算：连续几件要散开一点，全叠在同一个坐标上会让玩家
    // 一次只捡得起来一件（物理上互相卡住）。
    int spawned = 0;
    for (int index = 0; index < count; ++index) {
        const ue4::FVectorD where = InFrontOf(player, kDropDistanceCm + static_cast<double>(index) * 60.0);
        void* actor = ::pet::pet::PetManager::Instance().SpawnCarriedItem(player.pawn, cls, where);
        if (!IsValid(actor)) {
            // 生成失败就是没生成 —— 不重试、不换路（换哪条都是"收进枪套"那条，它会写进 SCUM
            // 自己的存档，历史三次复制事故都是它）。
            log::Warn("{}: spawn #{} of '{}' failed; {} of {} item(s) were created", reason, index + 1,
                      itemClass, spawned, count);
            break;
        }
        // Owner 指定给主人：SCUM 里被某个 actor 拥有的物品不算地上的散落物，别人捡不走。
        SetActorOwnerViaReflection(actor, player.pawn);
        ++spawned;
    }

    if (spawned > 0) {
        log::Info("{}: spawned '{}' x{} (of {} requested) for {} at {:.0f} cm -- verified valid, no slot was "
                  "touched",
                  reason, LabelOfPath(itemClass), spawned, count, player.steamId, kDropDistanceCm);
    }
    return spawned;
}

// ---------------------------------------------------------------------------
// 看主人手里有没有那一种物品（只读）
// ---------------------------------------------------------------------------

bool HandHoldsItemMatching(const PlayerRef& player, const std::string& hint, std::string* outClassPath) {
    if (outClassPath != nullptr) outClassPath->clear();
    if (hint.empty() || player.pawn == nullptr || !IsValid(player.pawn)) return false;

    void* held = ItemInHands(player.pawn);
    if (!IsValid(held)) return false;

    void* cls = ue4::ClassOf(held);
    if (!IsValid(cls)) return false;
    const std::string full = ue4::FullNameOf(cls);
    const std::string label = LabelOfPath(full);
    const std::string shortName = ue4::NameToString(ue4::NameOf(cls));

    // 匹配规则与配置里的写法对齐：**子串、不区分大小写**，类路径/短名都认。
    // 配置里写 "Phoenix_Tears" 就能命中 ".../Phoenix_Tears.Phoenix_Tears_C"。
    const bool hit = ContainsCaseInsensitive(full, hint) || ContainsCaseInsensitive(label, hint) ||
                     ContainsCaseInsensitive(shortName, hint) || ContainsCaseInsensitive(hint, label);
    if (!hit) return false;
    if (outClassPath != nullptr) *outClassPath = full;
    return true;
}

// ---------------------------------------------------------------------------
// 从手里拿走并销毁（复活付针）
// ---------------------------------------------------------------------------

bool ConsumeHeldItem(const PlayerRef& player, const std::string& classHint, int count,
                     std::string* failure) {
    const auto fail = [&](std::string text) {
        if (failure != nullptr) *failure = std::move(text);
        return false;
    };
    if (failure != nullptr) failure->clear();

    if (count <= 0) return fail("数量不对");
    if (player.pawn == nullptr || !IsValid(player.pawn)) return fail("读不到你的角色");

    // --- 第 1 步：手里那件，必须**还是**调用方刚才读到的那一类 -------------------
    void* held = ItemInHands(player.pawn);
    if (!IsValid(held)) return fail("你手里没有东西");
    void* heldClass = ue4::ClassOf(held);
    if (!IsValid(heldClass)) return fail("读不到你手里物品的类型");
    const std::string handClass = ue4::FullNameOf(heldClass);
    const std::string handLabel = LabelOfPath(handClass);

    const bool sameThing = ContainsCaseInsensitive(handClass, classHint) ||
                           ContainsCaseInsensitive(handLabel, classHint) ||
                           ContainsCaseInsensitive(classHint, handLabel);
    if (!sameThing) {
        log::Warn("Item: consume refused -- the caller asked for '{}' but the owner is now holding '{}' ({})",
                  classHint, handLabel, handClass);
        return fail(std::format("你手里那件已经不是 {} 了", classHint));
    }

    // 容器一律拒绝，而且**在动手之前**就拒绝：销毁一个容器 = 把它肚子里的东西一起弄没。
    if (LooksLikeContainer(handClass, handLabel)) {
        log::Warn("Item: consume refused -- '{}' ({}) looks like a container; consuming it would destroy "
                  "whatever it holds", handLabel, handClass);
        return fail(std::format("'{}' 是容器,不能这样销毁(会把它装的东西一起弄没)", handLabel));
    }

    // 手里那一叠有几个：多于要拿走的数量就拒绝 —— 销毁的是整个 actor，一次拿走 5 个针
    // 玩家会认为东西被吞了。
    const StackRead stack = ReadHandStackSize(held);
    if (stack.readable && stack.count > count) {
        log::Warn("Item: consume refused -- '{}' is a stack of {} (read from {}), and this request would destroy "
                  "all of them at once; ask the owner to hold exactly {}",
                  handLabel, stack.count, stack.source, count);
        return fail(std::format("你手里那一叠有 {} 个 {},会一起没;请只拿 {} 个", stack.count, handLabel, count));
    }
    if (!stack.readable) {
        // 读不出来也要说，绝不静默：这条 Warn 是运营判断"有没有多拿"的唯一线索。
        log::Warn("Item: the stack size of '{}' could not be read (no count UFunction and no 4-byte count "
                  "property on this build); consuming it as {} unit(s) -- if this line is followed by a report of "
                  "missing items, this is why",
                  handLabel, count);
    }

    const ue4::FVectorD anchor = GetActorLocation(player.pawn);
    const int32_t objectCountBefore = ue4::ObjectCount();
    const std::string actorNameBefore = ActorNameOf(held);

    // --- 第 2 步：只走掉落路径 --------------------------------------------------
    std::string functionUsed;
    const bool dropCalled = InvokeDropFromHands(player.pawn, &functionUsed);

    void* after = ItemInHands(player.pawn);
    void* afterField = nullptr;
    const bool fieldReadable = ReadItemInHandsField(player.pawn, &afterField);
    bool handEmpty = HandIsEmptyAfterDrop(dropCalled, IsValid(after), fieldReadable, IsValid(afterField));
    bool usedOwnInterface = false;

    // --- 第 3 步：引擎那条路没把东西拿走，就不再求它（自己的接口）----------------
    if (!handEmpty) {
        int32_t fieldSize = -1;
        const bool cleared = ClearObjectProperty(player.pawn, "_itemInHands", &fieldSize);
        log::Warn("Item: the engine's drop entry point did not take '{}' (dropCalled={}); own interface: clearing "
                  "the _itemInHands field directly (property size {}, write {})",
                  handLabel, dropCalled ? "yes" : "no", fieldSize,
                  cleared ? "done" : "refused -- size is not a pointer, so nothing was written");
        if (cleared) {
            usedOwnInterface = true;
            if (IsValid(held)) ::pet::game::DestroyActor(held);
            void* verifyField = nullptr;
            const bool verifyReadable = ReadItemInHandsField(player.pawn, &verifyField);
            const bool fieldGone = verifyReadable && !IsValid(verifyField);
            const bool actorGone = !IsValid(held);
            handEmpty = fieldGone && actorGone;
            log::Warn("Item: own-interface result for '{}': field now {} (readable={}), the actor is {}",
                      handLabel, IsValid(verifyField) ? "still set" : "empty", verifyReadable ? "yes" : "no",
                      actorGone ? "gone" : "STILL ALIVE");
            after = ItemInHands(player.pawn);
        }
    }

    if (!handEmpty) {
        log::Warn("Item: consume FAILED -- drop fn called={} ('{}'), hand before='{}', hand after='{}'; the owner "
                  "keeps the item",
                  dropCalled ? "yes" : "no", functionUsed, handClass,
                  IsValid(after) ? ue4::FullNameOf(after) : "<null>");
        return fail("引擎没能把它从你手里拿走");
    }

    if (usedOwnInterface) {
        // 自己清的字段、自己销毁的 actor，而且刚复核过 —— 这一件已经不在世界里了。
        log::Info("Item: consumed '{}' via the OWN interface (field cleared + actor destroyed, both verified)",
                  handLabel);
        return true;
    }

    // --- 第 4 步：认准掉落的那一个，销毁它 --------------------------------------
    double distance = 0.0;
    std::string how;
    void* located = LocateDropped(held, actorNameBefore, objectCountBefore, handLabel, anchor,
                                 kLocateRadiusCm, &distance, &how);

    PendingDestroy pending;
    pending.steamId = player.steamId;
    pending.label = handLabel;
    pending.actorBefore = held;
    pending.actorNameBefore = actorNameBefore;
    pending.objectCountBefore = objectCountBefore;
    pending.anchor = anchor;
    pending.deadlineUnix = NowUnixSeconds() + kPendingDestroySeconds;
    pending.spendOnSuccess = true;

    if (located == nullptr) {
        // 还没认准。东西已经离开手了（上面确认过），所以这里**不是失败**：排进队列继续认，
        // 认准了再销毁；超期会在日志里报 ERROR（那意味着这一份没被吃掉）。
        log::Warn("Item: '{}' is out of the owner's hand but the exact actor could not be identified yet "
                  "({}); retrying for {} s",
                  handLabel, how, kPendingDestroySeconds);
        g_pending.push_back(std::move(pending));
        return true;
    }

    const int attached = AttachedObjectCount(located);
    log::Info("Item: located the dropped '{}' -- {} (distance {:.0f} cm, attached objects={})", handLabel, how,
              distance, attached);
    if (attached >= kContainerChildThreshold) {
        // 它身上挂着一堆子物体 = 很可能装着东西。那就什么都不销毁，让主人自己捡回去。
        log::Warn("Item: refused to destroy '{}' -- the dropped actor carries {} attached objects, which means it "
                  "very likely holds items inside; nothing was destroyed and it is on the ground next to the owner",
                  handLabel, attached);
        return fail(std::format("'{}' 身上挂着 {} 个子物体(里面可能有东西),不能销毁;它掉在你脚边了,请自己捡起来",
                                handLabel, attached));
    }

    pending.actor = located;
    if (!DestroyAndVerify(located, pending)) {
        log::Warn("Item: destroy of '{}' is not confirmed yet; retrying on the next tick (record kept for {} s)",
                  handLabel, kPendingDestroySeconds);
        g_pending.push_back(std::move(pending));
        return true;
    }
    log::Info("Item: consumed '{}' -- gone from the owner's hand and destroyed ({})", handLabel, how);
    return true;
}

// ---------------------------------------------------------------------------
// 每 tick 一次：把没销毁成功的重试一遍
// ---------------------------------------------------------------------------

void TickPlayerItems() {
    if (g_pending.empty()) return;
    const int64_t now = NowUnixSeconds();

    for (auto it = g_pending.begin(); it != g_pending.end();) {
        PendingDestroy& pending = *it;

        if (pending.actor == nullptr) {
            // 还没认准：再认一次（判定与第一次完全相同，认准唯一一个才算数）。
            double distance = 0.0;
            std::string how;
            void* located = LocateDropped(pending.actorBefore, pending.actorNameBefore,
                                         pending.objectCountBefore, pending.label, pending.anchor,
                                         kLocateRadiusCm, &distance, &how);
            if (located == nullptr) {
                if (now <= pending.deadlineUnix) {
                    ++it;
                    continue;
                }
                log::Error("Item: gave up identifying the dropped '{}' after {} s ({}) -- it was taken out of the "
                           "owner's hand but NOT destroyed; whatever is on the ground near {} stays there",
                           pending.label, kPendingDestroySeconds, how, Where(pending.anchor));
                it = g_pending.erase(it);
                continue;
            }
            pending.actor = located;
            log::Info("Item: identified the dropped '{}' on a retry -- {} (distance {:.0f} cm)", pending.label,
                      how, distance);
        }

        if (!IsValid(pending.actor)) {
            // 已经不在世界里了：这一份确实被吃掉了。
            if (pending.spendOnSuccess) {
                log::Info("Item: '{}' is confirmed gone (the owner's hand is empty and the actor is no longer "
                          "valid) -- the item was consumed",
                          pending.label);
            }
            it = g_pending.erase(it);
            continue;
        }

        if (!DestroyAndVerify(pending.actor, pending)) {
            if (now > pending.deadlineUnix) {
                log::Error("Item: '{}' could not be confirmed destroyed after {} s (the engine's destroy is "
                           "unverifiable on this build AND the external 'DestroyAllItemsWithinRadius' did not "
                           "clear it either); it left the owner's hand but is still in the world near {} -- an "
                           "admin can delete that actor",
                           pending.label, kPendingDestroySeconds, Where(GetActorLocation(pending.actor)));
                it = g_pending.erase(it);
                continue;
            }
            ++it;
            continue;
        }

        log::Info("Item: '{}' destroyed on a retry -- confirmed gone", pending.label);
        it = g_pending.erase(it);
    }
}

}  // namespace pet::game
