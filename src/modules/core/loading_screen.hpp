#pragma once

#include "config/target_profile.hpp"

#include <cstdint>

namespace sf::modules {

// Starts a thread that watches the game's loading-screen flag. While a loading
// screen is up, both load fades take 0.1 s, and IOManager::WaitForTasks
// finishes completed loads every millisecond instead of every 50 ms. Does
// nothing when the profile is zero.
void StartLoadingScreenChanges(
    const config::LoadingScreenProfile& profile, std::uintptr_t moduleBase) noexcept;

[[nodiscard]] std::uint32_t FinishedLoadCount() noexcept;

// The checks and one pass of the thread's loop, for tests. The check returns
// true when the fade and the wait both match.
[[nodiscard]] bool CheckLoadingScreenForTest(
    const config::LoadingScreenProfile& profile, std::uintptr_t moduleBase) noexcept;
void PollLoadingScreenForTest() noexcept;

}  // namespace sf::modules
