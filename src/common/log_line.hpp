#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace sf {

inline constexpr std::size_t kMaximumLogLineBytes = 960;

[[nodiscard]] bool BuildLogLine(
    std::string_view prefix,
    std::string_view message,
    std::string& line) noexcept;

}  // namespace sf
