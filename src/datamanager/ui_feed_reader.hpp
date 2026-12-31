#pragma once

#include "config/target_profile.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sf::datamanager {

// Reads the objects the game fills for its menus, one per feed ("HUDModeData").
// There are two kinds, TUIDataToFlash<T> and UiFlashStructure<T>, because one was too easy.

// Reads only some elements of an array in the feed.
struct FeedFilter final {
    std::string_view array;
    // Text field of an element, and the values it is compared with.
    std::string_view field;
    std::span<const std::string_view> texts;
    bool keepsTexts{};
};

// One feed of a call, with every field the game has in it. Its object goes under
// key in the result.
struct FeedSection final {
    std::string_view key;
    std::string_view feed;
    const FeedFilter* filter{};
};

enum class FeedReadStatus {
    Delivered,
    // The Address Library has no record for this game build.
    Unavailable,
    // No feed exists yet, or a game thread is writing them.
    Pending,
};

// Runs once at startup, before the Scaleform bridge is installed.
void ConfigureUiFeeds(const config::UiFeedProfile& profile, std::uintptr_t moduleBase) noexcept;

// Where one element of an array is in the copied values and in the JSON.
struct FeedElement final {
    std::size_t bytesBegin{};
    std::size_t bytesEnd{};
    std::size_t jsonBegin{};
    std::size_t jsonEnd{};
};

// An element of the last read: its raw values, and its bytes in the snapshot.
struct FeedElementValues final {
    std::size_t valuesBegin{};
    std::size_t valuesEnd{};
    std::size_t bytesBegin{};
    std::size_t bytesEnd{};
};

// The result of one Game.* call made of feeds. The JSON is only written again
// when a value changed.
class UiFeedCall final {
public:
    explicit UiFeedCall(std::span<const FeedSection> sections) noexcept : sections_(sections) {}

    UiFeedCall(const UiFeedCall&) = delete;
    UiFeedCall& operator=(const UiFeedCall&) = delete;

    [[nodiscard]] FeedReadStatus Read(std::string& json) noexcept;

    // Copies the JSON only when the data is not the one revision stands for, and
    // sets revision to the current one. 0 always copies.
    [[nodiscard]] FeedReadStatus ReadIfChanged(
        std::string& json,
        std::uint64_t& revision) noexcept;

    [[nodiscard]] std::span<const FeedSection> Sections() const noexcept { return sections_; }

private:
    [[nodiscard]] FeedReadStatus Update();
    void KeepElementValues(std::size_t elementCount);

    static constexpr std::size_t kMaximumSections = 8;

    std::span<const FeedSection> sections_;
    std::array<std::uintptr_t, kMaximumSections> providers_{};
    std::vector<std::uint8_t> snapshot_;
    std::vector<std::uint8_t> lastSnapshot_;
    std::size_t lastSize_{};
    std::string json_;
    std::string lastJson_;
    std::vector<FeedElement> elements_;
    std::vector<FeedElement> lastElements_;
    std::vector<std::uint64_t> values_;
    std::vector<std::uint64_t> lastValues_;
    std::vector<FeedElementValues> elementValues_;
    std::vector<FeedElementValues> lastElementValues_;
    std::size_t lastElementCount_{};
    std::uint64_t fullReadTick_{};
    std::uint64_t readTick_{};
    std::uint64_t revision_{};
    bool hasJson_{};
};

}  // namespace sf::datamanager
