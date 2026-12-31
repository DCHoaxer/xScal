#include "modules/core/perf_panel.hpp"

#include "api/events.hpp"
#include "config/config.h"
#include "config/target_profile.hpp"
#include "input/hotkey_table.hpp"
#include "input/input_state.hpp"
#include "input/xinput_hook.hpp"
#include "modules/console/console.hpp"
#include "modules/core/frame_timing.hpp"
#include "modules/core/gpu_load.hpp"
#include "modules/core/ba2_mod_list.hpp"
#include "modules/core/ba2_mod_switch.hpp"
#include "modules/core/call_timing.hpp"
#include "modules/core/hotkey_page.hpp"
#include "modules/core/hud_mod_list.hpp"
#include "modules/core/hud_mod_loader.hpp"
#include "modules/core/hud_mod_reload.hpp"
#include "modules/core/loading_screen.hpp"
#include "modules/core/memory_counters.hpp"
#include "modules/core/perf_panel_blend.hpp"
#include "modules/core/perf_panel_paint.hpp"
#include "platform/diagnostics.hpp"
#include "platform/win32_file.hpp"
#include "plugins/plugins.hpp"
#include "xscal/plugin_api.h"

#include <Windows.h>
#include <d3d11.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sf::modules {
namespace {

// Samples are taken twice a second.
constexpr double kSampleIntervalMs = 500.0;
// The 1 % low is taken over this much recent play.
constexpr double kPercentileWindowMs = 10000.0;
// The display refresh rate is read again every this many samples.
constexpr std::uint32_t kRefreshReadSamples = 20;
// The suppression of the toggle key is applied again this often, because other
// plugins that use the same key can lift it when they unsuppress it.
constexpr std::uint32_t kSuppressFrames = 120;
constexpr std::size_t kFrameBufferSize = 1023;
// The module whose options the frame section lists in inspect mode.
constexpr std::string_view kFrameGenerationModule = "fallout76_dlss_frame_gen";
// The XSCAL tab's own row, listed before the Frame Generation options.
constexpr char kOverlayOptionId[] = "xScal.Overlay";
constexpr char kOverlayTimingsOptionId[] = "xScal.OverlayTimings";
constexpr char kOverlayCornerOptionId[] = "xScal.OverlayCorner";
// sent when a mod opens a window, the others close theirs
constexpr char kWindowOpenedEvent[] = "ModWindow.Opened";
constexpr std::string_view kWindowName = "xScal";

// Interval of the primary display's refresh, 0 when unknown.
[[nodiscard]] double ReadRefreshIntervalMs() noexcept {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) ||
        mode.dmDisplayFrequency <= 1) {
        return 0.0;
    }
    return 1000.0 / mode.dmDisplayFrequency;
}

// The picture on the card, in the back buffer's format, copied onto every
// presented frame while the panel is shown.
struct Picture final {
    ID3D11Texture2D* texture{};
    // Not owned; compared only, so the picture is remade for another device.
    ID3D11Device* device{};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    std::uint32_t width{};
    std::uint32_t height{};

    void release() noexcept {
        if (texture != nullptr) {
            texture->Release();
        }
        *this = {};
    }
};

// All state is used only from the presenting thread.
// A DLL in Data\XSCAL\Plugins. The loader skips names ending in
// .dll_disabled, so turning a plugin off renames its file to that.
struct PluginFile final {
    // File name without .dll or .dll_disabled.
    std::wstring name;
    bool enabled{};
};

// A mod line of Data\hudmodloader.ini. HUD Mod Loader skips lines that start
// with ; so turning a mod off comments its line out and keeps its place in
// the load order.
constexpr std::size_t kNoLine = static_cast<std::size_t>(-1);

constexpr double kSlideMs = 180.0;
constexpr double kLongestSlideStepMs = 100.0;

struct HudModLine final {
    std::size_t line{};
    std::string name;
    // The name as the SWF file is spelled, or as the line has it when no file was found.
    std::string shown;
    bool enabled{};
    // No SWF of this name in Data\Interface or the archives; HUD Mod Loader cannot load it.
    bool missing{};
};

struct PanelState final {
    InputState* input{};
    PanelPainter painter;
    Picture picture;
    PanelBlend blend;
    std::vector<std::uint8_t> packed;

    bool shown{};
    double slide{};
    double sideSlide{};
    LARGE_INTEGER lastSlide{};
    // The one-line strip shown while the panel is closed.
    bool overlay{};
    bool overlayTimings{};
    config::PerfPanelCorner overlayCorner{};
    bool inspecting{};
    bool keyWasDown{};
    bool escapeWasDown{};
    bool deleteWasDown{};
    bool enterWasDown{};
    bool needsPaint{true};
    bool needsUpload{};
    std::uint32_t framesUntilSuppress{};
    std::uint32_t samplesUntilRefreshRead{};
    double refreshMs{};
    double ticksPerMs{1.0};
    LARGE_INTEGER lastSample{};
    std::uint32_t finishedLoads{};
    // The panel key after ResolvePanelKey. The menu hint reads key and layout
    // from the UI thread, hence the atomics.
    std::atomic<std::uint8_t> key{};
    std::atomic<HKL> layout{};
    // What xscal.ini asked for, kept so a layout switch can map it again.
    std::uint8_t configuredKey{};
    // Thread of the game window; its layout is the one that turns key presses
    // into key codes. 0 until the first frame.
    DWORD windowThread{};
    std::uint32_t outputWidth{};
    std::uint32_t outputHeight{};
    // Inspect-mode cursor in panel pixels.
    double cursorX{};
    double cursorY{};
    // The options the frame section shows, in the order of its rows.
    std::vector<XScalPluginOptionV2> options;
    // The option the arrow keys change in inspect mode.
    std::size_t selected{};
    PanelPage page{PanelPage::Performance};
    // Up from the first row selects the tab row; Left and Right then switch
    // pages instead of changing a row.
    bool tabsSelected{true};
    std::wstring pluginDirectory;
    std::vector<PluginFile> plugins;
    std::size_t selectedPlugin{};
    std::vector<HudModLine> hudMods;
    std::size_t selectedHudMod{};
    std::vector<Ba2ModRow> ba2Mods;
    // Rows ba2Mods.size() is the ADD ARCHIVE row.
    std::size_t selectedBa2Mod{};
    std::string ba2Status;
    bool ba2StatusFailed{};
    bool adding{};
    std::vector<PanelAddRow> addRows;
    std::size_t selectedAdd{};
    // What the last add on the HUD Mods page did, shown under its list; empty for the default.
    std::string hudStatus;
    bool hudStatusFailed{};
    std::size_t hotkeyRows{1};
    std::size_t selectedHotkeyRow{};
    std::uint32_t hotkeysRead{};
    std::vector<PanelHotkey> hotkeys;
    bool isPickingKey{};
    std::size_t pickedKey{};
    bool isChangingKey{};
    std::uint8_t lastKey{};
    std::bitset<256> heldBefore;
    std::optional<std::size_t> hoveredKey;
    std::array<bool, 4> arrowWasDown{};
    // When the held Up or Down key moves the selection again.
    LARGE_INTEGER nextArrowRepeat{};
    bool gameInputHidden{};
    std::atomic<bool> otherWindowOpened{};
    // Output frame counter of the Frame Generation module, read at each sample.
    std::uint64_t (__cdecl* outputFrames)() noexcept{};
    bool outputFramesLooked{};
    std::uint64_t lastOutputFrames{};
    LARGE_INTEGER lastOutputSample{};
};

// Holding Up or Down moves the selection after this long, then at this interval.
constexpr double kArrowRepeatDelayMs = 400.0;
constexpr double kArrowRepeatIntervalMs = 80.0;

// Up, Down, Left, Right.
constexpr std::array<std::uint8_t, 4> kArrowKeys{VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};

PanelState* panel{};

[[nodiscard]] std::string FixedText(const char* text, std::size_t capacity) {
    return std::string(text, strnlen(text, capacity));
}

// The panel's font is drawn in capitals like the rest of its labels.
[[nodiscard]] std::string Capitals(std::string text) {
    for (char& letter : text) {
        if (letter >= 'a' && letter <= 'z')
            letter = static_cast<char>(letter - 'a' + 'A');
    }
    return text;
}

[[nodiscard]] std::string ValueText(const XScalPluginOptionV2& option) {
    switch (option.type) {
    case XSCAL_PLUGIN_OPTION_TOGGLE:
        return option.value != 0.0 ? "ON" : "OFF";
    case XSCAL_PLUGIN_OPTION_CHOICE: {
        const auto index = std::llround(option.value);
        const std::uint32_t count = (std::min)(option.choiceCount, XSCAL_PLUGIN_OPTION_CHOICE_CAPACITY);
        if (index < 0 || static_cast<std::uint32_t>(index) >= count)
            return "?";
        return Capitals(FixedText(option.choices[index], sizeof(option.choices[index])));
    }
    default: {
        char text[32]{};
        const int decimals = static_cast<int>((std::min)(option.decimals, 6u));
        (void)std::snprintf(text, sizeof(text), "%.*f", decimals, option.value);
        return text;
    }
    }
}

// The value a click moves an option to: direction is 1 for the left button
// and -1 for the right one. Choices wrap around; numbers stop at their range.
[[nodiscard]] double NextValue(const XScalPluginOptionV2& option, int direction) noexcept {
    switch (option.type) {
    case XSCAL_PLUGIN_OPTION_TOGGLE:
        return option.value != 0.0 ? 0.0 : 1.0;
    case XSCAL_PLUGIN_OPTION_CHOICE: {
        const auto count = static_cast<long long>(
            (std::min)(option.choiceCount, XSCAL_PLUGIN_OPTION_CHOICE_CAPACITY));
        if (count == 0)
            return option.value;
        return static_cast<double>(((std::llround(option.value) + direction) % count + count) % count);
    }
    default: {
        const double step = option.step > 0.0 ? option.step : (option.maximum - option.minimum) / 20.0;
        return std::clamp(option.value + direction * step, option.minimum, option.maximum);
    }
    }
}

