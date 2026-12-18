#pragma once

#include "xscal/plugin_api.h"

#include <cstdint>

namespace sf::modules {

// Defined in ba2_mod_switch.cpp. One copy of the lookup serves every typed Resolve wrapper.
[[nodiscard]] bool ResolveAddressValue(const XScalAddressLibraryV1& library, std::uint64_t id,
                                       std::uintptr_t& address) noexcept;

}  // namespace sf::modules
