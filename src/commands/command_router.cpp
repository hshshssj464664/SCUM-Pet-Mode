#include "commands/command_router.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "core/state_store.h"
#include "game/actor.h"
#include "game/hooks.h"
#include "game/player.h"
#include "pet/pet.h"
#include "pet/revive_exec.h"
#include "ue4/fname_pool.h"
#include "ue4/object_array.h"
#include "ue4/offsets.h"
#include "ue4/reflection.h"
#include "ue4/ue_types.h"

namespace pet::commands {
namespace {

// ASCII-only case folding. std::tolower is locale-dependent: under a non-"C"
// locale MSVC treats bytes >= 0x80 as DBCS lead bytes and may rewrite them,
// which silently corrupts the UTF-8 of a Chinese command such as 宠物信息 and
// makes it compare unequal to its own literal.
std::string ToLower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(c < 0x80 ? std::tolower(c) : c);
    });
    return out;
}

// Hex dump of a string, so a comparison failure is diagnosable from the log
// instead of being guessed at.
std::string ToHex(std::string_view text) {
    std::string out;
    for (unsigned char c : text) {
        out += std::format("{:02X} ", c);
    }
    return out;
}

std::string Trim(std::string_view text) {
    // The FString -> std::string conversion leaves the string's terminator in
    // place, so a command arrives as "宠物信息\0": 13 bytes, not 12, and it
    // compares unequal to its own literal. isspace() does not remove '\0', so
    // the NUL is dropped explicitly here rather than left for the comparison to
    // trip over -- which is exactly what the hex dump showed:
    //   received [E5 AE A0 E7 89 A9 E4 BF A1 E6 81 AF 00]
    //   expected [E5 AE A0 E7 89 A9 E4 BF A1 E6 81 AF]
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        if (c != '\0') out.push_back(c);
    }

    size_t begin = 0;
    size_t end = out.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(out[begin])) != 0) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(out[end - 1])) != 0) --end;
    return out.substr(begin, end - begin);
}

std::vector<std::string> Split(const std::string& text) {
    std::vector<std::string> tokens;
    size_t index = 0;
    while (index < text.size()) {
        while (index < text.size() && std::isspace(static_cast<unsigned char>(text[index])) != 0) ++index;
        if (index >= text.size()) break;
        const size_t start = index;
        while (index < text.size() && std::isspace(static_cast<unsigned char>(text[index])) == 0) ++index;
        tokens.push_back(text.substr(start, index - start));
    }
    return tokens;
}

// Walks the Outer chain looking for the PlayerController that owns this object.
void* FindOwningController(void* object) {
    void* cursor = object;
    for (int depth = 0; cursor != nullptr && depth < 8; ++depth) {
        if (ue4::ObjectIsA(cursor, "PlayerController")) return cursor;
        cursor = ue4::OuterOf(cursor);
    }
    return nullptr;
}

// Parameter names a chat/command RPC might use. `commandText` is the one this
// server actually uses on PlayerRpcChannel::Chat_Server_ProcessAdminCommand --
// read off the live function's parameter list, not guessed.
constexpr std::array<std::string_view, 11> kMessageParameterNames = {
    "commandText", "CommandText", "InCommandText", "Message", "message",
    "Text",        "text",        "InMessage",     "InText",  "Command",
    "command"};

// Extracts the chat text from a chat-processing UFunction's live parameters.
std::string ExtractChatText(void* function, void* parameters) {
    ue4::Params view(function, parameters);
    if (!view.Valid()) return {};

    for (std::string_view name : kMessageParameterNames) {
        if (!view.HasParameter(name)) continue;
        const std::string text = view.GetString(name);
        if (!text.empty()) return text;
    }

    // Name-agnostic fallback: a single-argument command RPC carries the command
    // text in its only parameter whatever it happens to be called. Without this
    // a server-side rename silently disabled every command.
    const std::vector<std::string>& parameterNames = view.ParameterNames();
    if (!parameterNames.empty()) {
        const std::string text = view.GetString(parameterNames.front());
        if (!text.empty()) {
            log::Info("Chat text read from the first parameter ('{}')", parameterNames.front());
            return text;
        }
    }

    // Unknown parameter naming: report what the function actually exposes once.
    if (log::ShouldLogThrottled("chat.unknown_params", 300)) {
        std::string names;
        for (const auto& name : view.ParameterNames()) {
            if (!names.empty()) names += ", ";
            names += name;
        }
        log::Warn("Chat function '{}' has unexpected parameters [{}]; update kMessageParameterNames",
                  ue4::NameToString(ue4::NameOf(function)), names);
    }
    return {};
}

