#include "api/event_values.hpp"

#include "common/json.hpp"
#include "platform/diagnostics.hpp"
#include "scaleform/native_handler.hpp"
#include "scaleform/scaleform_layout.hpp"
#include "scaleform/value.hpp"
#include "scaleform/value_writer.hpp"

#include <Windows.h>

#include <atomic>
#include <cstring>
#include <limits>

namespace sf::events {
namespace {

[[nodiscard]] std::uint8_t TypeOf(const ScaleformValue& value) noexcept {
    return static_cast<std::uint8_t>(InspectScaleformValue(value).rawType & layout::kTypeMask);
}

// The game never calls this function itself.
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

}  // namespace

// Appends values to an EventValue. Its functions can throw std::bad_alloc.
class EventValueReader final {
public:
    enum class Status { Added, LeftOut, Failed };

    explicit EventValueReader(EventValue& target) noexcept : target_{target} {
        target_.nodes_.clear();
        target_.text_.clear();
    }

    [[nodiscard]] Status AddScaleformValue(
        const MovieRootContext& context,
        const ScaleformValue& source,
        std::string_view name,
        std::size_t depth) {
        const std::uint8_t type = TypeOf(source);
        switch (type) {
            case 0:
            case layout::kNullType:
                return Add(type, name) ? Status::Added : Status::Failed;
            case layout::kBooleanType:
            case layout::kIntType:
            case layout::kUIntType:
            case layout::kNumberType: {
                double number = 0.0;
                // False for NaN and infinity, but number is set.
                (void)TryDecodeScaleformValueNumber(source, number);
                return AddNumber(type, name, number) ? Status::Added : Status::Failed;
            }
            case layout::kStringType: {
                std::string_view text;
                return TryDecodeScaleformValueString(source, text) && AddText(name, text)
                    ? Status::Added : Status::Failed;
            }
            case layout::kObjectType:
                return AddObject(context, source, name, depth) ? Status::Added : Status::Failed;
            case layout::kArrayType:
                return AddArray(context, source, name, depth) ? Status::Added : Status::Failed;
            default:
                return Status::LeftOut;
        }
    }

    [[nodiscard]] bool AddJson(const json::Value& source, std::string_view name) {
        double number = 0.0;
        switch (source.GetType()) {
            case json::Type::Null:
                return Add(layout::kNullType, name);
            case json::Type::Boolean: {
                bool boolean = false;
                return source.ReadBoolean(boolean) &&
                    AddNumber(layout::kBooleanType, name, boolean ? 1.0 : 0.0);
            }
            case json::Type::Integer:
            case json::Type::Real: {
                if (!source.ReadNumber(number)) {
                    return false;
                }
                const bool isInt = source.GetType() == json::Type::Integer &&
                    number >= (std::numeric_limits<std::int32_t>::min)() &&
                    number <= (std::numeric_limits<std::int32_t>::max)();
                return AddNumber(isInt ? layout::kIntType : layout::kNumberType, name, number);
            }
            case json::Type::String: {
                std::string_view text;
                return source.ReadString(text) && AddText(name, text);
            }
            case json::Type::Object: {
                const std::size_t index = target_.nodes_.size();
                if (!Add(layout::kObjectType, name)) {
                    return false;
                }
                auto members = source.Members();
                std::string_view memberName;
                json::Value member;
                while (members.Next(memberName, member)) {
                    if (!AddJson(member, memberName)) {
                        return false;
                    }
                    ++target_.nodes_[index].childCount;
                }
                return true;
            }
            case json::Type::Array: {
                const std::size_t index = target_.nodes_.size();
                if (!Add(layout::kArrayType, name)) {
                    return false;
                }
                auto items = source.Items();
                json::Value item;
                while (items.Next(item)) {
                    if (!AddJson(item, {})) {
                        return false;
                    }
                    ++target_.nodes_[index].childCount;
                }
                return true;
            }
            default:
                return false;
        }
    }

    [[nodiscard]] bool Add(std::uint8_t type, std::string_view name) {
        std::uint32_t nameOffset = 0;
        if (target_.nodes_.size() == kMaximumValues || !Store(name, nameOffset)) {
            return false;
        }
        target_.nodes_.push_back({.type = type, .name = nameOffset});
        return true;
    }

    [[nodiscard]] bool AddNumber(std::uint8_t type, std::string_view name, double number) {
        if (!Add(type, name)) {
            return false;
        }
        target_.nodes_.back().number = number;
        return true;
    }

    [[nodiscard]] bool AddText(std::string_view name, std::string_view text) {
        std::uint32_t offset = 0;
        // The game's strings end at the first zero.
        if (text.find('\0') != std::string_view::npos ||
            !Add(layout::kStringType, name) || !Store(text, offset)) {
            return false;
        }
        target_.nodes_.back().text = offset;
        target_.nodes_.back().textLength = static_cast<std::uint32_t>(text.size());
        return true;
    }

private:
    class MemberReader final : public ScaleformMemberVisitor {
    public:
        MemberReader(EventValueReader& reader, const MovieRootContext& context,
            std::size_t object, std::size_t depth) noexcept
            : reader_{reader}, context_{context}, object_{object}, depth_{depth} {}

