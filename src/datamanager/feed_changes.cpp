#include "datamanager/feed_changes.hpp"

#include "datamanager/ui_feed_map.hpp"
#include "platform/diagnostics.hpp"
#include "platform/native_access.hpp"

#include <Windows.h>

#include <array>
#include <atomic>
#include <mutex>

namespace sf::datamanager {
namespace {

constexpr std::size_t kMaximumFeedName = 63;

using RegisterFeed = void(__fastcall*)(std::uintptr_t manager, const char* const* name, void* provider);

// The object of a shuttle with the timer of its checks.
constexpr std::size_t kShuttleTimerOffset = 0x50;
constexpr std::size_t kTimerIntervalOffset = 0x14;
constexpr std::size_t kTimerElapsedOffset = 0x18;
constexpr std::size_t kTimerFlushOffset = 0x1C;
// Not 0 while a check waits for a lock.
constexpr std::size_t kTimerPendingOffset = 0x21;
// Set by each check for the values that differ from what the menus have.
constexpr std::size_t kBindingChangedOffset = 0x29;
constexpr std::size_t kMaximumBindings = 256;

// Only used during a flush, under g_shuttleMutex.
struct ShuttleState final {
    std::uintptr_t provider{};
    bool isShuttle{};
    bool isPending{};
    std::uintptr_t timer{};
    std::uint32_t flush{};
    float elapsed{};
};

struct WatchedFeed final {
    std::string_view name;
    std::atomic<std::uint32_t> changes{};
    ShuttleState shuttle;
};

std::uintptr_t g_managerGlobal{};
RegisterFeed g_registerFeed{};
std::atomic<std::uintptr_t> g_manager{};

std::atomic<bool> g_isAdded{};

// Only for adding to g_watched. Names never change after g_watchedCount covers them.
std::mutex g_watchMutex;
std::array<WatchedFeed, kMaximumWatchedFeeds> g_watched;
std::atomic<std::size_t> g_watchedCount{};
std::atomic<std::uint32_t> g_lastChange{};

std::mutex g_shuttleMutex;
// What the last search for the watched feeds went through.
std::size_t g_searchedFeeds{};
std::size_t g_searchedWatched{};

[[nodiscard]] std::string_view FindFeedName(std::uintptr_t feeds, std::uintptr_t provider) {
    auto node = Load<std::uintptr_t>(feeds + kNodeParentOffset);
    for (std::size_t steps = 0; steps < 64 && !IsNil(node); ++steps) {
        const auto key = Load<std::uintptr_t>(node + kNodeProviderOffset);
        if (key == provider) {
            return LoadStdString(node + kNodeNameOffset, kMaximumFeedName);
        }
        node = Load<std::uintptr_t>(node + (key < provider ? kNodeRightOffset : kNodeLeftOffset));
    }
    return {};
}

void AddChange(WatchedFeed& feed) noexcept {
    feed.changes.fetch_add(1, std::memory_order_release);
    g_lastChange.fetch_add(1, std::memory_order_release);
}

[[nodiscard]] WatchedFeed* FindWatched(std::string_view name) noexcept {
    const std::size_t count = g_watchedCount.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < count; ++index) {
        if (g_watched[index].name == name) {
            return &g_watched[index];
        }
    }
    return nullptr;
}

// Feeds come and go with their menus. Searches only when one is missing and
// something was added.
void FindWatchedProviders(std::uintptr_t manager, std::size_t watchedCount) {
    const auto feeds = Load<std::uintptr_t>(manager + kManagerFeedMapOffset);
    const auto feedCount = Load<std::size_t>(manager + kManagerFeedMapOffset + sizeof(std::uintptr_t));
    bool isMissing = false;
    for (std::size_t index = 0; index < watchedCount; ++index) {
        ShuttleState& shuttle = g_watched[index].shuttle;
        if (shuttle.provider != 0 && FindFeedName(feeds, shuttle.provider) != g_watched[index].name) {
            shuttle = {};
            g_searchedFeeds = 0;
        }
        isMissing = isMissing || shuttle.provider == 0;
    }
    if (!isMissing || (feedCount == g_searchedFeeds && watchedCount == g_searchedWatched)) {
        return;
    }
    g_searchedFeeds = feedCount;
    g_searchedWatched = watchedCount;
    auto node = Load<std::uintptr_t>(feeds);
    for (std::size_t steps = 0; steps < kMaximumMapSteps && !IsNil(node); ++steps) {
        WatchedFeed* const feed = FindWatched(LoadStdString(node + kNodeNameOffset, kMaximumFeedName));
        if (feed != nullptr && feed->shuttle.provider == 0) {
            const auto provider = Load<std::uintptr_t>(node + kNodeProviderOffset);
            feed->shuttle.provider = provider;
            feed->shuttle.isShuttle = IsShuttle(provider);
        }
        node = NextNode(node);
    }
}

[[nodiscard]] bool HasChangedBinding(std::uintptr_t provider) {
    const auto vector = provider - kFlashBindingsBeforeShuttle;
    const auto begin = Load<std::uintptr_t>(vector);
    const auto end = Load<std::uintptr_t>(vector + sizeof(std::uintptr_t));
    for (std::size_t index = 0; index < kMaximumBindings && begin + index * kFlashBindingSize < end; ++index) {
        if (Load<std::uint8_t>(begin + index * kFlashBindingSize + kBindingChangedOffset) != 0) {
            return true;
        }
    }
    return false;
}

// The results of a check stay until the next one, so each check counts once.
void CheckShuttle(WatchedFeed& feed) {
    ShuttleState& shuttle = feed.shuttle;
    const auto timer = Load<std::uintptr_t>(shuttle.provider + kShuttleTimerOffset);
    if (timer == 0) {
        return;
    }
    const auto flush = Load<std::uint32_t>(timer + kTimerFlushOffset);
    const bool isNew = timer != shuttle.timer;
    if (!isNew && flush == shuttle.flush) {
        return;
    }
    const auto interval = Load<float>(timer + kTimerIntervalOffset);
    const auto elapsed = Load<float>(timer + kTimerElapsedOffset);
    const bool isPending = Load<std::uint8_t>(timer + kTimerPendingOffset) != 0;
#ifdef XSCAL_EVENT_TIMING
    if (isNew) {
        DiagnosticLogFormat("xScal feed changes: the game checks %s every %.3f s",
            feed.name.data(), static_cast<double>(interval));
    }
#endif
    const bool isChecked = !isPending &&
        (isNew || shuttle.isPending || interval == 0.0F || elapsed <= shuttle.elapsed);
    shuttle.timer = timer;
    shuttle.flush = flush;
    shuttle.elapsed = elapsed;
    shuttle.isPending = isPending;
    if (isChecked && HasChangedBinding(shuttle.provider)) {
        AddChange(feed);
    }
}

void CheckLockedShuttles(std::uintptr_t manager) noexcept {
    __try {
        const std::size_t count = g_watchedCount.load(std::memory_order_acquire);
        FindWatchedProviders(manager, count);
        for (std::size_t index = 0; index < count; ++index) {
            if (g_watched[index].shuttle.isShuttle) {
                CheckShuttle(g_watched[index]);
            }
        }
    } __except (platform::MemoryAccessExceptionFilter(GetExceptionCode())) {
    }
}

void CheckShuttles(std::uintptr_t manager) noexcept {
    const std::unique_lock lock{g_shuttleMutex, std::try_to_lock};
    if (lock.owns_lock()) {
        CheckLockedShuttles(manager);
    }
}

void CountChangedFeeds(std::uintptr_t manager) noexcept {
    __try {
        const auto feeds = Load<std::uintptr_t>(manager + kManagerFeedMapOffset);
        auto node = Load<std::uintptr_t>(Load<std::uintptr_t>(manager + kManagerChangedMapOffset));
        for (std::size_t steps = 0; steps < kMaximumMapSteps && !IsNil(node); ++steps) {
            WatchedFeed* const feed =
                FindWatched(FindFeedName(feeds, Load<std::uintptr_t>(node + kNodeProviderOffset)));
            if (feed != nullptr) {
                AddChange(*feed);
            }
            node = NextNode(node);
        }
    } __except (platform::MemoryAccessExceptionFilter(GetExceptionCode())) {
    }
}

std::uintptr_t __fastcall ReturnZero(void*) noexcept { return 0; }

// The game asks for this with the lock held and the list of changes still full.
// It asks twice each time, so changes count twice.
std::uintptr_t __fastcall GetUpdater(void*) noexcept {
    const auto manager = g_manager.load(std::memory_order_acquire);
    CountChangedFeeds(manager);
    CheckShuttles(manager);
    return 0;
}

using FeedFunction = std::uintptr_t(__fastcall*)(void*);

constexpr std::size_t kGetUpdaterSlot = 9;
constexpr auto kListenerVtable = [] {
    std::array<FeedFunction, 15> slots;
    slots.fill(&ReturnZero);
    slots[kGetUpdaterSlot] = &GetUpdater;
    return slots;
}();

// The game reads a pointer at +0x40 of every feed and skips it when null.
struct ListenerFeed final {
    const FeedFunction* vtable{kListenerVtable.data()};
    std::array<std::uintptr_t, 31> unused{};
};

ListenerFeed g_listener;

[[nodiscard]] bool RegisterListener(std::uintptr_t manager) noexcept {
    static constexpr const char* kName = "xScalFeedChanges";
    __try {
        g_registerFeed(manager, &kName, &g_listener);
        return true;
    } __except (platform::MemoryAccessExceptionFilter(GetExceptionCode())) {
        return false;
    }
}

}  // namespace

