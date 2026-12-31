#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sf::plugins {

// Developer ID of the certificate that signs the plugins shipped with xScal.
inline constexpr std::uint32_t kProjectDeveloperId = 1;

struct BannedUse {
    // The function, or empty when the problem is the file itself.
    std::string function;
    // Reads after "the plugin", e.g. "imports CreateRemoteThread".
    std::string text;
};

// Functions a plugin may not use.
[[nodiscard]] std::span<const char* const> BannedFunctions() noexcept;
// The same for functions of ntdll.dll.
[[nodiscard]] std::span<const char* const> BannedNtdllFunctions() noexcept;

// True for a banned function that this developer may use anyway.
[[nodiscard]] bool IsAllowedForDeveloper(
    std::string_view function, std::uint32_t developerId) noexcept;

// Searches a plugin DLL, as stored on disk, for functions that plugins may not
// use. Empty when it has none.
[[nodiscard]] std::vector<BannedUse> FindBannedUses(
    std::span<const std::uint8_t> file, std::uint32_t developerId);

}  // namespace sf::plugins