template <std::size_t IdSize, std::size_t LabelSize>
[[nodiscard]] XScalPluginOptionV2 OverlayOption(
    const char (&id)[IdSize], const char (&label)[LabelSize], bool on) noexcept {
    XScalPluginOptionV2 option{};
    std::memcpy(option.id, id, IdSize);
    std::memcpy(option.group, "xScal", sizeof("xScal"));
    std::memcpy(option.label, label, LabelSize);
    option.type = XSCAL_PLUGIN_OPTION_TOGGLE;
    option.value = on ? 1.0 : 0.0;
    return option;
}

// The choices are in the order of PerfPanelCorner.
[[nodiscard]] XScalPluginOptionV2 OverlayCornerOption(config::PerfPanelCorner corner) noexcept {
    XScalPluginOptionV2 option = OverlayOption(kOverlayCornerOptionId, "Overlay corner", false);
    option.type = XSCAL_PLUGIN_OPTION_CHOICE;
    option.value = static_cast<double>(corner);
    for (const char* const name : {"Top left", "Top right", "Bottom left", "Bottom right"})
        (void)std::snprintf(option.choices[option.choiceCount++], sizeof(option.choices[0]), "%s", name);
    return option;
}

// Overlay rows first, then Frame Generation when its module is loaded.
void ReadSettings(PanelState& state) noexcept {
    try {
        state.options = plugins::ReadModuleOptions(kFrameGenerationModule);
        state.options.insert(state.options.begin(), {
            OverlayOption(kOverlayOptionId, "FPS overlay", state.overlay),
            OverlayCornerOption(state.overlayCorner),
            OverlayOption(kOverlayTimingsOptionId, "Times in overlay", state.overlayTimings)});
        std::vector<PanelSetting> rows;
        rows.reserve(state.options.size());
        for (const XScalPluginOptionV2& option : state.options) {
            rows.push_back(PanelSetting{
                Capitals(FixedText(option.group, sizeof(option.group))),
                Capitals(FixedText(option.label, sizeof(option.label))),
                "< " + ValueText(option) + " >"});
        }
        state.painter.SetSettings(std::move(rows));
    } catch (...) {
        state.options.clear();
        state.painter.SetSettings({});
    }
    if (state.selected >= state.options.size())
        state.selected = 0;
    state.painter.SetSelectedSetting(state.options.empty() || state.tabsSelected
        ? std::nullopt : std::optional<std::size_t>{state.selected});
    state.needsPaint = true;
}

// Moves the selected option to its next value (direction 1) or its previous
// one (direction -1).
void ChangeSelected(PanelState& state, int direction) noexcept {
    if (state.selected >= state.options.size())
        return;
    const XScalPluginOptionV2& option = state.options[state.selected];
    const std::string_view id(option.id, strnlen(option.id, sizeof(option.id)));
    if (id == kOverlayCornerOptionId) {
        state.overlayCorner = static_cast<config::PerfPanelCorner>(std::llround(NextValue(option, direction)));
        if (!config::SavePerfPanelSetting("overlayCorner", config::PerfPanelCornerName(state.overlayCorner)))
            DiagnosticLog("xScal perf panel: the overlay change is not saved in xscal.ini");
        ReadSettings(state);
        return;
    }
    if (id == kOverlayOptionId || id == kOverlayTimingsOptionId) {
        const bool timings = id == kOverlayTimingsOptionId;
        bool& on = timings ? state.overlayTimings : state.overlay;
        on = !on;
        state.painter.SetStripTimings(state.overlayTimings);
        timing::SetTimingLog(state.overlayTimings);
        // if (!config::SavePerfPanelToggle(timings ? "overlayTimings" : "overlay", on))
        if (!config::SavePerfPanelSetting(timings ? "overlayTimings" : "overlay", on ? "true" : "false"))
            DiagnosticLog("xScal perf panel: the overlay change is not saved in xscal.ini");
        ReadSettings(state);
        return;
    }
    if (!plugins::SetModuleOption(kFrameGenerationModule, id, NextValue(option, direction)))
        DiagnosticLogFormat("xScal perf panel: %.*s refused the new value of %.*s",
            static_cast<int>(kFrameGenerationModule.size()), kFrameGenerationModule.data(),
            static_cast<int>(id.size()), id.data());
    ReadSettings(state);
}

[[nodiscard]] std::string Utf8(const std::wstring& text) {
    const int size = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
        nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>((std::max)(size, 0)), '\0');
    if (size > 0)
        (void)::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
            out.data(), size, nullptr, nullptr);
    return out;
}

[[nodiscard]] bool EndsWith(const std::wstring& text, std::wstring_view end) noexcept {
    return text.size() > end.size() &&
        _wcsicmp(text.c_str() + text.size() - end.size(), end.data()) == 0;
}

// Lists Data\XSCAL\Plugins again and hands the rows to the painter. The
// Frame Generation module comes from Framegen.Pack2 and is not listed.
void ReadPlugins(PanelState& state) noexcept {
    try {
        if (state.pluginDirectory.empty()) {
            platform::ExecutableRelativePath directory;
            if (platform::ResolveExecutableRelativePath(L"Data\\XSCAL\\Plugins\\", directory))
                state.pluginDirectory.assign(directory.c_str(), directory.length);
        }
        state.plugins.clear();
        if (!state.pluginDirectory.empty()) {
            const std::wstring pattern = state.pluginDirectory + L"*.dll*";
            WIN32_FIND_DATAW file{};
            const HANDLE search = ::FindFirstFileW(pattern.c_str(), &file);
            if (search != INVALID_HANDLE_VALUE) {
                do {
                    if (file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                        continue;
                    const std::wstring fileName = file.cFileName;
                    PluginFile plugin;
                    if (EndsWith(fileName, L".dll")) {
                        plugin.name = fileName.substr(0, fileName.size() - 4);
                        plugin.enabled = true;
                    } else if (EndsWith(fileName, L".dll_disabled")) {
                        plugin.name = fileName.substr(0, fileName.size() - 13);
                    } else {
                        continue;
                    }
                    state.plugins.push_back(std::move(plugin));
                } while (::FindNextFileW(search, &file));
                (void)::FindClose(search);
            }
        }
        std::sort(state.plugins.begin(), state.plugins.end(), [](const auto& a, const auto& b) {
            return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
        });
        std::vector<PanelPlugin> rows;
        rows.reserve(state.plugins.size());
        for (const PluginFile& plugin : state.plugins)
            rows.push_back(PanelPlugin{Capitals(Utf8(plugin.name)), plugin.enabled});
        state.painter.SetPlugins(std::move(rows));
    } catch (...) {
        state.plugins.clear();
        state.painter.SetPlugins({});
    }
    if (state.selectedPlugin >= state.plugins.size())
        state.selectedPlugin = 0;
    if (state.page == PanelPage::Plugins)
        state.painter.SetSelectedPlugin(state.plugins.empty() || state.tabsSelected
            ? std::nullopt : std::optional<std::size_t>{state.selectedPlugin});
    state.needsPaint = true;
}

// Renames the selected plugin between .dll and .dll_disabled. Windows allows
// renaming a loaded DLL; the change takes effect at the next start.
void ToggleSelectedPlugin(PanelState& state) noexcept {
    if (state.selectedPlugin >= state.plugins.size())
        return;
    try {
        const PluginFile& plugin = state.plugins[state.selectedPlugin];
        const std::wstring on = state.pluginDirectory + plugin.name + L".dll";
        const std::wstring off = on + L"_disabled";
        const std::wstring& from = plugin.enabled ? on : off;
        const std::wstring& to = plugin.enabled ? off : on;
        if (!::MoveFileExW(from.c_str(), to.c_str(), 0))
            DiagnosticLogFormat("xScal perf panel: could not rename '%ls' to '%ls' (%lu)",
                from.c_str(), to.c_str(), ::GetLastError());
    } catch (...) {
    }
    ReadPlugins(state);
}

[[nodiscard]] std::string_view Trimmed(std::string_view text) noexcept {
    // Lines from SplitLines still end in their line break.
    constexpr std::string_view kSpace = " \t\r\n";
    const std::size_t begin = text.find_first_not_of(kSpace);
    if (begin == std::string_view::npos)
        return {};
    return text.substr(begin, text.find_last_not_of(kSpace) - begin + 1);
}

// Lines of text, each keeping its own line break so the file is written back
// with the same breaks.
[[nodiscard]] std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t begin = 0;
    while (begin < text.size()) {
        const std::size_t end = text.find('\n', begin);
        const std::size_t next = end == std::string::npos ? text.size() : end + 1;
        lines.push_back(text.substr(begin, next - begin));
        begin = next;
    }
    return lines;
}

[[nodiscard]] bool ReadAt(HANDLE file, std::uint64_t offset, void* buffer, std::size_t size) noexcept {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    if (!::SetFilePointerEx(file, position, nullptr, FILE_BEGIN))
        return false;
    auto* bytes = static_cast<char*>(buffer);
    while (size > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size, 1u << 30));
        DWORD read = 0;
        if (!::ReadFile(file, bytes, chunk, &read, nullptr) || read == 0)
            return false;
        bytes += read;
        size -= read;
    }
    return true;
}

[[nodiscard]] std::string Lowercase(std::string_view text) {
    std::string lower(text);
    for (char& letter : lower) {
        if (letter >= 'A' && letter <= 'Z')
            letter = static_cast<char>(letter - 'A' + 'a');
    }
    return lower;
}

