#include "datamanager/server_info.hpp"

#include "common/json.hpp"
#include "sync/joined_server.hpp"
#include "sync/world_players.hpp"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <vector>

namespace sf::datamanager {
namespace {

using sync::ReadJoinedWorldId;
using sync::ReadWorldAddresses;
using sync::ReadWorldPlayers;
using sync::WorldAddresses;
using sync::WorldPlayer;

WorldAddresses g_addresses{};
bool g_hasAddresses{};

constexpr std::size_t kMaximumJsonBytes = 64 * 1024;

// GlobalFunc.as WORLD_TYPE_* constants.
[[nodiscard]] const char* WorldTypeName(std::uint32_t worldType) noexcept {
    constexpr const char* kNames[] = {"Invalid", "Normal", "Survival", "NWTemp",
        "NuclearWinter", "Private", "OpenCustom", "PublicCustom"};
    return worldType < std::size(kNames) ? kNames[worldType] : "Unknown";
}

// The game's region-to-name switch (Steam 1.7.28.16 0x2E03CE0), "Region" cut off.
// Used for both region bytes.
[[nodiscard]] const char* RegionName(std::uint8_t worldRegion) noexcept {
    constexpr const char* kNames[] = {"Global", "Local", "USEast1", "USEast2",
        "USWest1", "USWest2", "EUCentral1", "EUWest1", "EUWest2", "EUWest3",
        "APSouth1", "APSouthEast2", "APSouthEast1", "APNorthEast1", "APNorthEast2",
        "AzureUSSouthCentral", "AzureUSEast", "AzureGermanyWestCentral",
        "AzureAustraliaEast"};
    return worldRegion < std::size(kNames) ? kNames[worldRegion] : "Unknown";
}

[[nodiscard]] const char* PlatformIdFormatName(sync::PlatformIdFormat format) noexcept {
    constexpr const char* kNames[] = {"", "steamid64", "hex40", "text36", "other"};
    const auto index = static_cast<std::size_t>(format);
    return index < std::size(kNames) ? kNames[index] : "";
}

struct WorldRead final {
    std::vector<WorldPlayer> players;
    sync::JoinedServer server;
    std::uint64_t worldId{};
    bool inWorld{};
    bool hasServer{};
};

[[nodiscard]] ServerReadStatus ReadWorld(WorldRead& read) noexcept {
    if (!g_hasAddresses) {
        return ServerReadStatus::Unavailable;
    }
    if (!ReadWorldPlayers(g_addresses, read.players)) {
        return ServerReadStatus::Pending;
    }
    // read.worldId = ReadJoinedWorldId(g_addresses);
    // +0x340 is only set by some join paths, the match-make copy by all of them.
    if (sync::IsJoinedServerHookActive()) {
        read.hasServer = sync::ReadJoinedServer(read.server);
        read.worldId = read.hasServer ? read.server.worldId : 0;
    } else {
        read.worldId = ReadJoinedWorldId(g_addresses);
    }
    // The game keeps the world ID after leaving, so the local player has to
    // be in the player map too. Same test as protoSync's UpdateWorld.
    const bool hasLocal = std::any_of(read.players.begin(), read.players.end(),
        [](const WorldPlayer& player) { return player.isLocal; });
    read.inWorld = read.worldId != 0 && hasLocal;
    return ServerReadStatus::Delivered;
}

// Writes "inWorld" and "worldId" without the closing brace. The ID is a hex
// string because AS3 Numbers hold only 53 bits exactly.
[[nodiscard]] bool AppendWorldFields(const WorldRead& read, std::string& json) noexcept {
    char worldId[17]{};
    if (read.inWorld) {
        (void)std::snprintf(worldId, sizeof(worldId), "%016llX",
            static_cast<unsigned long long>(read.worldId));
    }
    try {
        json.assign(read.inWorld ? R"({"inWorld":true,"worldId":")" :
                                   R"({"inWorld":false,"worldId":")");
        json.append(worldId);
        json.push_back('"');
        if (read.inWorld && read.hasServer) {
            char fields[256]{};
            (void)std::snprintf(fields, sizeof(fields),
                R"(,"worldType":%u,"worldTypeName":"%s","region":%u,"regionName":"%s",)"
                R"("worldRegion":%u,"worldRegionName":"%s","isOwner":%s)",
                static_cast<unsigned>(read.server.worldType),
                WorldTypeName(read.server.worldType),
                static_cast<unsigned>(read.server.region),
                RegionName(read.server.region),
                static_cast<unsigned>(read.server.worldRegion),
                RegionName(read.server.worldRegion),
                read.server.isOwner ? "true" : "false");
            json.append(fields);
        }
    } catch (...) {
        return false;
    }
    return true;
}

}  // namespace

