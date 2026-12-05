#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

struct IDXGISwapChain;
struct ID3D11Device;
struct ID3D11DeviceContext;

namespace sf::modules {

// One presented frame, as measured by the Present hook.
struct FrameSample final {
    // Time from the previous Present return to this one.
    float intervalMs{};
    // Time spent inside the real Present call.
    float presentWaitMs{};
};

struct FrameSummary final {
    std::size_t frames{};
    double fps{};
    double averageMs{};
    // Average of interval minus Present wait.
    double cpuWorkMs{};
    double presentWaitMs{};
};

// Plain statistics over the given frames. Empty input gives an all-zero summary.
[[nodiscard]] FrameSummary SummarizeFrames(std::span<const FrameSample> frames) noexcept;

// The frame time that 99 % of the frames do not exceed (the "1 % low").
// Reorders intervalsMs. Returns 0 for empty input.
[[nodiscard]] double Percentile99FrameMs(std::span<float> intervalsMs) noexcept;

// Called from the D3D11CreateDeviceAndSwapChain hook after the game's device
// and swap chain exist. Installs the Present hooks, the GPU timestamp queries
// and, when [PerfPanel] vramByKind is on, the resource creation hooks. Only the
// first call does anything. fromGraphicsProvider is true when a graphics
// provider plugin created the device, so the swap chain may be its wrapper.
void AttachPerfCounters(
    IDXGISwapChain* swapChain,
    ID3D11Device* device,
    ID3D11DeviceContext* immediateContext,
    bool fromGraphicsProvider) noexcept;

[[nodiscard]] bool PerfCountersAttached() noexcept;
[[nodiscard]] bool PerfCountersFromGraphicsProvider() noexcept;

// Copies the frames presented since the previous call into out, newest last,
// and returns how many were copied. At most out.size() of the newest frames are
// returned; older ones are lost. Single reader: the performance panel's sample
// on the Present thread.
[[nodiscard]] std::size_t ReadNewFrames(std::span<FrameSample> out) noexcept;

// Copies the newest frames, up to out.size(), whether or not they were read
// before. Returns the count.
[[nodiscard]] std::size_t ReadRecentFrames(std::span<FrameSample> out) noexcept;

// Average GPU frame span over the frames resolved since the previous call, in
// milliseconds. Negative when no timestamp pair was resolved.
[[nodiscard]] double ReadGpuSpanMs() noexcept;

// Bytes of the swap chain's buffers, from its description.
[[nodiscard]] std::uint64_t BackBufferBytes() noexcept;

}  // namespace sf::modules
