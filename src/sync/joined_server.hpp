#pragma once

#include "config/target_profile.hpp"

#include <cstdint>

namespace sf::sync {

// Copied from the game's last MatchMakeSuccess notification. Every join sends
// one (Play button, server browser, friends) and the game keeps none of this
// in a fixed field.
struct JoinedServer final {
    std::uint64_t worldId{};
    std::uint32_t worldType{};
    std::uint8_t region{};
    std::uint8_t worldRegion{};
    bool isOwner{};
};

// Keeps the slot for InstallJoinedServerHook; called during host init.
void ConfigureJoinedServerHook(
    const config::MatchMakeProfile& profile, std::uintptr_t moduleBase) noexcept;

// Swaps the MatchMakeSuccess _Do_call slot. Only call it while the game's main
// thread is still held before its static initializers. Runs after plugin
// load(), so a plugin detour already there gets chained.
void InstallJoinedServerHook() noexcept;

[[nodiscard]] bool IsJoinedServerHookActive() noexcept;

// False until the first join.
[[nodiscard]] bool ReadJoinedServer(JoinedServer& server) noexcept;

}
