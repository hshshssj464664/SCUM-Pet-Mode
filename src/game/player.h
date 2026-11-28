// Player resolution: controller/pawn lookup, identity, and messaging.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "ue4/ue_types.h"

namespace pet::game {

struct PlayerRef {
    void*       controller = nullptr;  // APlayerController (or SCUM's subclass)
    void*       pawn = nullptr;        // current pawn, may be null while dead/loading
    void*       channel = nullptr;     // SCUM PlayerRpcChannel when available
    std::string steamId;
    std::string name;

    [[nodiscard]] bool valid() const { return controller != nullptr; }
};

// Enumerates every live player controller.
std::vector<PlayerRef> GetAllPlayers();

// Fills in the identity fields of `player` (steamId / name / channel).
void ResolveIdentity(PlayerRef& player);

PlayerRef FindPlayerBySteamId(std::string_view steamId);
PlayerRef FindPlayerByController(void* controller);

// Sends a private chat line to one player. Returns false when no messaging
// path could be resolved.
bool SendMessage(const PlayerRef& player, const std::string& text);

// Sends to every connected player.
size_t Broadcast(const std::string& text);

}  // namespace pet::game
