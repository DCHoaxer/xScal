#include "modules/core/frame_timing.hpp"

#include "config/config.h"
#include "hook/vtable_hook.hpp"
#include "modules/console/console.hpp"
#include "modules/core/gpu_load.hpp"
#include "modules/core/memory_counters.hpp"
#include "modules/core/call_timing.hpp"
#include "modules/core/perf_panel.hpp"
#if XSCAL_DEV_BUILD
#include "modules/core/dev_watermark.hpp"
#endif
#include "platform/diagnostics.hpp"
#include "plugins/plugin_local.hpp"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>

namespace sf::modules {
namespace {

// IDXGISwapChain::Present and IDXGISwapChain1::Present1 vtable slots.
constexpr std::size_t kPresentSlot = 8;
constexpr std::size_t kPresent1Slot = 22;

constexpr std::size_t kFrameRingSize = 1024;
// GPU timestamp results are read this many frames after they were issued.
constexpr std::size_t kGpuQueryFrames = 4;
// The swap chain description is read again after this many frames so the back
// buffer size follows ResizeBuffers.
constexpr std::uint32_t kBackBufferRefreshFrames = 120;

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

struct GpuFrameQueries final {
    ID3D11Query* disjoint{};
    ID3D11Query* begin{};
    ID3D11Query* end{};
    bool open{};
    bool issued{};
};

std::atomic<bool> attached{false};
std::atomic<bool> fromProvider{false};
IDXGISwapChain* trackedSwapChain{};

VtableHook presentHook;
VtableHook present1Hook;
std::atomic<PresentFn> originalPresent{};
std::atomic<Present1Fn> originalPresent1{};

// Written by the Present thread, read by the HUD thread. Each entry packs a
// FrameSample into 64 bits so a reader never sees half of a sample.
std::array<std::atomic<std::uint64_t>, kFrameRingSize> frameRing{};
std::atomic<std::uint64_t> framesWritten{0};
std::uint64_t framesRead{};

double ticksPerMs{};
LARGE_INTEGER lastPresentReturn{};
thread_local int presentDepth{};

// The game's device and immediate context, used only by the Present thread.
ID3D11Device* trackedDevice{};
ID3D11DeviceContext* context{};
std::array<GpuFrameQueries, kGpuQueryFrames> gpuFrames{};
std::size_t gpuFrameIndex{};
bool gpuQueriesReady{};
std::atomic<std::uint64_t> gpuSpanMicrosTotal{0};
std::atomic<std::uint32_t> gpuSpanCount{0};

std::atomic<std::uint64_t> backBufferBytes{0};
std::uint32_t framesUntilBackBufferRead{};

[[nodiscard]] std::uint64_t PackSample(FrameSample sample) noexcept {
    return (static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(sample.intervalMs)) << 32) |
        std::bit_cast<std::uint32_t>(sample.presentWaitMs);
}

[[nodiscard]] FrameSample UnpackSample(std::uint64_t packed) noexcept {
    return {
        std::bit_cast<float>(static_cast<std::uint32_t>(packed >> 32)),
        std::bit_cast<float>(static_cast<std::uint32_t>(packed)),
    };
}

void ReadBackBufferBytes(IDXGISwapChain* swapChain) noexcept {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(swapChain->GetDesc(&desc))) {
        return;
    }
    const std::uint64_t perBuffer = TextureBytes(
        desc.BufferDesc.Format, desc.BufferDesc.Width, desc.BufferDesc.Height,
        1, 1, 1, desc.SampleDesc.Count);
    backBufferBytes.store(
        perBuffer * (std::max)(desc.BufferCount, 1u), std::memory_order_relaxed);
}

