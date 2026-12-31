#pragma once

struct IDXGISwapChain;

namespace sf {
class InputState;
}

namespace sf::console {

// Ctrl with the panel key opens it over any menu
#if XSCAL_CONSOLE

[[nodiscard]] bool IsEnabled() noexcept;
void SetInput(InputState& input) noexcept;
void Install() noexcept;

void Draw(IDXGISwapChain* swapChain) noexcept;

[[nodiscard]] bool IsUsingPanelKey() noexcept;

#else

[[nodiscard]] constexpr bool IsEnabled() noexcept { return false; }
inline void SetInput(InputState&) noexcept {}
inline void Install() noexcept {}
inline void Draw(IDXGISwapChain*) noexcept {}
[[nodiscard]] constexpr bool IsUsingPanelKey() noexcept { return false; }

#endif

}  // namespace sf::console
