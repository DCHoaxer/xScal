#pragma once

#include <dxgiformat.h>

#include <cstddef>
#include <cstdint>

struct ID3D11Device;
struct IDXGIAdapter3;

namespace sf::modules {

enum class ResourceKind : std::uint8_t {
    Texture,
    RenderTarget,
    Depth,
    Buffer,
};
inline constexpr std::size_t kResourceKindCount = 4;

// Depth wins over render target because a resource with both bind flags is
// used as a depth buffer.
[[nodiscard]] ResourceKind ResourceKindForTexture(unsigned int bindFlags) noexcept;

// Bytes of a texture with all its mips and array slices, without driver
// padding or compression. mipLevels 0 means the full chain, as in D3D11.
[[nodiscard]] std::uint64_t TextureBytes(
    DXGI_FORMAT format,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t depth,
    std::uint32_t mipLevels,
    std::uint32_t arraySize,
    std::uint32_t sampleCount) noexcept;

struct ResourceTotals final {
    std::uint64_t bytes[kResourceKindCount]{};
    std::uint64_t count[kResourceKindCount]{};
};

// Vtable hooks on the device's CreateBuffer and CreateTexture1D/2D/3D.
void InstallResourceCounters(ID3D11Device* device) noexcept;
[[nodiscard]] bool ResourceCountersInstalled() noexcept;
[[nodiscard]] ResourceTotals ReadResourceTotals() noexcept;

// Keeps the adapter for ReadVideoMemory. Takes a reference.
void SetVideoMemoryAdapter(IDXGIAdapter3* adapter) noexcept;

struct VideoMemory final {
    std::uint64_t used{};
    std::uint64_t budget{};
};
// Local segment usage of this process. All zero without an adapter.
[[nodiscard]] VideoMemory ReadVideoMemory() noexcept;

struct ProcessCounters final {
    // Share of all logical processors, 0 to 100. Negative on the first call.
    double cpuPercent{-1.0};
    // Busy share of the whole PC from GetSystemTimes, 0 to 100. Negative on
    // the first call.
    double systemCpuPercent{-1.0};
    std::uint64_t privateBytes{};
    std::uint64_t workingSetBytes{};
};
// CPU use is measured since the previous call. Single caller.
[[nodiscard]] ProcessCounters ReadProcessCounters() noexcept;

}  // namespace sf::modules
