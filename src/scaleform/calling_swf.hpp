#pragma once

#include <array>
#include <string_view>

namespace sf {

using SwfName = std::array<char, 64>;

// all HUD mods share HUDMenu's movie, so read the running script's SWF
[[nodiscard]] std::string_view ReadCallingSwf(const void* thisValue, SwfName& name) noexcept;

}  // namespace sf
