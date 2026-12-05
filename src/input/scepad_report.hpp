#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace sf {

// Input report layouts of the PlayStation pads Fallout's libScePad reads
// (RE/scepad_bluetooth_controllers.md, "Report filter").
enum class PlayStationPad : std::uint8_t {
    DualShock4,
    DualSense,
};

// libScePad reads 32 reports at a time: 64 bytes each over USB, 78 over
// Bluetooth.
inline constexpr std::size_t kScePadUsbReportSize = 64;
inline constexpr std::size_t kScePadBluetoothReportSize = 78;
inline constexpr std::uint32_t kScePadUsbReadSize = 0x800;
inline constexpr std::uint32_t kScePadBluetoothReadSize = 0x9C0;

// The layout for a HID device, or nullopt when libScePad does not read it as
// a DualShock 4 or DualSense.
[[nodiscard]] std::optional<PlayStationPad> FindPlayStationPad(
    std::uint16_t vendorId,
    std::uint16_t productId) noexcept;

// Pressed buttons of one input report as XInput button bits, or nullopt when
// report is not a full input report of pad.
[[nodiscard]] std::optional<std::uint16_t> ReadScePadReportButtons(
    PlayStationPad pad,
    bool bluetooth,
    std::span<const std::uint8_t> report) noexcept;

// Releases buttons (XInput button bits) in one input report. With
// centerAnalog the sticks are centred and the triggers released as well. A
// changed Bluetooth report gets a new CRC32, which libScePad checks. Returns
// false when report is not a full input report of pad.
bool ClearScePadReportInput(
    PlayStationPad pad,
    bool bluetooth,
    std::span<std::uint8_t> report,
    std::uint16_t buttons,
    bool centerAnalog) noexcept;

// CRC32 of a Bluetooth input report as libScePad checks it: one 0xA1 byte,
// then every report byte but the last four, which hold the result.
[[nodiscard]] std::uint32_t ScePadBluetoothReportCrc(
    std::span<const std::uint8_t> report) noexcept;

}  // namespace sf
