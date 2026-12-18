#include "datamanager/server_info.hpp"

#include "common/json.hpp"
#include "sync/world_players.hpp"

#include <algorithm>
#include <cstdio>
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

struct WorldRead final {
    std::vector<WorldPlayer> players;
    std::uint64_t worldId{};
    bool inWorld{};
};

[[nodiscard]] ServerReadStatus ReadWorld(WorldRead& read) noexcept {
    if (!g_hasAddresses) {
        return ServerReadStatus::Unavailable;
    }
    if (!ReadWorldPlayers(g_addresses, read.players)) {
        return ServerReadStatus::Pending;
    }
    read.worldId = ReadJoinedWorldId(g_addresses);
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
    } catch (...) {
        return false;
    }
    return true;
}

}  // namespace

void ConfigureServerInfo(
    const config::ProtoSyncProfile& profile,
    std::uintptr_t moduleBase) noexcept {
    g_hasAddresses = ReadWorldAddresses(profile, moduleBase, g_addresses);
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
            json.append(player.isLocal ? R"(,"isLocal":true})" : R"(,"isLocal":false})");
        }
        json.append("]}");
    } catch (...) {
        return ServerReadStatus::Pending;
    }
    return ServerReadStatus::Delivered;
}

}  // namespace sf::datamanager
