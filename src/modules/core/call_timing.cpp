#include "modules/core/call_timing.hpp"

#include "common/ascii_case.hpp"
#include "platform/diagnostics.hpp"

#include <Windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <numeric>

namespace sf::timing {
namespace {

struct Sums final {
    std::uint64_t total{};
    std::uint64_t worst{};
    std::uint32_t frames{};

    void Add(std::uint64_t ticks) noexcept {
        total += ticks;
        worst = (std::max)(worst, ticks);
        ++frames;
    }
};

struct History final {
    std::array<double, kAverageReads> ms{};
    std::array<std::uint32_t, kAverageReads> frames{};
    double worstMs{};
};

}  // namespace

// one cache line each, movies and plugins run on several threads
struct alignas(64) Counter final {
    std::atomic<std::uint64_t> ticks{};
    char name[64]{};
    Sums panel;
    Sums minute;
    History history;
};

namespace {

constexpr std::size_t kMostPlugins = 64;
constexpr std::size_t kMostMovieNames = 96;
constexpr std::size_t kMostMovies = 48;
constexpr double kLogIntervalMs = 60000.0;
constexpr std::size_t kMostLogged = 5;
constexpr std::string_view kHudFileName = "HUDMenu.swf";

struct Image final {
    std::uintptr_t begin{};
    std::uintptr_t end{};
};

struct Movie final {
    std::atomic<void*> root{};
    std::atomic<Counter*> counter{};
};

std::array<Image, kMostPlugins> images;
std::array<Counter, kMostPlugins> pluginCounters;
std::atomic<std::size_t> pluginCount{};

std::array<Counter, kMostMovieNames> movieCounters;
std::atomic<std::size_t> movieNameCount{1};
std::array<Movie, kMostMovies> movies;
std::atomic<std::size_t> movieCount{};
std::mutex mutex;

thread_local CallTimer* activeTimer{};

struct Window final {
    std::uint64_t startClock{};
    LONGLONG startTime{};
    std::uint32_t frames{};
    Sums allPlugins;
};

Window panelWindow;
Window minuteWindow;
History allPluginsHistory;
std::array<std::uint32_t, kAverageReads> readFrames{};
std::size_t nextRead{};
std::atomic<bool> logTimings{};

// rdtsc is about 7 times faster than asking Windows
const bool hasSteadyCounter = [] {
    int info[4]{};
    __cpuid(info, static_cast<int>(0x80000000));
    if (static_cast<unsigned int>(info[0]) < 0x80000007u)
        return false;
    __cpuid(info, static_cast<int>(0x80000007));
    return (info[3] & (1 << 8)) != 0;
}();

[[nodiscard]] LONGLONG ReadTime() noexcept {
    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    return now.QuadPart;
}

[[nodiscard]] std::uint64_t ReadClock() noexcept {
    return hasSteadyCounter ? __rdtsc() : static_cast<std::uint64_t>(ReadTime());
}

[[nodiscard]] double ElapsedMs(const Window& window, LONGLONG now) noexcept {
    static const double timePerMs = [] {
        LARGE_INTEGER frequency{};
        ::QueryPerformanceFrequency(&frequency);
        return static_cast<double>(frequency.QuadPart) / 1000.0;
    }();
    return static_cast<double>(now - window.startTime) / timePerMs;
}

void CopyName(char (&target)[64], std::string_view name) noexcept {
    const std::size_t length = (std::min)(name.size(), sizeof(target) - 1);
    std::memcpy(target, name.data(), length);
    target[length] = '\0';
}

[[nodiscard]] Movie* FindEntry(void* movieRoot) noexcept {
    const std::size_t count = movieCount.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < count; ++index) {
        if (movies[index].root.load(std::memory_order_acquire) == movieRoot)
            return &movies[index];
    }
    return nullptr;
}

[[nodiscard]] Timing MakeTiming(
    std::string_view name, const Sums& sums, std::uint32_t frames, double clockPerMs) {
    Timing timing;
    timing.name = name;
    if (frames != 0 && clockPerMs > 0.0) {
        timing.averageMs = static_cast<double>(sums.total) / frames / clockPerMs;
        timing.worstMs = static_cast<double>(sums.worst) / clockPerMs;
    }
    return timing;
}

[[nodiscard]] Timing TakeRead(std::string_view name, Sums& sums, History& history,
    const std::array<std::uint32_t, kAverageReads>* readFrames, double clockPerMs) {
    history.ms[nextRead] = static_cast<double>(sums.total) / clockPerMs;
    history.frames[nextRead] = sums.frames;
    history.worstMs = (std::max)(history.worstMs, static_cast<double>(sums.worst) / clockPerMs);
    sums = {};
    const std::array<std::uint32_t, kAverageReads>& frames =
        readFrames != nullptr ? *readFrames : history.frames;
    Timing timing;
    timing.name = name;
    timing.worstMs = history.worstMs;
    if (frames[nextRead] != 0)
        timing.currentMs = history.ms[nextRead] / frames[nextRead];
    const std::uint32_t allFrames = std::accumulate(frames.begin(), frames.end(), 0u);
    if (allFrames != 0)
        timing.averageMs = std::accumulate(history.ms.begin(), history.ms.end(), 0.0) / allFrames;
    return timing;
}

template <std::size_t Size>
[[nodiscard]] std::vector<Timing> TakeTimings(std::array<Counter, Size>& counters,
    std::size_t count, Sums Counter::*member, std::uint32_t frames, double clockPerMs) {
    std::vector<Timing> timings;
    for (std::size_t index = 0; index < count; ++index) {
        Sums& sums = counters[index].*member;
        if (sums.frames == 0)
            continue;
        const char* const name = counters[index].name;
        timings.push_back(MakeTiming(name[0] != '\0' ? name : "unnamed movies", sums,
            frames != 0 ? frames : sums.frames, clockPerMs));
        sums = {};
    }
    std::ranges::sort(timings, std::ranges::greater{}, &Timing::averageMs);
    return timings;
}

void AppendTimings(std::string& line, const std::vector<Timing>& timings) {
    const std::size_t count = (std::min)(timings.size(), kMostLogged);
    for (std::size_t index = 0; index < count; ++index) {
        char text[112];
        std::snprintf(text, sizeof(text), "%s%s %.2f/%.2f", index == 0 ? " " : ", ",
            timings[index].name.c_str(), timings[index].averageMs, timings[index].worstMs);
        line += text;
    }
}

void WriteLogLine(std::uint64_t clock, double elapsedMs) {
    const double clockPerMs = static_cast<double>(clock - minuteWindow.startClock) / elapsedMs;
    const std::vector<Timing> movieTimings = TakeTimings(movieCounters,
        movieNameCount.load(std::memory_order_acquire), &Counter::minute, 0, clockPerMs);
    const std::vector<Timing> pluginTimings = TakeTimings(pluginCounters,
        pluginCount.load(std::memory_order_acquire), &Counter::minute, minuteWindow.frames, clockPerMs);
    if (!logTimings.load(std::memory_order_relaxed))
        return;
    const Timing all = MakeTiming({}, minuteWindow.allPlugins, minuteWindow.frames, clockPerMs);
    std::string line = "movies";
    AppendTimings(line, movieTimings);
    char text[64];
    std::snprintf(text, sizeof(text), "; all plugins %.2f/%.2f:", all.averageMs, all.worstMs);
    line += text;
    AppendTimings(line, pluginTimings);
    DiagnosticLogFormat("xScal timing, average/worst ms per frame, %u frames in %.0f s: %s",
        minuteWindow.frames, elapsedMs / 1000.0, line.c_str());
}

}  // namespace