        bool IncludesClassMembers() const noexcept override { return false; }

        void Visit(const char* name, const std::byte* value) noexcept override {
            if (hasFailed_ || name == nullptr || value == nullptr) {
                return;
            }
            ScaleformValue member{};
            std::memcpy(member.storage, value, layout::kValueArrayStride);
            try {
                const Status status = reader_.AddScaleformValue(context_, member, name, depth_);
                hasFailed_ = status == Status::Failed;
                if (status == Status::Added) {
                    ++reader_.target_.nodes_[object_].childCount;
                }
            } catch (...) {
                hasFailed_ = true;
            }
        }

        [[nodiscard]] bool HasFailed() const noexcept { return hasFailed_; }

    private:
        EventValueReader& reader_;
        const MovieRootContext& context_;
        std::size_t object_{};
        std::size_t depth_{};
        bool hasFailed_{};
    };

    [[nodiscard]] bool AddObject(
        const MovieRootContext& context,
        const ScaleformValue& source,
        std::string_view name,
        std::size_t depth) {
        const auto info = InspectScaleformValue(source);
        const std::size_t index = target_.nodes_.size();
        // An object that contains itself stops at the depth limit.
        if (context.api.visitMembers == nullptr || info.objectInterface == nullptr ||
            info.data == nullptr || depth == kMaximumDepth || !Add(layout::kObjectType, name)) {
            return false;
        }
        MemberReader members{*this, context, index, depth + 1};
        if (!VisitMembers(context.api.visitMembers, info.objectInterface, info.data, &members)) {
            static std::atomic<bool> isLogged{};
            if (!isLogged.exchange(true)) {
                DiagnosticLogFormat("xScal events: reading the members of an object crashed");
            }
            return false;
        }
        return !members.HasFailed();
    }

    [[nodiscard]] bool AddArray(
        const MovieRootContext& context,
        const ScaleformValue& source,
        std::string_view name,
        std::size_t depth) {
        // Not owned, so the copy needs no release.
        ScaleformValue array = source;
        ScaleformValue lengthValue{};
        ScopedScaleformValue releaseLength{context, lengthValue};
        double length = 0.0;
        const std::size_t index = target_.nodes_.size();
        if (depth == kMaximumDepth || !GetScaleformMember(context, array, "length", lengthValue) ||
            !TryDecodeScaleformValueNumber(lengthValue, length) ||
            length < 0.0 || length > static_cast<double>(kMaximumValues) ||
            !Add(layout::kArrayType, name)) {
            return false;
        }
        const auto count = static_cast<std::uint32_t>(length);
        for (std::uint32_t item = 0; item < count; ++item) {
            ScaleformValue value{};
            ScopedScaleformValue release{context, value};
            // Empty places stay undefined.
            (void)GetScaleformMember(context, array, IndexName{item}.text, value);
            const Status status = AddScaleformValue(context, value, {}, depth + 1);
            if (status == Status::Failed ||
                (status == Status::LeftOut && !Add(layout::kNullType, {}))) {
                return false;
            }
        }
        target_.nodes_[index].childCount = count;
        return true;
    }

    [[nodiscard]] bool Store(std::string_view text, std::uint32_t& offset) {
        if (text.size() > kMaximumTextLength ||
            target_.text_.size() + text.size() + 1 > kMaximumTotalText) {
            return false;
        }
        offset = static_cast<std::uint32_t>(target_.text_.size());
        target_.text_.append(text);
        target_.text_.push_back('\0');
        return true;
    }

