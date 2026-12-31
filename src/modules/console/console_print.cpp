#include "modules/console/console_print.hpp"

#include "api/scaleform_movie_interface.hpp"
#include "common/json.hpp"
#include "scaleform/native_handler.hpp"
#include "scaleform/scaleform_layout.hpp"
#include "scaleform/value.hpp"
#include "scaleform/value_writer.hpp"

#include <Windows.h>

#include <algorithm>
#include <charconv>

namespace sf::console {
namespace {

[[nodiscard]] std::size_t SkipValue(std::string_view json, std::size_t offset) noexcept {
    std::size_t depth = 0;
    bool inText = false;
    for (; offset < json.size(); ++offset) {
        const char c = json[offset];
        if (inText) {
            if (c == '\\') {
                ++offset;
            } else if (c == '"') {
                inText = false;
                if (depth == 0)
                    return offset + 1;
            }
        } else if (c == '"') {
            inText = true;
        } else if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            if (depth == 0)
                return offset;
            if (--depth == 0)
                return offset + 1;
        } else if (depth == 0 && (c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n')) {
            return offset;
        }
    }
    return json.size();
}

[[nodiscard]] std::size_t SkipSpace(std::string_view json, std::size_t offset) noexcept {
    const std::size_t found = json.find_first_not_of(" \t\r\n", offset);
    return found == std::string_view::npos ? json.size() : found;
}

[[nodiscard]] std::string_view FindChild(std::string_view json, std::string_view key) noexcept {
    const std::size_t start = SkipSpace(json, 0);
    if (start == json.size() || (json[start] != '{' && json[start] != '['))
        return {};
    const bool isObject = json[start] == '{';
    std::size_t wanted = 0;
    if (!isObject) {
        const auto parsed = std::from_chars(key.data(), key.data() + key.size(), wanted);
        if (parsed.ec != std::errc{} || parsed.ptr != key.data() + key.size())
            return {};
    }
    std::size_t offset = SkipSpace(json, start + 1);
    for (std::size_t index = 0; offset < json.size() && json[offset] != '}' && json[offset] != ']'; ++index) {
        std::string_view name;
        if (isObject) {
            const std::size_t end = SkipValue(json, offset);
            if (end < offset + 2)
                return {};
            name = json.substr(offset + 1, end - offset - 2);
            offset = SkipSpace(json, SkipSpace(json, end) + 1);
        }
        const std::size_t end = SkipValue(json, offset);
        if (isObject ? name == key : index == wanted)
            return json.substr(offset, end - offset);
        offset = SkipSpace(json, end);
        if (offset < json.size() && json[offset] == ',')
            offset = SkipSpace(json, offset + 1);
    }
    return {};
}

// no destructors in here, __try doesn't allow them
[[nodiscard]] bool VisitMembers(
    ScaleformVisitMembersRoutine visitMembers,
    void* objectInterface,
    void* data,
    ScaleformMemberVisitor* visitor) noexcept {
    __try {
        visitMembers(objectInterface, data, visitor);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
            ? EXCEPTION_EXECUTE_HANDLER
            : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

class ValueWriter final {
public:
    ValueWriter(const MovieRootContext& context, std::string& json) noexcept
        : context_{context}, json_{json} {}

    void Add(const ScaleformValue& value, std::size_t depth) {
        ++count_;
        const auto type = static_cast<std::uint8_t>(InspectScaleformValue(value).rawType & layout::kTypeMask);
        switch (type) {
            case 0:
                json_ += "\"undefined\"";
                return;
            case layout::kNullType:
                json_ += "null";
                return;
            case layout::kBooleanType: {
                bool boolean = false;
                (void)TryDecodeScaleformValueBoolean(value, boolean);
                json_ += boolean ? "true" : "false";
                return;
            }
            case layout::kIntType:
            case layout::kUIntType:
            case layout::kNumberType:
                AddNumber(value);
                return;
            case layout::kStringType: {
                std::string_view text;
                (void)TryDecodeScaleformValueString(value, text);
                json::AppendString(text, json_);
                return;
            }
            case layout::kObjectType:
                AddObject(value, depth);
                return;
            case layout::kArrayType:
                AddArray(value, depth);
                return;
            case layout::kDisplayObjectType:
                json_ += "\"[display object]\"";
                return;
            case layout::kClosureType:
                json_ += "\"[function]\"";
                return;
            default:
                json_ += "\"[unknown]\"";
        }
    }

private:
    class MemberWriter final : public ScaleformMemberVisitor {
    public:
        MemberWriter(ValueWriter& writer, std::size_t depth) noexcept : writer_{writer}, depth_{depth} {}

        bool IncludesClassMembers() const noexcept override { return false; }

        void Visit(const char* name, const std::byte* value) noexcept override {
            if (failed_ || name == nullptr || value == nullptr || writer_.count_ >= kMaximumValues)
                return;
            try {
                if (!isFirst_)
                    writer_.json_ += ',';
                isFirst_ = false;
                json::AppendString(name, writer_.json_);
                writer_.json_ += ':';
                writer_.Add(movieapi::BorrowArgument(value), depth_);
            } catch (...) {
                failed_ = true;
            }
        }

    private:
        ValueWriter& writer_;
        std::size_t depth_{};
        bool isFirst_{true};
        bool failed_{};
    };

    void AddNumber(const ScaleformValue& value) {
        double number = 0.0;
        if (!TryDecodeScaleformValueNumber(value, number)) {
            json_ += "\"NaN\"";
            return;
        }
        // std::to_chars for double would add its tables to the DLL
        constexpr double kLargestWhole = 9007199254740992.0;
        if (number >= -kLargestWhole && number <= kLargestWhole &&
            number == static_cast<double>(static_cast<std::int64_t>(number)))
            json_ += std::to_string(static_cast<std::int64_t>(number));
        else
            (void)json::AppendDouble(number, json_);
    }

    void AddObject(const ScaleformValue& value, std::size_t depth) {
        const auto info = InspectScaleformValue(value);
        if (depth >= kMaximumDepth || context_.api.visitMembers == nullptr ||
            info.objectInterface == nullptr || info.data == nullptr) {
            json_ += "\"[object]\"";
            return;
        }
        const std::size_t start = json_.size();
        json_ += '{';
        MemberWriter members{*this, depth + 1};
        if (!VisitMembers(context_.api.visitMembers, info.objectInterface, info.data, &members)) {
            json_.resize(start);
            json_ += "\"[unreadable object]\"";
            return;
        }
        json_ += '}';
    }

    void AddArray(const ScaleformValue& value, std::size_t depth) {
        ScaleformValue array = value;
        ScaleformValue lengthValue{};
        ScopedScaleformValue releaseLength{context_, lengthValue};
        double length = 0.0;
        if (depth >= kMaximumDepth || !GetScaleformMember(context_, array, "length", lengthValue) ||
            !TryDecodeScaleformValueNumber(lengthValue, length) || length < 0.0) {
            json_ += "\"[array]\"";
            return;
        }
        json_ += '[';
        for (std::uint32_t index = 0; index < length && count_ < kMaximumValues; ++index) {
            if (index != 0)
                json_ += ',';
            ScaleformValue item{};
            ScopedScaleformValue release{context_, item};
            (void)GetScaleformMember(context_, array, IndexName{index}.text, item);
            Add(item, depth + 1);
        }
        json_ += ']';
    }

    const MovieRootContext& context_;
    std::string& json_;
    std::size_t count_{};
};

}  // namespace

void Append(std::string& text, std::initializer_list<std::string_view> parts) {
    for (const std::string_view part : parts)
        text += part;
}

std::string IndentJson(std::string_view json) {
    std::string out;
    out.reserve(json.size() * 2);
    std::size_t depth = 0;
    const auto newLine = [&] {
        out += '\n';
        out.append(depth * 2, ' ');
    };
    for (std::size_t offset = SkipSpace(json, 0); offset < json.size(); offset = SkipSpace(json, offset)) {
        const char c = json[offset];
        if (c == '{' || c == '[') {
            const std::size_t next = SkipSpace(json, offset + 1);
            out += c;
            if (next < json.size() && (json[next] == '}' || json[next] == ']')) {
                out += json[next];
                offset = next + 1;
                continue;
            }
            ++depth;
            newLine();
            ++offset;
        } else if (c == '}' || c == ']') {
            if (depth != 0)
                --depth;
            newLine();
            out += c;
            ++offset;
        } else if (c == ',') {
            out += c;
            newLine();
            ++offset;
        } else if (c == ':') {
            out += ": ";
            ++offset;
        } else if (c == '"') {
            const std::size_t end = SkipValue(json, offset);
            out.append(json.substr(offset, end - offset));
            offset = end;
        } else {
            const std::size_t end = (std::min)(json.find_first_of(",]} \t\r\n", offset), json.size());
            out.append(json.substr(offset, end - offset));
            offset = end;
        }
    }
    return out;
}

std::string_view FindJsonField(std::string_view json, std::string_view path) {
    while (!path.empty()) {
        const std::size_t dot = path.find('.');
        json = FindChild(json, path.substr(0, dot));
        if (json.empty() || dot == std::string_view::npos)
            return json;
        path.remove_prefix(dot + 1);
    }
    return {};
}

bool IsJson(std::string_view text) noexcept {
    constexpr std::size_t kMaximumBytes = 32 * 1024 * 1024;
    json::Document document;
    return json::ParseDocument(
        text, {json::NumberSyntax::Any, kMaximumBytes, json::kMaximumParserDepth, false}, document);
}

void AppendValue(const MovieRootContext& context, const XScalMovieValue& value, std::string& json) {
    ValueWriter writer{context, json};
    writer.Add(movieapi::BorrowArgument(reinterpret_cast<const std::byte*>(&value)), 0);
}

}  // namespace sf::console
