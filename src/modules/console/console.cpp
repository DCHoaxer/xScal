#include "modules/console/console.hpp"

#include "api/events.hpp"
#include "api/scaleform_callbacks.hpp"
#include "api/scaleform_movie_interface.hpp"
#include "common/ascii_case.hpp"
#include "config/config.h"
#include "input/hotkey_table.hpp"
#include "input/input_state.hpp"
#include "modules/console/console_commands.hpp"
#include "modules/console/console_paint.hpp"
#include "modules/console/console_print.hpp"
#include "modules/core/perf_panel.hpp"
#include "modules/core/perf_panel_blend.hpp"
#include "platform/diagnostics.hpp"
#include "platform/mutex_lock.hpp"
#include "platform/win32_file.hpp"
#include "xscal/movie.hpp"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstdio>
#include <deque>
#include <initializer_list>
#include <mutex>
#include <new>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sf::console {
namespace {

constexpr std::size_t kMostOutputLines = 200;
constexpr std::size_t kMostKeptLines = 2000;
// --raw can print a megabyte on one line, and someone will
constexpr std::size_t kMostLineBytes = 1000;
constexpr std::size_t kMostHistory = 100;
constexpr std::size_t kMostSavedBytes = 1024 * 1024;
constexpr std::uint64_t kWatchIntervalMs = 250;
constexpr std::uint64_t kAnswerTimeoutMs = 3000;
constexpr std::uint64_t kKeyRepeatDelayMs = 400;
constexpr std::uint64_t kKeyRepeatIntervalMs = 50;
constexpr float kOpacity = 0.94f;
constexpr std::array<std::uint8_t, 5> kKeys{VK_UP, VK_DOWN, VK_PRIOR, VK_NEXT, VK_TAB};

struct Menu final {
    std::uintptr_t movie{};
    std::array<char, 56> file{};

    [[nodiscard]] std::string_view Name() const noexcept { return file.data(); }
};

struct Shared final {
    std::mutex mutex;
    std::uint32_t number{};
    bool isRunning{};
    std::shared_ptr<const Command> command;
    std::unique_ptr<CommandResult> result;
};

Shared shared;

// not in Shared, that would put the whole array into the DLL file
std::array<Menu, 64> menus;
std::size_t menuCount{};

struct State final {
    InputState* input{};
    bool isOpen{};
    bool toggleWasDown{};
    bool isInputHidden{};
    std::uint32_t textSession{};
    InputState::TextInputSnapshot text;
    std::uint64_t postedAt{};
    bool isWatching{};
    std::shared_ptr<const Command> lastCommand;
    std::uint64_t nextWatch{};
    std::size_t watchLines{};
    std::deque<Line> lines;
    std::size_t scroll{};
    std::vector<std::string> history;
    std::size_t historyAt{};
    std::bitset<256> keysDown;
    std::uint64_t nextRepeat{};
    std::string menu;
    bool needsPaint{true};
    bool isCaretDrawn{};
    // The caret stays visible while typing.
    std::uint64_t caretMovedAt{};
    Painter painter;
    modules::PanelBlend blend;
    ID3D11Device* device{};
    ID3D11Texture2D* texture{};
    std::uint32_t outputWidth{};
    std::uint32_t outputHeight{};
    std::uint32_t textureWidth{};
    std::uint32_t textureHeight{};
};

// never freed, the game keeps drawing on its deathbed
State* state{};

[[nodiscard]] std::string_view WithoutExtension(std::string_view file) noexcept {
    constexpr std::string_view kExtension = ".swf";
    if (file.size() > kExtension.size() &&
        EqualsAsciiIgnoreCase(file.substr(file.size() - kExtension.size()), kExtension))
        file.remove_suffix(kExtension.size());
    return file;
}

class MenuList final : public xscal::MoviePatch {
public:
    MenuList() : MoviePatch(nullptr) {}

    void onLoad(xscal::Movie& movie) override {
        std::string_view file = movie.url() != nullptr ? movie.url() : "";
        file = file.substr(file.find_last_of("/\\") + 1);
        file = WithoutExtension(file);
        Menu menu{movie.identity()};
        file.copy(menu.file.data(), menu.file.size() - 1);
        platform::MutexLock lock{shared.mutex};
        if (menuCount < menus.size())
            menus[menuCount++] = menu;
    }

