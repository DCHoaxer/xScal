#include "modules/core/hotkey_page.hpp"

#include <Xinput.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdio>
#include <span>
#include <string_view>
#include <utility>

namespace sf::modules {
namespace {

struct TypingRow final {
    std::uint8_t x;
    std::uint8_t row;
    std::uint8_t firstScanCode;
    std::string_view usKeys;
};

constexpr TypingRow kTypingRows[]{
    {4, 1, 0x02, "1234567890-="},
    {6, 2, 0x10, "QWERTYUIOP[]"},
    {7, 3, 0x1E, "ASDFGHJKL;'"},
    {9, 4, 0x2C, "ZXCVBNM,./"},
};

struct FixedKey final {
    const char* label;
    std::uint8_t key;
    std::uint8_t x;
    std::uint8_t row;
    std::uint8_t width{4};
    std::uint8_t rows{1};
};

constexpr FixedKey kFixedKeys[]{
    {"ESC", VK_ESCAPE, 0, 0},
    {"F1", VK_F1, 8, 0}, {"F2", VK_F2, 12, 0}, {"F3", VK_F3, 16, 0}, {"F4", VK_F4, 20, 0},
    {"F5", VK_F5, 26, 0}, {"F6", VK_F6, 30, 0}, {"F7", VK_F7, 34, 0}, {"F8", VK_F8, 38, 0},
    {"F9", VK_F9, 44, 0}, {"F10", VK_F10, 48, 0}, {"F11", VK_F11, 52, 0}, {"F12", VK_F12, 56, 0},
    {"PRT", VK_SNAPSHOT, 61, 0}, {"SCR", VK_SCROLL, 65, 0}, {"PAU", VK_PAUSE, 69, 0},
    {"TAB", VK_TAB, 0, 2, 6}, {"CAPS", VK_CAPITAL, 0, 3, 7},
    {"CTRL", VK_CONTROL, 0, 5, 5}, {"WIN", VK_LWIN, 5, 5, 5}, {"ALT", VK_MENU, 10, 5, 5},
    {"ALT", VK_MENU, 40, 5, 5}, {"WIN", VK_RWIN, 45, 5, 5},
    {"MENU", VK_APPS, 50, 5, 5}, {"CTRL", VK_CONTROL, 55, 5, 5},
    {"INS", VK_INSERT, 61, 1}, {"HOM", VK_HOME, 65, 1}, {"PGU", VK_PRIOR, 69, 1},
    {"DEL", VK_DELETE, 61, 2}, {"END", VK_END, 65, 2}, {"PGD", VK_NEXT, 69, 2},
    {"UP", VK_UP, 65, 4}, {"LT", VK_LEFT, 61, 5}, {"DN", VK_DOWN, 65, 5}, {"RT", VK_RIGHT, 69, 5},
    {"NUM", VK_NUMLOCK, 74, 1}, {"/", VK_DIVIDE, 78, 1}, {"*", VK_MULTIPLY, 82, 1},
    {"-", VK_SUBTRACT, 86, 1},
    {"7", VK_NUMPAD7, 74, 2}, {"8", VK_NUMPAD8, 78, 2}, {"9", VK_NUMPAD9, 82, 2},
    {"+", VK_ADD, 86, 2, 4, 2},
    {"4", VK_NUMPAD4, 74, 3}, {"5", VK_NUMPAD5, 78, 3}, {"6", VK_NUMPAD6, 82, 3},
    {"1", VK_NUMPAD1, 74, 4}, {"2", VK_NUMPAD2, 78, 4}, {"3", VK_NUMPAD3, 82, 4},
    {"ENT", VK_RETURN, 86, 4, 4, 2}, {"0", VK_NUMPAD0, 74, 5, 8}, {".", VK_DECIMAL, 82, 5},
    {"MOUSE 1", VK_LBUTTON, 0, 6, 9}, {"MOUSE 2", VK_RBUTTON, 9, 6, 9}, {"MOUSE 3", VK_MBUTTON, 18, 6, 9},
    {"MOUSE 4", VK_XBUTTON1, 27, 6, 9}, {"MOUSE 5", VK_XBUTTON2, 36, 6, 9},
};

constexpr FixedKey kAnsiKeys[]{
    {"BACK", VK_BACK, 52, 1, 8}, {"ENTER", VK_RETURN, 51, 3, 9}, {"SHIFT", VK_SHIFT, 0, 4, 9},
    {"SHIFT", VK_SHIFT, 49, 4, 11}, {"SPACE", VK_SPACE, 15, 5, 25},
};
constexpr FixedKey kIsoKeys[]{
    {"BACK", VK_BACK, 52, 1, 8}, {"ENTER", VK_RETURN, 55, 2, 5, 2}, {"SHIFT", VK_SHIFT, 0, 4, 5},
    {"SHIFT", VK_SHIFT, 49, 4, 11}, {"SPACE", VK_SPACE, 15, 5, 25},
};
constexpr FixedKey kBrazilianKeys[]{
    {"BACK", VK_BACK, 52, 1, 8}, {"ENTER", VK_RETURN, 55, 2, 5, 2}, {"SHIFT", VK_SHIFT, 0, 4, 5},
    {"SHIFT", VK_SHIFT, 53, 4, 7}, {"SPACE", VK_SPACE, 15, 5, 25},
};
constexpr FixedKey kJapaneseKeys[]{
    {"BACK", VK_BACK, 56, 1, 4}, {"ENTER", VK_RETURN, 55, 2, 5, 2}, {"SHIFT", VK_SHIFT, 0, 4, 9},
    {"SHIFT", VK_SHIFT, 53, 4, 7}, {"NCV", VK_NONCONVERT, 15, 5, 5}, {"SPACE", VK_SPACE, 20, 5, 10},
    {"CNV", VK_CONVERT, 30, 5, 5}, {"KANA", VK_KANA, 35, 5, 5},
};

struct TypingKeyPlace final {
    std::uint8_t scanCode;
    char usKey;
    std::uint8_t x;
    std::uint8_t row;
    std::uint8_t width{4};
};

constexpr TypingKeyPlace kAnsiTyping[]{{0x2B, '\\', 54, 2, 6}};
constexpr TypingKeyPlace kIsoTyping[]{{0x2B, '\\', 51, 3}, {0x56, '<', 5, 4}};
constexpr TypingKeyPlace kBrazilianTyping[]{{0x2B, ']', 51, 3}, {0x56, '\\', 5, 4}, {0x73, '/', 49, 4}};
constexpr TypingKeyPlace kJapaneseTyping[]{{0x2B, ']', 51, 3}, {0x7D, '\\', 52, 1}, {0x73, '\\', 49, 4}};

struct Shape final {
    std::span<const FixedKey> keys;
    std::span<const TypingKeyPlace> typing;
};

// Windows has no idea what your keyboard looks like, so guess from the layout
[[nodiscard]] Shape FindShape(HKL layout) noexcept {
    const auto bits = reinterpret_cast<ULONG_PTR>(layout);
    LANGID language = HIWORD(bits);
    if (language == 0 || language >= 0xE000)
        language = LOWORD(bits);
    if (language == MAKELANGID(LANG_PORTUGUESE, SUBLANG_PORTUGUESE_BRAZILIAN))
        return {kBrazilianKeys, kBrazilianTyping};
    switch (PRIMARYLANGID(language)) {
    case LANG_JAPANESE:
        return {kJapaneseKeys, kJapaneseTyping};
    case LANG_ENGLISH:
        if (language == MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_UK) ||
            language == MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_EIRE))
            return {kIsoKeys, kIsoTyping};
        return {kAnsiKeys, kAnsiTyping};
    case LANG_CHINESE:
    case LANG_DUTCH:
    case LANG_HINDI:
    case LANG_KOREAN:
    case LANG_POLISH:
    case LANG_RUSSIAN:
    case LANG_THAI:
    case LANG_UKRAINIAN:
    case LANG_VIETNAMESE:
        return {kAnsiKeys, kAnsiTyping};
    default:
        return {kIsoKeys, kIsoTyping};
    }
}

