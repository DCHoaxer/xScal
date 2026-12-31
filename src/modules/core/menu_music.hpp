#pragma once

#include <string_view>

namespace sf::modules {

// Changes what the main menu plays. Called on every seventysixmenu.swf frame; only a change does
// anything. While the credits are open the game's Nuka theme plays. Otherwise pluginFile, a "file"
// value of Plugins.GetList, selects that plugin's own track. The menu's own music plays when it is
// empty or the plugin has no track.
void SetMenuMusic(bool creditsOpen, std::string_view pluginFile) noexcept;

}  // namespace sf::modules
