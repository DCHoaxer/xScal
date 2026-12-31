#pragma once

#include <cstdint>

namespace sf {

struct MovieRootContext;

namespace modules {

// One instance belongs to each cached MovieRoot on the calling thread.
class CoreModule final {
public:
    void Update(const MovieRootContext& context) noexcept;

private:
    [[nodiscard]] static bool AddVersionText(
        const MovieRootContext& context) noexcept;

    std::uint8_t versionTextAttempts_{};
    // Set once the text was added, or the movie turned out to be another menu.
    bool versionTextDone_{};
};

}  // namespace modules
}  // namespace sf