void ConfigureFeedChanges(
    const config::FeedChangesProfile& profile,
    std::uintptr_t moduleBase) noexcept {
    const bool hasAddresses =
        moduleBase != 0 && profile.managerGlobal != 0 && profile.registerFeed != 0;
    g_managerGlobal = hasAddresses ? moduleBase + profile.managerGlobal : 0;
    g_registerFeed = hasAddresses
        ? reinterpret_cast<RegisterFeed>(moduleBase + profile.registerFeed)
        : nullptr;
    g_manager.store(0, std::memory_order_release);
    g_isAdded.store(false, std::memory_order_release);
}

void AddFeedListener() noexcept {
    if (g_managerGlobal == 0) {
        return;
    }
    const auto manager = *reinterpret_cast<const volatile std::uintptr_t*>(g_managerGlobal);
    auto known = g_manager.load(std::memory_order_acquire);
    if (manager == 0 || manager == known ||
        !g_manager.compare_exchange_strong(known, manager, std::memory_order_acq_rel)) {
        return;
    }
    const bool isAdded = RegisterListener(manager);
    g_isAdded.store(isAdded, std::memory_order_release);
    DiagnosticLog(isAdded
            ? "xScal feed changes: listening"
            : "xScal feed changes: the game's register function failed");
}

bool IsFeedListenerAdded() noexcept {
    return g_isAdded.load(std::memory_order_acquire);
}

std::size_t WatchFeed(std::string_view feed) noexcept {
    const std::scoped_lock lock{g_watchMutex};
    const std::size_t count = g_watchedCount.load(std::memory_order_relaxed);
    for (std::size_t index = 0; index < count; ++index) {
        if (g_watched[index].name == feed) {
            return index;
        }
    }
    if (count == g_watched.size()) {
        return count;
    }
    g_watched[count].name = feed;
    g_watchedCount.store(count + 1, std::memory_order_release);
    return count;
}

std::uint32_t FeedChangeNumber(std::size_t watched) noexcept {
    return watched < g_watched.size() ? g_watched[watched].changes.load(std::memory_order_acquire) : 0;
}

std::uint32_t LastFeedChange() noexcept {
    return g_lastChange.load(std::memory_order_acquire);
}

}  // namespace sf::datamanager
