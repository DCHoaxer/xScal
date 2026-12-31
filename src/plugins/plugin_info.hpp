#pragma once

#include <Windows.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace sf::plugins {

// What the XSCAL PLUGINS menu shows about a plugin. xscal_add_plugin stores it as resources in the plugin
// DLL, so it can be read while the plugin is turned off and none of its code runs.
struct PluginInfo {
    std::string name;
    std::string author;
    std::string description;
    // Empty when the plugin has none.
    std::string version;
};

// Reads the info resources of a DLL loaded normally or as a data file. picture gets the PNG bytes
// inside the module. music is optional: the .xwm bytes or the name of a game track. Returns null, or
// what is wrong with the info; all three are then empty.
[[nodiscard]] const char* ReadPluginInfo(
    HMODULE module, PluginInfo& info, std::span<const std::uint8_t>& picture,
    std::span<const std::uint8_t>& music);

// Track path the way sMainMenuMusic wants it. name is Music\76\track.xwm or an old short
// name like "season_06", empty for anything else.
[[nodiscard]] std::string FindGameTrack(std::string_view name);

}  // namespace sf::plugins
