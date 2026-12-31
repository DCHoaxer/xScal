#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Interface\<Name>.swfxl, HUD Mod Loader only sees .swf
namespace sf::modules::hudmods {

[[nodiscard]] bool IsModName(std::string_view name) noexcept;

struct ModLine final {
    std::string_view name;
    bool enabled{};
};

[[nodiscard]] std::optional<ModLine> ParseModLine(std::string_view line) noexcept;

[[nodiscard]] bool SameModName(std::string_view a, std::string_view b) noexcept;

[[nodiscard]] std::optional<std::string_view> XScalModName(std::string_view path) noexcept;

inline constexpr std::size_t kMaximumModJsonBytes = 64 * 1024;

inline constexpr std::string_view kHudMenu = "HUDMenu";
inline constexpr std::string_view kMainMenu = "SeventySixMenu";

[[nodiscard]] bool IsSupportedMenu(std::string_view menu) noexcept;

[[nodiscard]] bool ReadModMenus(std::string_view text, std::vector<std::string>& menus);

[[nodiscard]] std::vector<std::string> ModsToStart(const std::vector<std::string>& found,
    std::string_view hudModLoaderIni);

}  // namespace sf::modules::hudmods
