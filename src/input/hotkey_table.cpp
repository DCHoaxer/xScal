#include "input/hotkey_table.hpp"

#include "common/json.hpp"
#include "platform/win32_file.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <mutex>
#include <utility>

namespace sf::hotkeys {
namespace {

constexpr std::size_t kMostUsers = 64;
constexpr std::size_t kMostChanges = 512;
constexpr wchar_t kChangesFile[] = L"Data\\XSCAL\\hotkeys.txt";

std::mutex mutex;
Table table;
std::atomic<std::uint32_t> changeNumber{1};
std::array<std::atomic<std::uint64_t>, 4> changedKeys{};
std::atomic<bool> pollingPaused{};
std::atomic<bool> pollingWatched{};

void CountChange() noexcept {
    if (changeNumber.fetch_add(1, std::memory_order_release) == UINT32_MAX)
        changeNumber.fetch_add(1, std::memory_order_release);
}

[[nodiscard]] bool IsUsableText(std::string_view text) noexcept {
    return !text.empty() && text.size() <= kLongestText && json::IsValidUtf8(text);
}

[[nodiscard]] auto FindChange(const std::vector<KeyChange>& changes, std::string_view user, std::uint8_t key) noexcept {
    return std::ranges::find_if(
        changes, [&](const KeyChange& change) { return change.key == key && change.user == user; });
}

void MarkChangedKeys() noexcept {
    std::array<std::uint64_t, 4> bits{};
    for (const KeyChange& change : table.changes)
        bits[change.key / 64] |= std::uint64_t{1} << (change.key % 64);
    for (std::size_t i = 0; i < bits.size(); ++i)
        changedKeys[i].store(bits[i], std::memory_order_release);
}

}  // namespace

std::uint8_t Table::KeyFor(std::string_view user, std::uint8_t key) const noexcept {
    const auto found = FindChange(changes, user, key);
    return found != changes.end() ? found->newKey : key;
}

bool Table::IsUsed(std::uint8_t key) const noexcept {
    return std::ranges::any_of(users, [&](const KeyUser& user) {
        const std::bitset<256> keys = user.keys | user.polled;
        if (keys[key] && KeyFor(user.name, key) == key)
            return true;
        return std::ranges::any_of(changes, [&](const KeyChange& change) {
            return change.newKey == key && change.user == user.name && keys[change.key];
        });
    });
}

bool Set(Hotkey hotkey) noexcept {
    if (!IsUsableText(hotkey.mod) || !IsUsableText(hotkey.action))
        return false;
    try {
        const std::scoped_lock lock{mutex};
        const auto found = std::ranges::find_if(table.hotkeys, [&](const Hotkey& other) {
            return other.mod == hotkey.mod && other.action == hotkey.action;
        });
        if (hotkey.key == 0 && hotkey.buttons == 0) {
            if (found == table.hotkeys.end())
                return true;
            table.hotkeys.erase(found);
        } else if (found != table.hotkeys.end()) {
            if (*found == hotkey)
                return true;
            *found = std::move(hotkey);
        } else {
            if (table.hotkeys.size() == kMostHotkeys)
                return false;
            table.hotkeys.push_back(std::move(hotkey));
        }
        CountChange();
        return true;
    } catch (...) {
        return false;
    }
}

namespace {

void SetKeyBit(std::string_view user, std::uint8_t key, std::bitset<256> KeyUser::*keys) noexcept {
    try {
        const std::scoped_lock lock{mutex};
        auto found = std::ranges::find(table.users, user, &KeyUser::name);
        if (found == table.users.end()) {
            if (table.users.size() == kMostUsers)
                return;
            table.users.push_back({std::string{user}, {}, {}});
            found = table.users.end() - 1;
        }
        std::bitset<256>& bits = (*found).*keys;
        if (bits[key])
            return;
        bits[key] = true;
        CountChange();
    } catch (...) {
    }
}

}  // namespace

void NoteKey(std::string_view user, std::uint8_t key) noexcept {
    SetKeyBit(user, key, &KeyUser::keys);
}

void NotePoll(std::string_view user, std::uint8_t key) noexcept {
    SetKeyBit(user, key, &KeyUser::polled);
}

void WatchPolling(bool watched) noexcept {
    pollingWatched.store(watched, std::memory_order_relaxed);
}

bool IsPollingWatched() noexcept {
    return pollingWatched.load(std::memory_order_relaxed);
}

void ForgetKey(std::string_view user, std::uint8_t key) noexcept {
    const std::scoped_lock lock{mutex};
    const auto found = std::ranges::find(table.users, user, &KeyUser::name);
    if (found == table.users.end() || !found->keys[key])
        return;
    found->keys[key] = false;
    found->polled[key] = false;
    CountChange();
}

bool ChangeKey(std::string_view user, std::uint8_t key, std::uint8_t newKey) noexcept {
    if (!IsUsableText(user) || key == 0 || newKey == 0)
        return false;
    try {
        const std::scoped_lock lock{mutex};
        const auto found = FindChange(table.changes, user, key);
        const auto at = table.changes.begin() + (found - table.changes.cbegin());
        if (newKey == key) {
            if (at == table.changes.end())
                return true;
            table.changes.erase(at);
        } else if (at != table.changes.end()) {
            at->newKey = newKey;
        } else {
            if (table.changes.size() == kMostChanges)
                return false;
            table.changes.push_back({std::string{user}, key, newKey});
        }
        MarkChangedKeys();
        CountChange();
        return true;
    } catch (...) {
        return false;
    }
}

bool IsChanged(std::uint8_t key) noexcept {
    return (changedKeys[key / 64].load(std::memory_order_acquire) >> (key % 64) & 1) != 0;
}

std::uint8_t KeyFor(std::string_view user, std::uint8_t key) noexcept {
    const std::scoped_lock lock{mutex};
    return table.KeyFor(user, key);
}

void PausePolling(bool paused) noexcept {
    pollingPaused.store(paused, std::memory_order_relaxed);
}

bool IsPollingPaused() noexcept {
    return pollingPaused.load(std::memory_order_relaxed);
}

std::string WriteChanges(const std::vector<KeyChange>& changes) {
    std::string text = "; Keys changed in the HOTKEYS tab: the mod's key, your key, the mod\n";
    for (const KeyChange& change : changes)
        text += std::to_string(change.key) + ' ' + std::to_string(change.newKey) + ' ' + change.user + '\n';
    return text;
}

std::vector<KeyChange> ReadChanges(std::string_view text) {
    std::vector<KeyChange> changes;
    while (!text.empty() && changes.size() < kMostChanges) {
        std::string_view line = text.substr(0, text.find('\n'));
        text.remove_prefix((std::min)(line.size() + 1, text.size()));
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        std::uint8_t keys[2]{};
        bool isValid = true;
        for (std::uint8_t& key : keys) {
            const auto [end, error] = std::from_chars(line.data(), line.data() + line.size(), key);
            isValid = isValid && error == std::errc{} && key != 0 && end != line.data() + line.size() && *end == ' ';
            if (!isValid)
                break;
            line.remove_prefix(static_cast<std::size_t>(end - line.data()) + 1);
        }
        if (isValid && keys[0] != keys[1] && IsUsableText(line) && FindChange(changes, line, keys[0]) == changes.end())
            changes.push_back({std::string{line}, keys[0], keys[1]});
    }
    return changes;
}

void LoadChanges() noexcept {
    try {
        platform::ExecutableRelativePath path;
        std::string text;
        if (!platform::ResolveExecutableRelativePath(kChangesFile, path) ||
            !platform::ReadBoundedFile(path, 1u << 16, text))
            return;
        std::vector<KeyChange> changes = ReadChanges(text);
        const std::scoped_lock lock{mutex};
        table.changes = std::move(changes);
        MarkChangedKeys();
        CountChange();
    } catch (...) {
    }
}

bool SaveChanges() noexcept {
    try {
        platform::ExecutableRelativePath path;
        return platform::ResolveExecutableRelativePath(kChangesFile, path) &&
            platform::WriteFileAtomically(path, WriteChanges(Read().changes));
    } catch (...) {
        return false;
    }
}

std::uint32_t ChangeNumber() noexcept {
    return changeNumber.load(std::memory_order_acquire);
}

Table Read() {
    const std::scoped_lock lock{mutex};
    return table;
}

bool Collide(const Hotkey& a, const Hotkey& b) noexcept {
    if (a.mod == b.mod)
        return false;
    return (a.key != 0 && a.key == b.key && a.modifiers == b.modifiers) ||
        (a.buttons != 0 && a.buttons == b.buttons);
}

}  // namespace sf::hotkeys
