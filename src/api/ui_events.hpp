#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace sf {

enum class UiEventResult {
    Sent,
    // no address for this game build
    Unavailable,
    Failed,
};

[[nodiscard]] bool BuildNumberEventJson(
    std::string_view type,
    std::string_view parameter,
    std::uint32_t number,
    std::string& json) noexcept;

[[nodiscard]] bool BuildTextEventJson(
    std::string_view type,
    std::string_view parameter,
    std::string_view text,
    std::string& json) noexcept;

[[nodiscard]] bool BuildLeaveTeamEventJson(std::uint64_t accountId, std::string& json) noexcept;

void InstallUiEvents() noexcept;

// BSUIDataManager.dispatchEvent without the menu. Movie thread only.
// json: {"type":"SocialData::JoinPublicTeam","params":{...}}
[[nodiscard]] UiEventResult SendUiEvent(void* movie, std::string_view json) noexcept;

}  // namespace sf
