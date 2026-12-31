#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sf::events {

// Tells whether the JSON of Game.GetEffects says something new. Time passing doesn't count.
class EffectChanges final {
public:
    [[nodiscard]] bool Update(std::string_view json, std::uint64_t nowMs) {
        std::string text;
        std::vector<float> remaining;
        text.reserve(json.size());
        // A quote inside a text is escaped, so this is only found as a member.
        constexpr std::string_view kElapsed = R"(,"elapsed":)";
        constexpr std::string_view kRemaining = R"(,"remaining":)";
        for (std::size_t found; (found = json.find(kElapsed)) != std::string_view::npos;) {
            text += json.substr(0, found);
            json.remove_prefix(found + kElapsed.size());
            json.remove_prefix((std::min)(json.find_first_of(",}"), json.size()));
            float value{};
            if (json.starts_with(kRemaining)) {
                json.remove_prefix(kRemaining.size());
                (void)std::from_chars(json.data(), json.data() + json.size(), value);
                json.remove_prefix((std::min)(json.find_first_of(",}"), json.size()));
            }
            remaining.push_back(value);
        }
        text += json;

        const float passed = static_cast<float>(nowMs - readAt_) / 1000.0F;
        bool isNew = !hasRead_ || text != text_ || remaining.size() != remaining_.size();
        for (std::size_t index = 0; !isNew && index < remaining.size(); ++index) {
            // Taken again, or the game stopped its time.
            isNew = std::fabs(remaining_[index] - passed - remaining[index]) > kToleranceSeconds;
        }
        if (isNew) {
            hasRead_ = true;
            text_ = std::move(text);
            remaining_ = std::move(remaining);
            readAt_ = nowMs;
        }
        return isNew;
    }

private:
    static constexpr float kToleranceSeconds = 2.0F;

    bool hasRead_{};
    std::string text_;
    std::vector<float> remaining_;
    std::uint64_t readAt_{};
};

}