bool IsChatFunction(std::string_view name) {
    static constexpr std::array<std::string_view, 6> kNames = {
        "Chat_Server_ProcessAdminCommand", "Chat_Server_ProcessCommand", "Chat_Server_ProcessChatMessage",
        "Server_ProcessAdminCommand",      "Server_ProcessCommand",      "ProcessChatMessage"};
    return std::find(kNames.begin(), kNames.end(), name) != kNames.end();
}

// The OUTGOING direction: anything the server pushes into a player's chat.
//
// 为什么必须把这一半也算进来：模组要"自开接口"（用 SCUM 自己的管理指令做事），而**游戏的
// 回答才是唯一能证明指令被接受、参数对不对的东西**。SCUM 对管理指令一律用聊天回话
// （"… is not allowed to be spawned"、用法提示、权限不足…），代码里早就记着这条行为
// （见 IssueLoaderCommandOnce 的注释："SCUM validates the class itself and answers in chat"）。
// 在这之前模组只看得到**玩家发来的**指令，看不到游戏回了什么 —— 于是"指令发出了但没有效果"
// 和"指令被拒绝了"在日志里长得一模一样，只能靠猜。这一条把猜变成读。
bool IsOutgoingChatFunction(std::string_view name) {
    static constexpr std::array<std::string_view, 4> kNames = {
        "Chat_Client_SendMessageToChat", "Client_SendMessageToChat", "ClientMessage", "Client_ReceiveMessage"};
    return std::find(kNames.begin(), kNames.end(), name) != kNames.end();
}

bool IsLoginFunction(std::string_view name) {
    return name.find("HandlePlayerLogin") != std::string_view::npos && name.find("Logout") == std::string_view::npos;
}

bool IsLogoutFunction(std::string_view name) {
    return name.find("HandlePlayerLogout") != std::string_view::npos;
}

bool IsAdmin(const game::PlayerRef& player) {
    if (player.steamId.empty()) return false;
    return config::Get().permissions.IsAnyAdmin(player.steamId);
}

// Replies to whoever issued a command. SendMessage reports its own outcome at
// Info/Warn level, so a reply that goes nowhere can no longer be silent.
void Reply(const game::PlayerRef& player, const std::string& text) {
    if (text.empty()) {
        log::Warn("Command handler produced no reply text for '{}'",
                  player.name.empty() ? player.steamId : player.name);
        return;
    }
    game::SendMessage(player, text);
}

}  // namespace

