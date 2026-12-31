#pragma once

struct IDXGIAdapter;

namespace sf::modules {

void StartGpuLoadReads(IDXGIAdapter* adapter) noexcept;

[[nodiscard]] double ReadGpuPercent() noexcept;

}  // namespace sf::modules
