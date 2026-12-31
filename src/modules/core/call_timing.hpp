#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sf::timing {

struct Counter;

[[nodiscard]] std::string_view CallerName() noexcept;

// timers started inside this one are not counted
class CallTimer final {
public:
    explicit CallTimer(Counter* counter) noexcept;
    ~CallTimer();
    CallTimer(const CallTimer&) = delete;
    CallTimer& operator=(const CallTimer&) = delete;

private:
    friend std::string_view CallerName() noexcept;

    Counter* counter_;
    CallTimer* outer_{};
    std::uint64_t start_{};
    std::uint64_t nested_{};
};

void AddPlugin(const void* image, std::size_t imageSize, const char* name) noexcept;
[[nodiscard]] Counter* FindPlugin(const void* function) noexcept;

[[nodiscard]] Counter* FindMovie(void* movieRoot) noexcept;
[[nodiscard]] bool IsMovieUnnamed(void* movieRoot) noexcept;
void NameMovie(void* movieRoot, std::string_view fileName) noexcept;
// I see dead movies, the game reuses their addresses
void ForgetMovie(void* movieRoot) noexcept;

// 5 seconds at two reads per second
inline constexpr std::size_t kAverageReads = 10;

struct Timing final {
    std::string name;
    double currentMs{};
    double averageMs{};
    double worstMs{};
};

struct Timings final {
    Timing hud;
    Timing menu;
    Timing allPlugins;
    std::vector<Timing> plugins;
};

void SetTimingLog(bool on) noexcept;

void EndFrame() noexcept;
[[nodiscard]] Timings ReadTimings();
void ResetTimings() noexcept;

}  // namespace sf::timing