[[nodiscard]] bool CreateGpuQueries(ID3D11Device* device) noexcept {
    D3D11_QUERY_DESC disjointDesc{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    D3D11_QUERY_DESC timestampDesc{D3D11_QUERY_TIMESTAMP, 0};
    for (auto& frame : gpuFrames) {
        if (FAILED(device->CreateQuery(&disjointDesc, &frame.disjoint)) ||
            FAILED(device->CreateQuery(&timestampDesc, &frame.begin)) ||
            FAILED(device->CreateQuery(&timestampDesc, &frame.end))) {
            return false;
        }
    }
    return true;
}

// Reads a frame issued kGpuQueryFrames - 1 frames ago. A frame whose results
// are not ready is dropped instead of waited for.
void ReadGpuFrame(GpuFrameQueries& frame) noexcept {
    frame.issued = false;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
    UINT64 begin{};
    UINT64 end{};
    if (context->GetData(frame.disjoint, &disjoint, sizeof(disjoint),
            D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
        context->GetData(frame.begin, &begin, sizeof(begin),
            D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
        context->GetData(frame.end, &end, sizeof(end),
            D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
        return;
    }
    if (disjoint.Disjoint || disjoint.Frequency == 0 || end < begin) {
        return;
    }
    const std::uint64_t micros = (end - begin) * 1000000ull / disjoint.Frequency;
    gpuSpanMicrosTotal.fetch_add(micros, std::memory_order_relaxed);
    gpuSpanCount.fetch_add(1, std::memory_order_relaxed);
}

// Closes the current frame's timestamp pair and opens the next one. Runs
// before the real Present, so the pair spans one Present to the next.
void AdvanceGpuQueries() noexcept {
    GpuFrameQueries& current = gpuFrames[gpuFrameIndex];
    if (current.open) {
        context->End(current.end);
        context->End(current.disjoint);
        current.open = false;
        current.issued = true;
    }
    gpuFrameIndex = (gpuFrameIndex + 1) % kGpuQueryFrames;
    GpuFrameQueries& next = gpuFrames[gpuFrameIndex];
    if (next.issued) {
        ReadGpuFrame(next);
    }
    context->Begin(next.disjoint);
    context->End(next.begin);
    next.open = true;
}

// Closes the open pair and drops results that were not read, so the next opening of the panel doesn't
// show old ones.
void StopGpuQueries() noexcept {
    GpuFrameQueries& current = gpuFrames[gpuFrameIndex];
    if (!current.open) {
        return;
    }
    context->End(current.end);
    context->End(current.disjoint);
    current.open = false;
    for (GpuFrameQueries& frame : gpuFrames) {
        frame.issued = false;
    }
}

void RecordFrame(LARGE_INTEGER before, LARGE_INTEGER after) noexcept {
    if (lastPresentReturn.QuadPart != 0) {
        const FrameSample sample{
            static_cast<float>(
                static_cast<double>(after.QuadPart - lastPresentReturn.QuadPart) / ticksPerMs),
            static_cast<float>(
                static_cast<double>(after.QuadPart - before.QuadPart) / ticksPerMs),
        };
        const std::uint64_t index = framesWritten.load(std::memory_order_relaxed);
        frameRing[index % kFrameRingSize].store(PackSample(sample), std::memory_order_relaxed);
        framesWritten.store(index + 1, std::memory_order_release);
    }
    lastPresentReturn = after;
}

// Timing that runs before the real call. Returns false for calls that are not
// timed: other swap chains, nested calls, and DXGI_PRESENT_TEST, which shows
// nothing.
[[nodiscard]] bool BeginTimedPresent(IDXGISwapChain* self, UINT flags) noexcept {
    if (self != trackedSwapChain || presentDepth != 0 ||
        (flags & DXGI_PRESENT_TEST) != 0) {
        return false;
    }
    timing::EndFrame();
    plugins::local::OnPresent();
    // The panel is copied before the GPU query ends, so its copy counts in
    // this frame's GPU span.
    console::Draw(self);
    DrawPerfPanel(self, trackedDevice, context);
#if XSCAL_DEV_BUILD
    DrawDevWatermark(self);
#endif
    // if (gpuQueriesReady) {
    //     AdvanceGpuQueries();
    // }
    if (gpuQueriesReady) {
        if (IsPerfPanelDrawn())
            AdvanceGpuQueries();
        else
            StopGpuQueries();
    }
    if (framesUntilBackBufferRead == 0) {
        ReadBackBufferBytes(self);
        framesUntilBackBufferRead = kBackBufferRefreshFrames;
    }
    --framesUntilBackBufferRead;
    return true;
}

HRESULT STDMETHODCALLTYPE PresentHook(
    IDXGISwapChain* self, UINT syncInterval, UINT flags) {
    const PresentFn original = originalPresent.load(std::memory_order_acquire);
    if (!BeginTimedPresent(self, flags)) {
        return original(self, syncInterval, flags);
    }
    LARGE_INTEGER before{};
    QueryPerformanceCounter(&before);
    // Some DXGI implementations call Present1 from Present; the depth counter
    // keeps that inner call from being counted as a second frame.
    ++presentDepth;
    const HRESULT result = original(self, syncInterval, flags);
    --presentDepth;
    LARGE_INTEGER after{};
    QueryPerformanceCounter(&after);
    RecordFrame(before, after);
    return result;
}

HRESULT STDMETHODCALLTYPE Present1Hook(
    IDXGISwapChain1* self, UINT syncInterval, UINT flags,
    const DXGI_PRESENT_PARAMETERS* parameters) {
    const Present1Fn original = originalPresent1.load(std::memory_order_acquire);
    if (!BeginTimedPresent(self, flags)) {
        return original(self, syncInterval, flags, parameters);
    }
    LARGE_INTEGER before{};
    QueryPerformanceCounter(&before);
    ++presentDepth;
    const HRESULT result = original(self, syncInterval, flags, parameters);
    --presentDepth;
    LARGE_INTEGER after{};
    QueryPerformanceCounter(&after);
    RecordFrame(before, after);
    return result;
}

// The original is stored before the slot is written, because the game's
// render thread can call the hook as soon as the slot changes.
template <class Function>
[[nodiscard]] VtableHookStatus HookSlot(
    VtableHook& hook,
    void** vtable,
    std::size_t slot,
    void* replacement,
    std::atomic<Function>& original) noexcept {
    original.store(reinterpret_cast<Function>(vtable[slot]), std::memory_order_release);
    const VtableHookStatus status = hook.InstallSlot(
        reinterpret_cast<std::uintptr_t>(&vtable[slot]), 0, replacement);
    if (status == VtableHookStatus::Installed) {
        original.store(
            reinterpret_cast<Function>(reinterpret_cast<void*>(hook.Original())),
            std::memory_order_release);
    }
    return status;
}

void AttachVideoMemoryAdapter(ID3D11Device* device) noexcept {
    IDXGIDevice* dxgiDevice{};
    if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice)))) {
        DiagnosticLog("xScal perf panel: the device has no IDXGIDevice; VRAM is not shown");
        return;
    }
    IDXGIAdapter* adapter{};
    const HRESULT adapterResult = dxgiDevice->GetAdapter(&adapter);
    dxgiDevice->Release();
    if (FAILED(adapterResult)) {
        DiagnosticLog("xScal perf panel: IDXGIDevice::GetAdapter failed; VRAM is not shown");
        return;
    }
    IDXGIAdapter3* adapter3{};
    const HRESULT queryResult =
        adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3));
    adapter->Release();
    if (FAILED(queryResult)) {
        DiagnosticLog("xScal perf panel: the adapter has no IDXGIAdapter3; VRAM is not shown");
        return;
    }
    SetVideoMemoryAdapter(adapter3);
    StartGpuLoadReads(adapter3);
    adapter3->Release();
}

}  // namespace