// Adds the SWFs directly under interface\ in a BA2 general archive. The
// header is the magic BTDX, a version (u32), the type GNRL, the file count
// (u32) and the name table offset (u64); the name table holds a u16 length and
// the characters for each file.
void AddArchiveSwfNames(const std::wstring& path, std::vector<std::string>& names) {
    const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    struct Header final {
        char magic[4];
        std::uint32_t version;
        char type[4];
        std::uint32_t fileCount;
        std::uint64_t nameTableOffset;
    } header{};
    static_assert(sizeof(Header) == 24);
    LARGE_INTEGER size{};
    constexpr std::uint64_t kMaximumNameTable = 64u << 20;
    std::string table;
    if (ReadAt(file, 0, &header, sizeof(header)) && std::memcmp(header.magic, "BTDX", 4) == 0 &&
        std::memcmp(header.type, "GNRL", 4) == 0 && ::GetFileSizeEx(file, &size) &&
        header.nameTableOffset != 0 && header.nameTableOffset < static_cast<std::uint64_t>(size.QuadPart) &&
        static_cast<std::uint64_t>(size.QuadPart) - header.nameTableOffset <= kMaximumNameTable) {
        table.resize(static_cast<std::size_t>(static_cast<std::uint64_t>(size.QuadPart) - header.nameTableOffset));
        if (!ReadAt(file, header.nameTableOffset, table.data(), table.size()))
            table.clear();
    }
    (void)::CloseHandle(file);

    constexpr std::string_view kFolder = "interface\\";
    constexpr std::string_view kExtension = ".swf";
    std::size_t position = 0;
    for (std::uint32_t i = 0; i < header.fileCount && position + 2 <= table.size(); ++i) {
        std::uint16_t length = 0;
        std::memcpy(&length, table.data() + position, sizeof(length));
        position += 2;
        if (position + length > table.size())
            break;
        std::string name(table.data() + position, length);
        position += length;
        std::replace(name.begin(), name.end(), '/', '\\');
        const std::string lower = Lowercase(name);
        if (lower.size() > kFolder.size() + kExtension.size() && lower.starts_with(kFolder) &&
            lower.ends_with(kExtension) && lower.find('\\', kFolder.size()) == std::string::npos)
            names.push_back(name.substr(kFolder.size(), name.size() - kFolder.size() - kExtension.size()));
    }
}

// An installed SWF: its name without .swf in lowercase, for lookups, and as the file
// is named.
struct InstalledSwf final {
    std::string lower;
    std::string name;
    std::string source;
    bool game{};
    friend bool operator<(const InstalledSwf& a, const InstalledSwf& b) noexcept { return a.lower < b.lower; }
};

constexpr const char* kLooseSource = "Data\\Interface";

