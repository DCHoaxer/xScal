#pragma once

#include "config/target_profile.hpp"
#include "platform/windows_memory.hpp"

#include <cstdint>
#include <string>

namespace sf::datamanager {

struct ResolvedPlayerMapPositionRuntime final {
    config::NativePlayerMapPositionProfile layout{};
    std::uintptr_t localPlayerGlobal{};
    std::uintptr_t localPlayerPrimaryVtable{};
    std::uintptr_t mapWorldBoundsGlobal{};
    // Zero when the Address Library has no scene graph record.
    std::uintptr_t sceneGraphGlobal{};
};

// Normalized Pip-Boy map coordinates, the same as the MapMenuData
// marker x/y (PlayerLocal and location markers). required because ugh, bethesda...
struct PlayerMapPosition final {
    float x{};
    float y{};
};

[[nodiscard]] bool ResolvePlayerMapPositionRuntime(
    platform::VirtualQueryFn virtualQuery,
    std::uintptr_t moduleBase,
    const config::NativePlayerMapPositionProfile& profile,
    ResolvedPlayerMapPositionRuntime& runtime) noexcept;

[[nodiscard]] bool ReadPlayerMapPosition(
    const ResolvedPlayerMapPositionRuntime& runtime,
    PlayerMapPosition& position) noexcept;

// Game.Camera: the render camera's eye and view direction, and the local
// player's world position and angles. Angles are radians in the game's
// convention: yaw 0 faces north (+Y) and grows clockwise toward east (+X);
// pitch is positive looking down. The camera part is left out when the scene
// graph record is missing or the camera cannot be read.
[[nodiscard]] bool BuildCameraJson(
    const ResolvedPlayerMapPositionRuntime& runtime,
    std::string& json) noexcept;

[[nodiscard]] bool BuildPlayerMapPositionJson(
    const ResolvedPlayerMapPositionRuntime& runtime,
    std::string& json) noexcept;

}
