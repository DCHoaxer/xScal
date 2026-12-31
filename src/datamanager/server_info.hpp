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
    const config::PlayerPlatformsProfile& platforms,
    std::uintptr_t moduleBase) noexcept;

// Server.GetWorldId: {"inWorld":true,"worldId":"<16 hex digits>"}.
[[nodiscard]] ServerReadStatus BuildWorldIdJson(std::string& json) noexcept;

// Same inWorld as Server.GetWorldId.
[[nodiscard]] ServerReadStatus ReadInWorld(bool& inWorld) noexcept;

// The player's own account ID, for game functions that want it. 0 outside a world.
// Never goes into a result.
[[nodiscard]] std::uint64_t ReadLocalAccountId() noexcept;

[[nodiscard]] std::uint64_t ReadTeamAccountId() noexcept;

// Server.GetPlayers: the world ID fields plus a players array.
[[nodiscard]] ServerReadStatus BuildPlayersJson(std::string& json) noexcept;

[[nodiscard]] ServerReadStatus BuildPlatformsJson(std::string& json) noexcept;

}  // namespace sf::datamanager