    void onUnload(xscal::Movie& movie) override {
        const std::uintptr_t identity = movie.identity();
        ForgetMovie(identity);
        platform::MutexLock lock{shared.mutex};
        const auto end = menus.begin() + static_cast<std::ptrdiff_t>(menuCount);
        menuCount = static_cast<std::size_t>(std::remove_if(menus.begin(), end,
            [&](const Menu& menu) { return menu.movie == identity; }) - menus.begin());
    }
};

MenuList menuList;

void AddLine(State& s, std::initializer_list<std::string_view> parts, Tint tint) {
    Line& line = s.lines.emplace_back();
    Append(line.text, parts);
    line.tint = tint;
    if (s.lines.size() > kMostKeptLines)
        s.lines.pop_front();
    s.needsPaint = true;
}

std::size_t AddText(State& s, std::string_view text, Tint tint) {
    std::size_t count = 0;
    while (true) {
        const std::size_t end = text.find('\n');
        if (count == kMostOutputLines) {
            const auto left = static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')) + 1;
            AddLine(s, {xscal::detail::IndexName{static_cast<std::uint32_t>(left)}.text,
                " more lines, use --save to get all of them"}, Tint::Note);
            return count + 1;
        }
        std::string_view line = text.substr(0, end);
        if (line.size() > kMostLineBytes) {
            std::size_t cut = kMostLineBytes;
            // don't cut a UTF-8 character
            while (cut != 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80)
                --cut;
            line = line.substr(0, cut);
        }
        AddLine(s, {line, line.size() < text.substr(0, end).size() ? " ..." : ""}, tint);
        ++count;
        if (end == std::string_view::npos)
            return count;
        text.remove_prefix(end + 1);
    }
}

void __cdecl RunPosted(void* userData, XScalMovie* movie) noexcept {
    const auto number = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(userData));
    try {
        std::shared_ptr<const Command> command;
        {
            platform::MutexLock lock{shared.mutex};
            if (!shared.isRunning || shared.number != number)
                return;
            command = shared.command;
        }
        auto result = std::make_unique<CommandResult>();
        RunInMovie(movie, *command, *result);
        platform::MutexLock lock{shared.mutex};
        if (shared.isRunning && shared.number == number)
            shared.result = std::move(result);
    } catch (...) {
    }
}

[[nodiscard]] Menu FindTarget(const State& s) noexcept {
    platform::MutexLock lock{shared.mutex};
    if (menuCount == 0)
        return {};
    std::size_t target = s.menu.empty() ? menuCount - 1 : menuCount;
    const std::string_view wanted = s.menu.empty() ? std::string_view{"HUDMenu"} : std::string_view{s.menu};
    for (std::size_t index = 0; index < menuCount; ++index) {
        if (EqualsAsciiIgnoreCase(menus[index].Name(), wanted))
            target = index;
    }
    // a picked menu that closed must not send the command to another one
    return target < menuCount ? menus[target] : Menu{};
}

[[nodiscard]] bool IsRunning() noexcept {
    platform::MutexLock lock{shared.mutex};
    return shared.isRunning;
}

void PostLastCommand(State& s) {
    const Menu target = FindTarget(s);
    if (target.movie == 0) {
        if (s.menu.empty())
            AddLine(s, {"no menu is running yet"}, Tint::Error);
        else
            AddLine(s, {s.menu, " is closed, choose another menu with use"}, Tint::Error);
        s.isWatching = false;
        return;
    }
    std::uint32_t number = 0;
    {
        platform::MutexLock lock{shared.mutex};
        number = ++shared.number;
        shared.isRunning = true;
        shared.command = s.lastCommand;
        shared.result.reset();
    }
    s.postedAt = ::GetTickCount64();
    // xScal calls work in any menu
    const bool anyMenu = s.lastCommand->kind == CommandKind::Call && s.menu.empty();
    if (movieapi::Interface()->post(anyMenu ? 0 : target.movie, &RunPosted,
            reinterpret_cast<void*>(static_cast<std::uintptr_t>(number))) == 0) {
        platform::MutexLock lock{shared.mutex};
        shared.isRunning = false;
        AddLine(s, {"too much work is waiting in the menus, try again"}, Tint::Error);
        s.isWatching = false;
    }
}

