#pragma once

#include <string>
#include <vector>

namespace sf::modules {

void InstallHudModLoader() noexcept;

[[nodiscard]] std::vector<std::string> XScalHudMods();

}  // namespace sf::modules