FrameSummary SummarizeFrames(std::span<const FrameSample> frames) noexcept {
    FrameSummary summary{};
    double total{};
    double wait{};
    for (const FrameSample& frame : frames) {
        total += frame.intervalMs;
        wait += frame.presentWaitMs;
    }
    if (frames.empty() || total <= 0.0) {
        return summary;
    }
    const auto count = static_cast<double>(frames.size());
    summary.frames = frames.size();
    summary.fps = count * 1000.0 / total;
    summary.averageMs = total / count;
    summary.presentWaitMs = wait / count;
    summary.cpuWorkMs = (total - wait) / count;
    return summary;
}

double Percentile99FrameMs(std::span<float> intervalsMs) noexcept {
    if (intervalsMs.empty()) {
        return 0.0;
    }
    // Index of the frame that 99 % of the frames are not slower than.
    const std::size_t index = (intervalsMs.size() * 99) / 100;
    const auto nth = intervalsMs.begin() +
        static_cast<std::ptrdiff_t>((std::min)(index, intervalsMs.size() - 1));
    std::nth_element(intervalsMs.begin(), nth, intervalsMs.end());
    return *nth;
}

void AttachPerfCounters(
    IDXGISwapChain* swapChain,
    ID3D11Device* device,
    ID3D11DeviceContext* immediateContext,
    bool fromGraphicsProvider) noexcept {
    const config::PerfPanelConfig& settings = config::GetRuntimeConfig().perfPanel;
#if XSCAL_DEV_BUILD
    // The watermark draws from the Present hook, so the dev build hooks it
    // even with the panel turned off.
    (void)settings;
    if (swapChain == nullptr || device == nullptr || attached.exchange(true)) {
#else
    if ((!settings.enabled && !console::IsEnabled()) || swapChain == nullptr || device == nullptr ||
        attached.exchange(true)) {
#endif
        return;
    }
    fromProvider.store(fromGraphicsProvider, std::memory_order_relaxed);

    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    ticksPerMs = static_cast<double>(frequency.QuadPart) / 1000.0;

    AttachVideoMemoryAdapter(device);
    ReadBackBufferBytes(swapChain);
    framesUntilBackBufferRead = kBackBufferRefreshFrames;

    // Both are kept for the process lifetime, like the swap chain below.
    device->AddRef();
    trackedDevice = device;
    if (immediateContext != nullptr) {
        immediateContext->AddRef();
        context = immediateContext;
    }
    gpuQueriesReady = context != nullptr && CreateGpuQueries(device);
    if (!gpuQueriesReady) {
        DiagnosticLog("xScal perf panel: GPU timestamp queries unavailable");
    }

    if (settings.enabled && settings.vramByKind) {
        InstallResourceCounters(device);
    }

    // The swap chain is kept for the process lifetime: the game keeps its own
    // for as long, and the hooks compare against this pointer.
    swapChain->AddRef();
    trackedSwapChain = swapChain;
    auto** vtable = *reinterpret_cast<void***>(swapChain);
    plugins::local::OnSwapChain(swapChain);
    const VtableHookStatus presentStatus = HookSlot(
        presentHook, vtable, kPresentSlot,
        reinterpret_cast<void*>(&PresentHook), originalPresent);
    if (presentStatus != VtableHookStatus::Installed)
        DiagnosticLogFormat(
            "xScal perf panel: Present hook %s", VtableHookStatusName(presentStatus));

    IDXGISwapChain1* swapChain1{};
    if (SUCCEEDED(swapChain->QueryInterface(
            __uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&swapChain1)))) {
        auto** vtable1 = *reinterpret_cast<void***>(swapChain1);
        const VtableHookStatus present1Status = HookSlot(
            present1Hook, vtable1, kPresent1Slot,
            reinterpret_cast<void*>(&Present1Hook), originalPresent1);
        if (present1Status != VtableHookStatus::Installed)
            DiagnosticLogFormat(
                "xScal perf panel: Present1 hook %s", VtableHookStatusName(present1Status));
        swapChain1->Release();
    }
}

