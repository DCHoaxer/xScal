#pragma once

#include "hook/vtable_hook.hpp"
#include "input/hid_gamepad.hpp"
#include "input/input_state.hpp"

#include <Windows.h>
#include <Xinput.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>

namespace sf {

// Export ordinals shared by the XInput DLLs. Fallout imports all three from
// xinput1_3.dll by ordinal.
enum class XInputFunction : WORD {
    GetState = 2,
    SetState = 3,
    GetCapabilities = 4,
};

using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using XInputSetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);
using XInputGetCapabilitiesFn =
    DWORD(WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);
using XInputImportResolver = std::uintptr_t(*)(
    std::uintptr_t moduleBase,
    VtableHookPlatform::VirtualQueryFn virtualQuery,
    XInputFunction function) noexcept;
// Gamepads the game cannot read itself. Returns false when no gamepad has
// padIndex.
using ForwardedGamepadQuery = bool(*)(
    std::size_t padIndex,
    InputState::GamepadSnapshot& snapshot) noexcept;

// Returns the RVA of the import slot for function, or 0 when the module does
// not import it from an XInput DLL.
[[nodiscard]] std::uintptr_t FindXInputImport(
    std::uintptr_t moduleBase,
    VtableHookPlatform::VirtualQueryFn virtualQuery,
    XInputFunction function) noexcept;

// Returns the RVA of the import slot of functionName from moduleName (case
// ignored), or 0 when the module does not import it by name.
[[nodiscard]] std::uintptr_t FindNamedImport(
    std::uintptr_t moduleBase,
    VtableHookPlatform::VirtualQueryFn virtualQuery,
    std::string_view moduleName,
    std::string_view functionName) noexcept;

// Asking XInput for an index without a controller is slow, so xinput1_4 is asked about an empty index
// only once a second.
class EmptyIndexTimer final {
public:
    [[nodiscard]] bool IsDue(DWORD userIndex, ULONGLONG now) const noexcept {
        if (userIndex >= nextCheck_.size())
            return true;
        return now >= nextCheck_[userIndex].load(std::memory_order_relaxed);
    }
    void Record(DWORD userIndex, bool connected, ULONGLONG now) noexcept {
        if (userIndex < nextCheck_.size())
            nextCheck_[userIndex].store(connected ? 0 : now + kRetryMs, std::memory_order_relaxed);
    }

    static constexpr ULONGLONG kRetryMs = 1000;

private:
    std::array<std::atomic<ULONGLONG>, XUSER_MAX_COUNT> nextCheck_{};
};

class GamepadInputFilterController final {
public:
    explicit GamepadInputFilterController(
        VtableHookPlatform platform = SystemVtableHookPlatform(),
        XInputImportResolver resolver = &FindXInputImport,
        ForwardedGamepadQuery forwardedGamepadQuery =
            &ReadBluetoothDualShock4State) noexcept;

    GamepadInputFilterController(const GamepadInputFilterController&) = delete;
    GamepadInputFilterController& operator=(
        const GamepadInputFilterController&) = delete;

    // Replaces the XInputGetState import slot, and the XInputGetCapabilities
    // and XInputSetState slots when the module imports them. Also replaces
    // the ReadFile, GetOverlappedResultEx and HidD_GetAttributes slots, so
    // suppressed buttons are removed from the PlayStation pad reports the
    // game's libScePad reads.
    [[nodiscard]] VtableHookStatus Install(std::uintptr_t moduleBase) noexcept;
    [[nodiscard]] VtableHookStatus Restore() noexcept;
    [[nodiscard]] bool IsActive() const noexcept;

    // Returns the gamepads from forwardedGamepadQuery to the game at the
    // indices its XInput leaves empty. Fallout finds a controller with
    // XInputGetCapabilities, so this needs that slot.
    [[nodiscard]] bool ForwardGamepads() noexcept;
    // Writes 1 to the libScePad Bluetooth flag at flagAddress whenever the
    // game calls XInputGetCapabilities or XInputGetState and the flag is not
    // 1. ScePadInit sets it to 0.
    [[nodiscard]] bool EnableScePadBluetooth(std::uintptr_t flagAddress) noexcept;
    // Asks xinput1_4.dll for any index the game's XInput reports empty.
    // Steam Input hooks only the highest XInput version loaded in the
    // process, and xScal loads xinput1_4, so the game's older xinput1_3
    // never returns Steam Input's virtual controller.
    [[nodiscard]] bool ReadEmptyIndicesFromXInput14() noexcept;

private:
    void InstallScePadSlots(std::uintptr_t moduleBase) noexcept;
    void RestoreScePadSlots() noexcept;

    VtableHookPlatform platform_;
    XInputImportResolver resolver_{};
    ForwardedGamepadQuery forwardedGamepadQuery_{};
    VtableHook getStateHook_;
    VtableHook getCapabilitiesHook_;
    VtableHook setStateHook_;
    VtableHook readFileHook_;
    VtableHook overlappedResultHook_;
    VtableHook hidAttributesHook_;
    mutable std::mutex lifecycleMutex_;
};

[[nodiscard]] bool SuppressGamepadButtonsForGame(
    std::uint16_t buttons,
    std::uint32_t userIndex) noexcept;
[[nodiscard]] bool UnsuppressGamepadButtonsForGame(
    std::uint16_t buttons,
    std::uint32_t userIndex) noexcept;
[[nodiscard]] bool SuppressGamepadAnalogForGame(
    std::uint32_t userIndex) noexcept;
[[nodiscard]] bool UnsuppressGamepadAnalogForGame(
    std::uint32_t userIndex) noexcept;
[[nodiscard]] bool ClearGamepadSuppressionsForGame() noexcept;
void HideGamepadsFromGame(bool hidden) noexcept;

[[nodiscard]] DWORD WINAPI HookedXInputGetState(
    DWORD userIndex,
    XINPUT_STATE* state) noexcept;
[[nodiscard]] DWORD WINAPI HookedXInputGetCapabilities(
    DWORD userIndex,
    DWORD flags,
    XINPUT_CAPABILITIES* capabilities) noexcept;
[[nodiscard]] DWORD WINAPI HookedXInputSetState(
    DWORD userIndex,
    XINPUT_VIBRATION* vibration) noexcept;

}
