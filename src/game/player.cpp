#include "game/player.h"

#include <algorithm>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "game/actor.h"
#include "ue4/fname_pool.h"
#include "ue4/object_array.h"
#include "ue4/reflection.h"

namespace pet::game {
namespace {

// Wraps a reply in SCUM's yellow rich-text style.
//
// Chat_Client_SendMessageToChat has no colour parameter -- only Message, SenderPlayerState,
// netIdRepl, Channel and shouldCopyToClipboard -- so colouring the text means using the rich-text
// markup the chat widget already parses (that is how SCUM tints its own channel names). If a
// build does not parse markup the tags show up literally, which is immediately obvious and is a
// one-line change to undo.
std::string WrapForChat(const std::string& text) {
    if (text.empty()) return text;
    return text;
}

}  // namespace

namespace {

// SCUM exposes identity through its PlayerRpcChannel; vanilla UE4 exposes it
// through PlayerState. Try the game-specific path first, then the generic one.
void* ResolveChannel(void* controller) {
    for (const std::string_view name : {"GetPlayerRpcChannel", "GetRpcChannel", "PlayerRpcChannel"}) {
        if (void* channel = CallReturnObject(controller, name)) return channel;
    }
    return nullptr;
}

std::string ReadIdentityString(void* channel, void* controller, std::initializer_list<std::string_view> names) {
    for (const std::string_view name : names) {
        if (channel != nullptr) {
            const std::string value = CallReturnString(channel, name);
            if (!value.empty()) return value;
        }
        if (controller != nullptr) {
            const std::string value = CallReturnString(controller, name);
            if (!value.empty()) return value;
        }
    }
    return {};
}

bool LooksLikeSteamId(std::string_view text) {
    if (text.size() < 16 || text.size() > 20) return false;
    return std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}

}  // namespace

void ResolveIdentity(PlayerRef& player) {
    if (player.controller == nullptr) return;

    if (player.channel == nullptr) player.channel = ResolveChannel(player.controller);
    if (player.pawn == nullptr) player.pawn = GetPawnOf(player.controller);

    if (player.steamId.empty()) {
        player.steamId = ReadIdentityString(player.channel, player.controller,
                                            {"GetUserId", "GetSteamId", "GetSteamID", "GetServerUserProfileId",
                                             "GetPlayerId", "GetUniquePlayerId"});
        if (!player.steamId.empty() && !LooksLikeSteamId(player.steamId)) {
            // Some builds return a prefixed id; keep it but note the shape once.
            static bool warned = false;
            if (!warned) {
                log::Debug("SteamID from engine does not look numeric: '{}'", player.steamId);
                warned = true;
            }
        }
    }

    if (player.name.empty()) {
        player.name = ReadIdentityString(player.channel, player.controller,
                                         {"GetUserProfileName", "GetPlayerName", "GetUserName"});
        if (player.name.empty() && player.pawn != nullptr) {
            player.name = CallReturnString(player.pawn, "GetPlayerName");
        }
    }
}

std::vector<PlayerRef> GetAllPlayers() {
    std::vector<PlayerRef> players;
    const std::vector<void*> controllers = ue4::FindAllOfClass("PlayerController", 256);
    players.reserve(controllers.size());

    for (void* controller : controllers) {
        PlayerRef player;
        player.controller = controller;
        ResolveIdentity(player);
        players.push_back(std::move(player));
    }
    return players;
}

PlayerRef FindPlayerBySteamId(std::string_view steamId) {
    if (steamId.empty()) return {};
    for (PlayerRef& player : GetAllPlayers()) {
        if (player.steamId == steamId) return player;
    }
    return {};
}

PlayerRef FindPlayerByController(void* controller) {
    if (controller == nullptr) return {};
    PlayerRef player;
    player.controller = controller;
    ResolveIdentity(player);
    return player;
}

namespace {

// Tries the parameter names a chat RPC might use, then falls back to whatever
// the function's first parameter is actually called. The fallback matters: a
// name mismatch used to leave the FString empty while Invoke() still reported
// success, so the command "worked" and the player saw nothing at all.
bool SetChatText(ue4::Params& params, const std::string& text) {
    for (const std::string_view name : {"commandText", "CommandText", "Message", "message", "Text", "text", "S",
                                        "InString", "InText"}) {
        if (!params.SetString(name, text)) continue;
        log::Debug("Chat text written to parameter '{}'", name);
        return true;
    }

    const std::vector<std::string>& names = params.ParameterNames();
    if (!names.empty() && params.SetString(names.front(), text)) {
        log::Info("Chat text written to the first parameter ('{}')", names.front());
        return true;
    }

    std::string listing;
    for (const std::string& name : names) {
        if (!listing.empty()) listing += ", ";
        listing += name;
    }
    log::Warn("Could not write the chat text; the function's parameters are [{}]", listing);
    return false;
}

// Dumps a reply function's parameter list once. The names differ per build and
// guessing them produced an empty message that still reported success, so they
// are now read from the live function instead.
void LogParametersOnce(void* function, const char* label) {
    static std::unordered_set<void*> seen;
    if (function == nullptr || !seen.insert(function).second) return;

    ue4::Params params(function);
    if (!params.Valid()) {
        log::Warn("{}: parameter list unavailable", label);
        return;
    }

    std::string listing;
    for (const std::string& name : params.ParameterNames()) {
        if (!listing.empty()) listing += ", ";
        listing += name;
    }
    log::Info("{} parameters: [{}]", label, listing.empty() ? "<none>" : listing);
}

}  // namespace

bool SendMessage(const PlayerRef& player, const std::string& text) {
    if (player.controller == nullptr) return false;

    // 1. The generic "show this line in the chat box" RPC. This is the path SCUM
    //    itself used to deliver "Unrecognized command" to this client, so it is
    //    the one with direct evidence of actually reaching the screen.
    //
    //    Chat_Client_ProcessAdminCommand is deliberately NOT first: invoking a
    //    NetClient RPC through plain ProcessEvent only runs its native body on
    //    the server, it does not queue the RPC for the client, so it reported
    //    success while the player saw nothing.
    if (player.channel != nullptr) {
        for (const char* name : {"Chat_Client_SendMessageToChat", "Chat_Client_ProcessAdminCommand"}) {
            void* function = ue4::FindFunctionOnObject(player.channel, name);
            if (function == nullptr) continue;

            ue4::Params params(function);
            if (!params.Valid()) continue;
            LogParametersOnce(function, name);
            if (!SetChatText(params, std::string("『宠物system』:") + text)) continue;

            // Ask for a tinted channel instead of the default white.
            //
            // The markup attempt proved the chat DOES parse rich text -- the tags came back
            // consumed rather than printed -- but "<Yellow>" is not a style name this build knows,
            // and the style table lives in the game's content where the server cannot read it.
            // Channel is a real parameter of this RPC and SCUM colour-codes its own channel
            // messages, so it is the one colour lever reachable from here.
            if (params.HasParameter("Channel")) params.SetUInt8("Channel", 4);
            if (!ue4::Invoke(player.channel, function, params)) continue;

            log::Info("Reply sent via {}.{}: '{}'", ue4::NameToString(ue4::NameOf(player.channel)), name, text);
            return true;
        }
    }

    // 2. The engine's own client message, on the controller.
    for (const char* name : {"ClientMessage", "K2_ClientMessage"}) {
        void* function = ue4::FindFunctionOnObject(player.controller, name);
        if (function == nullptr) continue;

        ue4::Params params(function);
        if (!params.Valid()) continue;
        LogParametersOnce(function, name);
        if (!SetChatText(params, std::string("『宠物system』:") + text)) continue;
        if (name[0] == 'C') params.SetFloat("MsgLifeTime", 10.0f);
        if (!ue4::Invoke(player.controller, function, params)) continue;

        log::Info("Reply sent via PlayerController.{}: '{}'", name, text);
        return true;
    }

    log::Warn("No working messaging path for player '{}' (channel {})",
              player.name.empty() ? "<unknown>" : player.name,
              player.channel != nullptr ? "resolved" : "is null");
    return false;
}

size_t Broadcast(const std::string& text) {
    size_t delivered = 0;
    for (const PlayerRef& player : GetAllPlayers()) {
        if (SendMessage(player, text)) ++delivered;
    }
    return delivered;
}

}  // namespace pet::game
