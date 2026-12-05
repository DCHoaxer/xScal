#include "input/scepad_report.hpp"

#include <array>

namespace sf {
namespace {

constexpr std::uint16_t kSonyVendorId = 0x054C;

// XInput button bits (Xinput.h), kept here so the report code has no Windows
// header.
constexpr std::uint16_t kDpadUp = 0x0001;
constexpr std::uint16_t kDpadDown = 0x0002;
constexpr std::uint16_t kDpadLeft = 0x0004;
constexpr std::uint16_t kDpadRight = 0x0008;
constexpr std::uint16_t kDpadAll = kDpadUp | kDpadDown | kDpadLeft | kDpadRight;

// Byte offsets of one report layout, counted from the report ID byte.
struct ReportLayout final {
    std::uint8_t reportId;
    std::size_t size;
    // Left X, left Y, right X, right Y.
    std::size_t sticks;
    // L2, R2.
    std::size_t triggers;
    // Hat in the low nibble, Square, Cross, Circle, Triangle above it.
    std::size_t faceButtons;
    // L1, R1, L2, R2, Share/Create, Options, L3, R3.
    std::size_t shoulderButtons;
};

// From libScePad's parsers in Fallout 76 1.7.28.11 (DualSense 0x143088260,
// DualShock 4 0x143088710). Bluetooth DualSense moves the data one byte,
// Bluetooth DualShock 4 two bytes.
constexpr ReportLayout kDualSenseUsb{0x01, kScePadUsbReportSize, 1, 5, 8, 9};
constexpr ReportLayout kDualSenseBluetooth{
    0x31, kScePadBluetoothReportSize, 2, 6, 9, 10};
constexpr ReportLayout kDualShock4Usb{0x01, kScePadUsbReportSize, 1, 8, 5, 6};
constexpr ReportLayout kDualShock4Bluetooth{
    0x11, kScePadBluetoothReportSize, 3, 10, 7, 8};

// Hat values 0 to 7 run clockwise from up; 8 and above mean released.
constexpr std::array<std::uint16_t, 8> kHatDirections{
    kDpadUp,
    kDpadUp | kDpadRight,
    kDpadRight,
    kDpadDown | kDpadRight,
    kDpadDown,
    kDpadDown | kDpadLeft,
    kDpadLeft,
    kDpadUp | kDpadLeft,
};
constexpr std::uint8_t kHatReleased = 8;

struct ButtonBit final {
    std::uint8_t mask;
    std::uint16_t xinput;
};

// Face byte above the hat nibble: Square, Cross, Circle, Triangle.
constexpr std::array<ButtonBit, 4> kFaceBits{{
    {0x10, 0x4000},  // X
    {0x20, 0x1000},  // A
    {0x40, 0x2000},  // B
    {0x80, 0x8000},  // Y
}};
// Shoulder byte. L2 and R2 (0x04, 0x08) have no XInput button bit.
constexpr std::array<ButtonBit, 6> kShoulderBits{{
    {0x01, 0x0100},  // LEFT_SHOULDER
    {0x02, 0x0200},  // RIGHT_SHOULDER
    {0x10, 0x0020},  // BACK
    {0x20, 0x0010},  // START
    {0x40, 0x0040},  // LEFT_THUMB
    {0x80, 0x0080},  // RIGHT_THUMB
}};
constexpr std::uint8_t kDigitalTriggers = 0x04 | 0x08;
constexpr std::uint8_t kStickCentre = 0x80;

[[nodiscard]] const ReportLayout* FindLayout(
    PlayStationPad pad,
    bool bluetooth,
    std::span<const std::uint8_t> report) noexcept {
    const ReportLayout& layout = pad == PlayStationPad::DualSense
        ? (bluetooth ? kDualSenseBluetooth : kDualSenseUsb)
        : (bluetooth ? kDualShock4Bluetooth : kDualShock4Usb);
    // A Bluetooth pad sends short 0x01 reports until it is asked for full
    // ones; libScePad reads those without a CRC and they are left as they are.
    if (report.size() < layout.size || report[0] != layout.reportId) {
        return nullptr;
    }
    return &layout;
}

[[nodiscard]] std::uint8_t EncodeHat(std::uint16_t directions) noexcept {
    for (std::size_t value = 0; value < kHatDirections.size(); ++value) {
        if (kHatDirections[value] == directions) {
            return static_cast<std::uint8_t>(value);
        }
    }
    return kHatReleased;
}

[[nodiscard]] constexpr std::array<std::uint32_t, 256> MakeCrcTable() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < table.size(); ++i) {
        std::uint32_t value = i;
        for (int bit = 0; bit < 8; ++bit) {
            value = (value & 1U) != 0 ? (value >> 1U) ^ 0xEDB88320U : value >> 1U;
        }
        table[i] = value;
    }
    return table;
}