[[nodiscard]] std::vector<std::string> LooseSwfNames() {
    std::vector<std::string> names;
    platform::ExecutableRelativePath pattern;
    if (!platform::ResolveExecutableRelativePath(L"Data\\Interface\\*.swf", pattern))
        return names;
    WIN32_FIND_DATAW file{};
    const HANDLE search = ::FindFirstFileW(pattern.c_str(), &file);
    if (search == INVALID_HANDLE_VALUE)
        return names;
    do {
        if ((file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            continue;
        std::wstring name = file.cFileName;
        name.resize(name.size() - 4);
        names.push_back(Utf8(name));
    } while (::FindNextFileW(search, &file));
    (void)::FindClose(search);
    return names;
}

// The SWFs HUD Mod Loader can load, sorted by lowercase name: loose files in Data\Interface
// and the interface\ SWFs in Data\*.ba2. A loose file's spelling wins over an archive's. Made
// once, when the HUD mods are first listed; the game opens its archives at start.
[[nodiscard]] const std::vector<InstalledSwf>& InstalledSwfNames() {
    static const std::vector<InstalledSwf> names = [] {
        std::vector<InstalledSwf> result;
        std::vector<InstalledSwf> found;
        std::set<std::string> gameNames;
        platform::ExecutableRelativePath data;
        if (!platform::ResolveExecutableRelativePath(L"Data\\", data))
            return result;
        const std::wstring directory(data.c_str(), data.length);
        WIN32_FIND_DATAW file{};
        HANDLE search = ::FindFirstFileW((directory + L"*.ba2").c_str(), &file);
        if (search != INVALID_HANDLE_VALUE) {
            do {
                if ((file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
                    continue;
                std::vector<std::string> inArchive;
                AddArchiveSwfNames(directory + file.cFileName, inArchive);
                const std::string archive = Utf8(file.cFileName);
                for (std::string& name : inArchive) {
                    std::string lower = Lowercase(name);
                    if (ba2::IsGameArchive(archive))
                        gameNames.insert(lower);
                    found.push_back(InstalledSwf{std::move(lower), std::move(name), archive});
                }
            } while (::FindNextFileW(search, &file));
            (void)::FindClose(search);
        }
        for (std::string& name : LooseSwfNames())
            result.push_back(InstalledSwf{Lowercase(name), std::move(name), kLooseSource});
        result.insert(result.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
        // A stable sort keeps the loose files first among equal names, and unique keeps the first.
        std::stable_sort(result.begin(), result.end());
        result.erase(std::unique(result.begin(), result.end(),
                         [](const InstalledSwf& a, const InstalledSwf& b) { return a.lower == b.lower; }),
            result.end());
        for (InstalledSwf& swf : result)
            swf.game = gameNames.contains(swf.lower);
        return result;
    }();
    return names;
}

[[nodiscard]] const InstalledSwf* FindInstalledSwf(
    const std::vector<InstalledSwf>& installed, std::string_view name) {
    const std::string lower = Lowercase(name);
    const auto found = std::lower_bound(installed.begin(), installed.end(), lower,
        [](const InstalledSwf& each, const std::string& key) { return each.lower < key; });
    return found != installed.end() && found->lower == lower ? &*found : nullptr;
}

// Data\Interface\<name>.swf as a loose file. InstalledSwfNames is made once; this also finds a
// SWF copied in later.
[[nodiscard]] bool LooseSwfExists(std::string_view name) {
    std::wstring wide(name.size(), L'\0');
    const int length = ::MultiByteToWideChar(
        CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wide.data(), static_cast<int>(wide.size()));
    if (length <= 0)
        return false;
    wide.resize(static_cast<std::size_t>(length));
    platform::ExecutableRelativePath path;
    if (!platform::ResolveExecutableRelativePath((L"Data\\Interface\\" + wide + L".swf").c_str(), path))
        return false;
    const DWORD attributes = ::GetFileAttributesW(std::wstring(path.c_str(), path.length).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

[[nodiscard]] bool ReadHudModFile(
    platform::ExecutableRelativePath& path, std::vector<std::string>& lines) noexcept {
    try {
        if (!platform::ResolveExecutableRelativePath(L"Data\\hudmodloader.ini", path))
            return false;
        std::string text;
        if (!platform::ReadBoundedFile(path, 1u << 20, text))
            return false;
        lines = SplitLines(text);
        return true;
    } catch (...) {
        return false;
    }
}

// Writes the lines back to hudmodloader.ini; each line keeps its own line break.
[[nodiscard]] bool WriteHudModFile(platform::ExecutableRelativePath& path, const std::vector<std::string>& lines) {
    std::string text;
    for (const std::string& each : lines)
        text += each;
    return platform::WriteFileAtomically(path, text);
}

// Turns a mod line off: a ; before its first character.
void CommentOut(std::string& line) {
    const std::size_t first = line.find_first_not_of(" \t");
    line.insert(first == std::string::npos ? 0 : first, 1, ';');
}

[[nodiscard]] bool IsXScalHudMod(std::string_view name) {
    const std::vector<std::string> mods = XScalHudMods();
    return std::any_of(mods.begin(), mods.end(),
        [&](const std::string& each) { return hudmods::SameModName(each, name); });
}

[[nodiscard]] std::vector<PanelAddRow> UnlistedHudMods(const PanelState& state) {
    std::vector<PanelAddRow> rows;
    const auto add = [&](const std::string& name, const std::string& source) {
        const bool listed = std::any_of(state.hudMods.begin(), state.hudMods.end(),
            [&](const HudModLine& mod) { return hudmods::SameModName(mod.name, name); });
        if (!listed && hudmods::IsModName(name) && !hudmods::SameModName(name, "HUDModLoader") &&
            !hudmods::SameModName(name, "HUDTools"))
            rows.push_back(PanelAddRow{name, source});
    };
    const std::vector<InstalledSwf>& installed = InstalledSwfNames();
    for (const InstalledSwf& swf : installed) {
        if (!swf.game)
            add(swf.name, swf.source);
    }
    for (const std::string& name : LooseSwfNames()) {
        if (FindInstalledSwf(installed, name) == nullptr)
            add(name, kLooseSource);
    }
    return rows;
}

void ShowAddRows(PanelState& state) noexcept {
    try {
        state.addRows.clear();
        if (state.adding && state.page == PanelPage::HudMods) {
            state.addRows = UnlistedHudMods(state);
        } else if (state.adding) {
            for (std::string& name : ListUnlistedArchives())
                state.addRows.push_back(PanelAddRow{std::move(name), {}});
        }
        state.painter.SetAddRows(state.adding ? std::optional{state.addRows} : std::nullopt);
    } catch (...) {
        state.adding = false;
        state.painter.SetAddRows(std::nullopt);
    }
    if (state.selectedAdd >= state.addRows.size())
        state.selectedAdd = state.addRows.empty() ? 0 : state.addRows.size() - 1;
}

// Lists the mod lines of hudmodloader.ini again and hands them to the painter.
void ReadHudMods(PanelState& state) noexcept {
    state.hudMods.clear();
    try {
        platform::ExecutableRelativePath path;
        std::vector<std::string> lines;
        if (ReadHudModFile(path, lines)) {
            const std::vector<InstalledSwf>& installed = InstalledSwfNames();
            // Mods without a SWF go to the end of the list.
            std::vector<HudModLine> missingMods;
            for (std::size_t i = 0; i < lines.size(); ++i) {
                const std::optional<hudmods::ModLine> parsed = hudmods::ParseModLine(lines[i]);
                if (!parsed)
                    continue;
                const std::string_view name = parsed->name;
                const bool enabled = parsed->enabled;
                // only single SWF names, other comments aren't mods
                if (name.empty() || (!enabled && !hudmods::IsModName(name)))
                    continue;
                // A mod whose SWF is not installed is listed and marked; when nothing was found
                // (no Data folder read), no mod is marked.
                const InstalledSwf* const file = FindInstalledSwf(installed, name);
                const bool missing = !installed.empty() && file == nullptr && !LooseSwfExists(name) &&
                    !IsXScalHudMod(name);
                (missing ? missingMods : state.hudMods).push_back(HudModLine{
                    i, std::string(name), file != nullptr ? file->name : std::string(name), enabled, missing});
            }
            // A mod line that is on but has no SWF is commented out: HUD Mod Loader cannot load it.
            bool changed = false;
            for (HudModLine& mod : missingMods) {
                if (!mod.enabled)
                    continue;
                CommentOut(lines[mod.line]);
                mod.enabled = false;
                changed = true;
            }
            if (changed && !WriteHudModFile(path, lines))
                DiagnosticLog("xScal perf panel: could not write hudmodloader.ini");
            for (HudModLine& mod : missingMods)
                state.hudMods.push_back(std::move(mod));
        }
        std::vector<HudModLine> marked;
        for (const std::string& name : XScalHudMods()) {
            if (!std::any_of(state.hudMods.begin(), state.hudMods.end(),
                    [&](const HudModLine& mod) { return hudmods::SameModName(mod.name, name); }))
                marked.push_back(HudModLine{kNoLine, name, name, true, false});
        }
        state.hudMods.insert(state.hudMods.begin(), marked.begin(), marked.end());
        std::vector<PanelPlugin> rows;
        rows.reserve(state.hudMods.size());
        for (const HudModLine& mod : state.hudMods)
            rows.push_back(PanelPlugin{mod.shown, mod.enabled, mod.missing});
        state.painter.SetHudMods(std::move(rows), Capitals(state.hudStatus), state.hudStatusFailed);
    } catch (...) {
        state.hudMods.clear();
        state.painter.SetHudMods({}, {}, false);
    }
    // The row after the mods is the ADD MOD row.
    if (state.selectedHudMod > state.hudMods.size())
        state.selectedHudMod = state.hudMods.size();
    if (state.page == PanelPage::HudMods) {
        ShowAddRows(state);
        state.painter.SetSelectedPlugin(state.tabsSelected
            ? std::nullopt
            : std::optional<std::size_t>{state.adding ? state.selectedAdd : state.selectedHudMod});
    }
    state.needsPaint = true;
}

void AppendLine(std::vector<std::string>& lines, const std::string& line) {
    const bool crlf = !lines.empty() && lines.front().ends_with("\r\n");
    const char* const lineBreak = crlf || lines.empty() ? "\r\n" : "\n";
    if (!lines.empty() && !lines.back().ends_with('\n'))
        lines.back() += lineBreak;
    lines.push_back(line + lineBreak);
}

[[nodiscard]] bool AddHudModLine(const std::string& line) {
    platform::ExecutableRelativePath path;
    std::vector<std::string> lines;
    if (!ReadHudModFile(path, lines)) {
        lines.clear();
        if (!platform::ResolveExecutableRelativePath(L"Data\\hudmodloader.ini", path) ||
            ::GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
            return false;
    }
    AppendLine(lines, line);
    return WriteHudModFile(path, lines);
}

// Takes the selected mod's line out of hudmodloader.ini, and unloads the mod from the running
// HUD when it was on.
void DeleteSelectedHudMod(PanelState& state) noexcept {
    if (state.selectedHudMod >= state.hudMods.size())
        return;
    try {
        const HudModLine mod = state.hudMods[state.selectedHudMod];
        // without its line the mod would be on again
        if (IsXScalHudMod(mod.name)) {
            state.hudStatus = "xScal starts " + mod.shown + "; turn it off instead";
            state.hudStatusFailed = true;
            ReadHudMods(state);
            return;
        }
        platform::ExecutableRelativePath path;
        std::vector<std::string> lines;
        if (!ReadHudModFile(path, lines) || mod.line >= lines.size()) {
            DiagnosticLog("xScal perf panel: could not read hudmodloader.ini");
        } else {
            lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(mod.line));
            if (!WriteHudModFile(path, lines)) {
                state.hudStatus = "could not write hudmodloader.ini";
                state.hudStatusFailed = true;
            } else {
                state.hudStatus = "removed " + mod.shown;
                state.hudStatusFailed = false;
                if (mod.enabled)
                    RequestHudRebuild();
            }
        }
    } catch (...) {
    }
    ReadHudMods(state);
}

// Comments the selected mod's line out, or removes the ; in front of it,
// writes hudmodloader.ini back, and loads or unloads the mod in the running HUD.
void ToggleSelectedHudMod(PanelState& state) noexcept {
    if (state.selectedHudMod >= state.hudMods.size())
        return;
    try {
        const HudModLine& mod = state.hudMods[state.selectedHudMod];
        if (!mod.enabled && mod.missing) {
            state.hudStatus = mod.shown + ".swf is not in Data";
            state.hudStatusFailed = true;
            ReadHudMods(state);
            return;
        }
        platform::ExecutableRelativePath path;
        std::vector<std::string> lines;
        if (mod.line == kNoLine) {
            if (AddHudModLine(";" + mod.name))
                RequestHudRebuild();
            else
                DiagnosticLog("xScal perf panel: could not write hudmodloader.ini");
        } else if (!ReadHudModFile(path, lines) || mod.line >= lines.size()) {
            DiagnosticLog("xScal perf panel: could not read hudmodloader.ini");
        } else {
            std::string& line = lines[mod.line];
            const std::size_t first = line.find_first_not_of(" \t");
            if (mod.enabled)
                CommentOut(line);
            else if (first != std::string::npos && line[first] == ';')
                line.erase(first, 1);
            if (!WriteHudModFile(path, lines))
                DiagnosticLogFormat("xScal perf panel: could not write hudmodloader.ini (%lu)",
                    ::GetLastError());
            else
                RequestHudRebuild();
        }
    } catch (...) {
    }
    ReadHudMods(state);
}

// Adds the mod to hudmodloader.ini or turns its old line back on. Case doesn't matter,
// Windows can't tell either. True when the file changed.
[[nodiscard]] bool AddHudMod(PanelState& state, std::string_view typed) noexcept {
    state.hudStatusFailed = true;
    try {
        std::string name(Trimmed(typed));
        if (name.size() > 4 && Lowercase(std::string_view(name).substr(name.size() - 4)) == ".swf")
            name.resize(name.size() - 4);
        if (!hudmods::IsModName(name)) {
            state.hudStatus = "not a SWF name: " + name;
            return false;
        }
        const std::vector<InstalledSwf>& installed = InstalledSwfNames();
        const InstalledSwf* const file = FindInstalledSwf(installed, name);
        if (file != nullptr)
            name = file->name;
        // With no Data folder read, nothing counts as missing.
        const bool missing = file == nullptr && !installed.empty() && !IsXScalHudMod(name);
        platform::ExecutableRelativePath path;
        std::vector<std::string> lines;
        if (!ReadHudModFile(path, lines)) {
            // A missing file is started; HUD Mod Loader reads it at the next HUD load.
            if (!platform::ResolveExecutableRelativePath(L"Data\\hudmodloader.ini", path)) {
                state.hudStatus = "could not find Data\\hudmodloader.ini";
                return false;
            }
            lines.clear();
        }
        bool changed = false;
        bool found = false;
        const std::string lowerName = Lowercase(name);
        for (std::string& line : lines) {
            const std::optional<hudmods::ModLine> parsed = hudmods::ParseModLine(line);
            if (!parsed || Lowercase(parsed->name) != lowerName)
                continue;
            found = true;
            // A mod whose SWF is not installed stays off.
            if (!parsed->enabled && !missing) {
                line.erase(line.find(';'), 1);
                changed = true;
            }
            break;
        }
        if (!found) {
            // Commented out when the SWF is not installed: listed, but off.
            // lines.push_back((missing ? ";" : "") + name + lineBreak);
            AppendLine(lines, (missing ? ";" : "") + name);
            changed = true;
        }
        if (changed) {
            if (!WriteHudModFile(path, lines)) {
                state.hudStatus = "could not write hudmodloader.ini";
                return false;
            }
            RequestHudRebuild();
        }
        state.hudStatus = missing ? name + ".swf is not in Data; listed as off"
            : !changed              ? name + " is already on"
            : found                 ? "turned on " + name
                                    : "added " + name;
        state.hudStatusFailed = missing;
        if (missing)
            DiagnosticLogFormat("xScal perf panel: HUD mods: %s", state.hudStatus.c_str());
        return changed;
    } catch (...) {
        return false;
    }
}

// Reads the BA2 Mods rows and the state of the last change again and hands
// them to the painter.
void ReadBa2Mods(PanelState& state) noexcept {
    try {
        state.ba2Mods = ListBa2Mods();
        state.ba2Status = Ba2ModStatus(state.ba2StatusFailed);
        std::vector<PanelPlugin> rows;
        rows.reserve(state.ba2Mods.size());
        // Archives that are on are numbered in load order, 1 loading first; a later one wins
        // over an earlier one. Archives that are off do not load and get "-".
        std::size_t loadOrder = 0;
        for (const Ba2ModRow& mod : state.ba2Mods) {
            const std::string number = mod.enabled ? std::to_string(++loadOrder) + "." : std::string("-");
            // Names as written in the INI; the game compares them without case.
            rows.push_back(PanelPlugin{number + " " + mod.name, mod.enabled, mod.missing});
        }
        state.painter.SetBa2Mods(std::move(rows), Capitals(state.ba2Status), state.ba2StatusFailed);
    } catch (...) {
        state.ba2Mods.clear();
        state.painter.SetBa2Mods({}, {}, false);
    }
    if (state.selectedBa2Mod > state.ba2Mods.size())
        state.selectedBa2Mod = state.ba2Mods.size();
    if (state.page == PanelPage::Ba2Mods) {
        ShowAddRows(state);
        state.painter.SetSelectedPlugin(state.tabsSelected
            ? std::nullopt
            : std::optional<std::size_t>{state.adding ? state.selectedAdd : state.selectedBa2Mod});
    }
    state.needsPaint = true;
}

[[nodiscard]] std::vector<std::size_t> FindChangeableKeys(const PanelState& state) {
    std::vector<std::size_t> found;
    for (std::size_t i = 0; i < state.hotkeys.size(); ++i) {
        const PanelHotkey& hotkey = state.hotkeys[i];
        if (hotkey.user + 1 == state.selectedHotkeyRow && hotkey.modKey != 0 && !hotkey.owner.empty())
            found.push_back(i);
    }
    return found;
}

void ShowPickedKey(PanelState& state) noexcept {
    std::optional<std::size_t> picked;
    try {
        const std::vector<std::size_t> keys = FindChangeableKeys(state);
        state.isPickingKey = state.isPickingKey && !keys.empty();
        if (state.isPickingKey) {
            state.pickedKey = (std::min)(state.pickedKey, keys.size() - 1);
            picked = keys[state.pickedKey];
        }
    } catch (...) {
        state.isPickingKey = false;
    }
    state.painter.SetPickedHotkey(picked, state.isChangingKey && state.lastKey == 0);
    state.needsPaint = true;
}

void ReadHotkeys(PanelState& state) noexcept {
    if (state.page != PanelPage::Hotkeys)
        return;
    const std::uint32_t change = hotkeys::ChangeNumber();
    if (change != state.hotkeysRead) {
        try {
            PanelHotkeys page = BuildHotkeyPage(hotkeys::Read(), state.layout.load(std::memory_order_relaxed));
            state.hotkeyRows = page.users.size() + 1;
            state.hotkeys = page.hotkeys;
            state.painter.SetHotkeys(std::move(page));
        } catch (...) {
            state.hotkeyRows = 1;
            state.hotkeys.clear();
            state.painter.SetHotkeys({});
        }
        state.hotkeysRead = change;
        if (state.selectedHotkeyRow >= state.hotkeyRows)
            state.selectedHotkeyRow = 0;
        ShowPickedKey(state);
    }
    state.painter.SetSelectedPlugin(state.tabsSelected
        ? std::nullopt : std::optional<std::size_t>{state.selectedHotkeyRow});
}

void ShowHoveredKey(PanelState& state) noexcept {
    std::optional<std::size_t> hovered;
    if (state.inspecting && state.page == PanelPage::Hotkeys)
        hovered = state.painter.KeyNear({
            static_cast<std::uint32_t>(state.cursorX), static_cast<std::uint32_t>(state.cursorY)});
    if (hovered == state.hoveredKey)
        return;
    state.hoveredKey = hovered;
    state.painter.SetHoveredKey(hovered);
    state.needsPaint = true;
}

void SetHotkeyStatus(PanelState& state, const char* status) noexcept {
    try {
        state.painter.SetHotkeyStatus(status);
    } catch (...) {
    }
    state.needsPaint = true;
}

void StopPickingKey(PanelState& state) noexcept {
    if (!state.isPickingKey && !state.isChangingKey)
        return;
    state.isPickingKey = false;
    state.isChangingKey = false;
    hotkeys::PausePolling(false);
    SetHotkeyStatus(state, "");
    ShowPickedKey(state);
}

void ChangePickedKey(PanelState& state, std::uint8_t newKey) noexcept {
    try {
        const std::vector<std::size_t> keys = FindChangeableKeys(state);
        if (state.pickedKey >= keys.size())
            return;
        const PanelHotkey& hotkey = state.hotkeys[keys[state.pickedKey]];
        if (newKey == 0)
            newKey = hotkey.modKey;
        const std::uint8_t oldKey = hotkeys::KeyFor(hotkey.owner, hotkey.modKey);
        if (newKey == oldKey)
            return;
        if (!hotkeys::ChangeKey(hotkey.owner, hotkey.modKey, newKey)) {
            SetHotkeyStatus(state, "COULD NOT CHANGE THE KEY");
            return;
        }
        // the mod won't hide the new key itself
        if (state.input->IsKeySuppressed(oldKey)) {
            (void)state.input->SuppressKey(newKey);
            if (oldKey != state.key.load(std::memory_order_relaxed) && !hotkeys::Read().IsUsed(oldKey))
                (void)state.input->UnsuppressKey(oldKey);
        }
        SetHotkeyStatus(state, hotkeys::SaveChanges() ? "SAVED" : "CHANGED, BUT NOT SAVED TO HOTKEYS.TXT");
    } catch (...) {
        SetHotkeyStatus(state, "COULD NOT CHANGE THE KEY");
    }
    ReadHotkeys(state);
}

void StartKeyChange(PanelState& state) noexcept {
    state.isChangingKey = true;
    state.lastKey = 0;
    state.heldBefore = state.input->HeldKeys();
    hotkeys::PausePolling(true);
    SetHotkeyStatus(state, "PRESS THE NEW KEY");
    ShowPickedKey(state);
}

// IME keys flip between two codes on every press
[[nodiscard]] bool IsImeKey(UINT key) noexcept {
    return (key >= 0x15 && key <= 0x1F) || key == VK_PROCESSKEY || (key >= 0xF0 && key <= 0xF5);
}

[[nodiscard]] bool CanBeHotkey(std::size_t key, std::uint8_t panelKey) noexcept {
    return key > VK_CANCEL && key != panelKey && !(key >= VK_SHIFT && key <= VK_MENU) &&
        !(key >= VK_LSHIFT && key <= VK_RMENU) && key != VK_LWIN && key != VK_RWIN && !IsImeKey(static_cast<UINT>(key));
}

void ReadNewKey(PanelState& state) noexcept {
    const std::bitset<256> held = state.input->HeldKeys();
    if (state.lastKey != 0) {
        // wait for the release, else the mod takes it as pressed
        if (held[state.lastKey])
            return;
        state.isChangingKey = false;
        hotkeys::PausePolling(false);
        return;
    }
    state.heldBefore &= held;
    const std::bitset<256> pressed = held & ~state.heldBefore;
    for (std::size_t key = 1; pressed.any() && key < pressed.size(); ++key) {
        if (!pressed[key] || !CanBeHotkey(key, state.key.load(std::memory_order_relaxed)))
            continue;
        state.lastKey = static_cast<std::uint8_t>(key);
        SetHotkeyStatus(state, "");
        if (key != VK_ESCAPE)
            ChangePickedKey(state, state.lastKey);
        ShowPickedKey(state);
        return;
    }
}

void ListPanelKey(std::uint8_t key) noexcept {
    try {
        (void)hotkeys::Set({"xScal", "Open this panel", key, 0, 0});
    } catch (...) {
    }
}

void SetTabsSelected(PanelState& state, bool selected) noexcept {
    state.tabsSelected = selected;
    state.painter.SetTabsSelected(selected);
    StopPickingKey(state);
    SetHotkeyStatus(state, "");
    ReadSettings(state);
    ReadPlugins(state);
    ReadHudMods(state);
    ReadBa2Mods(state);
    ReadHotkeys(state);
}

void SetInspect(PanelState& state, bool on) noexcept {
    if (on == state.inspecting) {
        return;
    }
    state.inspecting = on;
    if (on) {
        (void)state.input->BeginMouseCapture();
        state.cursorX = state.painter.Width() / 2.0;
        state.cursorY = state.painter.DrawnHeight() / 2.0;
    } else {
        (void)state.input->EndMouseCapture();
    }
    ReadSettings(state);
}

void SetAdding(PanelState& state, bool on) noexcept {
    if (on == state.adding)
        return;
    state.adding = on;
    state.selectedAdd = 0;
    if (state.page == PanelPage::HudMods)
        ReadHudMods(state);
    else
        ReadBa2Mods(state);
}

void AddSelected(PanelState& state) noexcept {
    if (state.selectedAdd < state.addRows.size()) {
        const std::string name = state.addRows[state.selectedAdd].name;
        if (state.page == PanelPage::HudMods) {
            (void)AddHudMod(state, name);
            ReadHudMods(state);
            const auto row = std::find_if(state.hudMods.begin(), state.hudMods.end(),
                [&](const HudModLine& mod) { return hudmods::SameModName(mod.name, name); });
            if (row != state.hudMods.end())
                state.selectedHudMod = static_cast<std::size_t>(row - state.hudMods.begin());
        } else {
            std::size_t row = 0;
            if (AddBa2Mod(name, row))
                state.selectedBa2Mod = row;
        }
    }
    SetAdding(state, false);
}

// ~ panel, Shift+~ inspect mode, Esc one step back.
// Left and Right switch pages or change the row, Right is on and Left is off.
// Shift+Up and Shift+Down move a BA2 mod. Up, up, down, down does nothing, sorry.
void ReadArrows(PanelState& state) noexcept {
    std::array<bool, 4> pressed{};
    for (std::size_t i = 0; i < kArrowKeys.size(); ++i) {
        const bool down = state.input->IsKeyPressed(kArrowKeys[i]);
        pressed[i] = down && !state.arrowWasDown[i];
        state.arrowWasDown[i] = down;
    }
    // A held Up or Down moves again after kArrowRepeatDelayMs and then every
    // kArrowRepeatIntervalMs. Left and Right do not repeat, so holding them does
    // not flip a plugin on and off.
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (pressed[0] || pressed[1]) {
        state.nextArrowRepeat.QuadPart =
            now.QuadPart + static_cast<LONGLONG>(kArrowRepeatDelayMs * state.ticksPerMs);
    } else if (state.arrowWasDown[0] != state.arrowWasDown[1] &&
        now.QuadPart >= state.nextArrowRepeat.QuadPart) {
        pressed[0] = state.arrowWasDown[0];
        pressed[1] = state.arrowWasDown[1];
        state.nextArrowRepeat.QuadPart =
            now.QuadPart + static_cast<LONGLONG>(kArrowRepeatIntervalMs * state.ticksPerMs);
    }
    const PanelPage page = state.page;
    const std::size_t count = state.adding ? state.addRows.size()
        : page == PanelPage::Plugins ? state.plugins.size()
        : page == PanelPage::HudMods ? state.hudMods.size() + 1
        : page == PanelPage::Ba2Mods ? state.ba2Mods.size() + 1
        : page == PanelPage::Hotkeys ? state.hotkeyRows
        : state.options.size();
    std::size_t& selected = state.adding ? state.selectedAdd
        : page == PanelPage::Plugins ? state.selectedPlugin
        : page == PanelPage::HudMods ? state.selectedHudMod
        : page == PanelPage::Ba2Mods ? state.selectedBa2Mod
        : page == PanelPage::Hotkeys ? state.selectedHotkeyRow
        : state.selected;
    // Delete takes the selected archive or HUD mod out of the list.
    const bool deleteDown = state.input->IsKeyPressed(VK_DELETE);
    const bool deletePressed = deleteDown && !state.deleteWasDown;
    state.deleteWasDown = deleteDown;
    const bool enterDown = state.input->IsKeyPressed(VK_RETURN);
    const bool enterPressed = enterDown && !state.enterWasDown;
    state.enterWasDown = enterDown;
    if (page == PanelPage::Hotkeys && state.isPickingKey) {
        if (pressed[3] || enterPressed) {
            StartKeyChange(state);
        } else if (pressed[2]) {
            StopPickingKey(state);
        } else if (deletePressed) {
            ChangePickedKey(state, 0);
        } else if (pressed[0] || pressed[1]) {
            if (pressed[1])
                ++state.pickedKey;
            else if (state.pickedKey != 0)
                --state.pickedKey;
            SetHotkeyStatus(state, "");
            ShowPickedKey(state);
        }
        return;
    }
    if (deletePressed && page == PanelPage::Ba2Mods && !state.tabsSelected && !state.adding &&
        state.selectedBa2Mod < state.ba2Mods.size()) {
        (void)DeleteBa2Mod(state.selectedBa2Mod);
        ReadBa2Mods(state);
        return;
    }
    if (deletePressed && page == PanelPage::HudMods && !state.tabsSelected && !state.adding &&
        state.selectedHudMod < state.hudMods.size()) {
        DeleteSelectedHudMod(state);
        return;
    }
    // Shift+Up and Shift+Down move the selected archive in the load order; the
    // selection moves with it.
    if ((pressed[0] || pressed[1]) && page == PanelPage::Ba2Mods && !state.tabsSelected && !state.adding &&
        state.input->IsKeyPressed(VK_SHIFT)) {
        const std::size_t archives = state.ba2Mods.size();
        if (selected < archives && (pressed[0] ? selected > 0 : selected + 1 < archives) &&
            MoveBa2Mod(selected, pressed[0] ? -1 : 1))
            selected = pressed[0] ? selected - 1 : selected + 1;
        ReadBa2Mods(state);
        return;
    }
    if (pressed[0] || pressed[1]) {
        if (count == 0)
            return;
        const std::size_t last = count - 1;
        // The tab row sits above the first row and below the last one.
        if (state.tabsSelected) {
            selected = pressed[0] ? last : 0;
            SetTabsSelected(state, false);
        } else if ((pressed[0] && selected == 0) || (pressed[1] && selected >= last)) {
            SetAdding(state, false);
            SetTabsSelected(state, true);
        } else {
            selected = pressed[0] ? selected - 1 : selected + 1;
            SetTabsSelected(state, false);
        }
    } else if (pressed[2] || pressed[3]) {
        if (state.tabsSelected) {
            // Left and Right step through the pages and wrap around.
            const std::size_t index = static_cast<std::size_t>(page);
            const std::size_t next = pressed[3] ? (index + 1) % kPanelPageCount
                                                : (index + kPanelPageCount - 1) % kPanelPageCount;
            state.page = static_cast<PanelPage>(next);
            state.painter.SetPage(state.page);
            SetTabsSelected(state, true);
        } else if (state.adding) {
            if (pressed[3])
                AddSelected(state);
            else
                SetAdding(state, false);
        } else if (page == PanelPage::Plugins) {
            if (state.selectedPlugin < state.plugins.size() &&
                state.plugins[state.selectedPlugin].enabled != pressed[3])
                ToggleSelectedPlugin(state);
        } else if (page == PanelPage::HudMods) {
            if (state.selectedHudMod < state.hudMods.size()) {
                if (state.hudMods[state.selectedHudMod].enabled != pressed[3]) {
                    state.hudStatus.clear();
                    state.hudStatusFailed = false;
                    ToggleSelectedHudMod(state);
                }
            } else if (pressed[3]) {
                state.hudStatus.clear();
                state.hudStatusFailed = false;
                SetAdding(state, true);
            }
        } else if (page == PanelPage::Ba2Mods) {
            if (state.selectedBa2Mod < state.ba2Mods.size()) {
                if (state.ba2Mods[state.selectedBa2Mod].enabled != pressed[3])
                    (void)ToggleBa2Mod(state.selectedBa2Mod);
            } else if (pressed[3]) {
                SetAdding(state, true);
            }
            ReadBa2Mods(state);
        } else if (page == PanelPage::Hotkeys) {
            if (pressed[3]) {
                state.isPickingKey = true;
                state.pickedKey = 0;
                ShowPickedKey(state);
                if (!state.isPickingKey)
                    SetHotkeyStatus(state, state.selectedHotkeyRow == 0
                        ? "SELECT A MOD FIRST" : "ITS KEYS CAN'T BE CHANGED HERE");
            }
        } else if (page == PanelPage::Performance) {
            ChangeSelected(state, pressed[2] ? -1 : 1);
        }
    }
}

constexpr std::uint8_t kUsPanelKey = 0xC0;
constexpr UINT kKeyBelowEscape = 0x29;

// 0xC0 (VK_OEM_3) is ~ only on US layouts. On a French AZERTY keyboard the
// key below Esc is ² and reports VK_OEM_7, and ~ needs AltGr, so the default
// panel key could not be pressed there. The default is mapped to the key below
// Esc (scan code 0x29) in the given layout; any other configured key is kept.
[[nodiscard]] std::uint8_t ResolvePanelKey(std::uint8_t configured, HKL layout) noexcept {
    if (configured != kUsPanelKey)
        return configured;
    const UINT mapped = ::MapVirtualKeyExW(kKeyBelowEscape, MAPVK_VSC_TO_VK, layout);
    if (mapped == 0 || mapped > 0xFF)
        return configured;
    if (IsImeKey(mapped))
        return VK_F1;
    return static_cast<std::uint8_t>(mapped);
}

// The key below Esc reports a different code per layout (German ^ is
// VK_OEM_5, US ~ is VK_OEM_3), so after Alt+Shift the old code is dead.
// Checked every frame; GetKeyboardLayout is cheap and the remap only runs
// when the layout really changed.
void FollowKeyboardLayout(PanelState& state) noexcept {
    if (state.windowThread == 0)
        return;
    const HKL layout = ::GetKeyboardLayout(state.windowThread);
    if (layout == nullptr || layout == state.layout.load(std::memory_order_relaxed))
        return;
    state.layout.store(layout, std::memory_order_relaxed);
    state.hotkeysRead = 0;
    const std::uint8_t oldKey = state.key.load(std::memory_order_relaxed);
    const std::uint8_t newKey = ResolvePanelKey(state.configuredKey, layout);
    if (newKey == oldKey)
        return;
    // Left registered: InputState doesn't count registrations, and a plugin
    // may be using that key too. Unsuppressed so the game gets it back.
    (void)state.input->UnsuppressKey(oldKey);
    if (!state.input->RegisterKey(newKey))
        DiagnosticLogFormat("xScal perf panel: could not register panel key 0x%02X", newKey);
    state.key.store(newKey, std::memory_order_relaxed);
    ListPanelKey(newKey);
    // a key held through the switch shouldn't count as a fresh press
    state.keyWasDown = state.input->IsKeyPressed(newKey);
    state.framesUntilSuppress = 0;
    DiagnosticLogFormat("xScal perf panel: keyboard layout changed, panel key is now 0x%02X", newKey);
}

void SendWindowOpened() noexcept {
    XScalScaleformValue name{};
    name.type = XSCAL_SCALEFORM_VALUE_STRING;
    name.stringLength = static_cast<std::uint32_t>(kWindowName.size());
    name.value.stringValue = kWindowName.data();
    const XScalEventsV1* const events = events::PluginInterface();
    (void)events->publish(events->context, kWindowOpenedEvent, &name, 0);
}

void __cdecl OnWindowOpened(
    void* userData, const char*, const XScalScaleformValue* value, std::int32_t) noexcept {
    const bool isOurs = value != nullptr && value->type == XSCAL_SCALEFORM_VALUE_STRING &&
        std::string_view{value->value.stringValue, value->stringLength} == kWindowName;
    if (!isOurs)
        static_cast<PanelState*>(userData)->otherWindowOpened.store(true, std::memory_order_relaxed);
}

void ClosePanel(PanelState& state) noexcept {
    state.shown = false;
    StopPickingKey(state);
    SetInspect(state, false);
    SetAdding(state, false);
    state.needsPaint = true;
}

void ReadKeys(PanelState& state) noexcept {
    if (state.otherWindowOpened.exchange(false, std::memory_order_relaxed) && state.shown)
        ClosePanel(state);
    hotkeys::WatchPolling(state.shown);
    const std::uint8_t key = state.key;
    // wait for Esc to come up, else it opens the game menu
    const bool hideInput = state.shown ||
        (state.gameInputHidden && state.input->IsKeyPressed(VK_ESCAPE));
    if (state.framesUntilSuppress == 0) {
        (void)state.input->SuppressKey(key);
        state.framesUntilSuppress = kSuppressFrames;
    }
    --state.framesUntilSuppress;
    if (hideInput != state.gameInputHidden) {
        state.gameInputHidden = hideInput;
        (void)state.input->HideInputFromGame(hideInput);
        HideGamepadsFromGame(hideInput);
    }

    if (state.isChangingKey) {
        ReadNewKey(state);
        return;
    }

    const bool keyDown = state.input->IsKeyPressed(key);
    const bool escapeDown = state.input->IsKeyPressed(VK_ESCAPE);
    // Ctrl with the key belongs to the console.
    const bool keyPressed = keyDown && !state.keyWasDown && !console::IsUsingPanelKey();
    const bool escapePressed = escapeDown && !state.escapeWasDown;
    state.keyWasDown = keyDown;
    state.escapeWasDown = escapeDown;

    if (keyPressed && state.shown && state.input->IsKeyPressed(VK_SHIFT)) {
        SetInspect(state, !state.inspecting);
    } else if (keyPressed) {
        state.shown = !state.shown;
        if (!state.shown) {
            SetInspect(state, false);
            SetAdding(state, false);
            StopPickingKey(state);
        } else {
            // Each opening starts on the first tab with the tab row selected.
            state.page = PanelPage::Performance;
            state.painter.SetPage(state.page);
            SetTabsSelected(state, true);
            SendWindowOpened();
        }
        state.needsPaint = true;
    } else if (escapePressed && state.adding) {
        SetAdding(state, false);
    } else if (escapePressed && state.isPickingKey) {
        StopPickingKey(state);
    } else if (escapePressed && state.inspecting) {
        SetInspect(state, false);
    } else if (escapePressed && state.shown) {
        ClosePanel(state);
    }

    if (state.inspecting) {
        const InputState::MouseSnapshot mouse = state.input->PollMouse();
        if (mouse.dx != 0 || mouse.dy != 0) {
            const double right = (std::max)(state.painter.Width(), 1u) - 1.0;
            const double bottom = (std::max)(state.painter.DrawnHeight(), 1u) - 1.0;
            state.cursorX = std::clamp(state.cursorX + static_cast<double>(mouse.dx), 0.0, right);
            state.cursorY = std::clamp(state.cursorY + static_cast<double>(mouse.dy), 0.0, bottom);
            if (state.page != PanelPage::Hotkeys)
                state.needsPaint = true;
        }
    }
    ShowHoveredKey(state);
    if (state.shown)
        ReadArrows(state);
}

// Output frames per second since the previous call, from the Frame Generation
// module's counter; negative when the module is not loaded.
[[nodiscard]] double ReadOutputFps(PanelState& state) noexcept {
    if (!state.outputFramesLooked) {
        state.outputFramesLooked = true;
        state.outputFrames = reinterpret_cast<std::uint64_t (__cdecl*)() noexcept>(
            plugins::FindModuleExport(kFrameGenerationModule, "XScalFramegen_OutputFrames"));
    }
    if (state.outputFrames == nullptr)
        return -1.0;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const std::uint64_t frames = state.outputFrames();
    double fps = -1.0;
    if (state.lastOutputSample.QuadPart != 0 && now.QuadPart > state.lastOutputSample.QuadPart) {
        const double seconds = static_cast<double>(now.QuadPart - state.lastOutputSample.QuadPart) /
            (state.ticksPerMs * 1000.0);
        fps = static_cast<double>(frames - state.lastOutputFrames) / seconds;
    }
    state.lastOutputFrames = frames;
    state.lastOutputSample = now;
    return fps;
}

[[nodiscard]] PanelNumbers TakeSample(PanelState& state) noexcept {
    PanelNumbers numbers{};
    std::array<FrameSample, kFrameBufferSize> frames{};
    const FrameSummary summary =
        SummarizeFrames(std::span{frames.data(), ReadNewFrames(frames)});
    numbers.fps = summary.fps;
    numbers.frameAverageMs = summary.averageMs;
    numbers.cpuWorkMs = summary.cpuWorkMs;
    numbers.presentWaitMs = summary.presentWaitMs;

    // Frames of the last kPercentileWindowMs, newest first.
    const std::size_t recent = ReadRecentFrames(frames);
    std::array<float, kFrameBufferSize> intervals{};
    std::size_t intervalCount = 0;
    double windowMs = 0.0;
    for (std::size_t index = recent; index > 0 && windowMs < kPercentileWindowMs; --index) {
        intervals[intervalCount++] = frames[index - 1].intervalMs;
        windowMs += frames[index - 1].intervalMs;
    }
    numbers.frameLowMs = Percentile99FrameMs(std::span{intervals.data(), intervalCount});

    if (state.samplesUntilRefreshRead == 0) {
        state.refreshMs = ReadRefreshIntervalMs();
        state.samplesUntilRefreshRead = kRefreshReadSamples;
    }
    --state.samplesUntilRefreshRead;
    numbers.refreshMs = state.refreshMs;
    numbers.gpuSpanMs = ReadGpuSpanMs();
    numbers.gpuPercent = ReadGpuPercent();

    const ProcessCounters process = ReadProcessCounters();
    numbers.cpuPercent = process.cpuPercent;
    numbers.systemCpuPercent = process.systemCpuPercent;
    numbers.ramPrivateBytes = process.privateBytes;
    numbers.ramWorkingSetBytes = process.workingSetBytes;
    const VideoMemory video = ReadVideoMemory();
    numbers.vramUsedBytes = video.used;
    numbers.vramBudgetBytes = video.budget;
    numbers.resources = ReadResourceTotals();
    numbers.resourcesCounted = ResourceCountersInstalled();
    numbers.backBufferBytes = BackBufferBytes();
    numbers.fromGraphicsProvider = PerfCountersFromGraphicsProvider();
    for (const XScalPluginOptionV2& option : state.options) {
        if (std::strncmp(option.id, "FrameGeneration.Enabled", sizeof(option.id)) == 0)
            numbers.frameGenerationOn = option.value != 0.0;
    }
    numbers.outputFps = ReadOutputFps(state);
    numbers.timings = timing::ReadTimings();
    // nothing beats a loading screen, it would stay the worst frame forever
    if (const std::uint32_t loads = FinishedLoadCount(); loads != state.finishedLoads) {
        state.finishedLoads = loads;
        timing::ResetTimings();
    }
    return numbers;
}

void TakeSampleIfDue(PanelState& state) noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (state.lastSample.QuadPart != 0 &&
        static_cast<double>(now.QuadPart - state.lastSample.QuadPart) / state.ticksPerMs <
            kSampleIntervalMs) {
        return;
    }
    state.lastSample = now;
    // before the sample, that one shows whether Frame Generation is on
    // the HOTKEYS tab has nothing from the sample, so no repaint twice a second
    const bool showsHotkeys = state.shown && state.page == PanelPage::Hotkeys;
    if (showsHotkeys)
        ReadHotkeys(state);
    else if (state.shown)
        ReadSettings(state);
    if (state.shown && state.page == PanelPage::Plugins)
        ReadPlugins(state);
    if (state.shown && state.page == PanelPage::HudMods)
        ReadHudMods(state);
    if (state.shown && state.page == PanelPage::Ba2Mods)
        ReadBa2Mods(state);
    state.painter.AddSample(TakeSample(state));
    if (!showsHotkeys)
        state.needsPaint = true;
}

[[nodiscard]] bool IsFullPanelDrawn(const PanelState& state) noexcept {
    return state.shown || state.slide > 0.0;
}

void MoveSlide(PanelState& state) noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double elapsedMs =
        static_cast<double>(now.QuadPart - state.lastSlide.QuadPart) / state.ticksPerMs;
    state.lastSlide = now;
    const double step = (std::min)(elapsedMs, kLongestSlideStepMs) / kSlideMs;
    if (state.page != PanelPage::Hotkeys)
        state.sideSlide = 0.0;
    else
        state.sideSlide = std::clamp(state.sideSlide + (state.shown ? step : -step), 0.0, 1.0);
    if (state.shown) {
        state.slide = (std::min)(state.slide + step, 1.0);
    } else if (state.slide > 0.0) {
        state.slide = (std::max)(state.slide - step, 0.0);
        if (state.slide == 0.0)
            state.needsPaint = true;
    }
}

// Paints and packs the panel into the CPU copy of the picture.
void PaintIfNeeded(PanelState& state, DXGI_FORMAT format) noexcept {
    if (!state.needsPaint) {
        return;
    }
    std::optional<PanelPoint> cursor;
    if (state.inspecting) {
        cursor = PanelPoint{
            static_cast<std::uint32_t>(state.cursorX), static_cast<std::uint32_t>(state.cursorY)};
    }
    if (!state.painter.Paint(state.outputWidth, state.outputHeight, cursor)) {
        return;
    }
    state.needsPaint = false;
    const std::uint32_t pixelBytes = PackedPixelBytes(format);
    const std::size_t pitch = static_cast<std::size_t>(state.painter.Width()) * pixelBytes;
    state.packed.resize(pitch * state.painter.Height());
    state.needsUpload = state.painter.Pack(format, state.packed, pitch);
}

// The picture texture matches the back buffer's format so CopySubresourceRegion
// can write it without a shader.
[[nodiscard]] bool MakePictureIfMissing(
    PanelState& state, ID3D11Device* device, DXGI_FORMAT format) noexcept {
    const std::uint32_t width = state.painter.Width();
    const std::uint32_t height = state.painter.Height();
    Picture& picture = state.picture;
    if (picture.texture != nullptr && picture.device == device && picture.format == format &&
        picture.width == width && picture.height == height) {
        return true;
    }
    picture.release();
    if (width == 0 || height == 0) {
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    // PanelBlend reads it in a pixel shader.
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &picture.texture))) {
        picture = {};
        return false;
    }
    picture.device = device;
    picture.format = format;
    picture.width = width;
    picture.height = height;
    state.needsUpload = true;
    return true;
}

void CopyOntoBuffer(
    PanelState& state,
    ID3D11Texture2D* backBuffer,
    ID3D11Device* device,
    ID3D11DeviceContext* context) noexcept {
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || PackedPixelBytes(desc.Format) == 0) {
        return;
    }
    if (desc.Width != state.outputWidth || desc.Height != state.outputHeight) {
        state.outputWidth = desc.Width;
        state.outputHeight = desc.Height;
        state.needsPaint = true;
    }
    if (desc.Format != state.picture.format) {
        state.needsPaint = true;
    }
    const bool full = IsFullPanelDrawn(state);
    state.painter.SetCompact(!full);
    PaintIfNeeded(state, desc.Format);
    if (!MakePictureIfMissing(state, device, desc.Format)) {
        return;
    }
    if (state.needsUpload) {
        const UINT pitch = state.picture.width * PackedPixelBytes(desc.Format);
        const PanelRect side = state.painter.SideBox();
        if (side.width == 0) {
            context->UpdateSubresource(state.picture.texture, 0, nullptr, state.packed.data(), pitch, 0);
        } else {
            const D3D11_BOX panelBox{0, 0, 0, side.x, state.picture.height, 1};
            const D3D11_BOX sideBox{side.x, 0, 0, side.x + side.width, side.height, 1};
            context->UpdateSubresource(state.picture.texture, 0, &panelBox, state.packed.data(), pitch, 0);
            context->UpdateSubresource(state.picture.texture, 0, &sideBox,
                state.packed.data() + side.x * PackedPixelBytes(desc.Format), pitch, 0);
        }
        state.needsUpload = false;
    }

    const config::PerfPanelConfig& settings = config::GetRuntimeConfig().perfPanel;
    const config::PerfPanelCorner corner = settings.corner;
    const bool right = corner == config::PerfPanelCorner::TopRight ||
        corner == config::PerfPanelCorner::BottomRight;
    const PanelPoint at = state.painter.Place(desc.Width, desc.Height, right);
    {
        const PanelRect section = state.painter.Box();
        // const std::uint32_t x = at.x + section.x;
        // const std::uint32_t y = at.y + section.y;
        const PanelPoint strip = PlaceOverlay({desc.Width, desc.Height}, {section.width, section.height},
            state.overlayCorner, {settings.overlayX, settings.overlayY});
        std::uint32_t x = full ? at.x + section.x : strip.x;
        const std::uint32_t y = full ? at.y + section.y : strip.y;
        std::uint32_t hidden = 0;
        if (full) {
            const double rest = 1.0 - state.slide;
            const std::uint32_t distance = right ? desc.Width - (std::min)(x, desc.Width) : x + section.width;
            const auto offset = static_cast<std::uint32_t>(distance * rest * rest * rest);
            if (right) {
                x += offset;
            } else {
                hidden = offset > x ? offset - x : 0;
                x -= (std::min)(x, offset);
            }
        }
        if (section.width <= hidden || section.height == 0 || x >= desc.Width || y >= desc.Height) {
            return;
        }
        const D3D11_BOX box{
            section.x + hidden, section.y, 0,
            section.x + hidden + (std::min)(section.width - hidden, desc.Width - x),
            section.y + (std::min)(section.height, desc.Height - y),
            1};
        const auto draw = [&](std::uint32_t atX, std::uint32_t atY, const D3D11_BOX& from) {
            if (!state.blend.Draw(device, context, backBuffer, state.picture.texture, desc.Format, atX, atY,
                    atX + from.right - from.left, atY + from.bottom - from.top, from.left, from.top))
                context->CopySubresourceRegion(backBuffer, 0, atX, atY, 0, state.picture.texture, 0, &from);
        };
        draw(x, y, box);
        const PanelRect side = state.painter.SideBox();
        const double sideRest = 1.0 - state.sideSlide;
        const auto open = static_cast<std::uint32_t>(side.width * (1.0 - sideRest * sideRest * sideRest));
        if (full && open != 0) {
            const std::uint32_t edge = right ? x : x + (box.right - box.left);
            const std::uint32_t shownWidth = (std::min)(open, right ? edge : desc.Width - (std::min)(edge, desc.Width));
            const std::uint32_t height = (std::min)(side.height, desc.Height);
            const std::uint32_t from = right ? side.x + side.width - shownWidth : side.x;
            if (shownWidth != 0)
                draw(right ? edge - shownWidth : edge, 0, D3D11_BOX{from, 0, 0, from + shownWidth, height, 1});
        }
        const PanelRect list = state.painter.ListBox();
        if (!full && list.height != 0 && list.y < desc.Height)
            draw(0, list.y, D3D11_BOX{list.x, list.y, 0, list.x + (std::min)(list.width, desc.Width),
                list.y + (std::min)(list.height, desc.Height - list.y), 1});
    }
}

// The swap chain's device is the one the game was given. Every resource the
// panel draws with is made on the device that owns the back buffer instead,
// so a view or copy never mixes resources of two devices when a graphics
// provider hands the game a different device object.
void CopyOntoBackBuffer(
    PanelState& state,
    IDXGISwapChain* swapChain,
    ID3D11Device* device,
    ID3D11DeviceContext* context) noexcept {
    ID3D11Texture2D* backBuffer{};
    if (FAILED(swapChain->GetBuffer(
            0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuffer)))) {
        return;
    }
    ID3D11Device* owner{};
    backBuffer->GetDevice(&owner);
    if (owner == nullptr || owner == device) {
        CopyOntoBuffer(state, backBuffer, device, context);
    } else {
        ID3D11DeviceContext* ownerContext{};
        owner->GetImmediateContext(&ownerContext);
        if (ownerContext != nullptr) {
            CopyOntoBuffer(state, backBuffer, owner, ownerContext);
            ownerContext->Release();
        }
    }
    if (owner != nullptr)
        owner->Release();
    backBuffer->Release();
}

}  // namespace

