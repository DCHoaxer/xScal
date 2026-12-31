#include "datamanager/ui_feeds.hpp"

#include <string_view>

namespace sf::datamanager {
namespace {

// Players move all the time and the rest hardly changes, so they are two calls.
constexpr std::string_view kPlayerMarkerTypes[] = {"PlayerLocal", "PlayerRemote",
    "PlayerRemote_Friend", "PlayerRemote_PVP", "TeamLeader", "TeamMember", "MostWanted"};
constexpr FeedFilter kPlayersOnly{"MarkerData", "markerType", kPlayerMarkerTypes, true};
constexpr FeedFilter kNoPlayers{"MarkerData", "markerType", kPlayerMarkerTypes, false};

constexpr FeedSection kHudStateSections[] = {
    {"mode", "HUDModeData"},
    {"meters", "HUDRightMetersData"},
    {"powerArmor", "PowerArmorInfoData"},
    {"menus", "MenuStackData"},
    {"radialMenu", "RadialMenuStatus"},
    {"screen", "ScreenResolutionData"},
};
constexpr FeedSection kHudInventorySections[] = {
    {"inventory", "PlayerInventoryData"},
};
constexpr FeedSection kCharacterSections[] = {
    {"character", "CharacterInfoData"},
    {"account", "AccountInfoData"},
};
constexpr FeedSection kTeamSections[] = {
    {"party", "PartyMenuList"},
    {"lobby", "LobbyMenuList"},
};
constexpr FeedSection kPublicTeamSections[] = {
    {"teams", "PublicTeamsData"},
};
constexpr FeedSection kNameplateSections[] = {
    {"players", "TeamMarkers"},
    {"pets", "PetMarkers"},
};
constexpr FeedSection kFriendSections[] = {
    {"friends", "FriendsListDataCold"},
    {"online", "FriendsListDataHot"},
};
constexpr FeedSection kMapSections[] = {
    {"map", "MapMenuData", &kNoPlayers},
};
constexpr FeedSection kMapPlayerSections[] = {
    {"map", "MapMenuData", &kPlayersOnly},
};
constexpr FeedSection kQuestSections[] = {
    {"tracker", "QuestTrackerProvider"},
};
constexpr FeedSection kActivitySections[] = {
    {"activities", "RecentActivitiesData"},
};
constexpr FeedSection kChallengeSections[] = {
    {"challenges", "ChallengeData"},
};
constexpr FeedSection kSeasonSections[] = {
    {"season", "SeasonWidgetData"},
};
constexpr FeedSection kPetSections[] = {
    {"pet", "PetProgressionTrackData"},
};

}  // namespace

UiFeedCall& HudStateFeed() noexcept {
    static UiFeedCall call{kHudStateSections};
    return call;
}

FeedReadStatus ReadHudState(std::string& json) noexcept {
    return HudStateFeed().Read(json);
}

UiFeedCall& HudInventoryFeed() noexcept {
    static UiFeedCall call{kHudInventorySections};
    return call;
}

FeedReadStatus ReadHudInventory(std::string& json) noexcept {
    return HudInventoryFeed().Read(json);
}

UiFeedCall& CharacterFeed() noexcept {
    static UiFeedCall call{kCharacterSections};
    return call;
}

FeedReadStatus ReadCharacter(std::string& json) noexcept {
    return CharacterFeed().Read(json);
}

UiFeedCall& TeamMemberFeed() noexcept {
    static UiFeedCall call{kTeamSections};
    return call;
}

FeedReadStatus ReadTeamMembers(std::string& json) noexcept {
    return TeamMemberFeed().Read(json);
}

UiFeedCall& PublicTeamFeed() noexcept {
    static UiFeedCall call{kPublicTeamSections};
    return call;
}

FeedReadStatus ReadPublicTeams(std::string& json) noexcept {
    return PublicTeamFeed().Read(json);
}

UiFeedCall& NameplateFeed() noexcept {
    static UiFeedCall call{kNameplateSections};
    return call;
}

FeedReadStatus ReadNameplates(std::string& json) noexcept {
    return NameplateFeed().Read(json);
}

UiFeedCall& FriendFeed() noexcept {
    static UiFeedCall call{kFriendSections};
    return call;
}

FeedReadStatus ReadFriends(std::string& json) noexcept {
    return FriendFeed().Read(json);
}

UiFeedCall& MapMarkerFeed() noexcept {
    static UiFeedCall call{kMapSections};
    return call;
}

FeedReadStatus ReadMapMarkers(std::string& json) noexcept {
    return MapMarkerFeed().Read(json);
}

UiFeedCall& MapPlayerFeed() noexcept {
    static UiFeedCall call{kMapPlayerSections};
    return call;
}

FeedReadStatus ReadMapPlayers(std::string& json) noexcept {
    return MapPlayerFeed().Read(json);
}

UiFeedCall& TrackedQuestFeed() noexcept {
    static UiFeedCall call{kQuestSections};
    return call;
}

FeedReadStatus ReadTrackedQuests(std::string& json) noexcept {
    return TrackedQuestFeed().Read(json);
}

UiFeedCall& ActivityFeed() noexcept {
    static UiFeedCall call{kActivitySections};
    return call;
}

FeedReadStatus ReadActivities(std::string& json) noexcept {
    return ActivityFeed().Read(json);
}

UiFeedCall& ChallengeFeed() noexcept {
    static UiFeedCall call{kChallengeSections};
    return call;
}

FeedReadStatus ReadChallenges(std::string& json) noexcept {
    return ChallengeFeed().Read(json);
}

UiFeedCall& SeasonFeed() noexcept {
    static UiFeedCall call{kSeasonSections};
    return call;
}

FeedReadStatus ReadSeason(std::string& json) noexcept {
    return SeasonFeed().Read(json);
}

UiFeedCall& PetFeed() noexcept {
    static UiFeedCall call{kPetSections};
    return call;
}

FeedReadStatus ReadPet(std::string& json) noexcept {
    return PetFeed().Read(json);
}

}  // namespace sf::datamanager
