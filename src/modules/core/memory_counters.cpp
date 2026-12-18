#include "modules/core/memory_counters.hpp"

#include "hook/vtable_hook.hpp"
#include "platform/diagnostics.hpp"

#include <Windows.h>
#include <Psapi.h>
#include <d3d11.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <new>

namespace sf::modules {
namespace {

// ID3D11Device vtable slots.
constexpr std::size_t kCreateBufferSlot = 3;
constexpr std::size_t kCreateTexture1DSlot = 4;
constexpr std::size_t kCreateTexture2DSlot = 5;
constexpr std::size_t kCreateTexture3DSlot = 6;

// Private data key for ResourceTag. Generated for xScal, so it does not
// collide with private data the game or other plugins attach.
// {6F1E2B4C-93A7-4D85-B0C2-5E8A1D7F3C64}
constexpr GUID kResourceTagGuid{
    0x6f1e2b4c, 0x93a7, 0x4d85, {0xb0, 0xc2, 0x5e, 0x8a, 0x1d, 0x7f, 0x3c, 0x64}};

using CreateBufferFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
using CreateTexture1DFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, const D3D11_TEXTURE1D_DESC*, const D3D11_SUBRESOURCE_DATA*,
    ID3D11Texture1D**);
using CreateTexture2DFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*,
    ID3D11Texture2D**);
using CreateTexture3DFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, const D3D11_TEXTURE3D_DESC*, const D3D11_SUBRESOURCE_DATA*,
    ID3D11Texture3D**);

std::array<std::atomic<std::uint64_t>, kResourceKindCount> kindBytes{};
std::array<std::atomic<std::uint64_t>, kResourceKindCount> kindCount{};
std::atomic<bool> countersInstalled{false};

VtableHook createBufferHook;
VtableHook createTexture1DHook;
VtableHook createTexture2DHook;
VtableHook createTexture3DHook;
std::atomic<CreateBufferFn> originalCreateBuffer{};
std::atomic<CreateTexture1DFn> originalCreateTexture1D{};
std::atomic<CreateTexture2DFn> originalCreateTexture2D{};
std::atomic<CreateTexture3DFn> originalCreateTexture3D{};

IDXGIAdapter3* videoMemoryAdapter{};

// Attached to each counted resource with SetPrivateDataInterface. D3D11
// releases private data interfaces when the resource is destroyed, so the
// final Release here is the resource's destruction, without a hook on every
// resource's own Release.
class ResourceTag final : public IUnknown {
public:
    ResourceTag(ResourceKind kind, std::uint64_t bytes) noexcept : kind_(kind), bytes_(bytes) {
        const auto index = static_cast<std::size_t>(kind_);
        kindBytes[index].fetch_add(bytes_, std::memory_order_relaxed);
        kindCount[index].fetch_add(1, std::memory_order_relaxed);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (object == nullptr) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown)) {
            *object = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return references_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = references_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining == 0) {
            const auto index = static_cast<std::size_t>(kind_);
            kindBytes[index].fetch_sub(bytes_, std::memory_order_relaxed);
            kindCount[index].fetch_sub(1, std::memory_order_relaxed);
            delete this;
        }
        return remaining;
    }

private:
    ResourceKind kind_;
    std::uint64_t bytes_;
    std::atomic<ULONG> references_{1};
};

void TagResource(ID3D11DeviceChild* resource, ResourceKind kind, std::uint64_t bytes) noexcept {
    auto* tag = new (std::nothrow) ResourceTag(kind, bytes);
    if (tag == nullptr) {
        return;
    }
    // The resource takes its own reference; the creation reference is dropped
    // either way, so a failed attach removes the counts again.
    (void)resource->SetPrivateDataInterface(kResourceTagGuid, tag);
    tag->Release();
}