    EventValue& target_;
};

bool EventValue::Copy(const MovieRootContext& context, const ScaleformValue& source) noexcept {
    try {
        EventValueReader reader{*this};
        return reader.AddScaleformValue(context, source, {}, 0) == EventValueReader::Status::Added;
    } catch (...) {
        return false;
    }
}

bool EventValue::ReadPluginValue(const XScalScaleformValue& source) noexcept {
    try {
        EventValueReader reader{*this};
        switch (source.type) {
            case XSCAL_SCALEFORM_VALUE_UNDEFINED:
                return reader.Add(0, {});
            case XSCAL_SCALEFORM_VALUE_BOOLEAN:
                return reader.AddNumber(layout::kBooleanType, {}, source.value.booleanValue != 0 ? 1.0 : 0.0);
            case XSCAL_SCALEFORM_VALUE_INT32:
                return reader.AddNumber(layout::kIntType, {}, source.value.int32Value);
            case XSCAL_SCALEFORM_VALUE_UINT32:
                return reader.AddNumber(layout::kUIntType, {}, source.value.uint32Value);
            case XSCAL_SCALEFORM_VALUE_NUMBER:
                return reader.AddNumber(layout::kNumberType, {}, source.value.numberValue);
            case XSCAL_SCALEFORM_VALUE_STRING: {
                if (source.value.stringValue == nullptr) {
                    return source.stringLength == 0 && reader.AddText({}, {});
                }
                const std::string_view text{source.value.stringValue, source.stringLength};
                return text.size() <= kMaximumTextLength && json::IsValidUtf8(text) &&
                    reader.AddText({}, text);
            }
            default:
                return false;
        }
    } catch (...) {
        return false;
    }
}

bool EventValue::ReadJson(std::string_view text) noexcept {
    json::Document document;
    if (!json::ParseDocument(
            text, {json::NumberSyntax::Any, 4 * kMaximumTotalText, kMaximumDepth, false}, document)) {
        return false;
    }
    try {
        EventValueReader reader{*this};
        return reader.AddJson(document.Root(), {});
    } catch (...) {
        return false;
    }
}

bool EventValue::Build(const MovieRootContext& context, ScaleformValue& out) const noexcept {
    ScaleformValueWriter writer{context};
    std::size_t index = 0;
    return BuildNode(writer, index, out);
}

bool EventValue::BuildNode(
    ScaleformValueWriter& writer,
    std::size_t& index,
    ScaleformValue& out) const noexcept {
    out = {};
    if (index >= nodes_.size()) {
        return false;
    }
    const Node& node = nodes_[index++];
    switch (node.type) {
        case 0:
            return true;
        case layout::kNullType:
            return writer.Null(out);
        case layout::kBooleanType:
            return writer.Boolean(out, node.number != 0.0);
        case layout::kIntType:
            return writer.Int(out, static_cast<std::int32_t>(node.number));
        case layout::kUIntType:
        case layout::kNumberType:
            return writer.Number(out, node.number);
        case layout::kStringType:
            return writer.String(out, text_.c_str() + node.text);
        default:
            break;
    }
    const bool isArray = node.type == layout::kArrayType;
    if (!(isArray ? writer.Array(out) : writer.Object(out))) {
        return false;
    }
    for (std::uint32_t child = 0; child < node.childCount; ++child) {
        const char* const name = index < nodes_.size() ? text_.c_str() + nodes_[index].name : "";
        ScaleformValue value{};
        const bool isAdded = BuildNode(writer, index, value) &&
            (isArray ? writer.SetElement(out, child, value) : writer.SetMember(out, name, value));
        writer.Release(value);
        if (!isAdded) {
            writer.Release(out);
            return false;
        }
    }
    return true;
}

bool EventValue::WritePluginValue(
    XScalScaleformValue& out,
    std::string& json,
    bool& isJson) const noexcept {
    out = {};
    isJson = false;
    if (nodes_.empty()) {
        return false;
    }
    const Node& root = nodes_.front();
    switch (root.type) {
        case 0:
            return true;
        case layout::kBooleanType:
            out.type = XSCAL_SCALEFORM_VALUE_BOOLEAN;
            out.value.booleanValue = root.number != 0.0 ? 1 : 0;
            return true;
        case layout::kIntType:
            out.type = XSCAL_SCALEFORM_VALUE_INT32;
            out.value.int32Value = static_cast<std::int32_t>(root.number);
            return true;
        case layout::kUIntType:
            out.type = XSCAL_SCALEFORM_VALUE_UINT32;
            out.value.uint32Value = static_cast<std::uint32_t>(root.number);
            return true;
        case layout::kNumberType:
            out.type = XSCAL_SCALEFORM_VALUE_NUMBER;
            out.value.numberValue = root.number;
            return true;
        case layout::kStringType:
            out.type = XSCAL_SCALEFORM_VALUE_STRING;
            out.stringLength = root.textLength;
            out.value.stringValue = text_.c_str() + root.text;
            return true;
        default:
            break;
    }
    try {
        json.clear();
        std::size_t index = 0;
        WriteJson(index, json);
    } catch (...) {
        return false;
    }
    isJson = true;
    out.type = XSCAL_SCALEFORM_VALUE_STRING;
    out.stringLength = static_cast<std::uint32_t>(json.size());
    out.value.stringValue = json.c_str();
    return true;
}

void EventValue::WriteJson(std::size_t& index, std::string& json) const {
    const Node& node = nodes_[index++];
    switch (node.type) {
        case layout::kBooleanType:
            json.append(node.number != 0.0 ? "true" : "false");
            return;
        case layout::kIntType:
        case layout::kUIntType:
            json.append(std::to_string(static_cast<std::int64_t>(node.number)));
            return;
        case layout::kNumberType:
            // JSON has no NaN or infinity.
            if (!json::AppendDouble(node.number, json)) {
                json.append("null");
            }
            return;
        case layout::kStringType:
            json::AppendString({text_.data() + node.text, node.textLength}, json);
            return;
        case layout::kObjectType:
        case layout::kArrayType:
            break;
        default:
            json.append("null");
            return;
    }
    const bool isArray = node.type == layout::kArrayType;
    json.push_back(isArray ? '[' : '{');
    for (std::uint32_t child = 0; child < node.childCount; ++child) {
        if (child != 0) {
            json.push_back(',');
        }
        if (!isArray) {
            json::AppendString(text_.c_str() + nodes_[index].name, json);
            json.push_back(':');
        }
        WriteJson(index, json);
    }
    json.push_back(isArray ? ']' : '}');
}

}  // namespace sf::events