bool HandleChatLine(void* speakerController, const std::string& text, void* speakerChannel) {
    const std::string trimmed = Trim(text);
    if (trimmed.size() < 2) return false;

    // SCUM's client strips the leading '#' before it sends
    // Chat_Server_ProcessAdminCommand, so the text that arrives here is
    // '宠物信息', not '#宠物信息'. The prefix is therefore optional: this code
    // only runs for the admin-command RPC, which by definition carries a
    // command, so a bare token is still a command.
    std::string body = trimmed;
    if (body.front() == '#' || body.front() == '/') body.erase(0, 1);

    const std::vector<std::string> tokens = Split(body);
    if (tokens.empty()) return false;

    const std::string command = ToLower(tokens[0]);
    const auto& config = config::Get();

    static constexpr std::array<std::string_view, 3> kSummon = {"宠物", "pet", "summonpet"};
    static constexpr std::array<std::string_view, 3> kDismiss = {"解散宠物", "petoff", "dismisspet"};
    static constexpr std::array<std::string_view, 3> kUpgrade = {"宠物升级", "petupgrade"};
    static constexpr std::array<std::string_view, 3> kInfo = {"宠物信息", "petinfo"};
    // Server-side equivalents of the original mod's F7 / F8 hotkeys. A server
    // never sees a key press, so these are commands; bind a key to them in SCUM's
    // own key settings to get the hotkey behaviour back.
    static constexpr std::array<std::string_view, 3> kFix = {"宠物修复", "petfix", "petfollow"};
    static constexpr std::array<std::string_view, 3> kTeleport = {"宠物传送", "petteleport", "petrecall"};
    // Hand the pet the melee weapon you are holding. SCUM items are actors, so
    // the weapon is spawned as a copy of the held item's class and attached to
    // the pet's hand_r socket.
    static constexpr std::array<std::string_view, 3> kWeapon = {"宠物武器", "petweapon", "petequip"};
    static constexpr std::array<std::string_view, 3> kUnequip = {"宠物卸下武器", "petunequip",
                                                                 "petremoveweapon"};
    // 战斗模式：自动 / 护卫 / 自由。
    //
    // 命令层只做两件事：认出这条指令、把参数原样交给 PetManager::SetMode。
    // 三种模式的写法和它的中英文别名**只有一处定义**（pet::pet::mode 的别名表），
    // 所以这里不列 "auto|guard|free"，那样迟早会出现"命令认得、宠物不认得"的写法。
    // 不带参数 = 查询当前模式（与 #宠物亲密度 的用法一致：看比改更常用）。
    static constexpr std::array<std::string_view, 3> kMode = {"宠物模式", "petmode", "petstance"};
    // 通行证（BattlePass）。#宠物通行证 只读（列待领取），#宠物领取 会真的生成物品、
    // 改亲密度 —— 两个开关在 Commands 里分开，与背包那三条同一个理由。
    // 别名里的 petclaim / petbattlepass 是给英文客户端和脚本用的。
    static constexpr std::array<std::string_view, 3> kBattlePass = {"宠物通行证", "petbattlepass",
                                                                     "petpass"};
    static constexpr std::array<std::string_view, 3> kClaim = {"宠物领取", "petclaim", "claimpet"};
    // 复活（凤凰针）。主人死着或昏着的时候敲它，延迟若干秒后被宠物拉起来，并从**他手里**
    // 拿走那根针（2026-09-22 回滚：原来是"从宠物口袋里扣"）。**取针只发生在验证成功之后**
    // （见 pet/revive.h 的顺序）。别名里的 petrevive 是给英文客户端和脚本用的。
    static constexpr std::array<std::string_view, 3> kRevive = {"宠物复活", "petrevive", "revivepet"};

    const bool isSummon = std::find(kSummon.begin(), kSummon.end(), command) != kSummon.end();
    const bool isDismiss = std::find(kDismiss.begin(), kDismiss.end(), command) != kDismiss.end();
    const bool isUpgrade = std::find(kUpgrade.begin(), kUpgrade.end(), command) != kUpgrade.end();
    const bool isInfo = std::find(kInfo.begin(), kInfo.end(), command) != kInfo.end();
    const bool isFix = std::find(kFix.begin(), kFix.end(), command) != kFix.end();
    const bool isTeleport = std::find(kTeleport.begin(), kTeleport.end(), command) != kTeleport.end();
    const bool isWeapon = std::find(kWeapon.begin(), kWeapon.end(), command) != kWeapon.end();
    const bool isUnequip = std::find(kUnequip.begin(), kUnequip.end(), command) != kUnequip.end();
    const bool isMode = std::find(kMode.begin(), kMode.end(), command) != kMode.end();
    const bool isBattlePass =
        std::find(kBattlePass.begin(), kBattlePass.end(), command) != kBattlePass.end();
    const bool isClaim = std::find(kClaim.begin(), kClaim.end(), command) != kClaim.end();
    const bool isRevive = std::find(kRevive.begin(), kRevive.end(), command) != kRevive.end();
    // The original mod's documentation spells each admin command two ways.
    const bool isGrant = command == "赠送宠物" || command == "添加宠物" || command == "grantpet" ||
                         command == "setplayerpet";
    const bool isRevoke = command == "移除宠物" || command == "删除宠物" || command == "revokepet" ||
                          command == "removeplayerpet";
    const bool isSetLevel = command == "设置宠物等级" || command == "setpetlevel";
    const bool isReload = command == "重载宠物配置" || command == "reloadconfig" || command == "petreload";
    const bool isDebug = command == "宠物调试" || command == "petdebug";

    if (!isSummon && !isDismiss && !isUpgrade && !isInfo && !isFix && !isTeleport && !isWeapon &&
        !isUnequip && !isMode &&
        !isBattlePass && !isClaim && !isRevive &&
        !isGrant && !isRevoke && !isSetLevel && !isReload && !isDebug) {
        if (log::ShouldLogThrottled("chat.notacommand", 5)) {
            log::Info("Not a pet command: trimmed='{}' bytes=[{}] token='{}' bytes=[{}] expected 宠物信息=[{}]",
                      trimmed, ToHex(trimmed), command, ToHex(command), ToHex(kInfo[0]));
        }
        return false;
    }

    game::PlayerRef player = game::FindPlayerByController(speakerController);
    if (!player.valid()) {
        player.controller = speakerController;
        game::ResolveIdentity(player);
    }

    // The object the RPC was invoked on IS the PlayerRpcChannel, so it is the
    // authoritative reply route. ResolveChannel() only guesses at getter names
    // and returned null on this server, which sent every reply nowhere.
    if (speakerChannel != nullptr) player.channel = speakerChannel;

    // Any chat at all starts the blueprint load in the background -- the channel is only
    // known from here on, and waiting until the player actually asks for a pet is what
    // made the first summon feel like it hung.
    pet::PetManager::Instance().PreludeClassLoad(player);

    // Honour the per-command switches in PetMod.json.
    if ((isSummon && !config.commands.pet) || (isDismiss && !config.commands.petOff) ||
        (isUpgrade && !config.commands.petUpgrade) || (isInfo && !config.commands.petInfo) ||
        (isMode && !config.commands.petMode) ||
        (isBattlePass && !config.commands.petBattlePass) ||
        (isClaim && !config.commands.petClaim) ||
        (isRevive && !config.revive.enable)) {
        // Recognised but switched off in PetMod.json -- say so.
        //
        // It used to be consumed silently, which is a poor way to report "this command is turned
        // off": from the player's side the command is simply broken. Naming it is the entire point
        // of the reply.
        Reply(player, std::format("『宠物system』:指令 '{}' 已被管理员关闭。", command));
        return true;
    }

    std::string message;

    if (isSummon) {
        pet::PetManager::Instance().Summon(player, &message);
    } else if (isDismiss) {
        pet::PetManager::Instance().Dismiss(player, &message);
    } else if (isUpgrade) {
        pet::PetManager::Instance().Upgrade(player, &message);
    } else if (isInfo) {
        pet::PetManager::Instance().Describe(player, &message);
    } else if (isMode) {
        // 战斗模式。带参数 = 切换（参数原样交给 PetManager，由 pet::pet::mode 判定），
        // 不带参数 = 查询。查询/切换都是玩家自己的设置，不是管理员指令 ——
        // 与 #宠物亲密度 同一档权限：没有宠物也能先选好模式。
        //
        // 查询词单独认一下，是因为中文习惯里"#宠物模式 状态"和"#宠物模式"是一个意思，
        // 而 PetManager::SetMode 对不认识的写法必须报错（不能静默），所以这里要在
        // 交出去之前把"查询"这一类挑出来。
        const std::string argument = tokens.size() > 1 ? ToLower(tokens[1]) : std::string();
        static constexpr std::array<std::string_view, 8> kModeQuery = {"查询", "查看", "状态", "当前",
                                                                       "query", "status", "show", "?"};
        const bool wantsQuery =
            argument.empty() ||
            std::find(kModeQuery.begin(), kModeQuery.end(), argument) != kModeQuery.end();

        if (wantsQuery) {
            pet::PetManager::Instance().QueryMode(player, &message);
        } else {
            pet::PetManager::Instance().SetMode(player, tokens[1], &message);
        }
    } else if (isBattlePass) {
        // 只读：列出待领取，不写状态文件、不生成任何东西。
        pet::PetManager::Instance().ListBattlePass(player, &message);
    } else if (isClaim) {
        // 真的领取：待领取的每一级都会发物品 / 加亲密度。判定与发放全在
        // pet/battle_pass.cpp，命令层只负责认出这条指令。
        pet::PetManager::Instance().ClaimBattlePass(player, &message);
    } else if (isRevive) {
        // 复活（凤凰针）。**玩家指令，不是管理员指令** —— 它救的是自己。
        //
        // 能不能在"人已经死了"的时候敲到这条指令，取决于 SCUM 在死亡状态下还允不允许发聊天：
        // 这一条路走的是 `Chat_Server_BroadcastChatMessage` / `Chat_Server_ProcessAdminCommand`
        // 这类**服务器 RPC**（对象是 PlayerRpcChannel，不是角色实体），而我们的命令入口本来就
        // 挂在那里 —— 所以控制器还在就收得到。角色实体（pawn）死掉不影响这一条；这也是
        // 为什么整个救援过程都不需要"主人的 pawn 还在"。**但这一点只能在真机上验**（见
        // docs/宠物口袋与复活-交接.md 的"未验证"一节），我在这里说不出"实测可用"。
        pet::PetManager::Instance().RequestRescue(player, &message);
    } else if (isFix) {
        pet::PetManager::Instance().FixFollow(player, &message);
    } else if (isTeleport) {
        pet::PetManager::Instance().TeleportToOwner(player, &message);
    } else if (isWeapon || isUnequip) {
        // Handing a weapon to the pet was removed on request.
        //
        // The pet's own weapon now comes from the server's guard configuration -- the pak in
        // Content/Paks/~mods decides what it carries and how it attacks -- so a player-supplied
        // weapon on top of that was two systems fighting over one hand. The command names are
        // kept as a recognisable refusal rather than falling through to "Unrecognized
        // command.", so anyone who remembers the old syntax is told what happened instead of
        // being left guessing whether they typed it wrong.
        message = "该功能已移除:宠物现在使用自己配置的武器。";
    } else {
        // --- admin only -----------------------------------------------------
        if (!IsAdmin(player)) {
            Reply(player, "你没有权限使用该指令。");
            return true;
        }

        if (isGrant) {
            if (tokens.size() < 2 || !config.commands.setPlayerPet) {
                message = "用法: #赠送宠物 <steamid>";
            } else {
                pet::PetManager::Instance().Grant(tokens[1], &message);
            }
        } else if (isRevoke) {
            if (tokens.size() < 2 || !config.commands.removePlayerPet) {
                message = "用法: #移除宠物 <steamid>";
            } else {
                pet::PetManager::Instance().Revoke(tokens[1], &message);
            }
        } else if (isSetLevel) {
            if (tokens.size() < 3 || !config.commands.setPetLevel) {
                message = std::format("用法: #设置宠物等级 <steamid> <1-{}>", pet::MaxLevel());
            } else {
                const int level = std::atoi(tokens[2].c_str());
                pet::PetManager::Instance().ForceLevel(tokens[1], level, &message);
            }
        } else if (isReload) {
            if (!config.commands.petReload) {
                message = "该指令已被禁用。";
            } else {
                pet::PetManager::Instance().Reload(&message);
            }
        } else if (isDebug) {
            // A handful of keywords do not start a class search -- they audit the pet that
            // is standing right there. `#宠物调试 外观` is the one that answers "why do I
            // see two characters on the pet": it names every mesh, every attached child
            // object and every component-ish property on the summoned pawn, on demand,
            // instead of only once at summon time.
            const std::string keyword = tokens.size() > 1 ? tokens[1] : std::string();
            const bool wantsAppearanceAudit = keyword == "外观" || keyword == "组件" ||
                                              keyword == "mesh" || keyword == "components" ||
                                              keyword == "appearance";
            const bool wantsReviveSurvey = keyword == "复活" || keyword == "revive" ||
                                          keyword == "resurrect";

            if (wantsReviveSurvey) {
                if (!config.commands.petDebug) {
                    message = "该指令已被禁用。";
                } else {
                    // 全量对象数组遍历（~8 秒量级），与外观审计同一档，走游戏线程。
                    ::pet::revive::SurveyReviveFunctions();
                    message = "已在服务端日志里列出所有含 revive/unconscious/health 等关键词的函数(REVIVE-SURVEY)。";
                }
                Reply(player, message);
                return true;
            }

            if (wantsAppearanceAudit) {
                if (config.commands.petDebug) {
                    pet::PetManager::Instance().AuditAppearance(player, &message);
                } else {
                    message = "该指令已被禁用。";
                }
                Reply(player, message);
                return true;
            }

            if (config.commands.petDebug) pet::PetManager::Instance().LogStatus();
            // Queued for the worker thread: this walks the whole object array and
            // must not run on the game thread.
            // Fully qualified: inside namespace pet::commands the first `pet`
            // already resolves to pet::pet, so `pet::pet::` would not compile.
            //
            // A keyword narrows the class report to names containing it, e.g.
            // `#宠物调试 anim` lists the loaded animation blueprints -- which is how
            // Pet.AnimClassOverride is chosen. Without one the report covers the pet
            // class itself, as before.
            // A typed command is never throttled: the reply below promises the scan
            // is queued, and a promise the mod does not keep is worse than a refusal.
            // An automatic nudge four seconds earlier was silently swallowing this.
            ::pet::pet::RequestClassSearch(keyword, /*force=*/true);

            if (keyword.empty()) {
                message = std::format("引擎事件计数 {},挂钩状态 {}。已在后台重新扫描类清单,结果稍后写入服务端日志。",
                                      game::hooks::EventCount(),
                                      game::hooks::IsInstalled() ? "正常" : "未启用");
            } else {
                message = std::format("已在后台搜索名字里含『{}』的类,结果稍后写入服务端日志。",
                                      keyword);
            }
        }
    }

    Reply(player, message);
    return true;
}

