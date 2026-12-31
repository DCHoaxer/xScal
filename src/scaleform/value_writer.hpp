#pragma once

#include "scaleform/scaleform_layout.hpp"
#include "scaleform/value.hpp"

#include <charconv>
#include <cstdint>

namespace sf {

// Decimal text of an index, used as a member name on arrays and on the holder.
struct IndexName final {
    char text[12]{};

    explicit IndexName(std::uint32_t index) noexcept {
        const auto result = std::to_chars(text, text + sizeof(text) - 1, index);
        *result.ptr = '\0';
    }
};

class ScaleformValueWriter final {
public:
    using Value = ScaleformValue;

    explicit ScaleformValueWriter(const MovieRootContext& context) noexcept
        : context_{context} {}

    bool Null(Value& value) noexcept {
        InitializeScaleformValue(value, layout::kNullType, std::uint64_t{});
        return true;
    }

    bool Boolean(Value& value, bool boolean) noexcept {
        InitializeScaleformBoolean(value, boolean);
        return true;
    }

    bool Int(Value& value, std::int32_t integer) noexcept {
        InitializeScaleformValue(value, layout::kIntType, integer);
        return true;
    }

    bool Number(Value& value, double number) noexcept {
        InitializeScaleformValue(value, layout::kNumberType, number);
        return true;
    }

    // SetMember copies the text into the movie, so the borrowed pointer only
    // has to outlive the SetMember call.
    bool String(Value& value, const char* text) noexcept {
        InitializeBorrowedScaleformString(value, text);
        return true;
    }

    bool Object(Value& value) noexcept {
        return CreateUnnamedScaleformObject(context_, value);
    }

    bool Array(Value& value) noexcept {
        return CreateScaleformObject(context_, "Array", nullptr, 0, value);
    }

    bool SetMember(Value& object, const char* name, Value& member) noexcept {
        return SetScaleformMember(context_, object, name, member);
    }

    // ActionScript arrays take numeric member names as indexes.
    bool SetElement(Value& array, std::uint32_t index, Value& element) noexcept {
        return SetScaleformMember(context_, array, IndexName{index}.text, element);
    }

    bool GetMember(Value& container, const char* name, Value& child) noexcept {
        if (GetScaleformMember(context_, container, name, child) &&
            IsObjectLikeScaleformValue(child)) {
            return true;
        }
        Release(child);
        return false;
    }

    void Move(Value& to, Value& from) noexcept {
        to = from;
        // Owned values are list nodes.
        if ((InspectScaleformValue(to).rawType & layout::kOwnedValueFlag) != 0) {
            RelinkMovedScaleformValue(to);
        }
        from = {};
    }

    void Release(Value& value) noexcept {
        ReleaseValue(context_, value);
        value = {};
    }

private:
    const MovieRootContext& context_;
};

}  // namespace sf
