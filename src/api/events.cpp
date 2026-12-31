#include "api/events.hpp"

#include "api/event_values.hpp"
#include "api/internal/effect_changes.hpp"
#include "api/internal/enemy_meter_data.hpp"
#include "api/game_objects.hpp"
#include "api/scaleform_callbacks.hpp"
#include "api/scaleform_movie_interface.hpp"
#include "datamanager/feed_changes.hpp"
#include "datamanager/ui_feeds.hpp"
#include "hook/movie_root_hook.hpp"
#include "input/hotkey_table.hpp"
#include "input/input_state.hpp"
#include "modules/core/call_timing.hpp"
#include "platform/diagnostics.hpp"
#include "plugins/plugin_cut_off.hpp"
#include "scaleform/json_as3_changes.hpp"
#include "scaleform/native_handler.hpp"
#include "scaleform/scaleform_layout.hpp"
#include "scaleform/value.hpp"
#include "scaleform/value_writer.hpp"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <charconv>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

namespace sf::events {
namespace {

using datamanager::FeedReadStatus;

struct Feed final {
    std::string_view name;
    // Null for what xScal reads and compares itself.
    datamanager::UiFeedCall& (*call)() noexcept;
    // Between two reads while the game does not report changes.
    std::uint32_t intervalMs{};
    // The same while it does. It misses a few changes, mostly of the HUD state.
    std::uint32_t reportedIntervalMs{};
    // Between two reads at any time.
    std::uint32_t gapMs{};
    // Can take several ms after a change, so a frame reads only one of them.
    bool isLarge{};
};

constexpr std::array kFeeds{
    Feed{"Game.GetHUDState", &datamanager::HudStateFeed, 50, 200},
    Feed{"Game.GetNameplates", &datamanager::NameplateFeed, 100, 100},
    Feed{"Game.GetHUDInventory", &datamanager::HudInventoryFeed, 500, 1'000, 0, true},
    Feed{"Team.GetMembers", &datamanager::TeamMemberFeed, 250, 1'000},
    Feed{"Game.GetCharacter", &datamanager::CharacterFeed, 500, 1'000},
    Feed{"Game.GetTrackedQuests", &datamanager::TrackedQuestFeed, 500, 1'000, 0, true},
    Feed{"Game.GetMapPlayers", &datamanager::MapPlayerFeed, 1'000, 2'000, 0, true},
    Feed{"Game.GetActivities", &datamanager::ActivityFeed, 1'000, 2'000, 0, true},
    Feed{"Game.GetChallenges", &datamanager::ChallengeFeed, 1'000, 2'000, 0, true},
    Feed{"Game.GetFriends", &datamanager::FriendFeed, 1'000, 5'000},
    Feed{"Game.GetPet", &datamanager::PetFeed, 1'000, 2'000},
    Feed{"Game.GetSeason", &datamanager::SeasonFeed, 1'000, 2'000},
    Feed{"Team.GetPublicTeams", &datamanager::PublicTeamFeed, 1'000, 5'000},
    Feed{"Game.GetMapMarkers", &datamanager::MapMarkerFeed, 10'000, 10'000, 2'000, true},
    Feed{"Game.GetTarget", nullptr, 250, 500},
    // Weight, caps and resistances are not in the change number. AP changes all the time.
    Feed{"Game.GetStatus", nullptr, 500, 1'000, 100},
    Feed{"Game.GetEffects", nullptr, 1'000, 2'000},
};
constexpr std::size_t kTargetFeed = kFeeds.size() - 3;
constexpr std::size_t kStatusFeed = kFeeds.size() - 2;
constexpr std::size_t kEffectsFeed = kFeeds.size() - 1;
static_assert(kFeeds[kTargetFeed].name == "Game.GetTarget" && kFeeds[kStatusFeed].name == "Game.GetStatus" &&
    kFeeds[kEffectsFeed].name == "Game.GetEffects");
// The feed whose handlers get the changed items as a third argument.
constexpr std::size_t kInventoryFeed = 2;
static_assert(kFeeds[kInventoryFeed].name == "Game.GetHUDInventory");
constexpr std::size_t kNoFeed = kFeeds.size();

enum class InputEvent : std::uint8_t { KeyDown, KeyUp, TextChanged };
constexpr std::array<const char*, 3> kInputEvents{"Input.KeyDown", "Input.KeyUp", "Input.TextChanged"};
constexpr std::size_t kInputEventName = kMaximumEventNames;

// The first part of the names that belong to xScal.
constexpr std::array<std::string_view, 8> kReservedNames{
    "activity", "debug", "game", "input", "server", "team", "ui", "xscal"};

constexpr std::size_t kMaximumMovies = 16;
// C++ plugins share one queue behind those of the movies.
constexpr std::size_t kPluginReceiver = kMaximumMovies;
constexpr std::size_t kReceiverCount = kMaximumMovies + 1;
constexpr std::size_t kMaximumPluginSubscribers = 64;
// No feed is started after this long, the rest waits for the next frame.
constexpr std::int64_t kFrameBudgetUs = 2'000;
constexpr std::uint32_t kRetryMs = 1'000;

struct Subscriber final {
    std::int32_t id{};
    std::size_t feed{kNoFeed};
    std::size_t eventName{};
    // Messages up to this number were published before it subscribed.
    std::uint64_t subscribedAt{};
    std::uint32_t minIntervalMs{};
    // Not before this, whatever the game reports.
    std::uint64_t nextRead{};
    // Read then also without a report.
    std::uint64_t checkAt{};
    std::uint32_t changeNumber{};
    // What the handler got last.
    std::uint64_t revision{};
    bool hasFailed{};
};

using KeySet = std::bitset<256>;

struct RegisteredKey final {
    std::uint8_t key{};
    std::uint8_t userKey{};
};

struct InputSubscriber final {
    std::int32_t id{};
    InputEvent event{};
    std::string mod;
    std::vector<RegisteredKey> keys;
    KeySet held;
    KeySet pressed;
    // already held before the mod registered, so no KeyDown
    KeySet skipped;
    InputState::TextInputSnapshot text;
};

struct InputMessage final {
    std::int32_t subscriber{};
    InputEvent event{};
    std::uint8_t key{};
    std::uint8_t modifiers{};
    InputState::TextInputSnapshot text;
};

// A movie runs on one thread at a time, so only finding and freeing a slot needs the lock.
struct MovieSubscribers final {
    void* movieRoot{};
    // Left over after the hooks were removed. handlers is still linked into that movie.
    bool retired{};
    ScaleformReleaseValueRoutine release{};
    // Object with the handlers, named after their index in subscribers.
    ScaleformValue handlers{};
    std::array<Subscriber, kMaximumSubscribers> subscribers;
    std::vector<InputSubscriber> inputSubscribers;
    std::vector<InputMessage> inputMessages;
    std::uint32_t hotkeyChange{};
    std::uint64_t nextRead{};
    // LastFeedChange() when the feeds were looked at.
    std::uint32_t lastChange{};
    // Somebody wants the target, status or effects. They are only looked at then.
    bool hasTarget{};
    bool hasStatus{};
    bool hasEffects{};
    std::string json;
    // The inventory before the one in json.
    std::string oldInventory;
    std::vector<JsonItem> oldInventoryItems;
    std::uint64_t oldInventoryRevision{};
};

struct EventName final {
    // Empty while the entry is free.
    std::string text;
    std::array<std::uint16_t, kReceiverCount> subscribers{};
    std::shared_ptr<const EventValue> lastValue;
};

struct Message final {
    std::size_t eventName{};
    std::uint64_t number{};
    // Only for this subscriber, 0 for all.
    std::int32_t subscriber{};
    // Null when the movie that published it holds the value.
    std::shared_ptr<const EventValue> value;
};

struct MessageQueue final {
    std::array<Message, kMaximumMessages> messages;
    std::size_t first{};
    std::size_t count{};
    bool hasDropped{};
};

struct PluginSubscriber final {
    std::int32_t id{};
    std::size_t eventName{};
    std::uint64_t subscribedAt{};
    XScalEventFn handler{};
    void* userData{};
};

// Also for eventNames, queues and pluginSubscribers. Not held while a handler runs.
std::mutex movieMutex;
// On the heap, as globals they made the DLL 350 KB larger.
auto& movies = *new std::array<MovieSubscribers, kMaximumMovies>{};
std::atomic<bool> isAvailable{};
std::atomic<std::uint32_t> movieCount{};
std::atomic<std::uint32_t> lastGeneration{};
auto& eventNames = *new std::array<EventName, kMaximumEventNames>{};
std::array<MessageQueue, kReceiverCount> queues;
// Copies of queues[].count that can be read without the lock.
std::array<std::atomic<std::uint32_t>, kReceiverCount> waitingMessages{};
std::array<PluginSubscriber, kMaximumPluginSubscribers> pluginSubscribers;
std::uint64_t lastMessageNumber{};
std::atomic<bool> isCallingPlugins{};

struct SlotName final {
    char text[8]{};

    explicit SlotName(std::size_t slot) noexcept {
        *std::to_chars(text, text + sizeof(text) - 1, slot).ptr = '\0';
    }
};

// Member of MovieSubscribers::handlers with the value of a message.
struct HeldValueName final {
    char text[8]{'m'};

    explicit HeldValueName(std::size_t position) noexcept {
        *std::to_chars(text + 1, text + sizeof(text) - 1, position).ptr = '\0';
    }
};

struct NameText final {
    char text[ScaleformCallbackRouter::kMaximumNameLength + 1]{};

    explicit NameText(std::string_view name) noexcept {
        name.copy(text, sizeof(text) - 1);
    }
};

[[nodiscard]] std::int64_t MicrosecondsNow() noexcept {
    static const std::int64_t frequency = [] {
        LARGE_INTEGER value{};
        ::QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    LARGE_INTEGER ticks{};
    ::QueryPerformanceCounter(&ticks);
    return ticks.QuadPart / frequency * 1'000'000 +
        ticks.QuadPart % frequency * 1'000'000 / frequency;
}

#ifdef XSCAL_EVENT_TIMING
// Goes to xscal.log every 30 seconds.
struct Timing final {
    const char* name{};
    std::uint32_t count{};
    std::int64_t totalUs{};
    std::int64_t longestUs{};
};
enum TimingIndex { kIdleFrame, kBusyFrame, kReadFeed, kBuildObject, kCallHandler, kPublish, kTimingCount };
std::mutex timingMutex;
std::array<Timing, kTimingCount> timings{{
    {"idle frame"}, {"busy frame"}, {"read"}, {"build"}, {"handler"}, {"publish"}}};
std::uint64_t lastTimingLog{};

void AddTiming(TimingIndex index, std::int64_t startedUs) noexcept {
    const std::int64_t elapsed = MicrosecondsNow() - startedUs;
    const std::scoped_lock lock{timingMutex};
    Timing& timing = timings[index];
    ++timing.count;
    timing.totalUs += elapsed;
    timing.longestUs = (std::max)(timing.longestUs, elapsed);
}

void LogTimings(std::uint64_t now) noexcept {
    const std::scoped_lock lock{timingMutex};
    if (now - lastTimingLog < 30'000) {
        return;
    }
    lastTimingLog = now;
    for (Timing& timing : timings) {
        if (timing.count != 0) {
            DiagnosticLogFormat("xScal events: %s x%u, average %.2f us, longest %lld us",
                timing.name, timing.count,
                static_cast<double>(timing.totalUs) / timing.count,
                static_cast<long long>(timing.longestUs));
        }
        timing = {timing.name};
    }
}
#define XSCAL_ADD_TIMING(index, startedUs) AddTiming(index, startedUs)
#else
#define XSCAL_ADD_TIMING(index, startedUs) static_cast<void>(startedUs)
#endif

[[nodiscard]] MovieSubscribers* FindMovie(void* movieRoot) noexcept {
    const std::scoped_lock lock{movieMutex};
    for (auto& movie : movies) {
        if (!movie.retired && movie.movieRoot == movieRoot) {
            return &movie;
        }
    }
    return nullptr;
}

[[nodiscard]] MovieSubscribers* AddMovie(const MovieRootContext& context) noexcept {
    const std::scoped_lock lock{movieMutex};
    for (auto& movie : movies) {
        if (movie.retired || movie.movieRoot != nullptr) {
            continue;
        }
        if (!CreateUnnamedScaleformObject(context, movie.handlers)) {
            movie.handlers = {};
            return nullptr;
        }
        movie.movieRoot = context.movieRoot;
        movie.release = context.api.releaseValue;
        movieCount.fetch_add(1, std::memory_order_release);
        return &movie;
    }
    return nullptr;
}

[[nodiscard]] std::size_t IndexOf(const MovieSubscribers& movie) noexcept {
    return static_cast<std::size_t>(&movie - movies.data());
}

// The functions down to TakeMessage need movieMutex.

[[nodiscard]] std::size_t FindEventName(std::string_view name) noexcept {
    return static_cast<std::size_t>(
        std::ranges::find(eventNames, name, &EventName::text) - eventNames.begin());
}

[[nodiscard]] std::size_t FindOrAddEventName(std::string_view name) noexcept {
    std::size_t index = FindEventName(name);
    if (index != eventNames.size()) {
        return index;
    }
    index = FindEventName({});
    if (index != eventNames.size()) {
        try {
            eventNames[index].text.assign(name);
        } catch (...) {
            return eventNames.size();
        }
    }
    return index;
}

void RemoveUnusedEventName(std::size_t index) noexcept {
    EventName& name = eventNames[index];
    if (name.lastValue == nullptr &&
        std::ranges::all_of(name.subscribers, [](std::uint16_t count) { return count == 0; })) {
        name.text.clear();
    }
}

std::size_t AddMessage(std::size_t receiver, Message message) noexcept {
    MessageQueue& queue = queues[receiver];
    if (queue.count == kMaximumMessages) {
        if (!queue.hasDropped) {
            queue.hasDropped = true;
            DiagnosticLogFormat("xScal events: %u messages wait in one menu, dropping the oldest (%s)",
                static_cast<unsigned int>(kMaximumMessages),
                eventNames[queue.messages[queue.first].eventName].text.c_str());
        }
        queue.first = (queue.first + 1) % kMaximumMessages;
        --queue.count;
    }
    const std::size_t position = (queue.first + queue.count++) % kMaximumMessages;
    queue.messages[position] = std::move(message);
    waitingMessages[receiver].store(static_cast<std::uint32_t>(queue.count), std::memory_order_release);
    return position;
}

[[nodiscard]] bool TakeMessage(std::size_t receiver, Message& message, std::size_t& position) noexcept {
    MessageQueue& queue = queues[receiver];
    if (queue.count == 0) {
        return false;
    }
    position = queue.first;
    message = std::move(queue.messages[position]);
    queue.messages[position] = {};
    queue.first = (position + 1) % kMaximumMessages;
    --queue.count;
    waitingMessages[receiver].store(static_cast<std::uint32_t>(queue.count), std::memory_order_release);
    return true;
}

// Copies are for everybody but publisher.
struct Receivers final {
    bool hasPublisher{};
    bool hasOthers{};
};

[[nodiscard]] Receivers FindReceivers(std::string_view name, std::size_t publisher) noexcept {
    const std::scoped_lock lock{movieMutex};
    Receivers found;
    const std::size_t index = FindEventName(name);
    if (index == eventNames.size()) {
        return found;
    }
    for (std::size_t receiver = 0; receiver < kReceiverCount; ++receiver) {
        if (eventNames[index].subscribers[receiver] != 0) {
            (receiver == publisher ? found.hasPublisher : found.hasOthers) = true;
        }
    }
    return found;
}

// The publisher holds heldValue itself when it is set.
[[nodiscard]] bool AddMessages(
    std::string_view name,
    const std::shared_ptr<const EventValue>& value,
    bool keepLast,
    const MovieRootContext* context,
    MovieSubscribers* publisher,
    ScaleformValue* heldValue) noexcept {
    const std::scoped_lock lock{movieMutex};
    const std::size_t index = keepLast ? FindOrAddEventName(name) : FindEventName(name);
    if (index == eventNames.size()) {
        // Nobody listens, or there is no room to keep it.
        return !keepLast;
    }
    EventName& eventName = eventNames[index];
    const std::uint64_t number = ++lastMessageNumber;
    bool isHeld = true;
    for (std::size_t receiver = 0; receiver < kReceiverCount; ++receiver) {
        if (eventName.subscribers[receiver] == 0) {
            continue;
        }
        if (heldValue != nullptr && receiver == IndexOf(*publisher)) {
            const std::size_t position = AddMessage(receiver, {index, number});
            isHeld = SetScaleformMember(
                *context, publisher->handlers, HeldValueName{position}.text, *heldValue);
        } else if (value != nullptr) {
            AddMessage(receiver, {index, number, 0, value});
        }
    }
    if (keepLast) {
        eventName.lastValue = value;
    }
    return isHeld;
}

[[nodiscard]] std::int32_t MakeId(std::size_t slot) noexcept {
    constexpr std::uint32_t kGenerations =
        (std::numeric_limits<std::int32_t>::max)() / kMaximumSubscribers;
    const std::uint32_t generation = lastGeneration.fetch_add(1) % (kGenerations - 1) + 1;
    return static_cast<std::int32_t>(generation * kMaximumSubscribers + slot);
}

using ChangeNumbers = std::array<std::uint32_t, kFeeds.size()>;

[[nodiscard]] std::uint32_t FindInterval(const Subscriber& subscriber, std::uint32_t changeNumber) noexcept {
    const Feed& feed = kFeeds[subscriber.feed];
    return (std::max)(subscriber.minIntervalMs,
        changeNumber != 0 ? feed.reportedIntervalMs : feed.intervalMs);
}

[[nodiscard]] std::uint64_t FindReadTime(const Subscriber& subscriber, std::uint32_t changeNumber) noexcept {
    return changeNumber != subscriber.changeNumber
        ? (std::min)(subscriber.nextRead, subscriber.checkAt) : subscriber.checkAt;
}

// The due feed that is the most intervals late, so a slow one can't hold up the
// others. kFeeds.size() when none is due.
[[nodiscard]] std::size_t FindLatestFeed(
    const MovieSubscribers& movie,
    std::uint64_t now,
    const ChangeNumbers& changeNumbers,
    const std::array<bool, kFeeds.size()>& wasRead) noexcept {
    std::size_t latest = kFeeds.size();
    double longest = -1.0;
    for (const Subscriber& subscriber : movie.subscribers) {
        if (subscriber.id == 0 || subscriber.feed == kNoFeed || wasRead[subscriber.feed]) {
            continue;
        }
        const std::uint64_t readTime = FindReadTime(subscriber, changeNumbers[subscriber.feed]);
        if (now < readTime) {
            continue;
        }
        // By the timer interval, also for reported changes.
        const double waited = static_cast<double>(now - readTime) /
            (std::max)(subscriber.minIntervalMs, kFeeds[subscriber.feed].intervalMs);
        if (waited > longest) {
            longest = waited;
            latest = subscriber.feed;
        }
    }
    return latest;
}

void CallHandler(
    const MovieRootContext& context,
    MovieSubscribers& movie,
    std::size_t slot,
    const char* name,
    const ScaleformValue* arguments,
    std::uint32_t argumentCount) noexcept {
    const std::int32_t id = movie.subscribers[slot].id;
    const std::int64_t started = MicrosecondsNow();
    ScaleformValue result{};
    const bool called = InvokeScaleformMember(
        context, movie.handlers, SlotName{slot}.text,
        arguments, argumentCount, &result);
    ReleaseValue(context, result);
    XSCAL_ADD_TIMING(kCallHandler, started);
    // The handler may have unsubscribed itself.
    Subscriber& subscriber = movie.subscribers[slot];
    if (!called && subscriber.id == id && !subscriber.hasFailed) {
        subscriber.hasFailed = true;
        DiagnosticLogFormat("xScal events: handler %d of %s failed",
            static_cast<int>(id), name);
    }
}

void DeliverMessages(const MovieRootContext& context, MovieSubscribers& movie) noexcept {
    const std::size_t receiver = IndexOf(movie);
    // Messages the handlers publish wait for the next frame.
    const std::size_t count = (std::min)(kMessagesPerFrame,
        static_cast<std::size_t>(waitingMessages[receiver].load(std::memory_order_acquire)));
    for (std::size_t index = 0; index < count; ++index) {
        Message message;
        std::array<ScaleformValue, 2> arguments{};
        ScopedScaleformValue releaseData{context, arguments[0]};
        NameText name{{}};
        {
            const std::scoped_lock lock{movieMutex};
            std::size_t position = 0;
            if (!TakeMessage(receiver, message, position)) {
                return;
            }
            name = NameText{eventNames[message.eventName].text};
            if (message.value == nullptr) {
                const HeldValueName held{position};
                (void)GetScaleformMember(context, movie.handlers, held.text, arguments[0]);
                ScaleformValue undefined{};
                (void)SetScaleformMember(context, movie.handlers, held.text, undefined);
            }
        }
        // Handlers can subscribe, so the list is made before the first one runs.
        std::array<std::int32_t, kMaximumSubscribers> receivers;
        std::size_t receiverCount = 0;
        for (const Subscriber& subscriber : movie.subscribers) {
            if (subscriber.id != 0 && subscriber.feed == kNoFeed &&
                subscriber.eventName == message.eventName &&
                (message.subscriber != 0 ? message.subscriber == subscriber.id
                                         : message.number > subscriber.subscribedAt)) {
                receivers[receiverCount++] = subscriber.id;
            }
        }
        if (receiverCount == 0 ||
            (message.value != nullptr && !message.value->Build(context, arguments[0]))) {
            continue;
        }
        InitializeBorrowedScaleformString(arguments[1], name.text);
        for (std::size_t entry = 0; entry < receiverCount; ++entry) {
            const std::size_t slot = static_cast<std::size_t>(receivers[entry]) % kMaximumSubscribers;
            if (movie.subscribers[slot].id == receivers[entry]) {
                CallHandler(context, movie, slot, name.text, arguments.data(), 2);
            }
        }
    }
}

// out is null when there was no inventory before.
void ReadChangedItems(
    const MovieRootContext& context,
    MovieSubscribers& movie,
    std::uint64_t revision,
    ScaleformValue& inventory,
    ScaleformValue& out) noexcept {
    ScaleformValueWriter writer{context};
    (void)writer.Null(out);
    try {
        NewJsonItems found;
        const bool isRead = found.Read(movie.json, movie.oldInventory, movie.oldInventoryItems);
        if (isRead && movie.oldInventoryRevision != 0 &&
            !WriteNewItems(writer, found.newItems, inventory, out)) {
            (void)writer.Null(out);
        }
        movie.oldInventoryItems = std::move(found.items);
        movie.oldInventory.swap(movie.json);
        movie.oldInventoryRevision = isRead ? revision : 0;
    } catch (...) {
        movie.oldInventoryRevision = 0;
    }
}

#ifdef XSCAL_EVENT_TIMING
// Changes found before the game reported them, to see whether a report follows.
struct UnreportedChange final {
    std::uint64_t foundAt{};
    std::uint32_t changeNumber{};
};
std::array<UnreportedChange, kFeeds.size()> unreportedChanges;

void LogLateReports(const ChangeNumbers& changeNumbers, std::uint64_t now) noexcept {
    for (std::size_t feed = 0; feed < kFeeds.size(); ++feed) {
        UnreportedChange& change = unreportedChanges[feed];
        if (change.foundAt == 0) {
            continue;
        }
        if (changeNumbers[feed] != change.changeNumber) {
            DiagnosticLogFormat("xScal events: %s was reported %llu ms after the change was found",
                kFeeds[feed].name.data(), now - change.foundAt);
        } else if (now - change.foundAt > 1'000) {
            DiagnosticLogFormat("xScal events: %s changed without a report", kFeeds[feed].name.data());
        } else {
            continue;
        }
        change = {};
    }
}
#endif

void CallFeedSubscribers(
    const MovieRootContext& context,
    MovieSubscribers& movie,
    std::size_t feed,
    std::uint64_t now,
    ReadFeed readFeed,
    std::uint32_t changeNumber) noexcept {
    // Handlers can subscribe, so the list is made before the first one runs.
    std::array<std::int32_t, kMaximumSubscribers> due;
    std::size_t dueCount = 0;
    std::uint64_t revision = 0;
#ifdef XSCAL_EVENT_TIMING
    bool isReported = changeNumber == 0;
#endif
    for (Subscriber& subscriber : movie.subscribers) {
        if (subscriber.id == 0 || subscriber.feed != feed || now < FindReadTime(subscriber, changeNumber)) {
            continue;
        }
#ifdef XSCAL_EVENT_TIMING
        isReported = isReported || subscriber.changeNumber != changeNumber;
#endif
        subscriber.nextRead = now + (std::max)(subscriber.minIntervalMs, kFeeds[feed].gapMs);
        subscriber.checkAt = now + FindInterval(subscriber, changeNumber);
        subscriber.changeNumber = changeNumber;
        // 0 when they differ, somebody needs the JSON then.
        revision = dueCount == 0 || subscriber.revision == revision ? subscriber.revision : 0;
        due[dueCount++] = subscriber.id;
    }
    const std::uint64_t knownRevision = revision;
    const std::int64_t readStarted = MicrosecondsNow();
    const FeedReadStatus status = readFeed(context, kFeeds[feed].name, movie.json, revision);
    XSCAL_ADD_TIMING(kReadFeed, readStarted);
    if (status != FeedReadStatus::Delivered) {
        // No data yet, a slow feed is tried again sooner.
        for (std::size_t index = 0; index < dueCount; ++index) {
            Subscriber& subscriber =
                movie.subscribers[static_cast<std::size_t>(due[index]) % kMaximumSubscribers];
            subscriber.checkAt = now + (std::min)(kRetryMs,
                (std::max)(subscriber.minIntervalMs, kFeeds[feed].intervalMs));
        }
        return;
    }
    if (revision == knownRevision) {
        return;
    }
#ifdef XSCAL_EVENT_TIMING
    if (!isReported && knownRevision != 0) {
        unreportedChanges[feed] = {now, changeNumber};
    }
#endif

    std::array<ScaleformValue, 3> arguments{};
    ScopedScaleformValue releaseData{context, arguments[0]};
    ScopedScaleformValue releaseChanges{context, arguments[2]};
    const std::int64_t buildStarted = MicrosecondsNow();
    if (!ReadGameObject(context, FindGameObjectSlot(kFeeds[feed].name), movie.json, arguments[0])) {
        return;
    }
    const bool isInventory = feed == kInventoryFeed;
    const std::uint64_t oldRevision = movie.oldInventoryRevision;
    if (isInventory && revision != oldRevision) {
        ReadChangedItems(context, movie, revision, arguments[0], arguments[2]);
    }
    ScaleformValue noChanges{};
    InitializeScaleformValue(noChanges, layout::kNullType, std::uint64_t{});
    XSCAL_ADD_TIMING(kBuildObject, buildStarted);
    InitializeBorrowedScaleformString(arguments[1], kFeeds[feed].name.data());
    for (std::size_t index = 0; index < dueCount; ++index) {
        const std::size_t slot = static_cast<std::size_t>(due[index]) % kMaximumSubscribers;
        Subscriber& subscriber = movie.subscribers[slot];
        if (subscriber.id == due[index] && subscriber.revision != revision) {
            // Null for its first call and when it did not get the inventory before.
            const bool hasChanges = isInventory && oldRevision != 0 &&
                revision != oldRevision && subscriber.revision == oldRevision;
            const std::array<ScaleformValue, 3> own{
                arguments[0], arguments[1], hasChanges ? arguments[2] : noChanges};
            subscriber.revision = revision;
            CallHandler(context, movie, slot, kFeeds[feed].name.data(), own.data(), isInventory ? 3 : 2);
        }
    }
}

[[nodiscard]] FeedReadStatus ReadOwnFeed(
    const MovieRootContext& context,
    std::size_t feed,
    std::string& json,
    std::uint64_t& revision) noexcept {
    struct LastRead final {
        std::string json;
        std::uint64_t revision{};
    };
    static std::mutex& mutex = *new std::mutex;
    static LastRead& target = *new LastRead;
    static LastRead& status = *new LastRead;
    static EffectChanges& effects = *new EffectChanges;
    static std::uint64_t effectsRevision{};
    // Without the number the player isn't there yet, and the read would only log that.
    if (feed == kEffectsFeed && (FindEffectsChangeNumber() == 0 || !ReadEffectsJson(json))) {
        return FeedReadStatus::Pending;
    }
    if (feed == kStatusFeed && !ReadStatusJson(json)) {
        return FeedReadStatus::Pending;
    }
    if (feed == kTargetFeed) {
        ReadTargetJson(context.movieRoot, json);
    }
    try {
        const std::scoped_lock lock{mutex};
        if (feed == kEffectsFeed) {
            effectsRevision += effects.Update(json, ::GetTickCount64()) ? 1 : 0;
            revision = effectsRevision;
            return FeedReadStatus::Delivered;
        }
        LastRead& last = feed == kStatusFeed ? status : target;
        if (last.revision == 0 || json != last.json) {
            last.json = json;
            ++last.revision;
        }
        revision = last.revision;
        return FeedReadStatus::Delivered;
    } catch (...) {
        return FeedReadStatus::Pending;
    }
}

[[nodiscard]] FeedReadStatus ReadGameFeed(
    const MovieRootContext& context,
    std::string_view name,
    std::string& json,
    std::uint64_t& revision) noexcept {
    const auto feed = std::ranges::find(kFeeds, name, &Feed::name);
    return feed->call != nullptr
        ? feed->call().ReadIfChanged(json, revision)
        : ReadOwnFeed(context, static_cast<std::size_t>(feed - kFeeds.begin()), json, revision);
}

[[nodiscard]] std::uint32_t FindGameChangeNumber(std::string_view name) noexcept {
    if (name == kFeeds[kTargetFeed].name) {
        return enemy_meter::FindTargetChangeNumber();
    }
    if (name == kFeeds[kStatusFeed].name) {
        return FindStatusChangeNumber();
    }
    if (name == kFeeds[kEffectsFeed].name) {
        return FindEffectsChangeNumber();
    }
    struct WatchedFeeds final {
        std::array<std::size_t, 8> places{};
        std::size_t count{};
    };
    static const auto watched = [] {
        std::array<WatchedFeeds, kFeeds.size()> feeds;
        for (std::size_t index = 0; index < feeds.size(); ++index) {
            if (kFeeds[index].call == nullptr) {
                continue;
            }
            for (const auto& section : kFeeds[index].call().Sections()) {
                feeds[index].places[feeds[index].count++] = datamanager::WatchFeed(section.feed);
            }
        }
        return feeds;
    }();
    const WatchedFeeds& feeds =
        watched[static_cast<std::size_t>(std::ranges::find(kFeeds, name, &Feed::name) - kFeeds.begin())];
    if (feeds.count == 0 || !datamanager::IsFeedListenerAdded()) {
        return 0;
    }
    std::uint32_t number = 1;
    for (std::size_t index = 0; index < feeds.count; ++index) {
        number += datamanager::FeedChangeNumber(feeds.places[index]);
    }
    return (std::max)(number, 1U);
}

void FindRegisteredKeys(InputSubscriber& subscriber, const hotkeys::Table& table) {
    std::vector<RegisteredKey> keys;
    KeySet registered;
    const auto user = std::ranges::find(table.users, subscriber.mod, &hotkeys::KeyUser::name);
    for (std::size_t index = 1; user != table.users.end() && index < user->keys.size(); ++index) {
        if (!user->keys[index]) {
            continue;
        }
        const auto key = static_cast<std::uint8_t>(index);
        const std::uint8_t userKey = table.KeyFor(subscriber.mod, key);
        const auto old = std::ranges::find(subscriber.keys, key, &RegisteredKey::key);
        if (old == subscriber.keys.end() || old->userKey != userKey) {
            subscriber.skipped[key] = true;
        }
        registered[key] = true;
        keys.push_back({key, userKey});
    }
    subscriber.keys = std::move(keys);
    subscriber.held &= registered;
    subscriber.pressed &= registered;
}

void FindKeyChanges(
    MovieSubscribers& movie, InputSubscriber& subscriber, const KeySet& held, bool isOtherModTyping) {
    for (const auto [key, userKey] : subscriber.keys) {
        const bool isDown = held[userKey];
        if (isDown == subscriber.held[key]) {
            continue;
        }
        subscriber.held[key] = isDown;
        if (isDown ? subscriber.skipped[key] || isOtherModTyping : !subscriber.pressed[key]) {
            continue;
        }
        subscriber.pressed[key] = isDown;
        const InputEvent event = isDown ? InputEvent::KeyDown : InputEvent::KeyUp;
        if (event == subscriber.event) {
            movie.inputMessages.push_back(
                {.subscriber = subscriber.id, .event = event, .key = key});
        }
    }
}

void FindKeyChanges(MovieSubscribers& movie, InputState& input) {
    const std::uint32_t hotkeyChange = hotkeys::ChangeNumber();
    if (movie.hotkeyChange != hotkeyChange) {
        const hotkeys::Table table = hotkeys::Read();
        for (InputSubscriber& subscriber : movie.inputSubscribers) {
            FindRegisteredKeys(subscriber, table);
        }
        movie.hotkeyChange = hotkeyChange;
    }
    KeySet userKeys;
    for (const InputSubscriber& subscriber : movie.inputSubscribers) {
        for (const RegisteredKey& key : subscriber.keys) {
            userKeys[key.userKey] = true;
        }
    }
    if (userKeys.none()) {
        return;
    }
    const bool canRead = !hotkeys::IsPollingPaused() && input.IsGameInForeground();
    const KeySet held = canRead ? input.HeldKeys(userKeys) : KeySet{};
    const std::size_t messageCount = movie.inputMessages.size();
    for (InputSubscriber& subscriber : movie.inputSubscribers) {
        if (subscriber.event == InputEvent::TextChanged) {
            continue;
        }
        FindKeyChanges(movie, subscriber, held, input.IsOtherModTyping(subscriber.mod));
        // pressed in another window or picked in the HOTKEYS tab, not meant for the mod
        subscriber.skipped = canRead ? KeySet{} : ~KeySet{};
        if (hotkeys::IsPollingWatched()) {
            for (const RegisteredKey& key : subscriber.keys) {
                hotkeys::NotePoll(subscriber.mod, key.key);
            }
        }
    }
    if (movie.inputMessages.size() != messageCount) {
        constexpr std::array<std::uint8_t, 3> kModifiers{VK_SHIFT, VK_CONTROL, VK_MENU};
        static_assert(hotkeys::kShift == 1 && hotkeys::kControl == 2 && hotkeys::kAlt == 4);
        const auto modifiers = static_cast<std::uint8_t>(input.PressedKeyBits(kModifiers));
        for (std::size_t index = messageCount; index < movie.inputMessages.size(); ++index) {
            movie.inputMessages[index].modifiers = modifiers;
        }
    }
}

[[nodiscard]] bool BuildInputValue(
    const MovieRootContext& context, const InputMessage& message, ScaleformValue& out) noexcept {
    ScaleformValueWriter writer{context};
    if (!writer.Object(out)) {
        return false;
    }
    const auto addNumber = [&](const char* name, std::uint32_t number) {
        ScaleformValue value{};
        return writer.Number(value, number) && writer.SetMember(out, name, value);
    };
    if (message.event != InputEvent::TextChanged) {
        return addNumber("key", message.key) && addNumber("modifiers", message.modifiers);
    }
    using Status = InputState::TextInputStatus;
    const Status status = message.text.status;
    ScaleformValue text{};
    ScaleformValue state{};
    return addNumber("sessionId", message.text.sessionId) &&
        addNumber("revision", message.text.revision) &&
        addNumber("caretIndex", message.text.caretIndex) &&
        writer.String(text, message.text.text.c_str()) && writer.SetMember(out, "text", text) &&
        writer.String(state, status == Status::Active ? "active"
            : status == Status::Submitted ? "submitted" : "cancelled") &&
        writer.SetMember(out, "state", state);
}

[[nodiscard]] bool CallGameSubscribers(const MovieRootContext& context, void* now) noexcept {
    CallInputSubscribers(context);
    CallSubscribers(
        context, *static_cast<const std::uint64_t*>(now), &ReadGameFeed, &FindGameChangeNumber);
    return true;
}

[[nodiscard]] bool ReadNumberArgument(
    const FunctionParams& params,
    std::uint32_t index,
    double minimum,
    double maximum,
    double& number) noexcept {
    const ScaleformValue argument =
        movieapi::BorrowArgument(params.arguments + index * layout::kFunctionArgumentSize);
    return TryDecodeScaleformValueNumber(argument, number) &&
        number >= minimum && number <= maximum;
}

struct FunctionRequest final {
    const FunctionParams* params{};
    ScaleformResult result;
};

[[nodiscard]] bool RunSubscribe(const MovieRootContext& context, void* userData) noexcept {
    auto& request = *static_cast<FunctionRequest*>(userData);
    const FunctionParams& params = *request.params;
    request.result.SetInt32(0);
    std::string_view name;
    double interval = 0.0;
    if (params.argumentCount < 2 || params.argumentCount > 3 ||
        !TryDecodeScaleformString(params.arguments, name, ScaleformCallbackRouter::kMaximumNameLength + 1) ||
        (params.argumentCount == 3 && !ReadNumberArgument(params, 2, 0.0, 3'600'000.0, interval))) {
        return true;
    }
    ScaleformValue handler =
        movieapi::BorrowArgument(params.arguments + layout::kFunctionArgumentSize);
    SwfName mod;
    request.result.SetInt32(Subscribe(context, name, handler, static_cast<std::uint32_t>(interval),
        CallingMod(params.thisObject, mod)));
    return true;
}

[[nodiscard]] bool RunPublish(const MovieRootContext& context, void* userData) noexcept {
    auto& request = *static_cast<FunctionRequest*>(userData);
    const FunctionParams& params = *request.params;
    request.result.SetBoolean(false);
    std::string_view name;
    bool keepLast = false;
    if (params.argumentCount < 1 || params.argumentCount > 3 ||
        !TryDecodeScaleformString(params.arguments, name, ScaleformCallbackRouter::kMaximumNameLength + 1) ||
        (params.argumentCount == 3 &&
         !TryDecodeScaleformValueBoolean(
             movieapi::BorrowArgument(params.arguments + 2 * layout::kFunctionArgumentSize), keepLast))) {
        return true;
    }
    ScaleformValue value{};
    if (params.argumentCount > 1) {
        value = movieapi::BorrowArgument(params.arguments + layout::kFunctionArgumentSize);
    }
    request.result.SetBoolean(Publish(context, name, value, keepLast));
    return true;
}

[[nodiscard]] bool RunUnsubscribe(const MovieRootContext& context, void* userData) noexcept {
    auto& request = *static_cast<FunctionRequest*>(userData);
    double id = 0.0;
    request.result.SetBoolean(
        request.params->argumentCount == 1 &&
        ReadNumberArgument(*request.params, 0, 1.0,
            (std::numeric_limits<std::int32_t>::max)(), id) &&
        Unsubscribe(context, static_cast<std::int32_t>(id)));
    return true;
}

// GFx function handlers are 0x10 bytes, so each function needs its own vtable.
template <MovieRootVisitor kRun>
class FunctionHandler final {
private:
    using HandlerVtableEntry = void(__fastcall*)();

    static void* __fastcall Identity(void* handler) noexcept { return handler; }

    static void __fastcall Invoke(void*, const FunctionParams* params) noexcept {
        // Without arguments the pointer can be null.
        if (params == nullptr || (params->arguments == nullptr && params->argumentCount != 0)) {
            return;
        }
        FunctionRequest request{params};
        if (VisitMovieRoot(params->userData, kRun, &request)) {
            (void)CommitScaleformResult(*params, request.result);
        }
    }

    [[nodiscard]] static const HandlerVtableEntry* Vtable() noexcept {
        static const HandlerVtableEntry entries[]{
            reinterpret_cast<HandlerVtableEntry>(&Identity),
            reinterpret_cast<HandlerVtableEntry>(&Invoke),
        };
        return entries;
    }

    const HandlerVtableEntry* vtable_{Vtable()};
    volatile std::int32_t referenceCount_{1};
    std::uint32_t referenceCountPadding_{};
};

static_assert(sizeof(FunctionHandler<&RunSubscribe>) == 0x10);

// Functions are objects, methods of a class are closures.
[[nodiscard]] bool IsFunction(const ScaleformValue& value) noexcept {
    const auto info = InspectScaleformValue(value);
    const auto type = static_cast<std::uint8_t>(info.rawType & layout::kTypeMask);
    return (type == layout::kObjectType || type == layout::kClosureType) &&
        info.objectInterface != nullptr && info.data != nullptr;
}

[[nodiscard]] std::string_view PluginText(const char* text) noexcept {
    return text != nullptr
        ? std::string_view{text, strnlen(text, ScaleformCallbackRouter::kMaximumNameLength + 1)}
        : std::string_view{};
}

[[nodiscard]] bool PublishFromPlugin(
    const char* name,
    const std::shared_ptr<const EventValue>& value,
    bool keepLast) noexcept {
    return AddMessages(PluginText(name), value, keepLast, nullptr, nullptr, nullptr);
}

std::int32_t __cdecl PluginPublish(
    void*, const char* name, const XScalScaleformValue* value, std::int32_t keepLast) noexcept {
    try {
        const auto copy = std::make_shared<EventValue>();
        return isAvailable.load(std::memory_order_acquire) && IsModEventName(PluginText(name)) &&
            copy->ReadPluginValue(value != nullptr ? *value : XScalScaleformValue{}) &&
            PublishFromPlugin(name, copy, keepLast != 0) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

std::int32_t __cdecl PluginPublishJson(
    void*, const char* name, const char* json, std::uint32_t size, std::int32_t keepLast) noexcept {
    try {
        const auto copy = std::make_shared<EventValue>();
        return isAvailable.load(std::memory_order_acquire) && IsModEventName(PluginText(name)) &&
            json != nullptr && copy->ReadJson({json, size}) &&
            PublishFromPlugin(name, copy, keepLast != 0) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

std::int32_t __cdecl PluginSubscribe(
    void*, const char* name, XScalEventFn handler, void* userData) noexcept {
    const std::string_view text = PluginText(name);
    if (handler == nullptr || !IsModEventName(text)) {
        return 0;
    }
    const std::scoped_lock lock{movieMutex};
    const auto subscriber = std::ranges::find(pluginSubscribers, 0, &PluginSubscriber::id);
    const std::size_t eventName =
        subscriber != pluginSubscribers.end() ? FindOrAddEventName(text) : eventNames.size();
    if (eventName == eventNames.size()) {
        return 0;
    }
    const std::int32_t id =
        MakeId(static_cast<std::size_t>(subscriber - pluginSubscribers.begin()));
    *subscriber = {id, eventName, lastMessageNumber, handler, userData};
    ++eventNames[eventName].subscribers[kPluginReceiver];
    if (eventNames[eventName].lastValue != nullptr) {
        AddMessage(kPluginReceiver, {eventName, lastMessageNumber, id, eventNames[eventName].lastValue});
    }
    return id;
}

std::int32_t __cdecl PluginUnsubscribe(void*, std::int32_t id) noexcept {
    const std::scoped_lock lock{movieMutex};
    const auto subscriber = id > 0
        ? std::ranges::find(pluginSubscribers, id, &PluginSubscriber::id) : pluginSubscribers.end();
    if (subscriber == pluginSubscribers.end()) {
        return 0;
    }
    --eventNames[subscriber->eventName].subscribers[kPluginReceiver];
    RemoveUnusedEventName(subscriber->eventName);
    *subscriber = {};
    return 1;
}

[[nodiscard]] bool CallPluginHandler(
    const PluginSubscriber& subscriber,
    const char* name,
    const XScalScaleformValue& value,
    bool isJson) noexcept {
    if (plugins::IsCutOff(reinterpret_cast<const void*>(subscriber.handler))) return true;
    __try {
        subscriber.handler(subscriber.userData, name, &value, isJson ? 1 : 0);
        return true;
    } __except (GetExceptionCode() != EXCEPTION_BREAKPOINT && GetExceptionCode() != EXCEPTION_SINGLE_STEP
            ? EXCEPTION_EXECUTE_HANDLER
            : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

constexpr XScalEventsV1 kPluginInterface{
    sizeof(XScalEventsV1),
    XSCAL_EVENTS_API_VERSION,
    nullptr,
    &PluginPublish,
    &PluginPublishJson,
    &PluginSubscribe,
    &PluginUnsubscribe,
};

}  // namespace

std::array<FunctionMember, 3> Functions() noexcept {
    static FunctionHandler<&RunSubscribe> subscribe;
    static FunctionHandler<&RunUnsubscribe> unsubscribe;
    static FunctionHandler<&RunPublish> publish;
    return {{{"subscribe", &subscribe}, {"unsubscribe", &unsubscribe}, {"publish", &publish}}};
}

bool IsModEventName(std::string_view name) noexcept {
    const std::size_t dot = name.find('.');
    if (name.size() > ScaleformCallbackRouter::kMaximumNameLength || dot == std::string_view::npos ||
        dot == 0 || dot + 1 == name.size()) {
        return false;
    }
    const bool isPlainText = std::ranges::all_of(name, [](char letter) {
        return (letter >= 'a' && letter <= 'z') || (letter >= 'A' && letter <= 'Z') ||
            (letter >= '0' && letter <= '9') || letter == '.' || letter == '_' || letter == '-';
    });
    const std::string_view mod = name.substr(0, dot);
    return isPlainText && std::ranges::none_of(kReservedNames, [mod](std::string_view reserved) {
        return std::ranges::equal(mod, reserved, [](char left, char right) {
            return (left >= 'A' && left <= 'Z' ? left - 'A' + 'a' : left) == right;
        });
    });
}

std::int32_t Subscribe(
    const MovieRootContext& context,
    std::string_view name,
    ScaleformValue& handler,
    std::uint32_t minIntervalMs,
    std::string_view mod) noexcept {
    const auto feed = std::ranges::find(kFeeds, name, &Feed::name);
    const auto inputEvent = std::ranges::find(kInputEvents, name);
    if (!isAvailable.load(std::memory_order_acquire) || context.api.invoke == nullptr ||
        (feed == kFeeds.end() && inputEvent == kInputEvents.end() && !IsModEventName(name)) ||
        !IsFunction(handler)) {
        return 0;
    }
    MovieSubscribers* movie = FindMovie(context.movieRoot);
    if (movie == nullptr) {
        movie = AddMovie(context);
    }
    if (movie == nullptr) {
        return 0;
    }
    const auto subscriber = std::ranges::find(movie->subscribers, 0, &Subscriber::id);
    if (subscriber == movie->subscribers.end()) {
        return 0;
    }
    const auto slot = static_cast<std::size_t>(subscriber - movie->subscribers.begin());
    if (!SetScaleformMember(context, movie->handlers, SlotName{slot}.text, handler)) {
        return 0;
    }
    const std::int32_t id = MakeId(slot);
    if (inputEvent != kInputEvents.end()) {
        try {
            movie->inputSubscribers.push_back({
                .id = id,
                .event = static_cast<InputEvent>(inputEvent - kInputEvents.begin()),
                .mod = std::string{mod},
            });
        } catch (...) {
            return 0;
        }
        movie->hotkeyChange = 0;
        *subscriber = {.id = id, .eventName = kInputEventName};
        return id;
    }
    if (feed == kFeeds.end()) {
        const std::scoped_lock lock{movieMutex};
        const std::size_t eventName = FindOrAddEventName(name);
        if (eventName == eventNames.size()) {
            return 0;
        }
        const std::size_t receiver = IndexOf(*movie);
        ++eventNames[eventName].subscribers[receiver];
        *subscriber = {.id = id, .eventName = eventName, .subscribedAt = lastMessageNumber};
        if (eventNames[eventName].lastValue != nullptr) {
            AddMessage(receiver, {eventName, lastMessageNumber, id, eventNames[eventName].lastValue});
        }
        return id;
    }
    *subscriber = {
        .id = id,
        .feed = static_cast<std::size_t>(feed - kFeeds.begin()),
        .minIntervalMs = minIntervalMs,
    };
    movie->nextRead = 0;
    return subscriber->id;
}

bool Unsubscribe(const MovieRootContext& context, std::int32_t id) noexcept {
    MovieSubscribers* const movie = FindMovie(context.movieRoot);
    if (movie == nullptr || id <= 0) {
        return false;
    }
    const std::size_t slot = static_cast<std::size_t>(id) % kMaximumSubscribers;
    if (movie->subscribers[slot].id != id) {
        return false;
    }
    if (movie->subscribers[slot].eventName == kInputEventName) {
        std::erase_if(movie->inputSubscribers, [id](const InputSubscriber& entry) { return entry.id == id; });
    } else if (movie->subscribers[slot].feed == kNoFeed) {
        const std::scoped_lock lock{movieMutex};
        const std::size_t eventName = movie->subscribers[slot].eventName;
        --eventNames[eventName].subscribers[IndexOf(*movie)];
        RemoveUnusedEventName(eventName);
    }
    movie->subscribers[slot] = {};
    ScaleformValue undefined{};
    (void)SetScaleformMember(context, movie->handlers, SlotName{slot}.text, undefined);
    return true;
}

bool Publish(
    const MovieRootContext& context,
    std::string_view name,
    ScaleformValue& value,
    bool keepLast) noexcept {
    if (!isAvailable.load(std::memory_order_acquire) || !IsModEventName(name)) {
        return false;
    }
    const std::int64_t started = MicrosecondsNow();
    MovieSubscribers* const movie = FindMovie(context.movieRoot);
    const Receivers receivers = FindReceivers(name, movie != nullptr ? IndexOf(*movie) : kReceiverCount);
    const auto type = static_cast<std::uint8_t>(
        InspectScaleformValue(value).rawType & layout::kTypeMask);
    const bool isHeld = receivers.hasPublisher && type >= layout::kObjectType;
    std::shared_ptr<const EventValue> copy;
    if (keepLast || receivers.hasOthers || (receivers.hasPublisher && !isHeld)) {
        try {
            const auto newCopy = std::make_shared<EventValue>();
            if (!newCopy->Copy(context, value)) {
                return false;
            }
            copy = newCopy;
        } catch (...) {
            return false;
        }
    } else if (!isHeld) {
        return true;
    }
    const bool isAdded = AddMessages(name, copy, keepLast, &context, movie, isHeld ? &value : nullptr);
    XSCAL_ADD_TIMING(kPublish, started);
    return isAdded;
}

const XScalEventsV1* PluginInterface() noexcept {
    return &kPluginInterface;
}

void CallPluginSubscribers() noexcept {
    // Movies can advance on more than one thread.
    if (waitingMessages[kPluginReceiver].load(std::memory_order_acquire) == 0 ||
        isCallingPlugins.exchange(true, std::memory_order_acquire)) {
        return;
    }
    const std::size_t count = (std::min)(kMessagesPerFrame,
        static_cast<std::size_t>(waitingMessages[kPluginReceiver].load(std::memory_order_acquire)));
    std::string json;
    for (std::size_t index = 0; index < count; ++index) {
        Message message;
        NameText name{{}};
        std::array<PluginSubscriber, kMaximumPluginSubscribers> receivers;
        std::size_t receiverCount = 0;
        {
            const std::scoped_lock lock{movieMutex};
            std::size_t position = 0;
            if (!TakeMessage(kPluginReceiver, message, position)) {
                break;
            }
            name = NameText{eventNames[message.eventName].text};
            for (const PluginSubscriber& subscriber : pluginSubscribers) {
                if (subscriber.id != 0 && subscriber.eventName == message.eventName &&
                    (message.subscriber != 0 ? message.subscriber == subscriber.id
                                             : message.number > subscriber.subscribedAt)) {
                    receivers[receiverCount++] = subscriber;
                }
            }
        }
        XScalScaleformValue value{};
        bool isJson = false;
        if (receiverCount == 0 || !message.value->WritePluginValue(value, json, isJson)) {
            continue;
        }
        for (std::size_t entry = 0; entry < receiverCount; ++entry) {
            const timing::CallTimer timer{
                timing::FindPlugin(reinterpret_cast<const void*>(receivers[entry].handler))};
            if (!CallPluginHandler(receivers[entry], name.text, value, isJson)) {
                (void)PluginUnsubscribe(nullptr, receivers[entry].id);
                DiagnosticLogFormat("xScal events: a plugin handler of %s crashed and was removed", name.text);
            }
        }
    }
    isCallingPlugins.store(false, std::memory_order_release);
}

void CallSubscribers(
    const MovieRootContext& context,
    std::uint64_t now,
    ReadFeed readFeed,
    FindChangeNumber findChangeNumber) noexcept {
    MovieSubscribers* const movie = FindMovie(context.movieRoot);
    if (movie == nullptr) {
        return;
    }
    DeliverMessages(context, *movie);
    if (now < movie->nextRead && findChangeNumber == nullptr) {
        return;
    }
    ChangeNumbers changeNumbers{};
    std::array<bool, kFeeds.size()> wasLookedUp{};
    for (const Subscriber& subscriber : movie->subscribers) {
        if (findChangeNumber != nullptr && subscriber.id != 0 && subscriber.feed != kNoFeed &&
            !wasLookedUp[subscriber.feed]) {
            wasLookedUp[subscriber.feed] = true;
            changeNumbers[subscriber.feed] = findChangeNumber(kFeeds[subscriber.feed].name);
        }
    }
#ifdef XSCAL_EVENT_TIMING
    LogLateReports(changeNumbers, now);
#endif
    const std::int64_t started = MicrosecondsNow();
    std::array<bool, kFeeds.size()> wasRead{};
    do {
        const std::size_t feed = FindLatestFeed(*movie, now, changeNumbers, wasRead);
        if (feed == kFeeds.size()) {
            break;
        }
        wasRead[feed] = true;
        for (std::size_t other = 0; kFeeds[feed].isLarge && other < kFeeds.size(); ++other) {
            wasRead[other] = wasRead[other] || kFeeds[other].isLarge;
        }
        CallFeedSubscribers(context, *movie, feed, now, readFeed, changeNumbers[feed]);
    } while (MicrosecondsNow() - started < kFrameBudgetUs);

    movie->nextRead = (std::numeric_limits<std::uint64_t>::max)();
    movie->hasTarget = movie->hasStatus = movie->hasEffects = false;
    for (const Subscriber& subscriber : movie->subscribers) {
        if (subscriber.id != 0 && subscriber.feed != kNoFeed) {
            movie->hasTarget = movie->hasTarget || subscriber.feed == kTargetFeed;
            movie->hasStatus = movie->hasStatus || subscriber.feed == kStatusFeed;
            movie->hasEffects = movie->hasEffects || subscriber.feed == kEffectsFeed;
            movie->nextRead = (std::min)(
                movie->nextRead, FindReadTime(subscriber, changeNumbers[subscriber.feed]));
        }
    }
    XSCAL_ADD_TIMING(kBusyFrame, started);
}

bool FindInputChanges(void* movieRoot, InputState& input) noexcept {
    MovieSubscribers* const movie = FindMovie(movieRoot);
    if (movie == nullptr || movie->inputSubscribers.empty()) {
        return false;
    }
    try {
        for (InputSubscriber& subscriber : movie->inputSubscribers) {
            if (subscriber.event == InputEvent::TextChanged &&
                input.ReadTextInputChange(movieRoot, subscriber.mod, subscriber.text)) {
                movie->inputMessages.push_back(
                    {.subscriber = subscriber.id, .event = subscriber.event, .text = subscriber.text});
            }
        }
        FindKeyChanges(*movie, input);
    } catch (...) {
    }
    return !movie->inputMessages.empty();
}

void CallInputSubscribers(const MovieRootContext& context) noexcept {
    MovieSubscribers* const movie = FindMovie(context.movieRoot);
    if (movie == nullptr || movie->inputMessages.empty()) {
        return;
    }
    const std::vector<InputMessage> messages = std::exchange(movie->inputMessages, {});
    for (const InputMessage& message : messages) {
        const std::size_t slot = static_cast<std::size_t>(message.subscriber) % kMaximumSubscribers;
        // an earlier handler may have unsubscribed this one
        if (movie->subscribers[slot].id != message.subscriber) {
            continue;
        }
        std::array<ScaleformValue, 2> arguments{};
        ScopedScaleformValue releaseData{context, arguments[0]};
        if (!BuildInputValue(context, message, arguments[0])) {
            continue;
        }
        const char* const name = kInputEvents[static_cast<std::size_t>(message.event)];
        InitializeBorrowedScaleformString(arguments[1], name);
        CallHandler(context, *movie, slot, name, arguments.data(), 2);
    }
}

void AdvanceMovie(void* movieRoot) noexcept {
    CallPluginSubscribers();
    if (movieCount.load(std::memory_order_acquire) == 0) {
        return;
    }
    [[maybe_unused]] const std::int64_t started = MicrosecondsNow();
    std::uint64_t now = ::GetTickCount64();
    MovieSubscribers* const movie = FindMovie(movieRoot);
    if (movie == nullptr) {
        return;
    }
    datamanager::AddFeedListener();
    const std::uint32_t change = datamanager::LastFeedChange() +
        (movie->hasTarget ? enemy_meter::FindTargetChangeNumber() : 0) +
        (movie->hasStatus ? FindStatusChangeNumber() : 0) +
        (movie->hasEffects ? FindEffectsChangeNumber() : 0);
    InputState* const input = movie->inputSubscribers.empty() ? nullptr : NativeCallInput();
    const bool hasInput = input != nullptr && FindInputChanges(movieRoot, *input);
    if (!hasInput && now < movie->nextRead && change == movie->lastChange &&
        waitingMessages[IndexOf(*movie)].load(std::memory_order_acquire) == 0) {
        XSCAL_ADD_TIMING(kIdleFrame, started);
        return;
    }
    if (VisitMovieRoot(movieRoot, &CallGameSubscribers, &now)) {
        movie->lastChange = change;
    }
#ifdef XSCAL_EVENT_TIMING
    LogTimings(now);
#endif
}

void ForgetMovie(void* movieRoot) noexcept {
    MovieSubscribers* const movie = movieRoot != nullptr ? FindMovie(movieRoot) : nullptr;
    if (movie == nullptr) {
        return;
    }
    const std::scoped_lock lock{movieMutex};
    MovieRootContext context{};
    context.api.releaseValue = movie->release;
    ReleaseValue(context, movie->handlers);
    movie->handlers = {};
    for (const Subscriber& subscriber : movie->subscribers) {
        if (subscriber.id != 0 && subscriber.feed == kNoFeed && subscriber.eventName != kInputEventName) {
            --eventNames[subscriber.eventName].subscribers[IndexOf(*movie)];
            RemoveUnusedEventName(subscriber.eventName);
        }
    }
    queues[IndexOf(*movie)] = {};
    waitingMessages[IndexOf(*movie)].store(0, std::memory_order_release);
    movie->subscribers.fill({});
    movie->inputSubscribers = {};
    movie->inputMessages = {};
    movie->json = {};
    movie->oldInventory = {};
    movie->oldInventoryItems = {};
    movie->oldInventoryRevision = 0;
    movie->nextRead = 0;
    movie->release = nullptr;
    movie->movieRoot = nullptr;
    movieCount.fetch_sub(1, std::memory_order_release);
}

void SetAvailable(bool available) noexcept {
    isAvailable.store(available, std::memory_order_release);
    if (available) {
        return;
    }
    const std::scoped_lock lock{movieMutex};
    for (auto& movie : movies) {
        if (movie.retired || movie.movieRoot == nullptr) {
            continue;
        }
        movie.retired = true;
        for (std::size_t index = 0; index < eventNames.size(); ++index) {
            eventNames[index].subscribers[IndexOf(movie)] = 0;
            RemoveUnusedEventName(index);
        }
    }
    movieCount.store(0, std::memory_order_release);
}

}  // namespace sf::events