void LogChatFunctionSurvey() {
    const ue4::Layout& layout = ue4::Get().layout;

    // EFunctionFlags bits, from UE4's ObjectMacros.h.
    constexpr uint32_t kFuncNative = 0x00000200;
    constexpr uint32_t kFuncNet = 0x00000040;
    constexpr uint32_t kFuncNetMulticast = 0x00004000;
    constexpr uint32_t kFuncNetServer = 0x00200000;
    constexpr uint32_t kFuncNetClient = 0x01000000;

    static constexpr std::array<std::string_view, 8> kKeywords = {"Chat",     "Command", "Message", "Whisper",
                                                                 "Radio",    "Talk",    "Say",     "Send"};

    const int32_t count = ue4::ObjectCount();
    int functionsSeen = 0;
    int logged = 0;

    for (int32_t index = 0; index < count; ++index) {
        void* object = ue4::ObjectAt(index);
        if (object == nullptr) continue;

        // Cheap first: the name filter rejects almost everything before any of
        // the more expensive object checks run.
        const std::string name = ue4::NameToString(ue4::NameOf(object));
        if (name.empty() || name.size() < 4) continue;

        bool interesting = false;
        for (std::string_view keyword : kKeywords) {
            if (name.find(keyword) != std::string::npos) {
                interesting = true;
                break;
            }
        }
        if (!interesting) continue;
        if (!ue4::IsValidObject(object) || !ue4::ObjectIsA(object, "Function")) continue;

        ++functionsSeen;
        if (logged >= 300) continue;
        ++logged;

        const auto base = reinterpret_cast<uintptr_t>(object);
        const auto parmsSize = ue4::ReadAt<uint16_t>(base + layout.ufunctionParmsSize, uint16_t{0});
        const auto numParms = ue4::ReadAt<uint8_t>(base + 0xB4, uint8_t{0});
        const auto flags = ue4::ReadAt<uint32_t>(base + layout.ufunctionFlags, uint32_t{0});
        const auto native = ue4::ReadAt<uintptr_t>(base + layout.ufunctionNativeFunc, uintptr_t{0});

        void* outer = ue4::OuterOf(object);
        const std::string owner = outer != nullptr ? ue4::NameToString(ue4::NameOf(outer)) : std::string("-");

        std::string kind;
        if ((flags & kFuncNetServer) != 0) kind += "NetServer ";
        if ((flags & kFuncNetClient) != 0) kind += "NetClient ";
        if ((flags & kFuncNetMulticast) != 0) kind += "NetMulticast ";
        if ((flags & kFuncNet) != 0) kind += "Net ";
        if ((flags & kFuncNative) != 0) kind += "Native ";
        if (kind.empty()) kind = "plain";

        // Debug, not Error: this is an inventory of unrelated engine functions.
        // At Error level these 137 lines were the entire ERROR section of a
        // normal session's log, which is where an actual failure needs to be.
        log::Debug("SURVEY fn='{}' owner='{}' parmsSize={} num={} flags=0x{:08X} [{}] native=0x{:X}", name, owner,
                   parmsSize, numParms, flags, kind, native);
    }

    log::Info("SURVEY done: {} UFunction object(s) scanned, {} chat/command-related", count, functionsSeen);
}

