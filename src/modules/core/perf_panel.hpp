#pragma once

struct IDXGISwapChain;
struct ID3D11Device;
struct ID3D11DeviceContext;

#include <cstddef>
#include <cstdint>

namespace sf {
class InputState;
}

namespace sf::config {
struct RuntimeVersion;
}

namespace sf::modules {

// Registers the panel keys. Does nothing when [PerfPanel] enabled=false.
void InstallPerfPanel(InputState& input) noexcept;

// Writes the label printed on the panel key, UTF-8, such as "~" on a US
// keyboard or "²" on a French one. False when the panel is off or not
// installed yet, or the key has no label.
[[nodiscard]] bool PerfPanelKeyLabel(char* out, std::size_t size) noexcept;

[[nodiscard]] std::uint8_t PerfPanelKey() noexcept;

// The game's version for the line under the graphs, read once at startup.
void SetPerfPanelGameVersion(const config::RuntimeVersion& version) noexcept;

// Called by the Present hook before the real Present of the game's swap chain:
// reads the panel keys, takes a sample twice a second and, while the panel is
// shown, copies it onto the back buffer. Runs on the thread that presents.
void DrawPerfPanel(
    IDXGISwapChain* swapChain,
    ID3D11Device* device,
    ID3D11DeviceContext* context) noexcept;

// True while the panel or its overlay strip is on screen. Only for the thread that presents.
[[nodiscard]] bool IsPerfPanelDrawn() noexcept;

}  // namespace sf::modules
