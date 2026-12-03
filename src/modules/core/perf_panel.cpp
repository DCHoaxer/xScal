#include "modules/core/perf_panel.hpp"

#include "config/config.h"
#include "config/target_profile.hpp"
#include "input/input_state.hpp"
#include "modules/core/frame_timing.hpp"
#include "modules/core/memory_counters.hpp"
#include "modules/core/perf_panel_paint.hpp"
#include "platform/diagnostics.hpp"
#include "plugins/plugins.hpp"
#include "xscal/plugin_api.h"

#include <Windows.h>
#include <d3d11.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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
struct PanelState final {
    InputState* input{};
    PanelPainter painter;
    Picture picture;
    std::vector<std::uint8_t> packed;

    bool shown{};
    bool inspecting{};
    bool keyWasDown{};
    bool escapeWasDown{};
    bool needsPaint{true};
    bool needsUpload{};
    std::uint32_t framesUntilSuppress{};
    std::uint32_t samplesUntilRefreshRead{};
    double refreshMs{};
    double ticksPerMs{1.0};
    LARGE_INTEGER lastSample{};
    DXGI_FORMAT loggedFormat{DXGI_FORMAT_UNKNOWN};
    std::uint32_t outputWidth{};
    std::uint32_t outputHeight{};
    // Inspect-mode cursor in panel pixels.
    double cursorX{};
    double cursorY{};
    // The options the frame section shows, in the order of its rows.
    std::vector<XScalPluginOptionV2> options;
    // The option the arrow keys change in inspect mode.
    std::size_t selected{};
    std::array<bool, 4> arrowWasDown{};
    bool arrowsSuppressed{};
    // Output frame counter of the Frame Generation module, read at each sample.
    std::uint64_t (__cdecl* outputFrames)() noexcept{};
    bool outputFramesLooked{};
    std::uint64_t lastOutputFrames{};
    LARGE_INTEGER lastOutputSample{};
};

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