[[nodiscard]] bool CopyToClipboard(std::string_view text) noexcept {
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    const HGLOBAL memory = ::GlobalAlloc(GMEM_MOVEABLE, (static_cast<std::size_t>(length) + 1) * sizeof(wchar_t));
    if (memory == nullptr)
        return false;
    bool copied = false;
    if (auto* const wide = static_cast<wchar_t*>(::GlobalLock(memory)); wide != nullptr) {
        (void)::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide, length);
        wide[length] = L'\0';
        (void)::GlobalUnlock(memory);
        if (::OpenClipboard(::GetForegroundWindow()) != FALSE) {
            copied = ::EmptyClipboard() != FALSE && ::SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
            (void)::CloseClipboard();
        }
    }
    if (!copied)
        (void)::GlobalFree(memory);
    return copied;
}

void SaveOutput(State& s, std::string_view name, std::string_view text) {
    if (name.ends_with(".json"))
        name.remove_suffix(5);
    std::array<wchar_t, 65> wideName{};
    bool isPlain = !name.empty() && name.size() < wideName.size();
    for (std::size_t index = 0; isPlain && index < name.size(); ++index) {
        const char c = name[index];
        isPlain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        wideName[index] = static_cast<wchar_t>(c);
    }
    if (!isPlain) {
        AddLine(s, {"not saved: a file name has only letters, digits, _ and -"}, Tint::Error);
        return;
    }
    if (text.size() > kMostSavedBytes) {
        AddLine(s, {"not saved: larger than 1 MB"}, Tint::Error);
        return;
    }
    std::array<wchar_t, 100> relative{};
    (void)std::swprintf(relative.data(), relative.size(), L"Data\\XSCAL\\Console\\%ls.json", wideName.data());
    platform::ExecutableRelativePath path;
    if (platform::ResolveExecutableRelativePath(L"Data\\XSCAL\\Console", path))
        (void)::CreateDirectoryW(path.c_str(), nullptr);
    const bool saved = platform::ResolveExecutableRelativePath(relative.data(), path) &&
        platform::WriteFileAtomically(path, text);
    AddLine(s, {saved ? "saved" : "could not write", " Data\\XSCAL\\Console\\", name, ".json"},
        saved ? Tint::Note : Tint::Error);
}

void ShowResult(State& s, const CommandResult& result) {
    const Command& command = *s.lastCommand;
    std::string_view found = result.text;
    if (!command.field.empty() && !result.hasFailed) {
        found = result.isJson ? FindJsonField(result.text, command.field) : std::string_view{};
        if (found.empty()) {
            AddLine(s, {"the result has no field ", command.field}, Tint::Error);
            s.isWatching = false;
            return;
        }
    }
    const std::string text = result.isJson && !command.raw ? IndentJson(found) : std::string{found};

    std::vector<std::string> before;
    if (s.watchLines != 0) {
        const std::size_t count = (std::min)(s.watchLines, s.lines.size());
        for (auto line = s.lines.end() - static_cast<std::ptrdiff_t>(count); line != s.lines.end(); ++line)
            before.push_back(std::move(line->text));
        s.lines.resize(s.lines.size() - count);
    }
    const std::size_t added = AddText(s, text, result.hasFailed ? Tint::Error : Tint::Body);
    if (!before.empty()) {
        for (std::size_t index = 0; index < added && index < s.lines.size(); ++index) {
            Line& line = s.lines[s.lines.size() - added + index];
            if (index >= before.size() || line.text != before[index])
                line.tint = Tint::Changed;
        }
    }
    if (result.hasFailed)
        s.isWatching = false;
    if (s.isWatching) {
        s.watchLines = added;
        return;
    }
    if (command.kind == CommandKind::Call || command.kind == CommandKind::Invoke) {
        std::array<char, 64> note{};
        (void)std::snprintf(note.data(), note.size(), "%.3f ms, %zu bytes", result.milliseconds, result.text.size());
        AddLine(s, {note.data()}, Tint::Note);
    }
    if (command.copy)
        AddLine(s, {CopyToClipboard(text) ? "copied" : "could not open the clipboard"}, Tint::Note);
    if (!command.saveName.empty())
        SaveOutput(s, command.saveName, text);
}

