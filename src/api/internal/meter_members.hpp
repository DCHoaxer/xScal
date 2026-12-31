#pragma once

#include "scaleform/value.hpp"

#include <string>
#include <string_view>

namespace sf::meter_members {

[[nodiscard]] inline bool Decode(const ScaleformValue& value, bool& result) noexcept {
    return TryDecodeScaleformValueBoolean(value, result);
}

[[nodiscard]] inline bool Decode(const ScaleformValue& value, double& result) noexcept {
    return TryDecodeScaleformValueNumber(value, result);
}

[[nodiscard]] inline bool Decode(const ScaleformValue& value, std::string& result) {
    std::string_view text;
    if (!TryDecodeScaleformValueString(value, text)) {
        return false;
    }
    result.assign(text);
    return true;
}

// Reads object.name, or object.name.next and so on.
// One GetScaleformVariable takes about 0.5 ms in the game, a member 1 us.
template <class T, class... Names>
[[nodiscard]] bool ReadMember(
    const MovieRootContext& context,
    ScaleformValue& object,
    T& result,
    const char* name,
    Names... next) {
    ScaleformValue member{};
    ScopedScaleformValue release{context, member};
    if (!GetScaleformMember(context, object, name, member)) {
        return false;
    }
    if constexpr (sizeof...(next) == 0) {
        return Decode(member, result);
    } else {
        return IsObjectLikeScaleformValue(member) &&
            ReadMember(context, member, result, next...);
    }
}

}