constexpr std::array<std::uint32_t, 256> kCrcTable = MakeCrcTable();
constexpr std::uint8_t kInputReportCrcSeed = 0xA1;

}  // namespace

std::optional<PlayStationPad> FindPlayStationPad(
    std::uint16_t vendorId,
    std::uint16_t productId) noexcept {
    if (vendorId != kSonyVendorId) {
        return std::nullopt;
    }
    switch (productId) {
    case 0x05C4:
    case 0x09CC:
        return PlayStationPad::DualShock4;
    case 0x0CE6:
    case 0x0DF2:  // DualSense Edge
        return PlayStationPad::DualSense;
    default:
        return std::nullopt;
    }
}

std::optional<std::uint16_t> ReadScePadReportButtons(
    PlayStationPad pad,
    bool bluetooth,
    std::span<const std::uint8_t> report) noexcept {
    const ReportLayout* layout = FindLayout(pad, bluetooth, report);
    if (layout == nullptr) {
        return std::nullopt;
    }
    const std::uint8_t face = report[layout->faceButtons];
    const std::uint8_t shoulder = report[layout->shoulderButtons];
    const std::uint8_t hat = face & 0x0F;
    std::uint16_t buttons = hat < kHatDirections.size() ? kHatDirections[hat] : 0;
    for (const ButtonBit& bit : kFaceBits) {
        if ((face & bit.mask) != 0) {
            buttons |= bit.xinput;
        }
    }
    for (const ButtonBit& bit : kShoulderBits) {
        if ((shoulder & bit.mask) != 0) {
            buttons |= bit.xinput;
        }
    }
    return buttons;
}

bool ClearScePadReportInput(
    PlayStationPad pad,
    bool bluetooth,
    std::span<std::uint8_t> report,
    std::uint16_t buttons,
    bool centerAnalog) noexcept {
    const ReportLayout* layout = FindLayout(pad, bluetooth, report);
    if (layout == nullptr) {
        return false;
    }
    std::uint8_t& face = report[layout->faceButtons];
    std::uint8_t& shoulder = report[layout->shoulderButtons];
    const std::uint8_t oldFace = face;
    const std::uint8_t oldShoulder = shoulder;

    const std::uint8_t hat = face & 0x0F;
    if (hat < kHatDirections.size() && (buttons & kDpadAll) != 0) {
        const auto kept = static_cast<std::uint16_t>(kHatDirections[hat] & ~buttons);
        face = static_cast<std::uint8_t>((face & 0xF0) | EncodeHat(kept));
    }
    for (const ButtonBit& bit : kFaceBits) {
        if ((buttons & bit.xinput) != 0) {
            face = static_cast<std::uint8_t>(face & ~bit.mask);
        }
    }
    for (const ButtonBit& bit : kShoulderBits) {
        if ((buttons & bit.xinput) != 0) {
            shoulder = static_cast<std::uint8_t>(shoulder & ~bit.mask);
        }
    }
    bool changed = face != oldFace || shoulder != oldShoulder;
    if (centerAnalog) {
        shoulder = static_cast<std::uint8_t>(shoulder & ~kDigitalTriggers);
        for (std::size_t i = 0; i < 4; ++i) {
            changed = changed || report[layout->sticks + i] != kStickCentre;
            report[layout->sticks + i] = kStickCentre;
        }
        for (std::size_t i = 0; i < 2; ++i) {
            changed = changed || report[layout->triggers + i] != 0;
            report[layout->triggers + i] = 0;
        }
        changed = changed || shoulder != oldShoulder;
    }
    if (changed && bluetooth) {
        const std::uint32_t crc =
            ScePadBluetoothReportCrc(report.first(layout->size));
        const std::size_t at = layout->size - 4;
        for (std::size_t i = 0; i < 4; ++i) {
            report[at + i] = static_cast<std::uint8_t>(crc >> (8 * i));
        }
    }
    return true;
}

std::uint32_t ScePadBluetoothReportCrc(
    std::span<const std::uint8_t> report) noexcept {
    std::uint32_t crc = 0xFFFFFFFFU;
    const auto add = [&crc](std::uint8_t byte) noexcept {
        crc = (crc >> 8U) ^ kCrcTable[(crc ^ byte) & 0xFFU];
    };
    add(kInputReportCrcSeed);
    const std::size_t covered = report.size() >= 4 ? report.size() - 4 : 0;
    for (std::size_t i = 0; i < covered; ++i) {
        add(report[i]);
    }
    return ~crc;
}

}  // namespace sf
