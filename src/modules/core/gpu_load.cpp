#include "modules/core/gpu_load.hpp"

#include "platform/diagnostics.hpp"

#include <Windows.h>
#include <dxgi.h>

#include <atomic>
#include <string>
#include <string_view>
#include <thread>

namespace sf::modules {
namespace {

constexpr UINT kNvidiaVendor = 0x10DE;
constexpr DWORD kReadIntervalMs = 500;

using NvmlDevice = void*;
struct NvmlUtilization final {
    unsigned int gpu;
    unsigned int memory;
};
struct NvmlPciInfo final {
    char shortBusId[16];
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;
    unsigned int pciSubsystemId;
    char busId[32];
};
using NvmlInit = int (*)();
using NvmlGetCount = int (*)(unsigned int*);
using NvmlGetHandle = int (*)(unsigned int, NvmlDevice*);
using NvmlGetPciInfo = int (*)(NvmlDevice, NvmlPciInfo*);
using NvmlGetUtilization = int (*)(NvmlDevice, NvmlUtilization*);

std::atomic<int> gpuPercent{-1};

template <typename Function>
[[nodiscard]] Function find(HMODULE library, const char* name) noexcept {
    return reinterpret_cast<Function>(::GetProcAddress(library, name));
}

// Proton hides nvml.dll in its own folder, WINEDLLDIR0, 1, ... are the treasure map
[[nodiscard]] HMODULE loadNvml() noexcept {
    const HMODULE library = ::LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (library != nullptr)
        return library;
    try {
        for (int index = 0;; ++index) {
            std::wstring folder(1024, L'\0');
            const DWORD length = ::GetEnvironmentVariableW(
                (L"WINEDLLDIR" + std::to_wstring(index)).c_str(), folder.data(), static_cast<DWORD>(folder.size()));
            if (length == 0)
                return nullptr;
            if (length >= folder.size())
                continue;
            folder.resize(length);
            constexpr std::wstring_view kNtPrefix = L"\\??\\";
            if (folder.starts_with(kNtPrefix))
                folder.erase(0, kNtPrefix.size());
            const std::wstring file = folder + L"\\x86_64-windows\\nvml.dll";
            if (::GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES)
                continue;
            if (const HMODULE found = ::LoadLibraryW(file.c_str()))
                return found;
        }
    } catch (...) {
        return nullptr;
    }
}

void readLoads(unsigned int pciDeviceId) noexcept {
    const HMODULE library = loadNvml();
    if (library == nullptr) {
        DiagnosticLog("xScal GPU load: nvml.dll was not found; GPU load is not shown");
        return;
    }
    const auto init = find<NvmlInit>(library, "nvmlInit_v2");
    const auto getCount = find<NvmlGetCount>(library, "nvmlDeviceGetCount_v2");
    const auto getHandle = find<NvmlGetHandle>(library, "nvmlDeviceGetHandleByIndex_v2");
    const auto getPciInfo = find<NvmlGetPciInfo>(library, "nvmlDeviceGetPciInfo_v3");
    const auto getUtilization = find<NvmlGetUtilization>(library, "nvmlDeviceGetUtilizationRates");
    if (init == nullptr || getCount == nullptr || getHandle == nullptr || getPciInfo == nullptr ||
        getUtilization == nullptr || init() != 0) {
        DiagnosticLog("xScal GPU load: nvml.dll did not start; GPU load is not shown");
        return;
    }
    NvmlDevice card{};
    unsigned int count{};
    (void)getCount(&count);
    for (unsigned int index = 0; index < count && card == nullptr; ++index) {
        NvmlDevice each{};
        NvmlPciInfo info{};
        if (getHandle(index, &each) == 0 && getPciInfo(each, &info) == 0 && info.pciDeviceId == pciDeviceId)
            card = each;
    }
    if (card == nullptr) {
        DiagnosticLog("xScal GPU load: the game's card is not in nvml.dll; GPU load is not shown");
        return;
    }
    for (;;) {
        NvmlUtilization load{};
        gpuPercent.store(getUtilization(card, &load) == 0 ? static_cast<int>(load.gpu) : -1,
            std::memory_order_relaxed);
        ::Sleep(kReadIntervalMs);
    }
}

}  // namespace

void StartGpuLoadReads(IDXGIAdapter* adapter) noexcept {
    static std::atomic<bool> started{};
    DXGI_ADAPTER_DESC desc{};
    if (adapter == nullptr || started.exchange(true) || FAILED(adapter->GetDesc(&desc)) ||
        desc.VendorId != kNvidiaVendor)
        return;
    try {
        std::thread(readLoads, desc.DeviceId << 16 | desc.VendorId).detach();
    } catch (...) {
        DiagnosticLog("xScal GPU load: the thread could not be started; GPU load is not shown");
    }
}

double ReadGpuPercent() noexcept {
    return gpuPercent.load(std::memory_order_relaxed);
}

}  // namespace sf::modules
