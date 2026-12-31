#pragma once

#include <cstddef>
#include <string_view>

namespace sf {

struct MovieRootContext;
struct ScaleformValue;

// Calls Game.GetAS3Object and callAsObject return objects for. Each has one cached object per movie.
inline constexpr std::size_t kGameObjectSlotCount = 30;

// Builds json's object in context's movie, or hands out the last one of slot when
// nothing changed. The caller owns the reference in out.
// Look, don't touch: later calls return the same object.
[[nodiscard]] bool ReadGameObject(
    const MovieRootContext& context,
    std::size_t slot,
    std::string_view json,
    ScaleformValue& out) noexcept;

// Writes a new ActionScript object built from json into out. The caller releases it.
[[nodiscard]] bool BuildGameObject(
    const MovieRootContext& context,
    std::string_view json,
    ScaleformValue& out) noexcept;

// Releases the objects cached for movieRoot. The MovieRoot destructor hook
// calls this before the movie is destroyed.
void ReleaseGameObjects(void* movieRoot) noexcept;

// Objects are cached only while the MovieRoot destructor hook is installed,
// because nothing else releases them before their movie is destroyed.
void SetGameObjectCacheAvailable(bool available) noexcept;

}  // namespace sf