CallTimer::CallTimer(Counter* counter) noexcept : counter_{counter} {
    if (counter_ == nullptr)
        return;
    outer_ = activeTimer;
    activeTimer = this;
    start_ = ReadClock();
}

CallTimer::~CallTimer() {
    if (counter_ == nullptr)
        return;
    const std::uint64_t elapsed = ReadClock() - start_;
    activeTimer = outer_;
    if (outer_ != nullptr)
        outer_->nested_ += elapsed;
    if (elapsed > nested_)
        counter_->ticks.fetch_add(elapsed - nested_, std::memory_order_relaxed);
}

std::string_view CallerName() noexcept {
    for (const CallTimer* timer = activeTimer; timer != nullptr; timer = timer->outer_) {
        if (timer->counter_ >= pluginCounters.data() &&
            timer->counter_ < pluginCounters.data() + pluginCounters.size())
            return timer->counter_->name;
    }
    return activeTimer != nullptr ? std::string_view{activeTimer->counter_->name} : std::string_view{};
}

void AddPlugin(const void* image, std::size_t imageSize, const char* name) noexcept {
    const std::scoped_lock lock{mutex};
    const std::size_t index = pluginCount.load(std::memory_order_relaxed);
    if (index == kMostPlugins)
        return;
    const auto begin = reinterpret_cast<std::uintptr_t>(image);
    images[index] = {begin, begin + imageSize};
    CopyName(pluginCounters[index].name, name);
    pluginCount.store(index + 1, std::memory_order_release);
}

Counter* FindPlugin(const void* function) noexcept {
    const auto address = reinterpret_cast<std::uintptr_t>(function);
    const std::size_t count = pluginCount.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < count; ++index) {
        if (address >= images[index].begin && address < images[index].end)
            return &pluginCounters[index];
    }
    return nullptr;
}

Counter* FindMovie(void* movieRoot) noexcept {
    if (movieRoot == nullptr)
        return nullptr;
    if (const Movie* const movie = FindEntry(movieRoot))
        return movie->counter.load(std::memory_order_acquire);
    const std::scoped_lock lock{mutex};
    if (const Movie* const movie = FindEntry(movieRoot))
        return movie->counter.load(std::memory_order_acquire);
    Movie* entry = FindEntry(nullptr);
    if (entry == nullptr) {
        const std::size_t count = movieCount.load(std::memory_order_relaxed);
        if (count == kMostMovies)
            return &movieCounters[0];
        entry = &movies[count];
        movieCount.store(count + 1, std::memory_order_release);
    }
    entry->counter.store(&movieCounters[0], std::memory_order_release);
    entry->root.store(movieRoot, std::memory_order_release);
    return &movieCounters[0];
}