// Reads the options again and hands them to the painter. Without
// Framegen.Pack2 the module is not loaded and the frame section shows none.
void ReadSettings(PanelState& state) noexcept {
    try {
        state.options = plugins::ReadModuleOptions(kFrameGenerationModule);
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
    state.painter.SetSelectedSetting(state.options.empty()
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
    if (!plugins::SetModuleOption(kFrameGenerationModule, id, NextValue(option, direction)))
        DiagnosticLogFormat("xScal perf panel: %.*s refused the new value of %.*s",
            static_cast<int>(kFrameGenerationModule.size()), kFrameGenerationModule.data(),
            static_cast<int>(id.size()), id.data());
    ReadSettings(state);
}

void SetInspect(PanelState& state, bool on) noexcept {
    if (on == state.inspecting) {
        return;
    }
    state.inspecting = on;
    if (on) {
        (void)state.input->BeginMouseCapture();
        // Esc would also open the game menu when it leaves inspect mode.
        (void)state.input->SuppressKey(VK_ESCAPE);
        state.cursorX = state.painter.Width() / 2.0;
        state.cursorY = state.painter.DrawnHeight() / 2.0;
    } else {
        (void)state.input->EndMouseCapture();
        (void)state.input->UnsuppressKey(VK_ESCAPE);
    }
    ReadSettings(state);
}

// ~ toggles the panel, Shift+~ toggles inspect mode while it is shown, and
// Esc leaves inspect mode. While the panel is shown, Up and Down select a
// Frame Generation option in the frame section and Left and Right change it.
// While the panel lists options, the arrows change them and do not reach the
// game. The suppression is applied again with the toggle key's, because other
// plugins that use the same keys can lift it.
void SuppressArrows(PanelState& state, bool on) noexcept {
    for (const std::uint8_t arrow : kArrowKeys) {
        if (on)
            (void)state.input->SuppressKey(arrow);
        else
            (void)state.input->UnsuppressKey(arrow);
    }
    state.arrowsSuppressed = on;
}

void ReadArrows(PanelState& state) noexcept {
    std::array<bool, 4> pressed{};
    for (std::size_t i = 0; i < kArrowKeys.size(); ++i) {
        const bool down = state.input->IsKeyPressed(kArrowKeys[i]);
        pressed[i] = down && !state.arrowWasDown[i];
        state.arrowWasDown[i] = down;
    }
    if (state.options.empty())
        return;
    const std::size_t last = state.options.size() - 1;
    if (pressed[0] || pressed[1]) {
        state.selected = pressed[0]
            ? (state.selected == 0 ? last : state.selected - 1)
            : (state.selected >= last ? 0 : state.selected + 1);
        state.painter.SetSelectedSetting(state.selected);
        state.needsPaint = true;
    } else if (pressed[2]) {
        ChangeSelected(state, -1);
    } else if (pressed[3]) {
        ChangeSelected(state, 1);
    }
}

void ReadKeys(PanelState& state) noexcept {
    const std::uint8_t key = config::GetRuntimeConfig().perfPanel.key;
    const bool wantArrows = state.shown && !state.options.empty();
    if (state.framesUntilSuppress == 0) {
        (void)state.input->SuppressKey(key);
        if (wantArrows)
            SuppressArrows(state, true);
        state.framesUntilSuppress = kSuppressFrames;
    }
    --state.framesUntilSuppress;
    if (wantArrows != state.arrowsSuppressed)
        SuppressArrows(state, wantArrows);

    const bool keyDown = state.input->IsKeyPressed(key);
    const bool escapeDown = state.input->IsKeyPressed(VK_ESCAPE);
    const bool keyPressed = keyDown && !state.keyWasDown;
    const bool escapePressed = escapeDown && !state.escapeWasDown;
    state.keyWasDown = keyDown;
    state.escapeWasDown = escapeDown;

    if (keyPressed && state.shown && state.input->IsKeyPressed(VK_SHIFT)) {
        SetInspect(state, !state.inspecting);
    } else if (keyPressed) {
        state.shown = !state.shown;
        if (!state.shown) {
            SetInspect(state, false);
        } else {
            ReadSettings(state);
        }
        state.needsPaint = true;
    } else if (escapePressed && state.inspecting) {
        SetInspect(state, false);
    }

    if (state.inspecting) {
        const InputState::MouseSnapshot mouse = state.input->PollMouse();
        if (mouse.dx != 0 || mouse.dy != 0) {
            const double right = (std::max)(state.painter.Width(), 1u) - 1.0;
            const double bottom = (std::max)(state.painter.DrawnHeight(), 1u) - 1.0;
            state.cursorX = std::clamp(state.cursorX + static_cast<double>(mouse.dx), 0.0, right);
            state.cursorY = std::clamp(state.cursorY + static_cast<double>(mouse.dy), 0.0, bottom);
            state.needsPaint = true;
        }
    }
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
    // Also picks up changes made in the game's own menus. Read before the
    // sample, which shows whether Frame Generation is on.
    if (state.shown)
        ReadSettings(state);
    state.painter.AddSample(TakeSample(state));
    state.needsPaint = true;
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
    if (picture.texture != nullptr && picture.format == format &&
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
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &picture.texture))) {
        picture = {};
        return false;
    }
    picture.format = format;
    picture.width = width;
    picture.height = height;
    state.needsUpload = true;
    return true;
}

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
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    if (desc.Format != state.loggedFormat) {
        state.loggedFormat = desc.Format;
        DiagnosticLogFormat("xScal perf panel: back buffer %ux%u, DXGI format %d",
            desc.Width, desc.Height, static_cast<int>(desc.Format));
    }
    if (desc.SampleDesc.Count != 1 || PackedPixelBytes(desc.Format) == 0) {
        backBuffer->Release();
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
    PaintIfNeeded(state, desc.Format);
    if (!MakePictureIfMissing(state, device, desc.Format)) {
        backBuffer->Release();
        return;
    }
    if (state.needsUpload) {
        const UINT pitch = state.picture.width * PackedPixelBytes(desc.Format);
        context->UpdateSubresource(state.picture.texture, 0, nullptr, state.packed.data(), pitch, 0);
        state.needsUpload = false;
    }

    const config::PerfPanelCorner corner = config::GetRuntimeConfig().perfPanel.corner;
    const bool right = corner == config::PerfPanelCorner::TopRight ||
        corner == config::PerfPanelCorner::BottomRight;
    const bool bottom = corner == config::PerfPanelCorner::BottomLeft ||
        corner == config::PerfPanelCorner::BottomRight;
    PanelPoint at = state.painter.Place(desc.Width, desc.Height, right);
    const std::uint32_t drawn = state.painter.DrawnHeight();
    if (bottom && desc.Height > drawn + at.y) {
        at.y = desc.Height - drawn - at.y;
    }
    {
        const PanelRect section = state.painter.Box();
        const std::uint32_t x = at.x + section.x;
        const std::uint32_t y = at.y + section.y;
        if (section.width == 0 || section.height == 0 || x >= desc.Width || y >= desc.Height) {
            backBuffer->Release();
            return;
        }
        const D3D11_BOX box{
            section.x, section.y, 0,
            section.x + (std::min)(section.width, desc.Width - x),
            section.y + (std::min)(section.height, desc.Height - y),
            1};
        context->CopySubresourceRegion(backBuffer, 0, x, y, 0, state.picture.texture, 0, &box);
    }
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
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    state.ticksPerMs = static_cast<double>(frequency.QuadPart) / 1000.0;
    bool registered = input.RegisterKey(settings.key) && input.RegisterKey(VK_SHIFT) &&
        input.RegisterKey(VK_ESCAPE);
    for (const std::uint8_t key : kArrowKeys)
        registered = input.RegisterKey(key) && registered;
    if (!registered) {
        DiagnosticLog("xScal perf panel: could not register the panel keys");
    }
    panel = &state;
}

void SetPerfPanelGameVersion(const config::RuntimeVersion& version) noexcept {
    if (panel == nullptr) {
        return;
    }
    std::array<char, 64> game{};
    std::array<char, 32> xscal{};
    const int gameLength = std::snprintf(game.data(), game.size(), "FALLOUT 76 %u.%u.%u.%u %s",
        static_cast<unsigned int>(version.major), static_cast<unsigned int>(version.minor),
        static_cast<unsigned int>(version.build), static_cast<unsigned int>(version.revision),
        plugins::PlatformName());
    const int xscalLength = std::snprintf(xscal.data(), xscal.size(), "XSCAL %u.%u.%u",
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
    ReadKeys(*panel);
    TakeSampleIfDue(*panel);
    if (panel->shown) {
        CopyOntoBackBuffer(*panel, swapChain, device, context);
    }
}

}  // namespace sf::modules
