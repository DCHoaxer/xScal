#pragma once

#include "config/config.h"
#include "modules/core/call_timing.hpp"
#include "modules/core/memory_counters.hpp"

#include <dxgiformat.h>

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sf::modules {

// One sample of every number the panel shows, taken twice a second.
struct PanelNumbers final {
    // Frames the game presents.
    double fps{};
    // Frames shown on screen, generated frames included; negative when the
    // Frame Generation module does not report them.
    double outputFps{-1.0};
    // The Frame Generation module's Enabled option is on.
    bool frameGenerationOn{};
    double frameAverageMs{};
    // 99th percentile frame time over the last 10 seconds.
    double frameLowMs{};
    double cpuWorkMs{};
    double presentWaitMs{};
    // Negative when no GPU timestamp pair was resolved.
    double gpuSpanMs{-1.0};
    double gpuPercent{-1.0};
    // Display refresh interval; 0 when unknown.
    double refreshMs{};
    // 0 to 100; negative when not measured yet.
    double cpuPercent{-1.0};
    // Whole PC, 0 to 100; negative when not measured yet.
    double systemCpuPercent{-1.0};
    std::uint64_t ramPrivateBytes{};
    std::uint64_t ramWorkingSetBytes{};
    std::uint64_t vramUsedBytes{};
    std::uint64_t vramBudgetBytes{};
    ResourceTotals resources{};
    // False when the resource creation hooks are off; the VRAM bar then shows
    // only the total.
    bool resourcesCounted{};
    std::uint64_t backBufferBytes{};
    // A graphics provider plugin made the device, so frame generation may show
    // more frames than the game presents.
    bool fromGraphicsProvider{};
    timing::Timings timings;
};

struct PanelAddRow final {
    std::string name;
    std::string source;
};

struct PanelPoint final {
    std::uint32_t x{};
    std::uint32_t y{};
};

// Top left corner of the overlay strip. away is the distance from the corner;
// the strip stops at the opposite edge.
[[nodiscard]] constexpr PanelPoint PlaceOverlay(PanelPoint screen, PanelPoint strip,
    config::PerfPanelCorner corner, PanelPoint away) noexcept {
    const auto place = [](std::uint32_t whole, std::uint32_t part, std::uint32_t distance, bool fromEnd) {
        const std::uint32_t space = whole > part ? whole - part : 0;
        const std::uint32_t moved = distance < space ? distance : space;
        return fromEnd ? space - moved : moved;
    };
    return {
        place(screen.x, strip.x, away.x,
            corner == config::PerfPanelCorner::TopRight || corner == config::PerfPanelCorner::BottomRight),
        place(screen.y, strip.y, away.y,
            corner == config::PerfPanelCorner::BottomLeft || corner == config::PerfPanelCorner::BottomRight)};
}

// One module option, shown as a row in the frame section in inspect mode.
struct PanelSetting final {
    // Shown as a small heading above the first row of each group.
    std::string group;
    std::string label;
    std::string value;
};

// One row of the Plugins, HUD Mods or BA2 Mods page: a plugin DLL in
// Data\XSCAL\Plugins, a line of Data\hudmodloader.ini or an archive of
// sResourceArchive2List.
struct PanelPlugin final {
    std::string name;
    // Loads at the next start: the DLL ends in .dll, the line is not
    // commented out, or the archive is in sResourceArchive2List.
    bool enabled{};
    // Its file is not in Data: drawn greyed out with NOT IN DATA in place of OFF, and it
    // cannot be turned on.
    bool missing{};
};

// The panel shows one page at a time; the tab row at the top names both.
enum class PanelPage {
    Performance,
    Plugins,
    HudMods,
    Ba2Mods,
    Hotkeys,
};

inline constexpr std::size_t kPanelPageCount = 5;

// in quarters of a key
struct PanelKeyCap final {
    std::string label;
    std::uint8_t key{};
    std::uint8_t x{};
    std::uint8_t y{};
    std::uint8_t width{};
    std::uint8_t height{};
};

struct PanelHotkey final {
    std::size_t user{};
    std::string action;
    std::string keys;
    std::uint8_t key{};
    bool conflict{};
    bool described{true};
    std::string owner;
    std::uint8_t modKey{};
    std::string modKeyName;
};

struct PanelKeyUser final {
    std::string name;
    std::string keyNames;
    std::size_t otherKeys{};
    bool detected{};
    bool conflict{};
};

struct PanelHotkeys final {
    std::vector<PanelKeyCap> caps;
    std::vector<PanelHotkey> hotkeys;
    std::vector<PanelKeyUser> users;
};

// A part of the painted bitmap, in bitmap pixels.
struct PanelRect final {
    std::uint32_t x{};
    std::uint32_t y{};
    std::uint32_t width{};
    std::uint32_t height{};
};

// Paints the performance panel into a CPU bitmap with GDI. Used only from the
// thread that calls Present.
class PanelPainter final {
public:
    PanelPainter() noexcept;
    ~PanelPainter();
    PanelPainter(const PanelPainter&) = delete;
    PanelPainter& operator=(const PanelPainter&) = delete;

    // Texts of the small line under the graphs: the game's version on the
    // left, xScal's on the right.
    void SetVersions(std::string_view game, std::string_view xscal) noexcept;

    // Rows shown under the frame numbers by the next Paint; empty hides them.
    void SetSettings(std::vector<PanelSetting> settings) noexcept;

    // The option row drawn marked, or nullopt for none.
    void SetSelectedSetting(std::optional<std::size_t> index) noexcept;

    // The page the next Paint draws.
    void SetPage(PanelPage page) noexcept;

    // Rows of the Plugins page, in the order given.
    void SetPlugins(std::vector<PanelPlugin> plugins) noexcept;

    // Rows of the HUD Mods page, in the order of hudmodloader.ini, and the line under them:
    // empty, or what the last add did; failed draws it in the error colour.
    void SetHudMods(std::vector<PanelPlugin> mods, std::string status, bool failed) noexcept;

    // Rows of the BA2 Mods page, in load order, and the line under them: empty,
    // or what the last change did ("APPLYING", an error).
    // failed draws the line in the error colour.
    void SetBa2Mods(std::vector<PanelPlugin> mods, std::string status, bool failed) noexcept;

    void SetAddRows(std::optional<std::vector<PanelAddRow>> rows) noexcept;

    void SetHotkeys(PanelHotkeys hotkeys) noexcept;

    void SetHoveredKey(std::optional<std::size_t> cap) noexcept;

    [[nodiscard]] std::optional<std::size_t> KeyNear(PanelPoint point) const noexcept;

    void SetPickedHotkey(std::optional<std::size_t> hotkey, bool waitsForKey) noexcept;

    void SetHotkeyStatus(std::string status) noexcept;

    // The row of the Plugins, HUD Mods or BA2 Mods page drawn marked, or nullopt for none.
    void SetSelectedPlugin(std::optional<std::size_t> index) noexcept;

    // Draws the tab row marked; Left and Right then switch pages.
    void SetTabsSelected(bool selected) noexcept;

    // The next Paint draws only the one-line overlay strip: FPS, frame time,
    // CPU, GPU, VRAM and RAM.
    void SetCompact(bool compact) noexcept;

    void SetStripTimings(bool shown) noexcept;

    // Adds one sample to the graph history and keeps it for the next Paint.
    void AddSample(const PanelNumbers& numbers) noexcept;

    // Paints the panel for an output of outputWidth x outputHeight. cursor is
    // the inspect-mode cursor in panel pixels, or nullopt outside inspect mode;
    // the part of a bar under it is described below the bars. Returns false
    // when nothing could be painted.
    [[nodiscard]] bool Paint(
        std::uint32_t outputWidth,
        std::uint32_t outputHeight,
        std::optional<PanelPoint> cursor) noexcept;

    // Size of the bitmap of the last Paint, and how many of its rows are used.
    [[nodiscard]] std::uint32_t Width() const noexcept;
    [[nodiscard]] std::uint32_t Height() const noexcept;
    [[nodiscard]] std::uint32_t DrawnHeight() const noexcept;

    // The part of the bitmap the last Paint used.
    [[nodiscard]] PanelRect Box() const noexcept;
    [[nodiscard]] PanelRect SideBox() const noexcept;
    [[nodiscard]] PanelRect ListBox() const noexcept;

    // Converts the last painted bitmap to format (the back buffer's format)
    // into out, rows pitch bytes apart. Returns false for formats it cannot
    // write or when out is too small.
    [[nodiscard]] bool Pack(
        DXGI_FORMAT format, std::span<std::uint8_t> out, std::size_t pitch) const noexcept;

    [[nodiscard]] PanelPoint Place(
        std::uint32_t outputWidth, std::uint32_t outputHeight, bool right) const noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

// Bytes per pixel Pack writes for format, 0 when it cannot write format.
[[nodiscard]] std::uint32_t PackedPixelBytes(DXGI_FORMAT format) noexcept;

}  // namespace sf::modules
