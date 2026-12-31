#pragma once

#include <bitset>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sf::hotkeys {

inline constexpr std::uint8_t kShift = 1;
inline constexpr std::uint8_t kControl = 2;
inline constexpr std::uint8_t kAlt = 4;

inline constexpr std::size_t kMostHotkeys = 512;
inline constexpr std::size_t kLongestText = 64;

struct Hotkey final {
    std::string mod;
    std::string action;
    std::uint8_t key{};
    std::uint8_t modifiers{};
    std::uint16_t buttons{};
    std::string owner;

    [[nodiscard]] bool operator==(const Hotkey&) const = default;
};

struct KeyUser final {
    std::string name;
    std::bitset<256> keys;
    std::bitset<256> polled;
};

struct KeyChange final {
    std::string user;
    std::uint8_t key{};
    std::uint8_t newKey{};
};

struct Table final {
    std::vector<Hotkey> hotkeys;
    std::vector<KeyUser> users;
    std::vector<KeyChange> changes;

    [[nodiscard]] std::uint8_t KeyFor(std::string_view user, std::uint8_t key) const noexcept;
    [[nodiscard]] bool IsUsed(std::uint8_t key) const noexcept;
};

// no key and no buttons removes the hotkey
[[nodiscard]] bool Set(Hotkey hotkey) noexcept;

void NoteKey(std::string_view user, std::uint8_t key) noexcept;
void ForgetKey(std::string_view user, std::uint8_t key) noexcept;

[[nodiscard]] bool ChangeKey(std::string_view user, std::uint8_t key, std::uint8_t newKey) noexcept;

[[nodiscard]] bool IsChanged(std::uint8_t key) noexcept;
[[nodiscard]] std::uint8_t KeyFor(std::string_view user, std::uint8_t key) noexcept;

void WatchPolling(bool watched) noexcept;
[[nodiscard]] bool IsPollingWatched() noexcept;
void NotePoll(std::string_view user, std::uint8_t key) noexcept;

// mods see no key held while the tab waits for one or the console is open
void PausePolling(bool paused) noexcept;
[[nodiscard]] bool IsPollingPaused() noexcept;

// One "key newKey mod" line per change, in Data\\XSCAL\\hotkeys.txt.
[[nodiscard]] std::string WriteChanges(const std::vector<KeyChange>& changes);
[[nodiscard]] std::vector<KeyChange> ReadChanges(std::string_view text);
void LoadChanges() noexcept;
[[nodiscard]] bool SaveChanges() noexcept;

[[nodiscard]] std::uint32_t ChangeNumber() noexcept;
[[nodiscard]] Table Read();

[[nodiscard]] bool Collide(const Hotkey& a, const Hotkey& b) noexcept;

}  // namespace sf::hotkeys
