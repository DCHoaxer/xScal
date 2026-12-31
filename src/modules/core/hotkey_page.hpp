#pragma once

#include "input/hotkey_table.hpp"
#include "modules/core/perf_panel_paint.hpp"

#include <Windows.h>

namespace sf::modules {

[[nodiscard]] PanelHotkeys BuildHotkeyPage(const hotkeys::Table& table, HKL layout);

}  // namespace sf::modules
