#pragma once

#include "config/target_profile.hpp"

#include <cstdint>
#include <string>

namespace sf::datamanager {

enum class ServerReadStatus {
    Delivered,
    // The Address Library has no protoSync records for this game build.
    Unavailable,
    // A game thread held the player map lock; try again next call.
    Pending,
};

// Runs once at startup, before the Scaleform bridge is installed, so the
// Server.* handlers read the addresses without a lock.
void ConfigureServerInfo(
    const config::ProtoSyncProfile& profile,
    std::uintptr_t moduleBase) noexcept;

// Server.GetWorldId: {"inWorld":true,"worldId":"<16 hex digits>"}.
[[nodiscard]] ServerReadStatus BuildWorldIdJson(std::string& json) noexcept;

// Server.GetPlayers: the world ID fields plus a players array.
[[nodiscard]] ServerReadStatus BuildPlayersJson(std::string& json) noexcept;

}  // namespace sf::datamanager