[[nodiscard]] std::uint32_t BitsPerPixel(DXGI_FORMAT format) noexcept {
    switch (format) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            return 128;
        case DXGI_FORMAT_R32G32B32_TYPELESS:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32B32_SINT:
            return 96;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        case DXGI_FORMAT_Y416:
        case DXGI_FORMAT_Y210:
        case DXGI_FORMAT_Y216:
            return 64;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SNORM:
        case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B5G5R5A1_UNORM:
        case DXGI_FORMAT_B4G4R4A4_UNORM:
        case DXGI_FORMAT_YUY2:
            return 16;
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT:
        case DXGI_FORMAT_A8_UNORM:
        case DXGI_FORMAT_P8:
        case DXGI_FORMAT_AI44:
        case DXGI_FORMAT_IA44:
            return 8;
        case DXGI_FORMAT_R1_UNORM:
            return 1;
        case DXGI_FORMAT_NV12:
        case DXGI_FORMAT_420_OPAQUE:
        case DXGI_FORMAT_NV11:
            return 12;
        case DXGI_FORMAT_P010:
        case DXGI_FORMAT_P016:
            return 24;
        case DXGI_FORMAT_UNKNOWN:
            return 0;
        default:
            // The remaining formats are 32-bit: R10G10B10A2, R11G11B10,
            // R8G8B8A8, R16G16, R32, R24G8, R9G9B9E5, B8G8R8A8/X8 and the 32-bit
            // video formats. Block-compressed formats are read before this.
            return 32;
    }
}

// Bytes per 4x4 block for block-compressed formats, 0 for other formats.
[[nodiscard]] std::uint32_t BlockBytes(DXGI_FORMAT format) noexcept {
    switch (format) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
            return 8;
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return 16;
        default:
            return 0;
    }
}

[[nodiscard]] std::uint32_t FullMipCount(
    std::uint32_t width, std::uint32_t height, std::uint32_t depth) noexcept {
    std::uint32_t largest = (std::max)({width, height, depth, 1u});
    std::uint32_t levels = 1;
    while (largest > 1) {
        largest >>= 1;
        ++levels;
    }
    return levels;
}