void InstallPerfPanel(InputState& input) noexcept {
    const config::PerfPanelConfig& settings = config::GetRuntimeConfig().perfPanel;
    if (!settings.enabled) {
        return;
    }
    static PanelState state;
    state.input = &input;
    state.shown = settings.visible;
    state.overlay = settings.overlay;
    state.overlayTimings = settings.overlayTimings;
    state.overlayCorner = settings.overlayCorner;
    state.painter.SetStripTimings(state.overlayTimings);
    timing::SetTimingLog(state.overlayTimings);
    state.painter.SetTabsSelected(state.tabsSelected);
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    state.ticksPerMs = static_cast<double>(frequency.QuadPart) / 1000.0;
    // state.key = ResolvePanelKey(settings.key);
    state.configuredKey = settings.key;
    // The game window's thread isn't known yet; the first frame corrects this
    // if its layout differs.
    state.layout.store(::GetKeyboardLayout(0), std::memory_order_relaxed);
    state.key.store(ResolvePanelKey(settings.key, state.layout.load()), std::memory_order_relaxed);
    ListPanelKey(state.key.load());
    bool registered = input.RegisterKey(state.key) && input.RegisterKey(VK_SHIFT) &&
        input.RegisterKey(VK_ESCAPE) && input.RegisterKey(VK_DELETE) && input.RegisterKey(VK_RETURN);
    for (const std::uint8_t key : kArrowKeys)
        registered = input.RegisterKey(key) && registered;
    if (!registered) {
        DiagnosticLog("xScal perf panel: could not register the panel keys");
    }
    const XScalEventsV1* const events = events::PluginInterface();
    if (events->subscribe(events->context, kWindowOpenedEvent, &OnWindowOpened, &state) == 0)
        DiagnosticLog("xScal perf panel: could not subscribe to ModWindow.Opened");
    panel = &state;
}

