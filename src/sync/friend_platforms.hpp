#pragma once

#include "config/target_profile.hpp"
#include "sync/world_players.hpp"

#include <cstdint>
#include <string_view>

namespace sf::sync {

// friends' records have no platform ID, only their status updates do

void ConfigureFriendPlatformsHook(
    const config::PlayerPlatformsProfile& profile, std::uintptr_t moduleBase) noexcept;

void InstallFriendPlatformsHook() noexcept;

[[nodiscard]] PlatformIdFormat FindFriendPlatform(std::string_view accountGuid) noexcept;

[[nodiscard]] PlatformIdFormat ReadStatusPlatform(std::string_view customData) noexcept;

}  // namespace sf::sync
