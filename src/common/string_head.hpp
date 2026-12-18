#pragma once

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace sf {

// First min(count, size) characters. Unlike substr it has no out_of_range path,
// so noexcept callers need no terminate handler.
[[nodiscard]] constexpr std::string_view Head(std::string_view text, std::size_t count) noexcept {
    return {text.data(), (std::min)(count, text.size())};
}

}  // namespace sf