bool PerfCountersFromGraphicsProvider() noexcept {
    return fromProvider.load(std::memory_order_relaxed);
}

std::size_t ReadNewFrames(std::span<FrameSample> out) noexcept {
    const std::uint64_t written = framesWritten.load(std::memory_order_acquire);
    const std::uint64_t limit = (std::min<std::uint64_t>)(out.size(), kFrameRingSize - 1);
    const std::uint64_t available = written - framesRead;
    const std::uint64_t count = (std::min)(available, limit);
    const std::uint64_t first = written - count;
    for (std::uint64_t index = 0; index < count; ++index) {
        out[index] = UnpackSample(
            frameRing[(first + index) % kFrameRingSize].load(std::memory_order_relaxed));
    }
    framesRead = written;
    return static_cast<std::size_t>(count);
}

std::size_t ReadRecentFrames(std::span<FrameSample> out) noexcept {
    const std::uint64_t written = framesWritten.load(std::memory_order_acquire);
    // One slot is left out because the Present thread may be writing it.
    const std::uint64_t limit = (std::min<std::uint64_t>)(out.size(), kFrameRingSize - 1);
    const std::uint64_t count = (std::min)(written, limit);
    const std::uint64_t first = written - count;
    for (std::uint64_t index = 0; index < count; ++index) {
        out[index] = UnpackSample(
            frameRing[(first + index) % kFrameRingSize].load(std::memory_order_relaxed));
    }
    return static_cast<std::size_t>(count);
}

double ReadGpuSpanMs() noexcept {
    const std::uint32_t count = gpuSpanCount.exchange(0, std::memory_order_relaxed);
    const std::uint64_t micros = gpuSpanMicrosTotal.exchange(0, std::memory_order_relaxed);
    if (count == 0) {
        return -1.0;
    }
    return static_cast<double>(micros) / 1000.0 / count;
}

std::uint64_t BackBufferBytes() noexcept {
    return backBufferBytes.load(std::memory_order_relaxed);
}

}  // namespace sf::modules
