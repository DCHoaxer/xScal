#pragma once

#include "config/target_profile.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace sf::datamanager {

// Puts a feed of our own into the game's list to see which ones changed. Map, quests,
// challenges, season and pets aren't in that list, the game checks those on a timer.
void ConfigureFeedChanges(
    const config::FeedChangesProfile& profile,
    std::uintptr_t moduleBase) noexcept;

// Does nothing until the game has its feed manager.
void AddFeedListener() noexcept;
// False without the addresses, and until the game took our feed.
[[nodiscard]] bool IsFeedListenerAdded() noexcept;

inline constexpr std::size_t kMaximumWatchedFeeds = 32;
// Returns the place for FeedChangeNumber. feed needs static storage.
[[nodiscard]] std::size_t WatchFeed(std::string_view feed) noexcept;
[[nodiscard]] std::uint32_t FeedChangeNumber(std::size_t watched) noexcept;
// The same for all watched feeds together.
[[nodiscard]] std::uint32_t LastFeedChange() noexcept;

}  // namespace sf::datamanager
