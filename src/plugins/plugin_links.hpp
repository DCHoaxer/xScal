#pragma once

#include "xscal/plugin_api.h"

#include <string_view>

namespace sf::plugins {

// The "xscal.links" interface.
[[nodiscard]] const XScalLinksV1* LinksInterface() noexcept;

// True for an https:// link with only printable ASCII characters, no quotes and
// no user name in front of the host. host gets the part the player is shown.
[[nodiscard]] bool IsLinkAllowed(std::string_view url, std::string_view& host) noexcept;

// Opens url in the player's browser. Ask the player first.
[[nodiscard]] bool OpenInBrowser(const wchar_t* url) noexcept;

}  // namespace sf::plugins
