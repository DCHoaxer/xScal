#pragma once

#include "datamanager/ui_feed_reader.hpp"

#include <string>

namespace sf::datamanager {

// The feeds a mod can subscribe to, see api/events.hpp.
[[nodiscard]] UiFeedCall& HudStateFeed() noexcept;
[[nodiscard]] UiFeedCall& HudInventoryFeed() noexcept;
[[nodiscard]] UiFeedCall& NameplateFeed() noexcept;
[[nodiscard]] UiFeedCall& CharacterFeed() noexcept;
[[nodiscard]] UiFeedCall& TeamMemberFeed() noexcept;
[[nodiscard]] UiFeedCall& PublicTeamFeed() noexcept;
[[nodiscard]] UiFeedCall& FriendFeed() noexcept;
[[nodiscard]] UiFeedCall& MapMarkerFeed() noexcept;
[[nodiscard]] UiFeedCall& MapPlayerFeed() noexcept;
[[nodiscard]] UiFeedCall& TrackedQuestFeed() noexcept;
[[nodiscard]] UiFeedCall& ActivityFeed() noexcept;
[[nodiscard]] UiFeedCall& ChallengeFeed() noexcept;
[[nodiscard]] UiFeedCall& SeasonFeed() noexcept;
[[nodiscard]] UiFeedCall& PetFeed() noexcept;

[[nodiscard]] FeedReadStatus ReadHudState(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadHudInventory(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadCharacter(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadTeamMembers(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadPublicTeams(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadNameplates(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadFriends(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadMapMarkers(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadMapPlayers(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadTrackedQuests(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadActivities(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadChallenges(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadSeason(std::string& json) noexcept;
[[nodiscard]] FeedReadStatus ReadPet(std::string& json) noexcept;

}  // namespace sf::datamanager