void ConfigureServerInfo(
    const config::ProtoSyncProfile& profile,
    const config::PlayerPlatformsProfile& platforms,
    std::uintptr_t moduleBase) noexcept {
    g_hasAddresses = ReadWorldAddresses(profile, moduleBase, g_addresses);
    g_addresses.platforms = platforms;
}

ServerReadStatus BuildWorldIdJson(std::string& json) noexcept {
    WorldRead read;
    const ServerReadStatus status = ReadWorld(read);
    if (status != ServerReadStatus::Delivered) {
        return status;
    }
    if (!AppendWorldFields(read, json)) {
        return ServerReadStatus::Pending;
    }
    try {
        json.push_back('}');
    } catch (...) {
        return ServerReadStatus::Pending;
    }
    return ServerReadStatus::Delivered;
}

ServerReadStatus ReadInWorld(bool& inWorld) noexcept {
    WorldRead read;
    const ServerReadStatus status = ReadWorld(read);
    inWorld = status == ServerReadStatus::Delivered && read.inWorld;
    return status;
}

std::uint64_t ReadLocalAccountId() noexcept {
    return g_hasAddresses ? sync::ReadLocalAccountId(g_addresses) : 0;
}

std::uint64_t ReadTeamAccountId() noexcept {
    return g_hasAddresses ? sync::ReadTeamAccountId(g_addresses) : 0;
}

ServerReadStatus BuildPlayersJson(std::string& json) noexcept {
    WorldRead read;
    const ServerReadStatus status = ReadWorld(read);
    if (status != ServerReadStatus::Delivered) {
        return status;
    }
    if (!AppendWorldFields(read, json)) {
        return ServerReadStatus::Pending;
    }
    // Left empty outside a world: the map can still hold the last world's
    // players while the game unloads it.
    if (!read.inWorld) {
        read.players.clear();
    }
    std::sort(read.players.begin(), read.players.end(),
        [](const WorldPlayer& left, const WorldPlayer& right) {
            return left.playerId < right.playerId;
        });
    try {
        json.append(R"(,"players":[)");
        bool first = true;
        for (const WorldPlayer& player : read.players) {
            if (!first) {
                json.push_back(',');
            }
            first = false;
            json.append(R"({"playerId":)");
            if (!json::AppendInteger(player.playerId, json, kMaximumJsonBytes)) {
                return ServerReadStatus::Pending;
            }
            json.append(R"(,"name":)");
            // A name that is not valid UTF-8 comes out as "".
            if (!json::AppendString(player.name.data(), json, kMaximumJsonBytes)) {
                json.append(R"("")");
            }
            json.append(R"(,"platformIdFormat":")");
            json.append(PlatformIdFormatName(player.platformIdFormat));
            json.append(player.isLocal ? R"(","isLocal":true})" : R"(","isLocal":false})");
        }
        json.append("]}");
    } catch (...) {
        return ServerReadStatus::Pending;
    }
    return ServerReadStatus::Delivered;
}

ServerReadStatus BuildPlatformsJson(std::string& json) noexcept {
    if (!g_hasAddresses) {
        return ServerReadStatus::Unavailable;
    }
    std::vector<sync::PlayerPlatform> players;
    if (!sync::ReadPlayerPlatforms(g_addresses, players)) {
        return ServerReadStatus::Pending;
    }
    try {
        json.assign(R"({"players":[)");
        bool first = true;
        for (const sync::PlayerPlatform& player : players) {
            const std::size_t start = json.size();
            json.append(first ? R"({"name":)" : R"(,{"name":)");
            if (!json::AppendString(player.name.data(), json, kMaximumJsonBytes)) {
                json.resize(start);
                continue;
            }
            json.append(R"(,"platformIdFormat":")");
            json.append(PlatformIdFormatName(player.format));
            json.append(R"("})");
            first = false;
        }
        json.append("]}");
    } catch (...) {
        return ServerReadStatus::Pending;
    }
    return ServerReadStatus::Delivered;
}

}  // namespace sf::datamanager