void TakeResult(State& s) {
    std::unique_ptr<CommandResult> result;
    bool gaveUp = false;
    {
        platform::MutexLock lock{shared.mutex};
        if (!shared.isRunning)
            return;
        if (shared.result) {
            result = std::move(shared.result);
            shared.isRunning = false;
        } else if (::GetTickCount64() - s.postedAt > kAnswerTimeoutMs) {
            shared.isRunning = false;
            gaveUp = true;
        }
    }
    if (gaveUp) {
        AddLine(s, {"the menu did not answer; it is closed or paused, choose another with use"}, Tint::Error);
        s.isWatching = false;
    } else if (result) {
        ShowResult(s, *result);
    }
}

void ListMenus(State& s) {
    const std::uintptr_t target = FindTarget(s).movie;
    platform::MutexLock lock{shared.mutex};
    if (menuCount == 0)
        AddLine(s, {"no menu is running yet"}, Tint::Note);
    for (std::size_t index = 0; index < menuCount; ++index) {
        const Menu& menu = menus[index];
        AddLine(s, {menu.Name(), menu.movie == target ? "  (used)" : ""}, Tint::Body);
    }
}

void DropRepeat(const State& s) noexcept {
    if (s.lastCommand == nullptr || !s.lastCommand->watch)
        return;
    platform::MutexLock lock{shared.mutex};
    shared.isRunning = false;
    shared.result.reset();
}

void RunLine(State& s, const std::string& line) {
    if (line.find_first_not_of(" \t") == std::string::npos)
        return;
    if (s.history.empty() || s.history.back() != line) {
        s.history.push_back(line);
        if (s.history.size() > kMostHistory)
            s.history.erase(s.history.begin());
    }
    s.historyAt = s.history.size();
    s.scroll = 0;
    s.isWatching = false;
    s.watchLines = 0;
    AddLine(s, {"> ", line}, Tint::Input);

    const auto parsed = std::make_shared<Command>();
    const Command& command = *parsed;
    std::string error;
    if (!ParseCommand(line, *parsed, error)) {
        AddLine(s, {error}, Tint::Error);
        return;
    }
    switch (command.kind) {
        case CommandKind::Help:
            AddText(s, HelpText(), Tint::Body);
            return;
        case CommandKind::Clear:
            s.lines.clear();
            return;
        case CommandKind::Menus:
            ListMenus(s);
            return;
        case CommandKind::Use: {
            s.menu = WithoutExtension(command.target);
            if (!EqualsAsciiIgnoreCase(FindTarget(s).Name(), std::string_view{s.menu})) {
                AddLine(s, {s.menu, " is not running, see menus"}, Tint::Error);
                s.menu.clear();
            }
            return;
        }
        case CommandKind::Api: {
            bool isFound = false;
            std::string_view name;
            for (std::size_t index = 0; !(name = CallNameAt(index)).empty(); ++index) {
                if (!ContainsIgnoreCase(name, command.target))
                    continue;
                isFound = true;
                AddLine(s, {name}, Tint::Body);
            }
            if (!isFound)
                AddLine(s, {"no xScal call has that in its name"}, Tint::Note);
            return;
        }
        default:
            break;
    }
    DropRepeat(s);
    if (IsRunning()) {
        AddLine(s, {"the last command is still waiting for its menu"}, Tint::Error);
        return;
    }
    s.lastCommand = parsed;
    s.isWatching = command.watch;
    s.nextWatch = ::GetTickCount64() + kWatchIntervalMs;
    PostLastCommand(s);
}

void Complete(State& s) {
    std::string matches;
    const std::string completed = CompleteLine(s.text.text, matches);
    if (completed != s.text.text) {
        (void)s.input->SetTextInput(s.textSession, completed);
    } else if (!matches.empty()) {
        s.watchLines = 0;
        s.isWatching = false;
        AddLine(s, {matches}, Tint::Note);
    }
}

