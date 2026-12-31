#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace sf::datamanager {

// Feed manager. Steam 1.7.28.16: RegisterFeed 0x3224770, FlushFeeds 0x3224DA0.
inline constexpr std::size_t kManagerLockOffset = 0x4;
inline constexpr std::size_t kManagerFeedMapOffset = 0x10;
// Feeds that changed since the last flush, by the same key.
inline constexpr std::size_t kManagerChangedMapOffset = 0x20;
inline constexpr std::size_t kNodeLeftOffset = 0x0;
inline constexpr std::size_t kNodeParentOffset = 0x8;
inline constexpr std::size_t kNodeRightOffset = 0x10;
inline constexpr std::size_t kNodeIsNilOffset = 0x19;
inline constexpr std::size_t kNodeProviderOffset = 0x20;
inline constexpr std::size_t kNodeNameOffset = 0x28;
inline constexpr std::size_t kMaximumMapSteps = 4096;

// The newer feeds are a LocalDataShuttle at the end of a UiFlashStructure<T>,
// right behind the vector of its bindings.
inline constexpr std::size_t kFlashBindingsBeforeShuttle = 0x18;
inline constexpr std::size_t kFlashBindingSize = 0x30;
inline constexpr std::size_t kShuttleStructureOffset = 0x48;

// These read game memory without checks, so call them inside __try. They are not
// noexcept, so a fault gets there.
template <class T>
[[nodiscard]] T Load(std::uintptr_t address) {
    return *reinterpret_cast<const volatile T*>(address);
}

[[nodiscard]] inline std::string_view LoadStdString(std::uintptr_t address, std::size_t maximumLength = 256) {
    const auto length = Load<std::size_t>(address + 0x10);
    const auto capacity = Load<std::size_t>(address + 0x18);
    if (length > maximumLength || capacity < length) {
        return {};
    }
    return {reinterpret_cast<const char*>(capacity > 15 ? Load<std::uintptr_t>(address) : address), length};
}

// The class name from the MSVC type info behind a vtable.
[[nodiscard]] inline std::string_view LoadClassName(std::uintptr_t vtable) {
    const auto locator = Load<std::uintptr_t>(vtable - sizeof(std::uintptr_t));
    const auto moduleBase = locator - Load<std::uint32_t>(locator + 0x14);
    const auto* const name = reinterpret_cast<const char*>(
        moduleBase + Load<std::uint32_t>(locator + 0xC) + 0x10);
    return {name, strnlen(name, 512)};
}

[[nodiscard]] inline bool IsShuttle(std::uintptr_t provider) {
    return LoadClassName(Load<std::uintptr_t>(provider)).starts_with(".?AVLocalDataShuttle@");
}

[[nodiscard]] inline bool IsNil(std::uintptr_t node) {
    return Load<std::uint8_t>(node + kNodeIsNilOffset) != 0;
}

[[nodiscard]] inline std::uintptr_t NextNode(std::uintptr_t node) {
    auto next = Load<std::uintptr_t>(node + kNodeRightOffset);
    if (!IsNil(next)) {
        for (auto left = Load<std::uintptr_t>(next); !IsNil(left); left = Load<std::uintptr_t>(next)) {
            next = left;
        }
        return next;
    }
    next = Load<std::uintptr_t>(node + kNodeParentOffset);
    while (!IsNil(next) && node == Load<std::uintptr_t>(next + kNodeRightOffset)) {
        node = next;
        next = Load<std::uintptr_t>(next + kNodeParentOffset);
    }
    return next;
}

}  // namespace sf::datamanager
