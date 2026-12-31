#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace sf::plugins {

// Plugins turned off while the game runs. Unloading a DLL can crash the game, so we just
// stop calling it. Usually empty, the check is one load.
struct CutOffImages {
    struct Image {
        std::uintptr_t begin;
        std::uintptr_t end;
    };
    std::array<Image, 32> images;
    std::atomic<std::size_t> count;
};
inline CutOffImages cutOffImages{};

[[nodiscard]] inline bool IsCutOff(const void* function) noexcept {
    const std::size_t count = cutOffImages.count.load(std::memory_order_acquire);
    const auto address = reinterpret_cast<std::uintptr_t>(function);
    for (std::size_t index = 0; index < count; ++index)
        if (address >= cutOffImages.images[index].begin && address < cutOffImages.images[index].end) return true;
    return false;
}

}  // namespace sf::plugins
