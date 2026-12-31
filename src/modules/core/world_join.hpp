#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace sf::modules {

enum class WorldJoinResult {
    Queued,
    // no addresses for this game build
    Unavailable,
    // no HUD and no main menu yet
    NotReady,
    AlreadyInWorld,
    Busy,
};

// Takes what Server.GetWorldId gives out.
[[nodiscard]] bool ParseWorldId(std::string_view text, std::uint64_t& worldId) noexcept;

// Any thread. The join itself starts on the next HUD or main menu frame.
[[nodiscard]] WorldJoinResult RequestWorldJoin(
    std::uint64_t worldId,
    std::uint32_t worldType,
    std::optional<std::uint8_t> worldRegion,
    bool rejoin) noexcept;

// Any thread. True when a join is queued or was sent a moment ago.
[[nodiscard]] bool IsWorldJoinPending() noexcept;

[[nodiscard]] bool CanLeaveWorld() noexcept;

// Any thread. Quits to the main menu, check that the player is in a world first.
[[nodiscard]] bool RequestWorldLeave() noexcept;

void InstallWorldJoin() noexcept;

}  // namespace sf::modules