constexpr std::uint8_t kKeyHeight = 4;

[[nodiscard]] constexpr std::uint8_t TopOf(std::uint8_t row) noexcept {
    return static_cast<std::uint8_t>(row * kKeyHeight + (row > 0 ? 1 : 0) + (row > 5 ? 1 : 0));
}

[[nodiscard]] wchar_t TypedCharacter(UINT scanCode, HKL layout) noexcept {
    const UINT key = ::MapVirtualKeyExW(scanCode, MAPVK_VSC_TO_VK, layout);
    return static_cast<wchar_t>(::MapVirtualKeyExW(key, MAPVK_VK_TO_CHAR, layout) & 0x7FFF);
}

[[nodiscard]] PanelKeyCap TypingKey(
    std::uint8_t scanCode, char usKey, std::uint8_t x, std::uint8_t row, std::uint8_t width, HKL layout) {
    PanelKeyCap cap{std::string(1, usKey), 0, x, TopOf(row), width, kKeyHeight};
    cap.key = static_cast<std::uint8_t>(::MapVirtualKeyExW(scanCode, MAPVK_VSC_TO_VK, layout));
    // the game font is only good for Latin-1
    const wchar_t typed = TypedCharacter(scanCode, layout);
    if (typed == L'`' && cap.key == VK_OEM_3) {
        cap.label = "~";
    } else if (typed > 0x20 && typed <= 0xFF) {
        char text[8]{};
        const int size = ::WideCharToMultiByte(CP_UTF8, 0, &typed, 1, text, sizeof(text), nullptr, nullptr);
        if (size > 0)
            cap.label.assign(text, static_cast<std::size_t>(size));
    }
    return cap;
}