void PressKey(State& s, std::uint8_t key) {
    const std::size_t page = (std::max)(s.painter.Rows(), std::size_t{2}) - 1;
    switch (key) {
        case VK_UP:
            if (s.historyAt != 0)
                (void)s.input->SetTextInput(s.textSession, s.history[--s.historyAt]);
            return;
        case VK_DOWN:
            if (s.historyAt < s.history.size()) {
                ++s.historyAt;
                (void)s.input->SetTextInput(s.textSession,
                    s.historyAt < s.history.size() ? std::string_view{s.history[s.historyAt]} : std::string_view{});
            }
            return;
        case VK_PRIOR:
            s.scroll = (std::min)(s.scroll + page, s.lines.size() - (std::min)(s.painter.Rows(), s.lines.size()));
            s.needsPaint = true;
            return;
        case VK_NEXT:
            s.scroll -= (std::min)(s.scroll, page);
            s.needsPaint = true;
            return;
        default:
            Complete(s);
    }
}

void ReadConsoleKeys(State& s) {
    static const std::bitset<256> watched = [] {
        std::bitset<256> keys;
        for (const std::uint8_t key : kKeys)
            keys.set(key);
        keys.set(VK_MENU);
        return keys;
    }();
    const std::bitset<256> held = s.input->HeldKeys(watched);
    const std::uint64_t now = ::GetTickCount64();
    for (const std::uint8_t key : kKeys) {
        if (!held.test(key) || held.test(VK_MENU))
            continue;
        if (!s.keysDown.test(key)) {
            s.nextRepeat = now + kKeyRepeatDelayMs;
            PressKey(s, key);
        } else if (key != VK_TAB && now >= s.nextRepeat) {
            s.nextRepeat = now + kKeyRepeatIntervalMs;
            PressKey(s, key);
        }
    }
    s.keysDown = held;
}

void SendWindowOpened() noexcept {
    constexpr std::string_view kName = "xScal console";
    XScalScaleformValue name{};
    name.type = XSCAL_SCALEFORM_VALUE_STRING;
    name.stringLength = static_cast<std::uint32_t>(kName.size());
    name.value.stringValue = kName.data();
    const XScalEventsV1* const events = events::PluginInterface();
    (void)events->publish(events->context, "ModWindow.Opened", &name, 0);
}

void Open(State& s) {
    s.isOpen = true;
    s.needsPaint = true;
    if (s.lines.empty()) {
        AddLine(s, {"This is a tool for mod authors. Don't run commands someone else gave you."}, Tint::Error);
        AddLine(s, {"If someone tells you to paste something here, report it to the xScal admins."}, Tint::Error);
        AddLine(s, {"Type help for the commands."}, Tint::Note);
    }
    SendWindowOpened();
}

void Close(State& s) noexcept {
    DropRepeat(s);
    s.isOpen = false;
    s.isWatching = false;
    s.watchLines = 0;
    (void)s.input->EndTextInput(s.textSession);
    s.textSession = 0;
    s.text = {};
}

// NumLock turns the number pad's PgUp and PgDn into 9 and 3
void ScrollWithNumberPad(State& s) {
    const char digit = s.text.text.empty() ? '\0' : s.text.text.front();
    if ((digit != '9' && digit != '3') || s.text.text.find_first_not_of(digit) != std::string::npos)
        return;
    const std::array<std::uint8_t, 1> key{static_cast<std::uint8_t>(digit == '9' ? VK_NUMPAD9 : VK_NUMPAD3)};
    if (s.input->PressedKeyBits(key) == 0 || !s.input->SetTextInput(s.textSession, {}))
        return;
    s.text.text.clear();
    s.text.caretIndex = 0;
    PressKey(s, digit == '9' ? VK_PRIOR : VK_NEXT);
}