HRESULT STDMETHODCALLTYPE CreateBufferHook(
    ID3D11Device* self, const D3D11_BUFFER_DESC* desc,
    const D3D11_SUBRESOURCE_DATA* initialData, ID3D11Buffer** buffer) {
    const HRESULT result = originalCreateBuffer.load(std::memory_order_acquire)(
        self, desc, initialData, buffer);
    if (SUCCEEDED(result) && buffer != nullptr && *buffer != nullptr && desc != nullptr &&
        desc->Usage != D3D11_USAGE_STAGING) {
        TagResource(*buffer, ResourceKind::Buffer, desc->ByteWidth);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE CreateTexture1DHook(
    ID3D11Device* self, const D3D11_TEXTURE1D_DESC* desc,
    const D3D11_SUBRESOURCE_DATA* initialData, ID3D11Texture1D** texture) {
    const HRESULT result = originalCreateTexture1D.load(std::memory_order_acquire)(
        self, desc, initialData, texture);
    if (SUCCEEDED(result) && texture != nullptr && *texture != nullptr && desc != nullptr &&
        desc->Usage != D3D11_USAGE_STAGING) {
        TagResource(*texture, ResourceKindForTexture(desc->BindFlags),
            TextureBytes(desc->Format, desc->Width, 1, 1, desc->MipLevels, desc->ArraySize, 1));
    }
    return result;
}

HRESULT STDMETHODCALLTYPE CreateTexture2DHook(
    ID3D11Device* self, const D3D11_TEXTURE2D_DESC* desc,
    const D3D11_SUBRESOURCE_DATA* initialData, ID3D11Texture2D** texture) {
    const HRESULT result = originalCreateTexture2D.load(std::memory_order_acquire)(
        self, desc, initialData, texture);
    if (SUCCEEDED(result) && texture != nullptr && *texture != nullptr && desc != nullptr &&
        desc->Usage != D3D11_USAGE_STAGING) {
        TagResource(*texture, ResourceKindForTexture(desc->BindFlags),
            TextureBytes(desc->Format, desc->Width, desc->Height, 1, desc->MipLevels,
                desc->ArraySize, desc->SampleDesc.Count));
    }
    return result;
}

HRESULT STDMETHODCALLTYPE CreateTexture3DHook(
    ID3D11Device* self, const D3D11_TEXTURE3D_DESC* desc,
    const D3D11_SUBRESOURCE_DATA* initialData, ID3D11Texture3D** texture) {
    const HRESULT result = originalCreateTexture3D.load(std::memory_order_acquire)(
        self, desc, initialData, texture);
    if (SUCCEEDED(result) && texture != nullptr && *texture != nullptr && desc != nullptr &&
        desc->Usage != D3D11_USAGE_STAGING) {
        TagResource(*texture, ResourceKindForTexture(desc->BindFlags),
            TextureBytes(desc->Format, desc->Width, desc->Height, desc->Depth,
                desc->MipLevels, 1, 1));
    }
    return result;
}

// The original is stored before the slot is written, because other threads
// can create resources as soon as the slot changes.
template <class Function>
[[nodiscard]] bool HookSlot(
    VtableHook& hook,
    void** vtable,
    std::size_t slot,
    void* replacement,
    std::atomic<Function>& original,
    const char* name) noexcept {
    original.store(reinterpret_cast<Function>(vtable[slot]), std::memory_order_release);
    const VtableHookStatus status = hook.InstallSlot(
        reinterpret_cast<std::uintptr_t>(&vtable[slot]), 0, replacement);
    if (status != VtableHookStatus::Installed) {
        DiagnosticLogFormat(
            "xScal perf panel: %s hook %s", name, VtableHookStatusName(status));
        return false;
    }
    original.store(
        reinterpret_cast<Function>(reinterpret_cast<void*>(hook.Original())),
        std::memory_order_release);
    return true;
}

}  // namespace

ResourceKind ResourceKindForTexture(unsigned int bindFlags) noexcept {
    if ((bindFlags & D3D11_BIND_DEPTH_STENCIL) != 0) {
        return ResourceKind::Depth;
    }
    if ((bindFlags & D3D11_BIND_RENDER_TARGET) != 0) {
        return ResourceKind::RenderTarget;
    }
    return ResourceKind::Texture;
}

std::uint64_t TextureBytes(
    DXGI_FORMAT format,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t depth,
    std::uint32_t mipLevels,
    std::uint32_t arraySize,
    std::uint32_t sampleCount) noexcept {
    width = (std::max)(width, 1u);
    height = (std::max)(height, 1u);
    depth = (std::max)(depth, 1u);
    if (mipLevels == 0) {
        mipLevels = FullMipCount(width, height, depth);
    }
    const std::uint32_t blockBytes = BlockBytes(format);
    const std::uint32_t bitsPerPixel = blockBytes == 0 ? BitsPerPixel(format) : 0;
    std::uint64_t total{};
    for (std::uint32_t level = 0; level < mipLevels; ++level) {
        const std::uint64_t w = (std::max)(width >> (std::min)(level, 31u), 1u);
        const std::uint64_t h = (std::max)(height >> (std::min)(level, 31u), 1u);
        const std::uint64_t d = (std::max)(depth >> (std::min)(level, 31u), 1u);
        if (blockBytes != 0) {
            total += ((w + 3) / 4) * ((h + 3) / 4) * blockBytes * d;
        } else {
            total += (w * h * d * bitsPerPixel + 7) / 8;
        }
    }
    return total * (std::max)(arraySize, 1u) * (std::max)(sampleCount, 1u);
}

void InstallResourceCounters(ID3D11Device* device) noexcept {
    if (device == nullptr || countersInstalled.load(std::memory_order_relaxed)) {
        return;
    }
    auto** vtable = *reinterpret_cast<void***>(device);
    const bool buffers = HookSlot(createBufferHook, vtable, kCreateBufferSlot,
        reinterpret_cast<void*>(&CreateBufferHook), originalCreateBuffer, "CreateBuffer");
    const bool textures1D = HookSlot(createTexture1DHook, vtable, kCreateTexture1DSlot,
        reinterpret_cast<void*>(&CreateTexture1DHook), originalCreateTexture1D,
        "CreateTexture1D");
    const bool textures2D = HookSlot(createTexture2DHook, vtable, kCreateTexture2DSlot,
        reinterpret_cast<void*>(&CreateTexture2DHook), originalCreateTexture2D,
        "CreateTexture2D");
    const bool textures3D = HookSlot(createTexture3DHook, vtable, kCreateTexture3DSlot,
        reinterpret_cast<void*>(&CreateTexture3DHook), originalCreateTexture3D,
        "CreateTexture3D");
    // The kinds are shown only when every creation call is counted; a partial
    // set would show wrong shares.
    countersInstalled.store(buffers && textures1D && textures2D && textures3D,
        std::memory_order_relaxed);
    if (!countersInstalled.load(std::memory_order_relaxed))
        DiagnosticLog("xScal perf panel: resource creation hooks incomplete; VRAM kinds are not shown");
}

bool ResourceCountersInstalled() noexcept {
    return countersInstalled.load(std::memory_order_relaxed);
}

ResourceTotals ReadResourceTotals() noexcept {
    ResourceTotals totals{};
    for (std::size_t index = 0; index < kResourceKindCount; ++index) {
        totals.bytes[index] = kindBytes[index].load(std::memory_order_relaxed);
        totals.count[index] = kindCount[index].load(std::memory_order_relaxed);
    }
    return totals;
}

void SetVideoMemoryAdapter(IDXGIAdapter3* adapter) noexcept {
    if (adapter == nullptr || videoMemoryAdapter != nullptr) {
        return;
    }
    adapter->AddRef();
    videoMemoryAdapter = adapter;
}

VideoMemory ReadVideoMemory() noexcept {
    if (videoMemoryAdapter == nullptr) {
        return {};
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (FAILED(videoMemoryAdapter->QueryVideoMemoryInfo(
            0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
        return {};
    }
    return {info.CurrentUsage, info.Budget};
}

ProcessCounters ReadProcessCounters() noexcept {
    static ULONGLONG lastBusy{};
    static ULONGLONG lastWall{};
    static ULONGLONG lastSystemIdle{};
    static ULONGLONG lastSystemAll{};
    static const DWORD processors =
        (std::max)(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), static_cast<DWORD>(1));

    ProcessCounters counters{};
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const auto toTicks = [](FILETIME time) noexcept {
        return (static_cast<ULONGLONG>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    // System kernel time includes idle time, so kernel + user is all time.
    FILETIME systemIdle{};
    FILETIME systemKernel{};
    FILETIME systemUser{};
    if (GetSystemTimes(&systemIdle, &systemKernel, &systemUser)) {
        const ULONGLONG idle = toTicks(systemIdle);
        const ULONGLONG all = toTicks(systemKernel) + toTicks(systemUser);
        if (lastSystemAll != 0 && all > lastSystemAll && idle >= lastSystemIdle) {
            const double allDelta = static_cast<double>(all - lastSystemAll);
            const double idleDelta = static_cast<double>(idle - lastSystemIdle);
            counters.systemCpuPercent =
                std::clamp(100.0 * (allDelta - idleDelta) / allDelta, 0.0, 100.0);
        }
        lastSystemIdle = idle;
        lastSystemAll = all;
    }
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        const ULONGLONG busy = toTicks(kernel) + toTicks(user);
        const ULONGLONG wall = toTicks(now);
        if (lastWall != 0 && wall > lastWall) {
            counters.cpuPercent = 100.0 * static_cast<double>(busy - lastBusy) /
                (static_cast<double>(wall - lastWall) * processors);
        }
        lastBusy = busy;
        lastWall = wall;
    }

    // PROCESS_MEMORY_COUNTERS_EX has both fields; _EX2 needs a newer Windows
    // and may be refused under Wine.
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory))) {
        // Windows reports private bytes in both fields; Wine fills only
        // PagefileUsage and leaves PrivateUsage at 0.
        counters.privateBytes =
            memory.PrivateUsage != 0 ? memory.PrivateUsage : memory.PagefileUsage;
        counters.workingSetBytes = memory.WorkingSetSize;
    }
    return counters;
}

}  // namespace sf::modules
