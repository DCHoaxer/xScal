#pragma once

#include <cstdint>
#include <mutex>

namespace sf::datamanager {

// Counts how often a value was different from the last one. Never 0.
class ChangeCounter final {
public:
    [[nodiscard]] std::uint32_t Update(std::uint64_t value) noexcept {
        const std::scoped_lock lock{mutex_};
        if (value != value_) {
            value_ = value;
            number_ = number_ + 1 != 0 ? number_ + 1 : 1;
        }
        return number_;
    }
    [[nodiscard]] std::uint32_t Number() noexcept {
        const std::scoped_lock lock{mutex_};
        return number_;
    }

private:
    std::mutex mutex_;
    std::uint64_t value_{};
    std::uint32_t number_{1};
};

inline constexpr std::uint64_t kHashStart = 14695981039346656037ULL;

// One FNV-1a step with 8 bytes at a time.
[[nodiscard]] constexpr std::uint64_t AddToHash(std::uint64_t hash, std::uint64_t value) noexcept {
    hash = (hash ^ value) * 1099511628211ULL;
    return hash ^ (hash >> 32);
}

}
