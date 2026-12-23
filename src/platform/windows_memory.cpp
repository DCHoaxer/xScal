#include "platform/windows_memory.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace sf::platform {

bool IsReadableProtection(DWORD protection) noexcept {
    if ((protection & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
    switch (protection & 0xFFU) {
    case PAGE_READONLY: case PAGE_READWRITE: case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ: case PAGE_EXECUTE_READWRITE: case PAGE_EXECUTE_WRITECOPY: return true;
    default: return false;
    }
}

bool IsExecutableProtection(DWORD protection) noexcept {
    if ((protection & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
    switch (protection & 0xFFU) {
    case PAGE_EXECUTE: case PAGE_EXECUTE_READ: case PAGE_EXECUTE_READWRITE: case PAGE_EXECUTE_WRITECOPY: return true;
    default: return false;
    }
}

bool IsExecutableAddress(VirtualQueryFn virtualQuery, const void* address) noexcept {
    if (virtualQuery == nullptr || address == nullptr) return false;
    MEMORY_BASIC_INFORMATION region{};
    return virtualQuery(address, &region, sizeof(region)) != 0 &&
        region.State == MEM_COMMIT && IsExecutableProtection(region.Protect) &&
        RegionContains(region, address, 1);
}

bool RegionContains(const MEMORY_BASIC_INFORMATION& region, const void* address, std::size_t size) noexcept {
    if (address == nullptr || size == 0 || region.RegionSize < size) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
    const auto value = reinterpret_cast<std::uintptr_t>(address);
    return value >= base && value - base <= region.RegionSize - size;
}

bool IsReadableRange(VirtualQueryFn virtualQuery, const void* address, std::size_t size) noexcept {
    if (virtualQuery == nullptr || address == nullptr || size == 0) return false;
    auto current = reinterpret_cast<std::uintptr_t>(address);
    if (size > (std::numeric_limits<std::uintptr_t>::max)() - current) return false;
    const auto end = current + size;
    while (current < end) {
        MEMORY_BASIC_INFORMATION region{};
        if (virtualQuery(reinterpret_cast<const void*>(current), &region, sizeof(region)) == 0 ||
            region.State != MEM_COMMIT || !IsReadableProtection(region.Protect) ||
            !RegionContains(region, reinterpret_cast<const void*>(current), 1)) return false;
        const auto base = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
        if (region.RegionSize > (std::numeric_limits<std::uintptr_t>::max)() - base) return false;
        const auto regionEnd = base + region.RegionSize;
        if (regionEnd <= current) return false;
        current = std::min(regionEnd, end);
    }
    return true;
}

void* AllocateNear(std::uintptr_t address, std::size_t size) noexcept
{
    constexpr std::uintptr_t kStep = 0x10000;
    constexpr std::uintptr_t kReach = 0x7FF00000;
    const std::uintptr_t start = address & ~(kStep - 1);
    for (const bool up : {false, true}) {
        std::uintptr_t at = start;
        while ((up ? at - start : start - at) < kReach) {
            MEMORY_BASIC_INFORMATION region{};
            if (VirtualQuery(reinterpret_cast<void*>(at), &region, sizeof(region)) == 0)
                break;
            if (region.State == MEM_FREE) {
                void* const memory = VirtualAlloc(reinterpret_cast<void*>(at), size,
                    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                if (memory != nullptr)
                    return memory;
                at = up ? at + kStep : at - kStep;
                continue;
            }
            const auto base = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
            at = up ? (base + region.RegionSize + kStep - 1) & ~(kStep - 1)
                    : (base - 1) & ~(kStep - 1);
        }
    }
    return nullptr;
}

bool ReplaceCode(std::uintptr_t address, std::uint64_t before, std::uint64_t after) noexcept
{
    void* const code = reinterpret_cast<void*>(address);
    DWORD previous = 0;
    if (!VirtualProtect(code, sizeof(after), PAGE_EXECUTE_READWRITE, &previous))
        return false;
    const bool written = InterlockedCompareExchange64(static_cast<volatile LONG64*>(code),
        static_cast<LONG64>(after), static_cast<LONG64>(before)) == static_cast<LONG64>(before);
    DWORD ignored = 0;
    VirtualProtect(code, sizeof(after), previous, &ignored);
    FlushInstructionCache(GetCurrentProcess(), code, sizeof(after));
    return written;
}

}
