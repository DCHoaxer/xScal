#pragma once

#include "datamanager/ui_feed_reader.hpp"
#include "scaleform/abi.hpp"
#include "xscal/plugin_api.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace sf {
class InputState;
struct MovieRootContext;
}

// __SFCodeObj.subscribe(name, handler, minIntervalMs), unsubscribe(id) and
// publish(name, value, keepLast). Handlers never run inside publish.
namespace sf::events {

inline constexpr std::size_t kMaximumSubscribers = 256;
inline constexpr std::size_t kMaximumEventNames = 256;
// Waiting in one movie. A full queue drops its oldest message.
inline constexpr std::size_t kMaximumMessages = 256;
inline constexpr std::size_t kMessagesPerFrame = 64;

struct FunctionMember final {
    const char* name{};
    void* handler{};
};

[[nodiscard]] std::array<FunctionMember, 3> Functions() noexcept;

// Mod event names look like ModName.Event. Names that start like xScal's own calls are taken.
[[nodiscard]] bool IsModEventName(std::string_view name) noexcept;

// Returns the ID for Unsubscribe, 0 for an unknown name or a full house.
// mod is the subscribing SWF, it only gets its own keys and text.
[[nodiscard]] std::int32_t Subscribe(
    const MovieRootContext& context,
    std::string_view name,
    ScaleformValue& handler,
    std::uint32_t minIntervalMs,
    std::string_view mod = {}) noexcept;
[[nodiscard]] bool Unsubscribe(const MovieRootContext& context, std::int32_t id) noexcept;

// The movie that publishes gets value itself, the others a copy. With keepLast,
// later subscribers get it too.
[[nodiscard]] bool Publish(
    const MovieRootContext& context,
    std::string_view name,
    ScaleformValue& value,
    bool keepLast) noexcept;

[[nodiscard]] const XScalEventsV1* PluginInterface() noexcept;
// Runs the plugin handlers of the waiting messages.
void CallPluginSubscribers() noexcept;

// Works like UiFeedCall::ReadIfChanged.
using ReadFeed = datamanager::FeedReadStatus (*)(
    const MovieRootContext& context,
    std::string_view name,
    std::string& json,
    std::uint64_t& revision) noexcept;

// Changes when the feed did, 0 for feeds that only have a timer.
using FindChangeNumber = std::uint32_t (*)(std::string_view name) noexcept;

void CallSubscribers(
    const MovieRootContext& context,
    std::uint64_t now,
    ReadFeed readFeed,
    FindChangeNumber findChangeNumber = nullptr) noexcept;

[[nodiscard]] bool FindInputChanges(void* movieRoot, InputState& input) noexcept;
void CallInputSubscribers(const MovieRootContext& context) noexcept;

// Runs after every AdvanceFrame.
void AdvanceMovie(void* movieRoot) noexcept;
// Before the movie is destroyed.
void ForgetMovie(void* movieRoot) noexcept;
// Handlers are only taken while AdvanceFrame and the MovieRoot destructor are hooked.
void SetAvailable(bool available) noexcept;

}  // namespace sf::events
