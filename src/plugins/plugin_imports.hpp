#pragma once

#include "plugins/pe_file.hpp"

#include <cstdint>
#include <string_view>
#include <vector>

namespace sf::plugins {

// One imported function. The texts point into the file.
struct PluginImport {
    std::string_view dll;
    // Empty for an import by number.
    std::string_view name;
    std::uint16_t ordinal;
};

// Reads the normal and delay-load imports. False when a table is damaged or
// laid out so that Windows would read it from another place than this does.
[[nodiscard]] bool ReadPluginImports(const PeFile& file, std::vector<PluginImport>& imports);

}  // namespace sf::plugins
