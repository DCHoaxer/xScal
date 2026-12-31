#pragma once

#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>

struct XScalMovieValue;

namespace sf {
struct MovieRootContext;
}

namespace sf::console {

inline constexpr std::size_t kMaximumDepth = 6;
inline constexpr std::size_t kMaximumValues = 5000;

void Append(std::string& text, std::initializer_list<std::string_view> parts);

[[nodiscard]] std::string IndentJson(std::string_view json);

[[nodiscard]] std::string_view FindJsonField(std::string_view json, std::string_view path);

[[nodiscard]] bool IsJson(std::string_view text) noexcept;

void AppendValue(const MovieRootContext& context, const XScalMovieValue& value, std::string& json);

}  // namespace sf::console