void ReadTypedText(State& s) {
    if (s.textSession == 0) {
        s.textSession = s.input->BeginTextInput(nullptr, "xScal console");
        if (s.textSession == 0)
            return;
        s.text = {};
        s.needsPaint = true;
    }
    InputState::TextInputSnapshot text;
    if (!s.input->PollTextInput(s.textSession, text)) {
        s.textSession = 0;
        s.needsPaint = true;
        return;
    }
    if (text.revision != s.text.revision) {
        s.needsPaint = true;
        s.caretMovedAt = ::GetTickCount64();
    }
    s.text = std::move(text);
    if (s.text.status == InputState::TextInputStatus::Cancelled) {
        Close(s);
    } else if (s.text.status == InputState::TextInputStatus::Submitted) {
        const std::string line = std::move(s.text.text);
        (void)s.input->EndTextInput(s.textSession);
        s.textSession = s.input->BeginTextInput(nullptr, "xScal console");
        s.text = {};
        s.needsPaint = true;
        RunLine(s, line);
    }
}

[[nodiscard]] bool IsToggleDown(const State& s) noexcept {
    std::uint8_t key = modules::PerfPanelKey();
    if (key == 0) {
        constexpr UINT kKeyBelowEscape = 0x29;
        key = static_cast<std::uint8_t>(::MapVirtualKeyW(kKeyBelowEscape, MAPVK_VSC_TO_VK));
    }
    const std::array<std::uint8_t, 3> keys{key, VK_CONTROL, VK_MENU};
    // AltGr counts as Ctrl and Alt.
    return s.input->PressedKeyBits(keys) == 0b011;
}

[[nodiscard]] std::size_t CaretBytes(const InputState::TextInputSnapshot& text) noexcept {
    std::size_t offset = 0;
    for (std::uint32_t units = 0; offset < text.text.size() && units < text.caretIndex;) {
        const auto lead = static_cast<unsigned char>(text.text[offset]);
        offset += lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        units += lead < 0xF0 ? 1 : 2;
    }
    return (std::min)(offset, text.text.size());
}

// Changes only the caret's pixels, painting the whole console takes too long for this.
void BlinkCaret(State& s, ID3D11DeviceContext* context) {
    constexpr std::uint64_t kBlinkMs = 530;
    const CaretBox& caret = s.painter.Caret();
    const bool isVisible = (::GetTickCount64() - s.caretMovedAt) / kBlinkMs % 2 == 0;
    if (caret.right == 0 || isVisible == s.isCaretDrawn)
        return;
    const D3D11_BOX box{caret.left, caret.top, 0, caret.right, caret.bottom, 1};
    const std::uint32_t stride = s.painter.Width() * 4;
    if (isVisible)
        context->UpdateSubresource(s.texture, 0, &box, s.painter.CaretRgba().data(), (caret.right - caret.left) * 4, 0);
    else
        context->UpdateSubresource(s.texture, 0, &box,
            s.painter.Rgba().data() + std::size_t{caret.top} * stride + std::size_t{caret.left} * 4, stride, 0);
    s.isCaretDrawn = isVisible;
}

[[nodiscard]] bool UpdateTexture(State& s, ID3D11Device* device, ID3D11DeviceContext* context) {
    if (s.needsPaint) {
        s.scroll = (std::min)(s.scroll, s.lines.size() - (std::min)(s.painter.Rows(), s.lines.size()));
        const Menu target = FindTarget(s);
        std::string title;
        Append(title, {"XSCAL CONSOLE   ", target.movie != 0 ? target.Name() : s.menu.empty() ? "no menu" : s.menu,
            target.movie == 0 && !s.menu.empty() ? " (closed)" : "",
            s.isWatching ? "   repeating" : "", s.scroll != 0 ? "   scrolled up" : ""});
        const View view{.title = title, .lines = &s.lines, .scroll = s.scroll, .input = s.text.text,
            .caret = CaretBytes(s.text),
            .inputNote = s.textSession == 0 ? std::string_view{"another mod is reading the keyboard"} : std::string_view{}};
        if (!s.painter.Paint(s.outputWidth, s.outputHeight, view))
            return false;
    }
    const std::uint32_t width = s.painter.Width();
    const std::uint32_t height = s.painter.Height();
    const bool isNew = s.texture == nullptr || s.device != device || s.textureWidth != width || s.textureHeight != height;
    if (isNew) {
        if (s.texture != nullptr)
            s.texture->Release();
        s.texture = nullptr;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &s.texture))) {
            s.texture = nullptr;
            return false;
        }
        s.device = device;
        s.textureWidth = width;
        s.textureHeight = height;
    }
    if (isNew || s.needsPaint) {
        context->UpdateSubresource(s.texture, 0, nullptr, s.painter.Rgba().data(), width * 4, 0);
        s.isCaretDrawn = false;
    }
    BlinkCaret(s, context);
    s.needsPaint = false;
    return true;
}

