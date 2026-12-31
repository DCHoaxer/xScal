#include "api/ui_events.hpp"

#include "api/game_objects.hpp"
#include "common/json.hpp"
#include "hook/movie_root_hook.hpp"
#include "modules/core/address_resolve.hpp"
#include "platform/diagnostics.hpp"
#include "plugins/plugins.hpp"
#include "scaleform/native_handler.hpp"
#include "scaleform/value.hpp"
#include "xscal/address_ids.h"

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace sf {
namespace {

// BGSCodeObj.DispatchEventToGame, 0x11BA740 on Steam 1.7.28.16. Never reads its
// first argument.
using DispatchEventFn = void(__fastcall*)(void* callback, const FunctionParams* params);
DispatchEventFn dispatchEvent{};

[[nodiscard]] bool CallDispatchEvent(const ScaleformValue& event) noexcept {
    FunctionParams params{};
    params.arguments = reinterpret_cast<const std::byte*>(&event);
    params.argumentCount = 1;
    __try {
        dispatchEvent(nullptr, &params);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct EventRequest final {
    std::string_view json;
    UiEventResult result{UiEventResult::Failed};
};

[[nodiscard]] bool SendEvent(const MovieRootContext& context, void* userData) noexcept {
    auto& request = *static_cast<EventRequest*>(userData);
    ScaleformValue event{};
    if (!BuildGameObject(context, request.json, event)) {
        return false;
    }
    if (CallDispatchEvent(event)) {
        request.result = UiEventResult::Sent;
    }
    ReleaseValue(context, event);
    return true;
}

void BeginEvent(std::string_view type, std::string_view parameter, std::string& json) {
    json = R"json({"type":")json";
    json.append(type).append(R"json(","params":{")json");
    json.append(parameter).append(R"json(":)json");
}

}  // namespace

bool BuildNumberEventJson(
    std::string_view type,
    std::string_view parameter,
    std::uint32_t number,
    std::string& json) noexcept {
    try {
        BeginEvent(type, parameter, json);
        json.append(std::to_string(number)).append("}}");
        return true;
    } catch (...) {
        return false;
    }
}

bool BuildTextEventJson(
    std::string_view type,
    std::string_view parameter,
    std::string_view text,
    std::string& json) noexcept {
    try {
        BeginEvent(type, parameter, json);
        sf::json::AppendString(text, json);
        json.append("}}");
        return true;
    } catch (...) {
        return false;
    }
}

bool BuildLeaveTeamEventJson(std::uint64_t accountId, std::string& json) noexcept {
    // 8 is "leave team" in the game's player menu.
    char text[160]{};
    (void)std::snprintf(text, sizeof(text),
        R"json({"type":"UserContextMenu::MenuOptionSelected","params":{"selectionID":8,"playerID":{"hi":%u,"lo":%u}}})json",
        static_cast<unsigned>(accountId >> 32),
        static_cast<unsigned>(accountId & 0xFFFFFFFFU));
    try {
        json = text;
        return true;
    } catch (...) {
        return false;
    }
}

void InstallUiEvents() noexcept {
    const XScalAddressLibraryV1* const library = plugins::AddressLibrary();
    std::uintptr_t dispatch{};
    if (library == nullptr ||
        !modules::ResolveAddressValue(*library, XSCAL_ADDRESS_UI_DISPATCH_EVENT_TO_GAME, dispatch)) {
        DiagnosticLog("xScal UI events: no Address Library record for this game build");
        return;
    }
    dispatchEvent = reinterpret_cast<DispatchEventFn>(dispatch);
}

UiEventResult SendUiEvent(void* movie, std::string_view json) noexcept {
    if (dispatchEvent == nullptr) {
        return UiEventResult::Unavailable;
    }
    EventRequest request{json};
    (void)VisitMovieRoot(movie, &SendEvent, &request);
    return request.result;
}

}  // namespace sf
