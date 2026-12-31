#pragma once

#include "config/target_profile.hpp"

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

namespace sf::sync {

struct WorldAddresses final {
    std::uintptr_t playerManagerGlobal{};
    std::uintptr_t recordOwnerGlobal{};
    std::size_t recordOwnerOffset{};
    std::uintptr_t worldDataModelGlobal{};
    std::uintptr_t worldDataModelVtable{};
    std::uintptr_t tryAcquireReadLock{};
    std::uintptr_t releaseReadLock{};
    std::size_t joinedWorldOffset{};
    config::PlayerPlatformsProfile platforms{};
};

[[nodiscard]] bool ReadWorldAddresses(
    const config::ProtoSyncProfile& profile,
    std::uintptr_t moduleBase,
    WorldAddresses& addresses) noexcept;

[[nodiscard]] std::uint64_t AccountIdKey(std::uint64_t accountId) noexcept;
[[nodiscard]] std::uint64_t NameKey(std::string_view name) noexcept;
[[nodiscard]] std::uint64_t WorldKey(std::uint64_t worldId) noexcept;

inline constexpr std::size_t kMaximumPlayerNameLength = 64;

// only the format, the ID itself is never kept
enum class PlatformIdFormat : std::uint8_t {
    None,
    SteamId64,
    Hex40,
    Text36,
    Other,
};

[[nodiscard]] PlatformIdFormat ClassifyPlatformId(std::string_view id) noexcept;

struct WorldPlayer final {
    std::uint32_t playerId{};
    std::uint64_t accountKey{};
    std::uint64_t nameKey{};
    bool isLocal{};
    PlatformIdFormat platformIdFormat{};
    // Fixed buffer: ReadWorldPlayers fills it from noexcept map visitors.
    // Empty when the record has no readable name.
    std::array<char, kMaximumPlayerNameLength + 1> name{};
};

// The game keeps this ID after the player leaves the world.
[[nodiscard]] std::uint64_t ReadJoinedWorldId(const WorldAddresses& addresses) noexcept;

// 0 when the player is in no world or a game thread is writing the records.
[[nodiscard]] std::uint64_t ReadLocalAccountId(const WorldAddresses& addresses) noexcept;

[[nodiscard]] std::uint64_t ReadTeamAccountId(const WorldAddresses& addresses) noexcept;

[[nodiscard]] bool ReadWorldPlayers(
    const WorldAddresses& addresses,
    std::vector<WorldPlayer>& players) noexcept;

struct PlayerPlatform final {
    std::array<char, kMaximumPlayerNameLength + 1> name{};
    PlatformIdFormat format{};
};

[[nodiscard]] bool ReadPlayerPlatforms(
    const WorldAddresses& addresses,
    std::vector<PlayerPlatform>& players) noexcept;

}  // namespace sf::sync