[[nodiscard]] std::vector<PanelKeyCap> BuildKeyboard(HKL layout) {
    std::vector<PanelKeyCap> caps;
    caps.reserve(110);
    const Shape shape = FindShape(layout);
    const auto addKeys = [&caps](std::span<const FixedKey> keys) {
        for (const FixedKey& key : keys)
            caps.push_back({key.label, key.key, key.x, TopOf(key.row), key.width,
                static_cast<std::uint8_t>(key.rows * kKeyHeight)});
    };
    addKeys(kFixedKeys);
    addKeys(shape.keys);
    caps.push_back(TypingKey(0x29, '`', 0, 1, 4, layout));
    for (const TypingRow& row : kTypingRows) {
        for (std::size_t i = 0; i < row.usKeys.size(); ++i)
            caps.push_back(TypingKey(static_cast<std::uint8_t>(row.firstScanCode + i), row.usKeys[i],
                static_cast<std::uint8_t>(row.x + i * 4), row.row, 4, layout));
    }
    for (const TypingKeyPlace& key : shape.typing)
        caps.push_back(TypingKey(key.scanCode, key.usKey, key.x, key.row, key.width, layout));
    return caps;
}

[[nodiscard]] std::uint8_t WithoutSide(std::uint8_t key) noexcept {
    switch (key) {
    case VK_LSHIFT:
    case VK_RSHIFT:
        return VK_SHIFT;
    case VK_LCONTROL:
    case VK_RCONTROL:
        return VK_CONTROL;
    case VK_LMENU:
    case VK_RMENU:
        return VK_MENU;
    default:
        return key;
    }
}

