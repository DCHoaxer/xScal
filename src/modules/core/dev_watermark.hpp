#pragma once

struct IDXGISwapChain;

namespace sf::modules {

// Dev build only. Puts a see-through white "DEVELOPMENT BUILD" in the bottom
// right corner. The Present hook calls it right before the real Present.
void DrawDevWatermark(IDXGISwapChain* swapChain) noexcept;

}  // namespace sf::modules
