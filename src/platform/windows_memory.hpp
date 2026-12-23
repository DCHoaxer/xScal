#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>

namespace sf::platform {

using VirtualQueryFn = SIZE_T(WINAPI*)(LPCVOID, PMEMORY_BASIC_INFORMATION, SIZE_T);

[[nodiscard]] bool IsReadableProtection(DWORD protection) noexcept;
[[nodiscard]] bool IsExecutableProtection(DWORD protection) noexcept;
[[nodiscard]] bool IsExecutableAddress(VirtualQueryFn virtualQuery, const void* address) noexcept;
[[nodiscard]] bool RegionContains(const MEMORY_BASIC_INFORMATION& region, const void* address, std::size_t size) noexcept;
[[nodiscard]] bool IsReadableRange(VirtualQueryFn virtualQuery, const void* address, std::size_t size) noexcept;
// Writable memory that a 32-bit jump at address can reach, or nullptr.
[[nodiscard]] void* AllocateNear(std::uintptr_t address, std::size_t size) noexcept;
// Swaps one aligned qword of code, so other threads see it old or new.
[[nodiscard]] bool ReplaceCode(std::uintptr_t address, std::uint64_t before, std::uint64_t after) noexcept;

}