void DrawOnto(State& s, ID3D11Texture2D* backBuffer, ID3D11Device* device, ID3D11DeviceContext* context) {
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1)
        return;
    if (desc.Width != s.outputWidth || desc.Height != s.outputHeight) {
        s.outputWidth = desc.Width;
        s.outputHeight = desc.Height;
        s.needsPaint = true;
    }
    if (UpdateTexture(s, device, context) &&
        s.blend.DrawWithAlpha(device, context, backBuffer, desc.Format, s.texture, 0, 0, s.textureWidth,
            s.textureHeight, kOpacity))
        return;
    // can't draw, so give the keys back
    DiagnosticLogFormat("xScal console: could not draw onto DXGI format %d, closed", static_cast<int>(desc.Format));
    Close(s);
}

void DrawOpen(State& s, IDXGISwapChain* swapChain) {
    ID3D11Texture2D* backBuffer{};
    if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuffer))))
        return;
    ID3D11Device* device{};
    backBuffer->GetDevice(&device);
    if (device != nullptr) {
        ID3D11DeviceContext* context{};
        device->GetImmediateContext(&context);
        if (context != nullptr) {
            DrawOnto(s, backBuffer, device, context);
            context->Release();
        }
        device->Release();
    }
    backBuffer->Release();
}

void Update(State& s, IDXGISwapChain* swapChain) {
    const bool isToggleDown = IsToggleDown(s);
    if (isToggleDown && !s.toggleWasDown) {
        if (s.isOpen)
            Close(s);
        else
            Open(s);
    }
    s.toggleWasDown = isToggleDown;
    if (!s.isOpen) {
        // wait for Esc to come up, else it opens the game menu
        constexpr std::array<std::uint8_t, 1> kEscape{VK_ESCAPE};
        if (s.isInputHidden && s.input->PressedKeyBits(kEscape) == 0) {
            s.isInputHidden = false;
            (void)s.input->HideInputFromGame(false);
            hotkeys::PausePolling(false);
        }
        return;
    }
    // every frame, the panel undoes both when it closes
    s.isInputHidden = true;
    (void)s.input->HideInputFromGame(true);
    // mods read keys from Windows, typing would trigger their hotkeys
    hotkeys::PausePolling(true);
    ReadTypedText(s);
    if (!s.isOpen)
        return;
    ScrollWithNumberPad(s);
    ReadConsoleKeys(s);
    TakeResult(s);
    if (s.isWatching && ::GetTickCount64() >= s.nextWatch && !IsRunning()) {
        s.nextWatch = ::GetTickCount64() + kWatchIntervalMs;
        PostLastCommand(s);
    }
    DrawOpen(s, swapChain);
}

}  // namespace

bool IsEnabled() noexcept {
#if XSCAL_DEV_BUILD
    return true;
#else
    return config::GetRuntimeConfig().console.enabled;
#endif
}

void SetInput(InputState& input) noexcept {
    if (!IsEnabled())
        return;
    state = new (std::nothrow) State{};
    if (state != nullptr)
        state->input = &input;
}

void Install() noexcept {
    if (IsEnabled() && !menuList.install(movieapi::Interface()))
        DiagnosticLog("xScal console: could not follow the menus");
}

void Draw(IDXGISwapChain* swapChain) noexcept {
    if (state == nullptr || swapChain == nullptr)
        return;
    try {
        Update(*state, swapChain);
    } catch (...) {
        DiagnosticLog("xScal console: out of memory, closed");
        Close(*state);
    }
}

bool IsUsingPanelKey() noexcept {
    return state != nullptr && (state->isOpen || state->toggleWasDown);
}

}  // namespace sf::console
