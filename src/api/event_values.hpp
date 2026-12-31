#pragma once

#include "scaleform/abi.hpp"
#include "xscal/plugin_api.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sf {
struct MovieRootContext;
class ScaleformValueWriter;
}

namespace sf::events {

inline constexpr std::size_t kMaximumTextLength = 4 * 1024;
inline constexpr std::size_t kMaximumTotalText = 64 * 1024;
inline constexpr std::size_t kMaximumValues = 1024;
inline constexpr std::size_t kMaximumDepth = 16;

// Copy of an ActionScript value that any movie can build again.
class EventValue final {
public:
    // Functions, display objects and class members inside an object are left
    // out. False when the value is one of those itself or over a limit above.
    [[nodiscard]] bool Copy(const MovieRootContext& context, const ScaleformValue& source) noexcept;
    [[nodiscard]] bool ReadPluginValue(const XScalScaleformValue& source) noexcept;
    [[nodiscard]] bool ReadJson(std::string_view text) noexcept;

    // A text value points into this object.
    [[nodiscard]] bool Build(const MovieRootContext& context, ScaleformValue& out) const noexcept;
    // Objects and arrays are written to json, isJson is true then.
    [[nodiscard]] bool WritePluginValue(
        XScalScaleformValue& out,
        std::string& json,
        bool& isJson) const noexcept;

private:
    friend class EventValueReader;

    // An object or array is followed by its children.
    struct Node final {
        std::uint8_t type{};
        std::uint32_t name{};
        std::uint32_t text{};
        std::uint32_t textLength{};
        std::uint32_t childCount{};
        double number{};
    };

    [[nodiscard]] bool BuildNode(
        ScaleformValueWriter& writer,
        std::size_t& index,
        ScaleformValue& out) const noexcept;
    void WriteJson(std::size_t& index, std::string& json) const;

    std::vector<Node> nodes_;
    // Names and texts, each with a zero at the end.
    std::string text_;
};

}  // namespace sf::events