[[nodiscard]] std::string KeyName(std::uint8_t key, const std::vector<PanelKeyCap>& caps) {
    if (key >= VK_NUMPAD0 && key <= VK_NUMPAD9)
        return "NUM " + std::to_string(key - VK_NUMPAD0);
    switch (key) {
    case VK_DIVIDE: return "NUM /";
    case VK_MULTIPLY: return "NUM *";
    case VK_SUBTRACT: return "NUM -";
    case VK_ADD: return "NUM +";
    case VK_DECIMAL: return "NUM .";
    case VK_LEFT: return "LEFT";
    case VK_RIGHT: return "RIGHT";
    case VK_DOWN: return "DOWN";
    case VK_HOME: return "HOME";
    case VK_PRIOR: return "PGUP";
    case VK_NEXT: return "PGDN";
    default: break;
    }
    const auto cap = std::ranges::find(caps, WithoutSide(key), &PanelKeyCap::key);
    if (cap != caps.end())
        return cap->label;
    char text[16];
    (void)std::snprintf(text, sizeof(text), "KEY 0x%02X", key);
    return text;
}

constexpr std::pair<std::uint16_t, const char*> kButtonNames[]{
    {XINPUT_GAMEPAD_LEFT_SHOULDER, "LB"}, {XINPUT_GAMEPAD_RIGHT_SHOULDER, "RB"},
    {XINPUT_GAMEPAD_LEFT_THUMB, "L3"}, {XINPUT_GAMEPAD_RIGHT_THUMB, "R3"},
    {XINPUT_GAMEPAD_BACK, "BACK"}, {XINPUT_GAMEPAD_START, "START"},
    {XINPUT_GAMEPAD_DPAD_UP, "PAD UP"}, {XINPUT_GAMEPAD_DPAD_DOWN, "PAD DOWN"},
    {XINPUT_GAMEPAD_DPAD_LEFT, "PAD LEFT"}, {XINPUT_GAMEPAD_DPAD_RIGHT, "PAD RIGHT"},
    {XINPUT_GAMEPAD_A, "PAD A"}, {XINPUT_GAMEPAD_B, "PAD B"},
    {XINPUT_GAMEPAD_X, "PAD X"}, {XINPUT_GAMEPAD_Y, "PAD Y"},
};

[[nodiscard]] std::string HotkeyText(const hotkeys::Hotkey& hotkey, const std::vector<PanelKeyCap>& caps) {
    std::string text;
    const auto add = [&text](std::string_view part, const char* between) {
        if (!text.empty())
            text += between;
        text += part;
    };
    if (hotkey.key != 0) {
        if (hotkey.modifiers & hotkeys::kControl)
            add("CTRL", "+");
        if (hotkey.modifiers & hotkeys::kShift)
            add("SHIFT", "+");
        if (hotkey.modifiers & hotkeys::kAlt)
            add("ALT", "+");
        add(KeyName(hotkey.key, caps), "+");
    }
    const char* between = " / ";
    for (const auto& [button, name] : kButtonNames) {
        if (hotkey.buttons & button) {
            add(name, between);
            between = "+";
        }
    }
    return text;
}

[[nodiscard]] std::bitset<256> WindowKeys() noexcept {
    std::bitset<256> keys;
    for (const std::uint8_t key : {VK_LBUTTON, VK_RBUTTON, VK_RETURN, VK_ESCAPE, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT,
             VK_SHIFT, VK_LSHIFT, VK_RSHIFT, VK_CONTROL, VK_LCONTROL, VK_RCONTROL, VK_MENU, VK_LMENU, VK_RMENU})
        keys[key] = true;
    return keys;
}

[[nodiscard]] std::bitset<256> OpeningKeys(const hotkeys::Table& table, const hotkeys::KeyUser& user) noexcept {
    // a mod waiting for Shift reads no other key, so list them all
    std::bitset<256> keys = user.polled & ~WindowKeys();
    if (keys.none())
        keys = user.keys & ~WindowKeys();
    for (const hotkeys::KeyChange& change : table.changes) {
        if (change.user == user.name && (user.keys | user.polled)[change.key])
            keys[change.key] = true;
    }
    return keys;
}