// The menu font is only trusted with Latin-1; Cyrillic or kana can come out as
// boxes when the game runs in English.
[[nodiscard]] bool IsLatin1(const wchar_t* text) noexcept {
    for (; *text != L'\0'; ++text) {
        if (static_cast<unsigned int>(*text) > 0xFF)
            return false;
    }
    return true;
}

std::uint8_t PerfPanelKey() noexcept {
    return panel != nullptr ? panel->key.load(std::memory_order_relaxed) : std::uint8_t{};
}

bool PerfPanelKeyLabel(char* out, std::size_t size) noexcept {
    if (out == nullptr || size == 0 || panel == nullptr)
        return false;
    const std::uint8_t key = panel->key.load(std::memory_order_relaxed);
    if (key == 0)
        return false;
    out[0] = '\0';
    // Same layout the key was resolved with, not this thread's.
    HKL layout = panel->layout.load(std::memory_order_relaxed);
    if (layout == nullptr)
        layout = ::GetKeyboardLayout(0);
    // The character the key types without Shift. Dead keys such as ^ on German
    // layouts have the top bit set.
    const UINT character = ::MapVirtualKeyExW(key, MAPVK_VK_TO_CHAR, layout) & 0x7FFF;
    const UINT scanCode = ::MapVirtualKeyExW(key, MAPVK_VK_TO_VSC, layout);
    wchar_t label[32]{};
    if (character == L'`' && key == VK_OEM_3) {
        // The US key is printed with ~ on its top half, and the hint always
        // named it that way. UK has ` on VK_OEM_8 and ~ on another key, so
        // it gets the ` instead.
        label[0] = L'~';
    } else if (character >= 0x20 && character <= 0xFF) {
        label[0] = static_cast<wchar_t>(character);
    } else if (character > 0xFF && scanCode == kKeyBelowEscape) {
        // ё and friends: those keyboards print the US `~ on the same key.
        label[0] = L'~';
    } else {
        // Keys that type nothing, such as F1, use the layout's key name.
        if (scanCode == 0 ||
            ::GetKeyNameTextW(static_cast<LONG>(scanCode << 16), label, static_cast<int>(std::size(label))) <= 0 ||
            !IsLatin1(label))
            return false;
    }
    const int written = ::WideCharToMultiByte(
        CP_UTF8, 0, label, -1, out, static_cast<int>(size), nullptr, nullptr);
    return written > 1;
}

