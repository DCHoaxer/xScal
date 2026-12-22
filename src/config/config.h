#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace sf::config {

struct XScalVersion final {
    std::uint8_t major;
    std::uint8_t minor;
    std::uint8_t patch;
};

inline constexpr XScalVersion kXScalVersion{0, 6, 42};

inline constexpr std::size_t kMaximumScaleformComponentPaths = 16;
inline constexpr std::size_t kMaximumScaleformComponentPathLength = 255;

struct ScaleformConfig final {
    std::array<
        std::array<char, kMaximumScaleformComponentPathLength + 1>,
        kMaximumScaleformComponentPaths> componentPaths{};
    std::size_t componentPathCount{};

    [[nodiscard]] std::string_view ComponentPath(
        std::size_t index) const noexcept {
        return index < componentPathCount
            ? std::string_view{componentPaths[index].data()}
            : std::string_view{};
    }
};

//Default ini chatconfig values, can be overridden by the user in the xscal.ini file
struct ChatConfig final {
    bool enabled{true};
    char relayEndpoint[256]{"wss://falloutchatmod.com/relay"};

    [[nodiscard]] std::string_view Endpoint() const noexcept {
        return relayEndpoint;
    }
};

struct ProtoSyncConfig final {
    bool enabled{true};
};

enum class PerfPanelCorner {
    TopLeft,
    TopRight,
    BottomLeft,
    BottomRight,
};

struct PerfPanelConfig final {
    bool enabled{true};
    // Virtual key code; VK_OEM_3 is the ~ key on US layouts.
    std::uint8_t key{0xC0};
    bool visible{false};
    PerfPanelCorner corner{PerfPanelCorner::TopLeft};
    bool vramByKind{true};
    // A one-line FPS, CPU, GPU and memory strip shown while the panel is
    // closed. The panel's FPS OVERLAY row switches it and saves it here.
    bool overlay{false};
};

// Default ini address library values, can be overridden by the user in the xscal.ini file
struct AddressLibraryConfig final {
    bool autoUpdate{true};
};


struct FilesConfig final {
    bool overwriteInPlace{false};
};

enum class ProcessPriorityClass {
    NoChange,
    AboveNormal,
    High,
};

struct XScalPriorityConfig final {
    bool enabled{true};
    ProcessPriorityClass priority{ProcessPriorityClass::AboveNormal};
    bool autoAffinity{true};
    bool performanceCoresOnly{true};
    bool oneLogicalProcessorPerCore{false};
    std::uint32_t minimumLogicalProcessors{};

    [[nodiscard]] constexpr bool operator==(
        const XScalPriorityConfig&) const noexcept = default;
};

// Default xScalPriority settings. Other code refers to this constant, so keep
// it in sync with the member defaults above by using them directly.
inline constexpr XScalPriorityConfig kXScalPriority{};

struct RuntimeConfig final {
    ChatConfig chat{};
    ProtoSyncConfig protoSync{};
    AddressLibraryConfig addressLibrary{};
    XScalPriorityConfig xscalPriority{};
    ScaleformConfig scaleform{};
    PerfPanelConfig perfPanel{};
    FilesConfig files{};
    bool loadedFromIni{};
};

[[nodiscard]] bool ApplyXScalIni(
    std::string_view contents,
    RuntimeConfig& config) noexcept;
[[nodiscard]] bool ReadPerfPanelCorner(
    std::string_view value,
    PerfPanelCorner& corner) noexcept;
[[nodiscard]] const RuntimeConfig& GetRuntimeConfig() noexcept;

// Writes overlay=true or overlay=false into the [PerfPanel] section of
// xscal.ini: the existing overlay line is replaced, or a new one is put under
// the section heading; a missing section is added at the end. Every other
// line is kept as it was. Returns false when the file could not be written.
[[nodiscard]] bool SavePerfPanelOverlay(bool on) noexcept;

// The ini text SavePerfPanelOverlay writes for the text it read.
[[nodiscard]] std::string WithPerfPanelOverlay(std::string_view text, bool on);

}