[[nodiscard]] std::string Capitals(std::string text) {
    for (char& letter : text) {
        if (letter >= 'a' && letter <= 'z')
            letter = static_cast<char>(letter - 'a' + 'A');
    }
    return text;
}

}  // namespace

PanelHotkeys BuildHotkeyPage(const hotkeys::Table& table, HKL layout) {
    PanelHotkeys page;
    page.caps = BuildKeyboard(layout);
    std::vector<hotkeys::Hotkey> sorted = table.hotkeys;
    std::ranges::sort(sorted, [](const hotkeys::Hotkey& a, const hotkeys::Hotkey& b) {
        return a.mod != b.mod ? a.mod < b.mod : a.action < b.action;
    });
    const auto add = [&](std::size_t user, hotkeys::Hotkey& hotkey, bool described) {
        const std::uint8_t modKey = hotkey.key;
        const std::uint8_t key = table.KeyFor(hotkey.owner, modKey);
        hotkey.key = WithoutSide(key);
        page.hotkeys.push_back({user, described ? Capitals(hotkey.action) : "NO DESCRIPTION",
            HotkeyText(hotkey, page.caps), hotkey.key, false, described, hotkey.owner, modKey,
            key != modKey ? KeyName(modKey, page.caps) : std::string{}});
    };
    for (std::size_t i = 0; i < sorted.size(); ++i) {
        if (i == 0 || sorted[i - 1].mod != sorted[i].mod)
            page.users.push_back({Capitals(sorted[i].mod), {}, 0, false, false});
        add(page.users.size() - 1, sorted[i], true);
    }

    std::vector<hotkeys::KeyUser> registered = table.users;
    std::ranges::sort(registered, {}, &hotkeys::KeyUser::name);
    for (const hotkeys::KeyUser& user : registered) {
        const auto isOwn = [&](const PanelHotkey& hotkey) { return hotkey.described && hotkey.owner == user.name; };
        const auto own = std::ranges::find_if(page.hotkeys, isOwn);
        std::size_t index = own != page.hotkeys.end() ? own->user : page.users.size();
        const std::bitset<256> opening = OpeningKeys(table, user);
        std::size_t others = 0;
        for (std::size_t key = 1; key < user.keys.size(); ++key) {
            const auto isKey = [&](const PanelHotkey& hotkey) { return isOwn(hotkey) && hotkey.modKey == key; };
            if (!(user.keys[key] || user.polled[key]) || std::ranges::any_of(page.hotkeys, isKey))
                continue;
            if (!opening[key]) {
                ++others;
                continue;
            }
            if (index == page.users.size())
                page.users.push_back({Capitals(user.name), {}, 0, true, false});
            hotkeys::Hotkey hotkey{{}, {}, static_cast<std::uint8_t>(key), 0, 0, user.name};
            add(index, hotkey, false);
            std::string& names = page.users[index].keyNames;
            if (!names.empty())
                names += ", ";
            names += page.hotkeys.back().keys;
        }
        if (index < page.users.size())
            page.users[index].otherKeys = others;
    }

    const auto collide = [&](std::size_t a, std::size_t b) {
        const PanelHotkey& first = page.hotkeys[a];
        const PanelHotkey& second = page.hotkeys[b];
        if (first.user == second.user)
            return false;
        if (first.described && second.described)
            return hotkeys::Collide(sorted[a], sorted[b]);
        return first.key != 0 && first.key == second.key &&
            (!first.modKeyName.empty() || !second.modKeyName.empty());
    };
    for (std::size_t a = 0; a < page.hotkeys.size(); ++a) {
        for (std::size_t b = a + 1; b < page.hotkeys.size(); ++b) {
            if (!collide(a, b))
                continue;
            for (const std::size_t each : {a, b}) {
                page.hotkeys[each].conflict = true;
                page.users[page.hotkeys[each].user].conflict = true;
            }
        }
    }
    return page;
}

}  // namespace sf::modules
