#pragma once

#include <Windows.h>
#include <Xinput.h>

#include <array>
#include <atomic>
#include <cstdint>

namespace sf {

class GamepadSuppressionState final {
public:
    static constexpr std::size_t kGamepadCount = XUSER_MAX_COUNT;

    [[nodiscard]] bool Suppress(
        std::uint16_t buttons,
        std::uint32_t userIndex) noexcept;
    [[nodiscard]] bool Unsuppress(
        std::uint16_t buttons,
        std::uint32_t userIndex) noexcept;
    // While analog is suppressed for a user index, Filter zeroes the triggers
    // and both sticks. Clear and Reset also release it.
    [[nodiscard]] bool SuppressAnalog(std::uint32_t userIndex) noexcept;
    [[nodiscard]] bool UnsuppressAnalog(std::uint32_t userIndex) noexcept;
    [[nodiscard]] bool IsAnalogSuppressed(
        std::uint32_t userIndex) const noexcept;
    // buttons still held when this is turned off stay hidden until released
    void SetAllHidden(bool hidden) noexcept;
    void Clear() noexcept;
    void Reset() noexcept;
    void Filter(std::uint32_t userIndex, XINPUT_STATE& state) noexcept;
    // The buttons of rawButtons to hide from the game for one report: the
    // suppressed buttons, and released buttons still held since their
    // release. Consumes the release bits of buttons not held. Filter uses it
    // for XInput, the libScePad hook for PlayStation reports.
    [[nodiscard]] std::uint16_t TakeHiddenButtons(
        std::uint32_t userIndex,
        std::uint16_t rawButtons) noexcept;

    [[nodiscard]] std::uint16_t ActiveMask(
        std::uint32_t userIndex) const noexcept;
    [[nodiscard]] std::uint16_t ReleaseMask(
        std::uint32_t userIndex) const noexcept;

private:
    [[nodiscard]] static constexpr std::uint32_t Pack(
        std::uint16_t active,
        std::uint16_t release) noexcept {
        return static_cast<std::uint32_t>(active) |
            (static_cast<std::uint32_t>(release) << 16U);
    }
    [[nodiscard]] static constexpr std::uint16_t Active(
        std::uint32_t packed) noexcept {
        return static_cast<std::uint16_t>(packed);
    }
    [[nodiscard]] static constexpr std::uint16_t Release(
        std::uint32_t packed) noexcept {
        return static_cast<std::uint16_t>(packed >> 16U);
    }

    std::array<std::atomic<std::uint32_t>, kGamepadCount> masks_{};
    std::array<std::atomic<bool>, kGamepadCount> analogSuppressed_{};
    std::atomic<bool> allHidden_{};
};

}
