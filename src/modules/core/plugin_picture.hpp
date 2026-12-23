#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace sf::modules {

struct PictureConversion {
    std::span<const std::uint8_t> png;
    // Read swf only after done is true. Empty when the PNG could not be decoded.
    std::vector<unsigned char> swf;
    std::atomic<bool> done{};
};

// Decodes a PNG on its own thread and writes it as a one-frame SWF of 320x180 pixels, cropped to
// 16:9. The game's Scaleform cannot load a PNG with Loader.loadBytes and has no working BitmapData,
// but it shows bitmaps that come from SWF tags. png has to stay valid until process exit. Returns
// null when png is empty or the thread cannot be created.
[[nodiscard]] std::shared_ptr<PictureConversion> StartPictureConversion(std::span<const std::uint8_t> png);

}  // namespace sf::modules