bool IsMovieUnnamed(void* movieRoot) noexcept {
    const Movie* const movie = movieRoot != nullptr ? FindEntry(movieRoot) : nullptr;
    return movie != nullptr && movie->counter.load(std::memory_order_acquire) == &movieCounters[0];
}

void NameMovie(void* movieRoot, std::string_view fileName) noexcept {
    const std::scoped_lock lock{mutex};
    Movie* const movie = movieRoot != nullptr ? FindEntry(movieRoot) : nullptr;
    if (movie == nullptr || fileName.empty())
        return;
    // the game can't agree with itself how to spell the HUD's file name
    if (EqualsAsciiIgnoreCase(fileName, kHudFileName))
        fileName = kHudFileName;
    const std::size_t count = movieNameCount.load(std::memory_order_relaxed);
    for (std::size_t index = 1; index < count; ++index) {
        if (fileName.substr(0, sizeof(Counter::name) - 1) == movieCounters[index].name) {
            movie->counter.store(&movieCounters[index], std::memory_order_release);
            return;
        }
    }
    if (count == kMostMovieNames)
        return;
    CopyName(movieCounters[count].name, fileName);
    movieNameCount.store(count + 1, std::memory_order_release);
    movie->counter.store(&movieCounters[count], std::memory_order_release);
}

void ForgetMovie(void* movieRoot) noexcept {
    if (movieRoot == nullptr)
        return;
    const std::scoped_lock lock{mutex};
    if (Movie* const movie = FindEntry(movieRoot))
        movie->root.store(nullptr, std::memory_order_release);
}

void SetTimingLog(bool on) noexcept {
    logTimings.store(on, std::memory_order_relaxed);
}

void EndFrame() noexcept {
    const std::uint64_t clock = ReadClock();
    const LONGLONG now = ReadTime();
    if (minuteWindow.startTime == 0) {
        panelWindow.startClock = minuteWindow.startClock = clock;
        panelWindow.startTime = minuteWindow.startTime = now;
    }
    const auto addFrame = [](auto& counters, std::size_t count) noexcept {
        std::uint64_t sum = 0;
        for (std::size_t index = 0; index < count; ++index) {
            Counter& counter = counters[index];
            if (counter.ticks.load(std::memory_order_relaxed) == 0)
                continue;
            const std::uint64_t ticks = counter.ticks.exchange(0, std::memory_order_relaxed);
            counter.panel.Add(ticks);
            counter.minute.Add(ticks);
            sum += ticks;
        }
        return sum;
    };
    (void)addFrame(movieCounters, movieNameCount.load(std::memory_order_acquire));
    const std::uint64_t pluginTicks =
        addFrame(pluginCounters, pluginCount.load(std::memory_order_acquire));
    for (Window* const window : {&panelWindow, &minuteWindow}) {
        ++window->frames;
        window->allPlugins.Add(pluginTicks);
    }
    const double elapsedMs = ElapsedMs(minuteWindow, now);
    if (elapsedMs < kLogIntervalMs)
        return;
    WriteLogLine(clock, elapsedMs);
    minuteWindow = {clock, now};
}

Timings ReadTimings() {
    Timings timings;
    const std::uint64_t clock = ReadClock();
    const LONGLONG now = ReadTime();
    const double elapsedMs = ElapsedMs(panelWindow, now);
    if (panelWindow.startTime == 0 || elapsedMs <= 0.0)
        return timings;
    const double clockPerMs = static_cast<double>(clock - panelWindow.startClock) / elapsedMs;
    readFrames[nextRead] = panelWindow.frames;
    const std::size_t movieNames = movieNameCount.load(std::memory_order_acquire);
    for (std::size_t index = 1; index < movieNames; ++index) {
        Counter& counter = movieCounters[index];
        Timing movie = TakeRead(counter.name, counter.panel, counter.history, nullptr, clockPerMs);
        if (movie.name == kHudFileName)
            timings.hud = std::move(movie);
        else if (movie.averageMs > timings.menu.averageMs)
            timings.menu = std::move(movie);
    }
    const std::size_t plugins = pluginCount.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < plugins; ++index) {
        Counter& counter = pluginCounters[index];
        Timing plugin = TakeRead(counter.name, counter.panel, counter.history, &readFrames, clockPerMs);
        if (plugin.averageMs > 0.0)
            timings.plugins.push_back(std::move(plugin));
    }
    std::ranges::sort(timings.plugins, std::ranges::greater{}, &Timing::averageMs);
    timings.allPlugins =
        TakeRead({}, panelWindow.allPlugins, allPluginsHistory, &readFrames, clockPerMs);
    nextRead = (nextRead + 1) % kAverageReads;
    panelWindow = {clock, now};
    return timings;
}

void ResetTimings() noexcept {
    for (Counter& counter : movieCounters)
        counter.history = {};
    for (Counter& counter : pluginCounters)
        counter.history = {};
    allPluginsHistory = {};
    readFrames = {};
}

}  // namespace sf::timing
