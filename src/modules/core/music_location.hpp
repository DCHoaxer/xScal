#pragma once

#include <cstdint>
#include <span>

namespace sf::modules {

// Makes an .xwm file in memory playable by the game and returns the path to put into
// sMainMenuMusic. The same data gets the same path again. Returns null when xwm is empty, or when
// the resource system has not started or the Address Library lacks its addresses. xwm and the
// returned path stay valid until process exit; the caller has to keep xwm alive that long.
[[nodiscard]] const char* AddMusicTrack(std::span<const std::uint8_t> xwm);

}  // namespace sf::modules