void SetPerfPanelGameVersion(const config::RuntimeVersion& version) noexcept {
    if (panel == nullptr) {
        return;
    }
    std::array<char, 64> game{};
    std::array<char, 32> xscal{};
    const int gameLength = std::snprintf(game.data(), game.size(), "%u.%u.%u.%u %s",
        static_cast<unsigned int>(version.major), static_cast<unsigned int>(version.minor),
        static_cast<unsigned int>(version.build), static_cast<unsigned int>(version.revision),
        plugins::PlatformName());
    const int xscalLength = std::snprintf(xscal.data(), xscal.size(),
#if XSCAL_DEV_BUILD
        "XSCAL %u.%u.%u DEV",
#else
        "XSCAL %u.%u.%u",
#endif
        static_cast<unsigned int>(config::kXScalVersion.major),
        static_cast<unsigned int>(config::kXScalVersion.minor),
        static_cast<unsigned int>(config::kXScalVersion.patch));
    if (gameLength <= 0 || xscalLength <= 0) {
        return;
    }
    panel->painter.SetVersions(game.data(), xscal.data());
}

void DrawPerfPanel(
    IDXGISwapChain* swapChain,
    ID3D11Device* device,
    ID3D11DeviceContext* context) noexcept {
    if (panel == nullptr || swapChain == nullptr || device == nullptr || context == nullptr) {
        return;
    }
    if (panel->windowThread == 0) {
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(swapChain->GetDesc(&desc)) && desc.OutputWindow != nullptr)
            panel->windowThread = ::GetWindowThreadProcessId(desc.OutputWindow, nullptr);
    }
    FollowKeyboardLayout(*panel);
    ReadKeys(*panel);
    MoveSlide(*panel);
    ApplyBa2ModChanges();
    TakeSampleIfDue(*panel);
    // if (panel->shown) {
    if (IsFullPanelDrawn(*panel) || panel->overlay) {
        CopyOntoBackBuffer(*panel, swapChain, device, context);
    }
}

bool IsPerfPanelDrawn() noexcept {
    return panel != nullptr && (IsFullPanelDrawn(*panel) || panel->overlay);
}

}  // namespace sf::modules
