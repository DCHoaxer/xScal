#include "api/scaleform_payload.hpp"

#include "hook/movie_root_hook.hpp"
#include "scaleform/native_handler.hpp"
#include "scaleform/scaleform_layout.hpp"
#include "scaleform/value.hpp"

#include <cstring>

namespace sf {
namespace {

constexpr std::size_t kMaximumPayloadTextBytes = 8'192;

struct MemberRead final {
    const ScaleformValue* object{};
    const char* name{};
    std::string* text{};
    PayloadMemberStatus status{PayloadMemberStatus::Missing};
};

[[nodiscard]] bool ReadMemberText(
    const ScaleformValue& value,
    std::string& output) noexcept {
    std::string_view text;
    if (!TryDecodeScaleformValueString(
            value, text, kMaximumPayloadTextBytes + 1)) {
        return false;
    }
    try {
        output.assign(text);
        return true;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool VisitMember(
    const MovieRootContext& context,
    void* userData) noexcept {
    auto& read = *static_cast<MemberRead*>(userData);
    ScaleformValue value{};
    if (!GetScaleformMember(
            context,
            const_cast<ScaleformValue&>(*read.object),
            read.name,
            value)) {
        return false;
    }
    ScopedScaleformValue release{context, value};
    read.status = ReadMemberText(value, *read.text)
        ? PayloadMemberStatus::Found
        : PayloadMemberStatus::WrongType;
    return true;
}

// GetMember needs a NUL-terminated name
[[nodiscard]] PayloadMemberStatus ReadObjectMember(
    const ScaleformCall& call,
    const ScaleformValue& object,
    std::string_view name,
    std::string& text) noexcept {
    if (name.empty() || name.find('\0') != std::string_view::npos) {
        return PayloadMemberStatus::Missing;
    }
    std::string memberName;
    try {
        memberName.assign(name);
    } catch (...) {
        return PayloadMemberStatus::WrongType;
    }
    MemberRead read{&object, memberName.c_str(), &text};
    // call.movie is not a MovieRoot, that only worked in a HUD with its own __SFCodeObj
    // (void)VisitTrackedMovieRoots(call.movie, &VisitMember, &read);
    (void)VisitTrackedMovieRoots(call.movieRoot, &VisitMember, &read);
    return read.status;
}

[[nodiscard]] PayloadMemberStatus JsonStatus(
    json::MemberStatus status) noexcept {
    switch (status) {
    case json::MemberStatus::Found:
        return PayloadMemberStatus::Found;
    case json::MemberStatus::WrongType:
        return PayloadMemberStatus::WrongType;
    case json::MemberStatus::Missing:
        return PayloadMemberStatus::Missing;
    }
    return PayloadMemberStatus::Missing;
}

}  // namespace

ScaleformPayload::ScaleformPayload(
    const ScaleformCall& call,
    std::size_t argumentIndex) noexcept
    : call_{&call} {
    if (call.arguments == nullptr || argumentIndex >= call.argumentCount) {
        return;
    }
    std::string_view jsonText;
    if (TryGetScaleformStringArgument(
            call,
            argumentIndex,
            jsonText,
            kMaximumPayloadTextBytes + 1)) {
        if (json::ParseDocument(
                jsonText,
                {json::NumberSyntax::SignedInteger,
                 kMaximumPayloadTextBytes,
                 32,
                 true},
                json_) &&
            json_.Root().GetType() == json::Type::Object) {
            source_ = Source::Json;
        }
        return;
    }
    const auto* arguments = static_cast<const std::byte*>(call.arguments);
    std::memcpy(
        object_.storage,
        arguments + argumentIndex * layout::kFunctionArgumentSize,
        layout::kFunctionArgumentSize);
    if (IsObjectLikeScaleformValue(object_)) {
        source_ = Source::ScaleformObject;
    }
}

bool ScaleformPayload::IsObject() const noexcept {
    return source_ != Source::None;
}

PayloadMemberStatus ScaleformPayload::ReadString(
    std::string_view name,
    std::string& value) const noexcept {
    value.clear();
    if (source_ == Source::Json) {
        std::string_view text;
        const auto status = json_.Root().ReadStringMember(name, text);
        if (status == json::MemberStatus::Found) {
            try {
                value.assign(text);
            } catch (...) {
                return PayloadMemberStatus::WrongType;
            }
        }
        return JsonStatus(status);
    }
    if (source_ != Source::ScaleformObject) {
        return PayloadMemberStatus::Missing;
    }
    return ReadObjectMember(*call_, object_, name, value);
}

}  // namespace sf