bool HandleEngineEvent(void* object, void* function, void* parameters) {
    if (function == nullptr || object == nullptr) return false;

    const std::string functionName = ue4::NameToString(ue4::NameOf(function));
    if (functionName.empty()) return false;

    // Reveal the real chat/command entry points once. The candidate names this
    // mod ships with did not match anything on this server, and guessing further
    // is exactly what has wasted the most time -- so report what is actually
    // being called and let that decide.
    static std::unordered_set<std::string> chatProbeSeen;
    if ((functionName.find("Chat") != std::string::npos || functionName.find("Command") != std::string::npos ||
         functionName.find("Message") != std::string::npos) &&
        chatProbeSeen.size() < 60 && chatProbeSeen.insert(functionName).second) {
        log::Error("CHATPROBE fn='{}' class='{}'", functionName,
                   ue4::NameToString(ue4::NameOf(ue4::OuterOf(function))));
    }

    if (IsChatFunction(functionName)) {
        if (parameters == nullptr) return false;
        const std::string text = ExtractChatText(function, parameters);
        if (text.empty()) {
            if (log::ShouldLogThrottled("chat.emptypayload", 5)) {
                log::Warn("Chat RPC '{}' matched but no text could be read from its parameters", functionName);
            }
            return false;
        }

        log::Info("Chat RPC '{}' carried '{}'", functionName, text);

        void* controller = FindOwningController(object);
        if (controller == nullptr) controller = object;

        // `object` is the PlayerRpcChannel the RPC arrived on, and `controller`
        // is the PlayerController that owns it.
        const bool consumed = HandleChatLine(controller, text, object != controller ? object : nullptr);
        if (consumed) {
            log::Info("Command consumed: the engine call for '{}' is skipped, so SCUM never sees it", functionName);
        }
        return consumed;
    }

    // 出向聊天：游戏自己的回答。只观察，不拦截，不改行为 —— 它存在的唯一目的是让
    // "指令有没有被接受"从猜变成读（见 IsOutgoingChatFunction 的说明）。
    if (IsOutgoingChatFunction(functionName)) {
        if (parameters != nullptr) {
            const std::string text = ExtractChatText(function, parameters);
            if (!text.empty()) {
                log::Info("GAME-CHAT '{}': {}", functionName, text);
            }
        }
        return false;
    }

    if (IsLogoutFunction(functionName)) {
        void* controller = FindOwningController(object);
        if (controller != nullptr) pet::PetManager::Instance().OnPlayerLoggedOut(controller);
        return false;
    }

    if (IsLoginFunction(functionName)) {
        void* controller = FindOwningController(object);
        if (controller == nullptr) return false;
        game::PlayerRef player = game::FindPlayerByController(controller);
        if (player.valid()) pet::PetManager::Instance().OnPlayerLoggedIn(player);
    }
    return false;
}

}  // namespace pet::commands
