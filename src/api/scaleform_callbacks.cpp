#include "api/scaleform_callbacks.hpp"

#include "api/file_command_service.hpp"
#include "api/game_objects.hpp"
#include "api/internal/enemy_meter_data.hpp"
#include "api/internal/stealth_meter_data.hpp"
#include "api/scaleform_payload.hpp"
#include "api/ui_events.hpp"
#include "common/ascii_case.hpp"
#include "common/json.hpp"
#include "common/log_line.hpp"
#include "config/config.h"
#include "datamanager/pip_boy_providers.hpp"
#include "datamanager/pip_boy_stats_effects_provider.hpp"
#include "datamanager/player_map_position_provider.hpp"
#include "datamanager/server_info.hpp"
#include "datamanager/ui_feeds.hpp"
#include "hook/movie_root_hook.hpp"
#include "input/hotkey_table.hpp"
#include "input/input_state.hpp"
#include "modules/core/call_timing.hpp"
#include "modules/core/music_player.hpp"
#include "modules/core/perk_cards.hpp"
#include "modules/core/world_join.hpp"
#include "platform/diagnostics.hpp"
#include "xscal/plugin_api.h"
#include "plugins/plugins.hpp"
#include "scaleform/calling_swf.hpp"
#include "scaleform/native_handler.hpp"
#include "scaleform/scaleform_layout.hpp"

#include <Xinput.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sf {
namespace {

constexpr std::string_view kNoEnemyTargetPayload =
    R"json({"data": "notarget"})json";
constexpr std::string_view kUnavailableStealthMeterPayload =
    R"json({"data": "unavailable"})json";
constexpr std::string_view kInactiveProviderPayload =
    R"json({"status":"inactive"})json";
constexpr std::string_view kPendingEffectsPayload =
    R"json({"status":"pending","reason":"snapshot"})json";
constexpr std::string_view kPendingTimeDataPayload =
    R"json({"status":"pending","reason":"time_data"})json";
constexpr std::string_view kPendingPlayerMapPositionPayload =
    R"json({"status":"pending","reason":"player_map_position"})json";
constexpr std::string_view kPendingCameraPayload =
    R"json({"status":"pending","reason":"camera"})json";
constexpr std::string_view kPendingPipBoySpecialPayload =
    R"json({"status":"pending","reason":"special"})json";
constexpr std::string_view kPendingPipBoyStatusPayload =
    R"json({"status":"pending","reason":"status"})json";
constexpr std::string_view kPendingPipBoyPlayerInfoPayload =
    R"json({"status":"pending","reason":"player_info"})json";
constexpr std::string_view kPendingPipBoyPerksPayload =
    R"json({"status":"pending","reason":"perks"})json";
constexpr std::string_view kPendingPipBoyQuestsPayload =
    R"json({"status":"pending","reason":"quests"})json";
constexpr std::string_view kPendingPipBoyInventoryPayload =
    R"json({"status":"pending","reason":"inventory"})json";
constexpr std::string_view kPendingPipBoyCollectionsPayload =
    R"json({"status":"pending","reason":"collections"})json";
constexpr std::string_view kPendingHudStatePayload =
    R"json({"status":"pending","reason":"hud_state"})json";
constexpr std::string_view kPendingCharacterPayload =
    R"json({"status":"pending","reason":"character"})json";
constexpr std::string_view kPendingTeamMembersPayload =
    R"json({"status":"pending","reason":"team_members"})json";
constexpr std::string_view kPendingPublicTeamsPayload =
    R"json({"status":"pending","reason":"public_teams"})json";
constexpr std::string_view kPendingNameplatesPayload =
    R"json({"status":"pending","reason":"nameplates"})json";
constexpr std::string_view kPendingHudInventoryPayload =
    R"json({"status":"pending","reason":"hud_inventory"})json";
constexpr std::string_view kPendingFriendsPayload =
    R"json({"status":"pending","reason":"friends"})json";
constexpr std::string_view kPendingMapMarkersPayload =
    R"json({"status":"pending","reason":"map_markers"})json";
constexpr std::string_view kPendingMapPlayersPayload =
    R"json({"status":"pending","reason":"map_players"})json";
constexpr std::string_view kPendingTrackedQuestsPayload =
    R"json({"status":"pending","reason":"tracked_quests"})json";
constexpr std::string_view kPendingActivitiesPayload =
    R"json({"status":"pending","reason":"activities"})json";
constexpr std::string_view kPendingChallengesPayload =
    R"json({"status":"pending","reason":"challenges"})json";
constexpr std::string_view kPendingSeasonPayload =
    R"json({"status":"pending","reason":"season"})json";
constexpr std::string_view kPendingPetPayload =
    R"json({"status":"pending","reason":"pet"})json";
constexpr std::string_view kPendingWorldPayload =
    R"json({"status":"pending","reason":"world"})json";
constexpr std::string_view kUnavailableWorldPayload =
    R"json({"status":"unavailable"})json";
constexpr std::string_view kInvalidRequestPayload =
    R"json({"status":"error","reason":"invalid_request"})json";
constexpr std::string_view kFcmChatWidgetVendor = "FCMChatWidget";
constexpr std::string_view kFcmPrefix = "FCM: ";
constexpr std::string_view kTextChatVendor = "TextChat";
constexpr std::string_view kTextChatPrefix = "TextChat: ";

// Non-owning view of the router's dependencies. The router builds one per
// Dispatch call.
struct ScaleformCallbackTargets final {
    FileCommandService& fileCommands;
    InputState& input;
    datamanager::PipBoyStatsEffectsProvider& statsEffects;
    datamanager::PlayerMapPositionProvider& playerMapPosition;
    datamanager::PipBoyProviders& pipBoy;
    const std::atomic<TargetKind>& targetKind;
};

using ScaleformCallbackHandler = bool(*)(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept;

struct ScaleformCallbackDefinition final {
    std::string_view name;
    ScaleformCallbackHandler callback;
};

[[nodiscard]] bool DecodeUnsignedCandidate(
    std::uint64_t encodedType,
    std::uint64_t encodedValue,
    std::uint32_t maximum,
    bool allowZero,
    std::uint32_t& decoded) noexcept {
    decoded = 0;
    switch (static_cast<std::uint8_t>(encodedType) & layout::kTypeMask) {
        case layout::kIntType: {
            const auto value = static_cast<std::int32_t>(
                static_cast<std::uint32_t>(encodedValue));
            if (value < 0 || (!allowZero && value == 0)) {
                return false;
            }
            decoded = static_cast<std::uint32_t>(value);
            break;
        }
        case layout::kUIntType:
            decoded = static_cast<std::uint32_t>(encodedValue);
            break;
        case layout::kNumberType: {
            double value{};
            std::memcpy(&value, &encodedValue, sizeof(value));
            if (!std::isfinite(value) || value < 0.0 ||
                (!allowZero && value == 0.0) ||
                std::trunc(value) != value ||
                value > static_cast<double>(maximum)) {
                return false;
            }
            decoded = static_cast<std::uint32_t>(value);
            break;
        }
        default:
            return false;
    }

    return (allowZero || decoded != 0) && decoded <= maximum;
}

// Same rules as DecodeUnsignedCandidate, for values a C++ plugin passed.
[[nodiscard]] bool DecodeUnsignedValue(
    const XScalScaleformValue& value,
    std::uint32_t maximum,
    bool allowZero,
    std::uint32_t& decoded) noexcept {
    decoded = 0;
    switch (value.type) {
        case XSCAL_SCALEFORM_VALUE_INT32:
            if (value.value.int32Value < 0) {
                return false;
            }
            decoded = static_cast<std::uint32_t>(value.value.int32Value);
            break;
        case XSCAL_SCALEFORM_VALUE_UINT32:
            decoded = value.value.uint32Value;
            break;
        case XSCAL_SCALEFORM_VALUE_NUMBER: {
            const double number = value.value.numberValue;
            if (!std::isfinite(number) || number < 0.0 ||
                std::trunc(number) != number ||
                number > static_cast<double>(maximum)) {
                return false;
            }
            decoded = static_cast<std::uint32_t>(number);
            break;
        }
        default:
            return false;
    }
    return (allowZero || decoded != 0) && decoded <= maximum;
}

[[nodiscard]] bool TryGetUnsignedArgument(
    const ScaleformCall& call,
    std::size_t argumentIndex,
    std::uint32_t maximum,
    bool allowZero,
    std::uint32_t& decoded) noexcept {
    decoded = 0;
    if (call.values != nullptr) {
        return argumentIndex < call.argumentCount &&
            DecodeUnsignedValue(
                call.values[argumentIndex], maximum, allowZero, decoded);
    }
    if (call.arguments == nullptr || call.argumentCount <= argumentIndex) {
        return false;
    }

    const auto* arguments = static_cast<const std::byte*>(call.arguments);
    const auto* argument =
        arguments + argumentIndex * layout::kFunctionArgumentSize;
    const auto candidates = ReadArgumentCandidates(argument);
    if (DecodeUnsignedCandidate(
            candidates.primary.type,
            candidates.primary.payload,
            maximum,
            allowZero,
            decoded)) {
        return true;
    }

    return DecodeUnsignedCandidate(
        candidates.fallback.type,
        candidates.fallback.payload,
        maximum,
        allowZero,
        decoded);
}

[[nodiscard]] bool TryGetVirtualKeyArgument(
    const ScaleformCall& call,
    std::uint8_t& key) noexcept {
    std::uint32_t decoded{};
    if (!TryGetUnsignedArgument(
            call,
            1,
            (std::numeric_limits<std::uint8_t>::max)(),
            false,
            decoded)) {
        return false;
    }
    key = static_cast<std::uint8_t>(decoded);
    return true;
}

// Reads the optional controller index at argumentIndex. A call without that
// argument means controller 0.
[[nodiscard]] bool TryGetControllerArgument(
    const ScaleformCall& call,
    std::size_t argumentIndex,
    std::uint32_t& userIndex) noexcept {
    userIndex = 0;
    return call.argumentCount <= argumentIndex ||
        TryGetUnsignedArgument(
            call, argumentIndex, XUSER_MAX_COUNT - 1, true, userIndex);
}

[[nodiscard]] bool TryGetGamepadArguments(
    const ScaleformCall& call,
    std::uint16_t& buttons,
    std::uint32_t& userIndex) noexcept {
    std::uint32_t decodedButtons{};
    if (!TryGetUnsignedArgument(
            call,
            1,
            (std::numeric_limits<std::uint16_t>::max)(),
            false,
            decodedButtons)) {
        return false;
    }

    userIndex = 0;
    if (call.argumentCount > 2 &&
        !TryGetUnsignedArgument(
            call,
            2,
            XUSER_MAX_COUNT - 1,
            true,
            userIndex)) {
        return false;
    }

    buttons = static_cast<std::uint16_t>(decodedButtons);
    return true;
}

[[nodiscard]] bool LogChatMessage(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    call.result->SetBoolean(false);

    ScaleformPayload payload{call};
    std::string vendor;
    std::string message;
    if (!payload.IsObject() ||
        payload.ReadString("vendor", vendor) !=
            PayloadMemberStatus::Found ||
        payload.ReadString("message", message) !=
            PayloadMemberStatus::Found) {
        return true;
    }

    std::string prefix;
    if (vendor == kFcmChatWidgetVendor) {
        prefix = kFcmPrefix;
    } else if (vendor == kTextChatVendor) {
        prefix = kTextChatPrefix;
    } else {
        return true;
    }

    std::string line;
    if (!BuildLogLine(prefix, message, line)) {
        return true;
    }
    DiagnosticLog(line.c_str());
    call.result->SetBoolean(true);
    return true;
}

[[nodiscard]] bool QueueFileWriteCall(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets,
    FileCommand command) noexcept {
    call.result->SetBoolean(false);
    if ((call.arguments == nullptr && call.values == nullptr) ||
        call.argumentCount < 2) {
        return true;
    }

    std::string_view data;
    if (!TryGetScaleformStringArgument(
            call,
            1,
            data,
            FileCommandService::kMaximumPayloadBytes + 1)) {
        return true;
    }

    const auto status = targets.fileCommands.Submit(command, data);
    call.result->SetBoolean(status == FileCommandSubmitStatus::Accepted);
    return true;
}

template <FileCommand Command>
[[nodiscard]] bool HandleQueuedFileWrite(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    return QueueFileWriteCall(call, targets, Command);
}

[[nodiscard]] bool HandleRuntimeInfo(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    // Formatted on each call into a stack buffer: the platform comes from
    // targetKind, which can still change after the first call.
    char runtimeInfo[96];
    const int length = std::snprintf(
        runtimeInfo,
        sizeof(runtimeInfo),
        R"json({"runtime":"xScal","version":"%u.%u.%u","platform":"%s"})json",
        static_cast<unsigned int>(config::kXScalVersion.major),
        static_cast<unsigned int>(config::kXScalVersion.minor),
        static_cast<unsigned int>(config::kXScalVersion.patch),
        TargetKindName(targets.targetKind.load(std::memory_order_acquire)));
    if (length < 0 || static_cast<std::size_t>(length) >= sizeof(runtimeInfo)) {
        return false;
    }
    return call.result->SetString(
        std::string_view{runtimeInfo, static_cast<std::size_t>(length)});
}

// Result of one walk over the tracked movie roots. The walk stops at the
// first root whose status is not MeterUnavailable.
template <typename Status, typename Snapshot>
struct MeterRequest final {
    Status status{};
    Snapshot snapshot;
};

template <
    typename Status,
    typename Snapshot,
    Status (*kReadSnapshot)(const MovieRootContext&, Snapshot&) noexcept>
[[nodiscard]] bool ReadMeter(
    const MovieRootContext& context,
    void* userData) noexcept {
    auto& request = *static_cast<MeterRequest<Status, Snapshot>*>(userData);
    request.status = kReadSnapshot(context, request.snapshot);
    return request.status != Status::MeterUnavailable;
}

using EnemyMeterRequest =
    MeterRequest<enemy_meter::ReadStatus, enemy_meter::Snapshot>;
using StealthMeterRequest =
    MeterRequest<stealth_meter::ReadStatus, stealth_meter::Snapshot>;

[[nodiscard]] bool HandleEnemyMeter(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    std::string payload;
    // call.movie is not a MovieRoot, so every other open movie was asked first
    // ReadTargetJson(call.movie, payload);
    ReadTargetJson(call.movieRoot, payload);
    return call.result->SetString(payload);
}

[[nodiscard]] bool HandleStealthMeter(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    StealthMeterRequest request;
    (void)VisitTrackedMovieRoots(
        // call.movie,
        call.movieRoot,
        &ReadMeter<
            stealth_meter::ReadStatus,
            stealth_meter::Snapshot,
            &stealth_meter::ReadSnapshot>,
        &request);
    if (request.status != stealth_meter::ReadStatus::Meter) {
        return call.result->SetString(kUnavailableStealthMeterPayload);
    }

    std::string payload;
    if (!stealth_meter::BuildPayload(request.snapshot, payload)) {
        return call.result->SetString(kUnavailableStealthMeterPayload);
    }
    return call.result->SetString(payload);
}

[[nodiscard]] bool HandleStatsEffects(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    std::shared_ptr<const std::string> payload;
    const auto status = targets.statsEffects.Request(payload);
    switch (status) {
        case datamanager::StatsEffectsRequestStatus::Delivered:
            if (payload != nullptr && call.result->SetString(*payload)) {
                return true;
            }
            return call.result->SetString(kInvalidRequestPayload);
        case datamanager::StatsEffectsRequestStatus::Inactive:
            return call.result->SetString(kInactiveProviderPayload);
        case datamanager::StatsEffectsRequestStatus::SnapshotUnavailable:
            return call.result->SetString(kPendingEffectsPayload);
        default:
            return call.result->SetString(kInvalidRequestPayload);
    }
}

[[nodiscard]] [[nodiscard]] [[nodiscard]] bool HandlePlayerMapPosition(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    std::string payload;
    const auto status = targets.playerMapPosition.Request(payload);
    switch (status) {
        case datamanager::PlayerMapPositionRequestStatus::Delivered:
            if (call.result->SetString(payload)) {
                return true;
            }
            return call.result->SetString(kInvalidRequestPayload);
        case datamanager::PlayerMapPositionRequestStatus::Inactive:
            return call.result->SetString(kInactiveProviderPayload);
        case datamanager::PlayerMapPositionRequestStatus::SnapshotUnavailable:
            return call.result->SetString(kPendingPlayerMapPositionPayload);
        default:
            return call.result->SetString(kInvalidRequestPayload);
    }
}

[[nodiscard]] bool HandleCamera(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    std::string payload;
    switch (targets.playerMapPosition.RequestCamera(payload)) {
        case datamanager::PlayerMapPositionRequestStatus::Delivered:
            if (call.result->SetString(payload)) {
                return true;
            }
            return call.result->SetString(kInvalidRequestPayload);
        case datamanager::PlayerMapPositionRequestStatus::Inactive:
            return call.result->SetString(kInactiveProviderPayload);
        case datamanager::PlayerMapPositionRequestStatus::SnapshotUnavailable:
            return call.result->SetString(kPendingCameraPayload);
        default:
            return call.result->SetString(kInvalidRequestPayload);
    }
}

template <datamanager::ServerReadStatus (*kBuildJson)(std::string&) noexcept>
[[nodiscard]] bool HandleServerRead(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    std::string payload;
    switch (kBuildJson(payload)) {
        case datamanager::ServerReadStatus::Delivered:
            if (call.result->SetString(payload)) {
                return true;
            }
            return call.result->SetString(kInvalidRequestPayload);
        case datamanager::ServerReadStatus::Unavailable:
            return call.result->SetString(kUnavailableWorldPayload);
        case datamanager::ServerReadStatus::Pending:
            return call.result->SetString(kPendingWorldPayload);
        default:
            return call.result->SetString(kInvalidRequestPayload);
    }
}

[[nodiscard]] bool TryGetBooleanArgument(
    const ScaleformCall& call,
    std::size_t argumentIndex,
    bool& decoded) noexcept {
    decoded = false;
    if (argumentIndex >= call.argumentCount) {
        return false;
    }
    if (call.values != nullptr) {
        const XScalScaleformValue& value = call.values[argumentIndex];
        decoded = value.value.booleanValue != 0;
        return value.type == XSCAL_SCALEFORM_VALUE_BOOLEAN;
    }
    if (call.arguments == nullptr) {
        return false;
    }
    const auto candidates = ReadArgumentCandidates(
        static_cast<const std::byte*>(call.arguments) +
        argumentIndex * layout::kFunctionArgumentSize);
    for (const auto& candidate : {candidates.primary, candidates.fallback}) {
        if ((static_cast<std::uint8_t>(candidate.type) & layout::kTypeMask) ==
            layout::kBooleanType) {
            // the rest of the payload is junk
            decoded = static_cast<std::uint8_t>(candidate.payload) != 0;
            return true;
        }
    }
    return false;
}

// Server.Join(worldId, worldType = 1, worldRegion = last joined, rejoin = false)
[[nodiscard]] bool HandleServerJoin(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    std::string_view worldIdText;
    std::uint64_t worldId{};
    std::uint32_t worldType = 1;
    std::uint32_t regionValue{};
    std::optional<std::uint8_t> worldRegion;
    if ((call.arguments == nullptr && call.values == nullptr) ||
        call.argumentCount < 2 ||
        !TryGetScaleformStringArgument(call, 1, worldIdText, 17) ||
        !modules::ParseWorldId(worldIdText, worldId) ||
        (call.argumentCount > 2 &&
            !TryGetUnsignedArgument(call, 2, 7, false, worldType))) {
        return call.result->SetString(kInvalidRequestPayload);
    }
    if (call.argumentCount > 3) {
        if (!TryGetUnsignedArgument(
                call, 3, (std::numeric_limits<std::uint8_t>::max)(), true, regionValue)) {
            return call.result->SetString(kInvalidRequestPayload);
        }
        worldRegion = static_cast<std::uint8_t>(regionValue);
    }
    bool rejoin = false;
    if (call.argumentCount > 4 && !TryGetBooleanArgument(call, 4, rejoin)) {
        return call.result->SetString(kInvalidRequestPayload);
    }
    switch (modules::RequestWorldJoin(worldId, worldType, worldRegion, rejoin)) {
        case modules::WorldJoinResult::Queued:
            return call.result->SetString(R"json({"status":"queued"})json");
        case modules::WorldJoinResult::NotReady:
            return call.result->SetString(R"json({"status":"error","reason":"not_ready"})json");
        case modules::WorldJoinResult::AlreadyInWorld:
            return call.result->SetString(R"json({"status":"error","reason":"already_in_world"})json");
        case modules::WorldJoinResult::Busy:
            return call.result->SetString(R"json({"status":"error","reason":"join_in_progress"})json");
        default:
            return call.result->SetString(kUnavailableWorldPayload);
    }
}

[[nodiscard]] bool HandleServerLeave(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    if (!modules::CanLeaveWorld()) {
        return call.result->SetString(kUnavailableWorldPayload);
    }
    if (modules::IsWorldJoinPending()) {
        return call.result->SetString(R"json({"status":"error","reason":"join_in_progress"})json");
    }
    bool inWorld = false;
    switch (datamanager::ReadInWorld(inWorld)) {
        case datamanager::ServerReadStatus::Delivered:
            break;
        case datamanager::ServerReadStatus::Pending:
            return call.result->SetString(kPendingWorldPayload);
        default:
            return call.result->SetString(kUnavailableWorldPayload);
    }
    if (!inWorld) {
        return call.result->SetString(R"json({"status":"error","reason":"not_in_world"})json");
    }
    return call.result->SetString(modules::RequestWorldLeave() ?
        std::string_view{R"json({"status":"queued"})json"} : kUnavailableWorldPayload);
}

// first rule of Perks.Equip: it's not in the API reference
template <std::string (*Change)(std::vector<std::uint16_t>) noexcept>
[[nodiscard]] bool HandlePerkCards(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    std::string_view text;
    std::vector<std::uint16_t> ids;
    try {
        if (!TryGetScaleformStringArgument(call, 1, text, 768) ||
            !modules::ParsePerkCardIds(text, ids)) {
            return call.result->SetString(kInvalidRequestPayload);
        }
    } catch (...) {
        return call.result->SetString(kInvalidRequestPayload);
    }
    return call.result->SetString(Change(std::move(ids)));
}

// Writes a Game.* provider result: the JSON, or the status payload the
// request returned.
// The JSON a Game.* call returns for status: the provider's payload when it
// was delivered, otherwise the matching status payload.
[[nodiscard]] std::string_view SelectGameProviderPayload(
    datamanager::GameProviderRequestStatus status,
    std::string_view pendingPayload,
    std::string_view payload) noexcept {
    switch (status) {
        case datamanager::GameProviderRequestStatus::Delivered:
            return payload;
        case datamanager::GameProviderRequestStatus::Inactive:
            return kInactiveProviderPayload;
        case datamanager::GameProviderRequestStatus::SnapshotUnavailable:
            return pendingPayload;
        default:
            return kInvalidRequestPayload;
    }
}

// Provider payloads can be hundreds of KiB and Request copies them into the
// caller's string, so each thread keeps the buffer of its last request. A
// call nested on the same thread while the buffer is moved out finds it empty
// and allocates its own.
thread_local std::string providerPayloadBuffer;

using ProviderJsonReader = std::string_view (*)(
    datamanager::PipBoyProviders&,
    std::string&) noexcept;

// Requests the provider kProvider points to and returns the JSON its Game.*
// call would return. The text is payload or a status constant.
template <auto kProvider, const std::string_view& kPendingPayload>
[[nodiscard]] std::string_view ReadPipBoyProviderJson(
    datamanager::PipBoyProviders& providers,
    std::string& payload) noexcept {
    const auto status = (providers.*kProvider).Request(payload);
    return SelectGameProviderPayload(status, kPendingPayload, payload);
}

// Writes the result of one Game.* provider; readJson selects the provider.
[[nodiscard]] bool WriteProviderJson(
    const ScaleformCall& call,
    datamanager::PipBoyProviders& providers,
    ProviderJsonReader readJson) noexcept {
    std::string payload = std::move(providerPayloadBuffer);
    payload.clear();
    const std::string_view json = readJson(providers, payload);
    const bool written = call.result->SetString(json) ||
        call.result->SetString(kInvalidRequestPayload);
    providerPayloadBuffer = std::move(payload);
    return written;
}

// Writes the result of the Game.* provider kProvider points to.
template <auto kProvider, const std::string_view& kPendingPayload>
[[nodiscard]] bool HandlePipBoyProvider(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    return WriteProviderJson(
        call,
        targets.pipBoy,
        &ReadPipBoyProviderJson<kProvider, kPendingPayload>);
}

// Same for a Game.* call made of the game's menu feeds.
template <auto kRead, const std::string_view& kPendingPayload>
[[nodiscard]] std::string_view ReadUiFeedJson(
    datamanager::PipBoyProviders&,
    std::string& payload) noexcept {
    switch (kRead(payload)) {
        case datamanager::FeedReadStatus::Delivered:
            return payload;
        case datamanager::FeedReadStatus::Pending:
            return kPendingPayload;
        default:
            return kUnavailableWorldPayload;
    }
}

template <auto kRead, const std::string_view& kPendingPayload>
[[nodiscard]] bool HandleUiFeeds(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    return WriteProviderJson(call, targets.pipBoy, &ReadUiFeedJson<kRead, kPendingPayload>);
}

[[nodiscard]] bool SendUiEventCall(const ScaleformCall& call, std::string_view json) noexcept {
    switch (SendUiEvent(call.movieRoot, json)) {
        case UiEventResult::Sent:
            return call.result->SetString(R"json({"status":"sent"})json");
        case UiEventResult::Unavailable:
            return call.result->SetString(kUnavailableWorldPayload);
        default:
            return call.result->SetString(R"json({"status":"error","reason":"failed"})json");
    }
}

// Calls with one number: the event type and the name of its parameter.
struct NumberEvent final {
    std::string_view type;
    std::string_view parameter;
    std::uint32_t maximum;
};

constexpr NumberEvent kJoinTeamEvent{
    "SocialData::JoinPublicTeam", "teamId", (std::numeric_limits<std::uint32_t>::max)()};
// The game keeps only the low byte of a team type.
constexpr NumberEvent kCreateTeamEvent{"SocialData::CreatePublicTeam", "teamType", 0xFF};
constexpr NumberEvent kChangeTeamTypeEvent{"SocialData::ChangePublicTeamType", "teamType", 0xFF};
constexpr NumberEvent kExecuteActivityEvent{
    "RecentActivityData::ExecuteAction", "id", (std::numeric_limits<std::uint32_t>::max)()};

template <const NumberEvent& kEvent>
[[nodiscard]] bool HandleNumberEvent(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    std::uint32_t number{};
    if (!TryGetUnsignedArgument(call, 1, kEvent.maximum, false, number)) {
        return call.result->SetString(kInvalidRequestPayload);
    }
    std::string json;
    return BuildNumberEventJson(kEvent.type, kEvent.parameter, number, json) &&
        SendUiEventCall(call, json);
}

[[nodiscard]] bool HandleTeamLeave(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    // The game ignores the event without an ID, and refreshes its social menu with it.
    const std::uint64_t accountId = datamanager::ReadLocalAccountId();
    if (accountId == 0) {
        return call.result->SetString(R"json({"status":"error","reason":"not_in_world"})json");
    }
    std::string json;
    return BuildLeaveTeamEventJson(accountId, json) && SendUiEventCall(call, json);
}

struct TextEvent final {
    std::string_view type;
    std::string_view parameter;
    std::size_t maximumLength;
};

constexpr TextEvent kShowMessageEvent{"GlobalFunc::showHUDMessage", "text", 512};
constexpr TextEvent kPlaySoundEvent{"GlobalFunc::playMenuSound", "soundID", 128};

template <const TextEvent& kEvent>
[[nodiscard]] bool HandleTextEvent(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    std::string_view text;
    if (!TryGetScaleformStringArgument(call, 1, text, kEvent.maximumLength + 1) || text.empty()) {
        return call.result->SetString(kInvalidRequestPayload);
    }
    std::string json;
    return BuildTextEventJson(kEvent.type, kEvent.parameter, text, json) &&
        SendUiEventCall(call, json);
}

// 0 to 1, as an int, uint or Number.
[[nodiscard]] bool TryGetVolumeArgument(
    const ScaleformCall& call,
    std::size_t argumentIndex,
    float& volume) noexcept {
    if (argumentIndex >= call.argumentCount) {
        return false;
    }
    double number{};
    std::uint32_t whole{};
    if (TryGetUnsignedArgument(call, argumentIndex, 1, true, whole)) {
        number = whole;
    } else if (call.values != nullptr) {
        const XScalScaleformValue& value = call.values[argumentIndex];
        if (value.type != XSCAL_SCALEFORM_VALUE_NUMBER) {
            return false;
        }
        number = value.value.numberValue;
    } else if (call.arguments != nullptr) {
        const auto candidates = ReadArgumentCandidates(
            static_cast<const std::byte*>(call.arguments) +
            argumentIndex * layout::kFunctionArgumentSize);
        const auto isNumber = [](const auto& candidate) {
            return (static_cast<std::uint8_t>(candidate.type) & layout::kTypeMask) ==
                layout::kNumberType;
        };
        if (!isNumber(candidates.primary) && !isNumber(candidates.fallback)) {
            return false;
        }
        const std::uint64_t payload = isNumber(candidates.primary)
            ? candidates.primary.payload : candidates.fallback.payload;
        std::memcpy(&number, &payload, sizeof(number));
    }
    // also false for NaN
    if (!(number >= 0.0 && number <= 1.0)) {
        return false;
    }
    volume = static_cast<float>(number);
    return true;
}

[[nodiscard]] bool HandlePlayMusic(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    std::string_view text;
    float volume = 1.0F;
    bool loop = false;
    bool muteGameMusic = false;
    if (!TryGetScaleformStringArgument(call, 1, text, MAX_PATH + 8) ||
        (call.argumentCount > 2 && !TryGetVolumeArgument(call, 2, volume)) ||
        (call.argumentCount > 3 && !TryGetBooleanArgument(call, 3, loop)) ||
        (call.argumentCount > 4 && !TryGetBooleanArgument(call, 4, muteGameMusic))) {
        return call.result->SetString(kInvalidRequestPayload);
    }
    try {
        std::string path;
        if (!modules::ReadMusicPath(text, path)) {
            return call.result->SetString(kInvalidRequestPayload);
        }
        switch (modules::PlayMusic(path, volume, loop, muteGameMusic)) {
            case modules::MusicResult::Playing:
                return call.result->SetString(R"json({"status":"playing"})json");
            case modules::MusicResult::NotReady:
                return call.result->SetString(R"json({"status":"error","reason":"not_ready"})json");
            case modules::MusicResult::Unavailable:
                break;
        }
    } catch (...) {
        return false;
    }
    return call.result->SetString(R"json({"status":"unavailable"})json");
}

[[nodiscard]] bool HandleStopMusic(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    std::uint32_t fadeMilliseconds = 500;
    if (call.argumentCount > 1 &&
        !TryGetUnsignedArgument(
            call, 1, (std::numeric_limits<std::uint16_t>::max)(), true, fadeMilliseconds)) {
        call.result->SetBoolean(false);
        return true;
    }
    call.result->SetBoolean(
        modules::StopMusic(static_cast<std::uint16_t>(fadeMilliseconds)));
    return true;
}

[[nodiscard]] bool HandleIsMusicPlaying(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    call.result->SetBoolean(modules::IsMusicPlaying());
    return true;
}

struct GameObjectSource final {
    std::string_view name;
    std::string_view (*readJson)(
        datamanager::PipBoyProviders& providers,
        std::string& payload) noexcept;
    // For calls without readJson.
    ScaleformCallbackHandler callback{};
};

// The calls Game.GetAS3Object and callAsObject return objects for. The index is the cache slot.
constexpr std::array kGameObjectSources{
    GameObjectSource{
        "Game.Clock",
        &ReadPipBoyProviderJson<
            &datamanager::PipBoyProviders::time,
            kPendingTimeDataPayload>},
    GameObjectSource{
        "Game.GetCollections",
        &ReadPipBoyProviderJson<
            &datamanager::PipBoyProviders::collections,
            kPendingPipBoyCollectionsPayload>},
    GameObjectSource{
        "Game.GetInventory",
        &ReadPipBoyProviderJson<
            &datamanager::PipBoyProviders::inventory,
            kPendingPipBoyInventoryPayload>},
    GameObjectSource{
        "Game.GetPerks",
        &ReadPipBoyProviderJson<
            &datamanager::PipBoyProviders::perks,
            kPendingPipBoyPerksPayload>},
    GameObjectSource{
        "Game.GetPlayerInfo",
        &ReadPipBoyProviderJson<
            &datamanager::PipBoyProviders::playerInfo,
            kPendingPipBoyPlayerInfoPayload>},
    GameObjectSource{
        "Game.GetQuests",
        &ReadPipBoyProviderJson<
            &datamanager::PipBoyProviders::quests,
            kPendingPipBoyQuestsPayload>},
    GameObjectSource{
        "Game.GetSpecial",
        &ReadPipBoyProviderJson<
            &datamanager::PipBoyProviders::special,
            kPendingPipBoySpecialPayload>},
    GameObjectSource{
        "Game.GetStatus",
        &ReadPipBoyProviderJson<
            &datamanager::PipBoyProviders::status,
            kPendingPipBoyStatusPayload>},
    GameObjectSource{
        "Game.GetHUDState",
        &ReadUiFeedJson<&datamanager::ReadHudState, kPendingHudStatePayload>},
    GameObjectSource{
        "Game.GetCharacter",
        &ReadUiFeedJson<&datamanager::ReadCharacter, kPendingCharacterPayload>},
    GameObjectSource{
        "Team.GetMembers",
        &ReadUiFeedJson<&datamanager::ReadTeamMembers, kPendingTeamMembersPayload>},
    GameObjectSource{
        "Team.GetPublicTeams",
        &ReadUiFeedJson<&datamanager::ReadPublicTeams, kPendingPublicTeamsPayload>},
    GameObjectSource{
        "Game.GetNameplates",
        &ReadUiFeedJson<&datamanager::ReadNameplates, kPendingNameplatesPayload>},
    GameObjectSource{
        "Game.GetMapMarkers",
        &ReadUiFeedJson<&datamanager::ReadMapMarkers, kPendingMapMarkersPayload>},
    GameObjectSource{
        "Game.GetMapPlayers",
        &ReadUiFeedJson<&datamanager::ReadMapPlayers, kPendingMapPlayersPayload>},
    GameObjectSource{
        "Game.GetTrackedQuests",
        &ReadUiFeedJson<&datamanager::ReadTrackedQuests, kPendingTrackedQuestsPayload>},
    GameObjectSource{
        "Game.GetActivities",
        &ReadUiFeedJson<&datamanager::ReadActivities, kPendingActivitiesPayload>},
    GameObjectSource{
        "Game.GetChallenges",
        &ReadUiFeedJson<&datamanager::ReadChallenges, kPendingChallengesPayload>},
    GameObjectSource{
        "Game.GetSeason",
        &ReadUiFeedJson<&datamanager::ReadSeason, kPendingSeasonPayload>},
    GameObjectSource{
        "Game.GetPet",
        &ReadUiFeedJson<&datamanager::ReadPet, kPendingPetPayload>},
    GameObjectSource{
        "Game.GetFriends",
        &ReadUiFeedJson<&datamanager::ReadFriends, kPendingFriendsPayload>},
    GameObjectSource{
        "Game.GetHUDInventory",
        &ReadUiFeedJson<&datamanager::ReadHudInventory, kPendingHudInventoryPayload>},
    GameObjectSource{"Game.Camera", nullptr, &HandleCamera},
    GameObjectSource{"Game.GetEffects", nullptr, &HandleStatsEffects},
    GameObjectSource{"Game.GetMapPosition", nullptr, &HandlePlayerMapPosition},
    GameObjectSource{"Game.GetStealth", nullptr, &HandleStealthMeter},
    GameObjectSource{"Game.GetTarget", nullptr, &HandleEnemyMeter},
    GameObjectSource{
        "Server.GetPlatforms", nullptr, &HandleServerRead<&datamanager::BuildPlatformsJson>},
    GameObjectSource{
        "Server.GetPlayers", nullptr, &HandleServerRead<&datamanager::BuildPlayersJson>},
    GameObjectSource{
        "Server.GetWorldId", nullptr, &HandleServerRead<&datamanager::BuildWorldIdJson>},
};

static_assert(kGameObjectSources.size() == kGameObjectSlotCount);

struct GameObjectRequest final {
    std::size_t slot{};
    std::string_view json;
    ScaleformResult* result{};
};

// Builds the object in the calling movie, which owns the returned value.
[[nodiscard]] bool WriteGameObjectResult(
    const MovieRootContext& context,
    void* userData) noexcept {
    auto& request = *static_cast<GameObjectRequest*>(userData);
    ScaleformValue object{};
    if (!ReadGameObject(context, request.slot, request.json, object) &&
        !ReadGameObject(context, request.slot, kInvalidRequestPayload, object)) {
        return false;
    }
    request.result->SetOwnedValue(object, context.api.releaseValue);
    return true;
}

[[nodiscard]] const GameObjectSource* FindGameObjectSource(std::string_view name) noexcept {
    const auto source = std::find_if(
        kGameObjectSources.begin(),
        kGameObjectSources.end(),
        [name](const GameObjectSource& entry) { return entry.name == name; });
    return source != kGameObjectSources.end() ? &*source : nullptr;
}

// Without data the JSON is only a status. callAsObject returns nothing then.
[[nodiscard]] bool WriteGameObject(
    const GameObjectSource& source,
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets,
    bool skipsStatus) noexcept {
    std::string payload = std::move(providerPayloadBuffer);
    payload.clear();
    ScaleformResult text;
    std::string_view json = kInvalidRequestPayload;
    if (source.readJson != nullptr) {
        json = source.readJson(targets.pipBoy, payload);
    } else {
        ScaleformCall textCall = call;
        textCall.result = &text;
        if (source.callback(textCall, targets) && text.kind == ScaleformResultKind::String) {
            json = text.stringValue;
        }
    }
    bool written = skipsStatus && json.starts_with(R"json({"status":)json");
    if (!written) {
        GameObjectRequest request{
            static_cast<std::size_t>(&source - kGameObjectSources.data()),
            json,
            call.result,
        };
        // written = VisitMovieRoot(call.movie, &WriteGameObjectResult, &request);
        written = VisitMovieRoot(call.movieRoot, &WriteGameObjectResult, &request);
    }
    providerPayloadBuffer = std::move(payload);
    return written;
}

// Game.GetAS3Object(name): the result of the call name as an ActionScript
// object instead of a JSON string.
[[nodiscard]] bool HandleGameObject(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    if (call.arguments == nullptr || call.argumentCount < 2) {
        return false;
    }
    std::string_view name;
    if (!TryDecodeScaleformString(
            static_cast<const std::byte*>(call.arguments) +
                layout::kFunctionArgumentSize,
            name)) {
        return false;
    }
    const GameObjectSource* const source = FindGameObjectSource(name);
    return source != nullptr && WriteGameObject(*source, call, targets, false);
}

void NotePolls(const ScaleformCall& call, std::span<const std::uint8_t> keys) noexcept {
    if (!hotkeys::IsPollingWatched())
        return;
    SwfName name;
    const std::string_view caller = CallingMod(call.thisObject, name);
    for (const std::uint8_t key : keys)
        hotkeys::NotePoll(caller, key);
}

[[nodiscard]] std::uint8_t UserKey(const ScaleformCall& call, std::uint8_t key) noexcept {
    if (!hotkeys::IsChanged(key))
        return key;
    SwfName name;
    return hotkeys::KeyFor(CallingMod(call.thisObject, name), key);
}

using KeyOperation = bool (InputState::*)(std::uint8_t) noexcept;

[[nodiscard]] bool RunKeyOperation(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets,
    KeyOperation operation) noexcept {
    std::uint8_t key{};
    const bool succeeded = TryGetVirtualKeyArgument(call, key) &&
        (targets.input.*operation)(UserKey(call, key));
    call.result->SetBoolean(succeeded);
    return true;
}

[[nodiscard]] bool HandleIsKeyPressed(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    std::uint8_t key{};
    call.result->SetBoolean(false);
    if (!TryGetVirtualKeyArgument(call, key)) {
        return true;
    }
    NotePolls(call, {&key, 1});
    call.result->SetBoolean(!hotkeys::IsPollingPaused() &&
        targets.input.IsKeyPressed(key, UserKey(call, key)));
    return true;
}

template <KeyOperation kOperation>
[[nodiscard]] bool HandleKeyOperation(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    return RunKeyOperation(call, targets, kOperation);
}

template <bool kRegister>
[[nodiscard]] bool HandleKeyRegistration(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    std::uint8_t key{};
    const bool succeeded = TryGetVirtualKeyArgument(call, key) &&
        (kRegister ? targets.input.RegisterKey(key) : targets.input.UnregisterKey(key));
    call.result->SetBoolean(succeeded);
    if (succeeded) {
        SwfName name;
        const std::string_view user = CallingMod(call.thisObject, name);
        if constexpr (kRegister) {
            hotkeys::NoteKey(user, key);
        } else {
            hotkeys::ForgetKey(user, key);
        }
    }
    return true;
}

// Input.SetHotkey(mod, action, key, modifiers = 0, buttons = 0)
[[nodiscard]] bool HandleSetHotkey(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    call.result->SetBoolean(false);
    std::string_view mod;
    std::string_view action;
    std::uint32_t key{};
    std::uint32_t modifiers{};
    std::uint32_t buttons{};
    if (!TryGetScaleformStringArgument(call, 1, mod, hotkeys::kLongestText + 1) ||
        !TryGetScaleformStringArgument(call, 2, action, hotkeys::kLongestText + 1) ||
        !TryGetUnsignedArgument(call, 3, 0xFF, true, key) ||
        (call.argumentCount > 4 && !TryGetUnsignedArgument(call, 4, 7, true, modifiers)) ||
        (call.argumentCount > 5 && !TryGetUnsignedArgument(call, 5, 0xFFFF, true, buttons))) {
        return true;
    }
    try {
        SwfName name;
        call.result->SetBoolean(hotkeys::Set({
            std::string{mod},
            std::string{action},
            static_cast<std::uint8_t>(key),
            static_cast<std::uint8_t>(modifiers),
            static_cast<std::uint16_t>(buttons),
            std::string{CallingMod(call.thisObject, name)}}));
    } catch (...) {
    }
    return true;
}

// Any bad key code makes the whole result 0, so a typo shows up right away.
[[nodiscard]] bool HandleGetPressedKeys(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    call.result->SetUInt32(0);
    std::array<std::uint8_t, 32> keys{};
    // argument 0 is the call name
    if (call.argumentCount < 2 || call.argumentCount - 1 > keys.size()) {
        return true;
    }
    const std::size_t keyCount = call.argumentCount - 1;
    for (std::size_t index = 0; index < keyCount; ++index) {
        std::uint32_t key{};
        if (!TryGetUnsignedArgument(
                call,
                index + 1,
                (std::numeric_limits<std::uint8_t>::max)(),
                false,
                key)) {
            return true;
        }
        keys[index] = static_cast<std::uint8_t>(key);
    }
    NotePolls(call, {keys.data(), keyCount});
    for (std::size_t index = 0; index < keyCount; ++index) {
        keys[index] = UserKey(call, keys[index]);
    }
    if (!hotkeys::IsPollingPaused()) {
        call.result->SetUInt32(
            targets.input.PressedKeyBits({keys.data(), keyCount}));
    }
    return true;
}

[[nodiscard]] bool HandleClearKeys(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    targets.input.ClearKeys();
    call.result->SetBoolean(true);
    return true;
}

[[nodiscard]] bool HandleClearKeySuppressions(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    call.result->SetBoolean(targets.input.ClearKeySuppressions());
    return true;
}

using GamepadAnalogOperation = bool (InputState::*)(std::uint32_t) noexcept;

[[nodiscard]] bool RunGamepadAnalogOperation(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets,
    GamepadAnalogOperation operation) noexcept {
    std::uint32_t userIndex{};
    call.result->SetBoolean(
        TryGetControllerArgument(call, 1, userIndex) &&
        (targets.input.*operation)(userIndex));
    return true;
}

template <GamepadAnalogOperation kOperation>
[[nodiscard]] bool HandleGamepadAnalogOperation(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    return RunGamepadAnalogOperation(call, targets, kOperation);
}

[[nodiscard]] bool HandlePollGamepad(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    std::uint32_t userIndex{};
    const InputState::GamepadSnapshot pad =
        TryGetControllerArgument(call, 1, userIndex)
        ? targets.input.PollGamepad(userIndex)
        : InputState::GamepadSnapshot{};
    // SWFs call this on every poll, so the text is formatted into a stack
    // buffer instead of a heap string.
    char payload[160];
    const int length = std::snprintf(
        payload,
        sizeof(payload),
        "{\"connected\":%s,\"lt\":%d,\"rt\":%d,\"lx\":%d,\"ly\":%d,"
        "\"rx\":%d,\"ry\":%d,\"buttons\":%d}",
        pad.connected ? "true" : "false",
        static_cast<int>(pad.leftTrigger),
        static_cast<int>(pad.rightTrigger),
        static_cast<int>(pad.leftX),
        static_cast<int>(pad.leftY),
        static_cast<int>(pad.rightX),
        static_cast<int>(pad.rightY),
        static_cast<int>(pad.buttons));
    if (length < 0 || static_cast<std::size_t>(length) >= sizeof(payload)) {
        return false;
    }
    return call.result->SetString(
        std::string_view{payload, static_cast<std::size_t>(length)});
}

[[nodiscard]] bool HandleBeginMouseCapture(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    call.result->SetBoolean(targets.input.BeginMouseCapture());
    return true;
}

[[nodiscard]] bool HandleEndMouseCapture(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    call.result->SetBoolean(targets.input.EndMouseCapture());
    return true;
}

// Returned as a JSON string like the other object-shaped results.
[[nodiscard]] bool HandlePollMouse(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    const InputState::MouseSnapshot mouse = targets.input.PollMouse();
    const auto flag = [](bool value) { return value ? "true" : "false"; };
    char payload[256];
    const int length = std::snprintf(
        payload,
        sizeof(payload),
        "{\"dx\":%lld,\"dy\":%lld,\"wheel\":%lld,\"left\":%s,\"right\":%s,"
        "\"leftPressed\":%s,\"rightPressed\":%s,\"capturing\":%s}",
        static_cast<long long>(mouse.dx),
        static_cast<long long>(mouse.dy),
        static_cast<long long>(mouse.wheel),
        flag(mouse.left),
        flag(mouse.right),
        flag(mouse.leftPressed),
        flag(mouse.rightPressed),
        flag(mouse.capturing));
    if (length < 0 || static_cast<std::size_t>(length) >= sizeof(payload)) {
        return false;
    }
    return call.result->SetString(
        std::string_view{payload, static_cast<std::size_t>(length)});
}

[[nodiscard]] bool HandleBeginInput(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    SwfName name;
    const std::uint32_t sessionId =
        targets.input.BeginTextInput(call.movieRoot, CallingMod(call.thisObject, name));
    if (sessionId == 0) {
        return call.result->SetString(
            R"({"success":false,"error":"input_unavailable"})");
    }

    InputState::TextInputSnapshot snapshot;
    if (!targets.input.PollTextInput(sessionId, snapshot)) {
        (void)targets.input.EndTextInput(sessionId);
        return call.result->SetString(
            R"({"success":false,"error":"input_unavailable"})");
    }

    try {
        std::string payload{"{\"success\":true,\"sessionId\":"};
        payload.append(std::to_string(snapshot.sessionId));
        payload.append(",\"revision\":0,\"text\":\"\",\"caretIndex\":0,\"state\":\"active\"}");
        return call.result->SetString(payload);
    } catch (...) {
        (void)targets.input.EndTextInput(sessionId);
        return false;
    }
}

[[nodiscard]] bool HandlePollInput(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    std::uint32_t sessionId{};
    InputState::TextInputSnapshot snapshot;
    if (!TryGetUnsignedArgument(
            call,
            1,
            (std::numeric_limits<std::uint32_t>::max)(),
            false,
            sessionId) ||
        !targets.input.PollTextInput(sessionId, snapshot)) {
        return call.result->SetString(
            R"({"success":false,"error":"invalid_session"})");
    }
    const char* state = snapshot.status == InputState::TextInputStatus::Active
        ? "active"
        : snapshot.status == InputState::TextInputStatus::Submitted
            ? "submitted" : "cancelled";
    try {
        std::string payload{"{\"success\":true,\"sessionId\":"};
        payload.append(std::to_string(sessionId));
        payload.append(",\"revision\":");
        payload.append(std::to_string(snapshot.revision));
        payload.append(",\"text\":");
        json::AppendString(snapshot.text, payload);
        payload.append(",\"caretIndex\":");
        payload.append(std::to_string(snapshot.caretIndex));
        payload.append(",\"state\":\"");
        payload.append(state);
        payload.append("\"}");
        return call.result->SetString(payload);
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool HandleEndInput(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    std::uint32_t sessionId{};
    const bool success = TryGetUnsignedArgument(
            call,
            1,
            (std::numeric_limits<std::uint32_t>::max)(),
            false,
            sessionId) &&
        targets.input.EndTextInput(sessionId);
    if (!success) {
        return call.result->SetString(
            R"({"success":false,"error":"invalid_session"})");
    }
    try {
        return call.result->SetString(
            std::string{"{\"success\":true,\"sessionId\":"} +
            std::to_string(sessionId) + "}");
    } catch (...) {
        return false;
    }
}

using GamepadOperation = bool (InputState::*)(
    std::uint16_t,
    std::uint32_t) noexcept;

[[nodiscard]] bool RunGamepadOperation(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets,
    GamepadOperation operation) noexcept {
    std::uint16_t buttons{};
    std::uint32_t userIndex{};
    const bool succeeded =
        TryGetGamepadArguments(call, buttons, userIndex) &&
        (targets.input.*operation)(buttons, userIndex);
    call.result->SetBoolean(succeeded);
    return true;
}

template <GamepadOperation kOperation>
[[nodiscard]] bool HandleGamepadOperation(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    return RunGamepadOperation(call, targets, kOperation);
}

[[nodiscard]] bool HandleClearGamepadButtons(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    targets.input.ClearGamepadButtons();
    call.result->SetBoolean(true);
    return true;
}

[[nodiscard]] bool HandleClearGamepadSuppressions(
    const ScaleformCall& call,
    const ScaleformCallbackTargets& targets) noexcept {
    call.result->SetBoolean(targets.input.ClearGamepadSuppressions());
    return true;
}

[[nodiscard]] bool DecodePluginScalar(
    std::uint64_t encodedType,
    std::uint64_t encodedValue,
    XScalScaleformValue& decoded) noexcept {
    decoded = {};
    switch (static_cast<std::uint8_t>(encodedType) & layout::kTypeMask) {
        case layout::kBooleanType:
            decoded.type = XSCAL_SCALEFORM_VALUE_BOOLEAN;
            // The boolean is one byte; the bytes above it are not cleared,
            // so false can arrive as a nonzero 64-bit value.
            decoded.value.booleanValue = (encodedValue & 0xFF) != 0;
            return true;
        case layout::kIntType:
            decoded.type = XSCAL_SCALEFORM_VALUE_INT32;
            decoded.value.int32Value = static_cast<std::int32_t>(
                static_cast<std::uint32_t>(encodedValue));
            return true;
        case layout::kUIntType:
            decoded.type = XSCAL_SCALEFORM_VALUE_UINT32;
            decoded.value.uint32Value = static_cast<std::uint32_t>(encodedValue);
            return true;
        case layout::kNumberType:
            decoded.type = XSCAL_SCALEFORM_VALUE_NUMBER;
            std::memcpy(
                &decoded.value.numberValue,
                &encodedValue,
                sizeof(decoded.value.numberValue));
            return true;
        default:
            return false;
    }
}

[[nodiscard]] bool DecodePluginString(
    const std::byte* argument,
    XScalScaleformValue& decoded) noexcept {
    std::string_view text;
    if (!TryDecodeScaleformString(argument, text)) {
        return false;
    }
    decoded = {};
    decoded.type = XSCAL_SCALEFORM_VALUE_STRING;
    decoded.stringLength = static_cast<std::uint32_t>(text.size());
    decoded.value.stringValue = text.data();
    return true;
}

// Tries the primary argument candidate first, then the fallback candidate.
[[nodiscard]] bool DecodePluginArgument(
    const std::byte* argument,
    XScalScaleformValue& decoded) noexcept {
    const auto candidates = ReadArgumentCandidates(argument);
    const auto primaryKind =
        static_cast<std::uint8_t>(candidates.primary.type) & layout::kTypeMask;
    if (primaryKind == layout::kStringType) {
        if (DecodePluginString(argument, decoded)) {
            return true;
        }
    } else if (DecodePluginScalar(
                   candidates.primary.type, candidates.primary.payload, decoded)) {
        return true;
    }

    const auto fallbackKind =
        static_cast<std::uint8_t>(candidates.fallback.type) & layout::kTypeMask;
    if (fallbackKind == layout::kStringType) {
        return DecodePluginString(argument, decoded);
    }
    if (DecodePluginScalar(
            candidates.fallback.type, candidates.fallback.payload, decoded)) {
        return true;
    }
    if (primaryKind == 0 && fallbackKind == 0) {
        decoded = {};
        decoded.type = XSCAL_SCALEFORM_VALUE_UNDEFINED;
        return true;
    }
    return false;
}

[[nodiscard]] bool SetPluginResult(
    const XScalScaleformValue& pluginResult,
    ScaleformResult& result) noexcept {
    switch (pluginResult.type) {
        case XSCAL_SCALEFORM_VALUE_BOOLEAN:
            result.SetBoolean(pluginResult.value.booleanValue != 0);
            return true;
        case XSCAL_SCALEFORM_VALUE_INT32:
            result.SetInt32(pluginResult.value.int32Value);
            return true;
        case XSCAL_SCALEFORM_VALUE_UINT32:
            result.SetUInt32(pluginResult.value.uint32Value);
            return true;
        case XSCAL_SCALEFORM_VALUE_NUMBER:
            result.SetNumber(pluginResult.value.numberValue);
            return true;
        case XSCAL_SCALEFORM_VALUE_STRING:
            return result.SetString(std::string_view{
                pluginResult.value.stringValue,
                pluginResult.stringLength});
        default:
            return false;
    }
}

[[nodiscard]] bool DispatchPluginScaleform(
    std::string_view name,
    const ScaleformCall& call,
    PluginScaleformDispatch dispatch) noexcept {
    if (call.values != nullptr) {
        // already plain values, nothing to decode
        if (call.argumentCount == 0 ||
            call.argumentCount - 1 > XSCAL_SCALEFORM_MAX_ARGUMENTS) {
            return false;
        }
        const auto count = static_cast<std::uint32_t>(call.argumentCount - 1);
        XScalScaleformValue result{};
        if (!dispatch(name, count != 0 ? call.values + 1 : nullptr, count, result)) {
            return false;
        }
        return SetPluginResult(result, *call.result);
    }
    if (call.arguments == nullptr || call.argumentCount == 0 ||
        call.argumentCount - 1 > XSCAL_SCALEFORM_MAX_ARGUMENTS) {
        return false;
    }
    const auto* const rawArguments =
        static_cast<const std::byte*>(call.arguments);
    const std::uint32_t argumentCount =
        static_cast<std::uint32_t>(call.argumentCount - 1);
    std::array<XScalScaleformValue, XSCAL_SCALEFORM_MAX_ARGUMENTS>
        arguments{};
    for (std::uint32_t index = 0; index < argumentCount; ++index) {
        if (!DecodePluginArgument(
                rawArguments +
                    (static_cast<std::size_t>(index) + 1) *
                        layout::kFunctionArgumentSize,
                arguments[index])) {
            return false;
        }
    }

    XScalScaleformValue result{};
    if (!dispatch(
            name,
            argumentCount != 0 ? arguments.data() : nullptr,
            argumentCount,
            result)) {
        return false;
    }
    return SetPluginResult(result, *call.result);
}

constexpr std::string_view kDebugLogPrefix = "AS3: ";
// someone will log from ENTER_FRAME sooner or later, keep it from eating the log
constexpr std::uint32_t kDebugLogLinesPerSecond = 50;

std::atomic<std::uint64_t> debugLogWindowStart{};
std::atomic<std::uint32_t> debugLogLinesInWindow{};
std::atomic<std::uint32_t> debugLogDroppedLines{};

void AppendDebugLogValue(
    const XScalScaleformValue& value,
    std::string& text) {
    char number[32]{};
    switch (value.type) {
        case XSCAL_SCALEFORM_VALUE_UNDEFINED:
            text.append("undefined");
            return;
        case XSCAL_SCALEFORM_VALUE_BOOLEAN:
            text.append(value.value.booleanValue != 0 ? "true" : "false");
            return;
        case XSCAL_SCALEFORM_VALUE_INT32:
            std::snprintf(number, sizeof(number), "%d", value.value.int32Value);
            break;
        case XSCAL_SCALEFORM_VALUE_UINT32:
            std::snprintf(number, sizeof(number), "%u", value.value.uint32Value);
            break;
        case XSCAL_SCALEFORM_VALUE_NUMBER:
            std::snprintf(number, sizeof(number), "%.15g", value.value.numberValue);
            break;
        case XSCAL_SCALEFORM_VALUE_STRING:
            text.append(value.value.stringValue, value.stringLength);
            return;
        default:
            text.append("[value]");
            return;
    }
    text.append(number);
}

// Debug.Log(...) - lets SWF mods print to xscal.log
[[nodiscard]] bool WriteDebugLog(
    const ScaleformCall& call,
    const ScaleformCallbackTargets&) noexcept {
    call.result->SetBoolean(false);
    if ((call.arguments == nullptr && call.values == nullptr) ||
        call.argumentCount < 2) {
        return true;
    }

    const std::uint64_t now = ::GetTickCount64();
    if (now - debugLogWindowStart.load(std::memory_order_relaxed) >= 1000) {
        debugLogWindowStart.store(now, std::memory_order_relaxed);
        debugLogLinesInWindow.store(0, std::memory_order_relaxed);
        const std::uint32_t dropped =
            debugLogDroppedLines.exchange(0, std::memory_order_relaxed);
        if (dropped != 0) {
            DiagnosticLogFormat(
                "AS3: dropped %u Debug.Log lines over the %u per second cap",
                dropped,
                kDebugLogLinesPerSecond);
        }
    }
    if (debugLogLinesInWindow.fetch_add(1, std::memory_order_relaxed) >=
        kDebugLogLinesPerSecond) {
        debugLogDroppedLines.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    try {
        std::string text;
        const auto* arguments = static_cast<const std::byte*>(call.arguments);
        // arg 0 is the call name
        for (std::size_t index = 1; index < call.argumentCount; ++index) {
            if (index > 1) {
                text.push_back(' ');
            }
            XScalScaleformValue value{};
            if (call.values != nullptr) {
                value = call.values[index];
            } else if (!DecodePluginArgument(
                    arguments + index * layout::kFunctionArgumentSize, value)) {
                text.append("[value]");
                continue;
            }
            AppendDebugLogValue(value, text);
            if (text.size() >= kMaximumLogLineBytes) {
                break;
            }
        }

        // strips control chars and trims
        std::string line;
        if (!BuildLogLine(kDebugLogPrefix, text, line)) {
            DiagnosticLog("AS3: Debug.Log text is not valid UTF-8");
            return true;
        }
        DiagnosticLog(line.c_str());
    } catch (...) {
        return true;
    }
    call.result->SetBoolean(true);
    return true;
}

constexpr std::array kScaleformCallbacks{
    ScaleformCallbackDefinition{"Activity.Execute", &HandleNumberEvent<kExecuteActivityEvent>},
    ScaleformCallbackDefinition{"Debug.Log", &WriteDebugLog},
    ScaleformCallbackDefinition{"Game.Camera", &HandleCamera},
    ScaleformCallbackDefinition{
        "Game.Clock",
        &HandlePipBoyProvider<
            &datamanager::PipBoyProviders::time,
            kPendingTimeDataPayload>},
    ScaleformCallbackDefinition{"Game.GetAS3Object", &HandleGameObject},
    ScaleformCallbackDefinition{
        "Game.GetActivities",
        &HandleUiFeeds<&datamanager::ReadActivities, kPendingActivitiesPayload>},
    ScaleformCallbackDefinition{
        "Game.GetChallenges",
        &HandleUiFeeds<&datamanager::ReadChallenges, kPendingChallengesPayload>},
    ScaleformCallbackDefinition{
        "Game.GetCharacter",
        &HandleUiFeeds<&datamanager::ReadCharacter, kPendingCharacterPayload>},
    ScaleformCallbackDefinition{
        "Game.GetCollections",
        &HandlePipBoyProvider<
            &datamanager::PipBoyProviders::collections,
            kPendingPipBoyCollectionsPayload>},
    ScaleformCallbackDefinition{"Game.GetEffects", &HandleStatsEffects},
    ScaleformCallbackDefinition{
        "Game.GetFriends",
        &HandleUiFeeds<&datamanager::ReadFriends, kPendingFriendsPayload>},
    ScaleformCallbackDefinition{
        "Game.GetHUDInventory",
        &HandleUiFeeds<&datamanager::ReadHudInventory, kPendingHudInventoryPayload>},
    ScaleformCallbackDefinition{
        "Game.GetHUDState",
        &HandleUiFeeds<&datamanager::ReadHudState, kPendingHudStatePayload>},
    ScaleformCallbackDefinition{
        "Game.GetInventory",
        &HandlePipBoyProvider<
            &datamanager::PipBoyProviders::inventory,
            kPendingPipBoyInventoryPayload>},
    ScaleformCallbackDefinition{
        "Game.GetMapMarkers",
        &HandleUiFeeds<&datamanager::ReadMapMarkers, kPendingMapMarkersPayload>},
    ScaleformCallbackDefinition{
        "Game.GetMapPlayers",
        &HandleUiFeeds<&datamanager::ReadMapPlayers, kPendingMapPlayersPayload>},
    ScaleformCallbackDefinition{"Game.GetMapPosition", &HandlePlayerMapPosition},
    ScaleformCallbackDefinition{
        "Game.GetNameplates",
        &HandleUiFeeds<&datamanager::ReadNameplates, kPendingNameplatesPayload>},
    ScaleformCallbackDefinition{
        "Game.GetPerks",
        &HandlePipBoyProvider<
            &datamanager::PipBoyProviders::perks,
            kPendingPipBoyPerksPayload>},
    ScaleformCallbackDefinition{
        "Game.GetPet",
        &HandleUiFeeds<&datamanager::ReadPet, kPendingPetPayload>},
    ScaleformCallbackDefinition{
        "Game.GetPlayerInfo",
        &HandlePipBoyProvider<
            &datamanager::PipBoyProviders::playerInfo,
            kPendingPipBoyPlayerInfoPayload>},
    ScaleformCallbackDefinition{
        "Game.GetQuests",
        &HandlePipBoyProvider<
            &datamanager::PipBoyProviders::quests,
            kPendingPipBoyQuestsPayload>},
    ScaleformCallbackDefinition{
        "Game.GetSeason",
        &HandleUiFeeds<&datamanager::ReadSeason, kPendingSeasonPayload>},
    ScaleformCallbackDefinition{
        "Game.GetSpecial",
        &HandlePipBoyProvider<
            &datamanager::PipBoyProviders::special,
            kPendingPipBoySpecialPayload>},
    ScaleformCallbackDefinition{
        "Game.GetStatus",
        &HandlePipBoyProvider<
            &datamanager::PipBoyProviders::status,
            kPendingPipBoyStatusPayload>},
    ScaleformCallbackDefinition{"Game.GetStealth", &HandleStealthMeter},
    ScaleformCallbackDefinition{"Game.GetTarget", &HandleEnemyMeter},
    ScaleformCallbackDefinition{
        "Game.GetTrackedQuests",
        &HandleUiFeeds<&datamanager::ReadTrackedQuests, kPendingTrackedQuestsPayload>},
    ScaleformCallbackDefinition{"GetXSRuntimeInfo", &HandleRuntimeInfo},
    ScaleformCallbackDefinition{"GetZFERuntimeInfo", &HandleRuntimeInfo},
    ScaleformCallbackDefinition{
        "Input.AreGamepadButtonsPressed",
        &HandleGamepadOperation<&InputState::AreGamepadButtonsPressed>},
    ScaleformCallbackDefinition{"Input.BeginInput", &HandleBeginInput},
    ScaleformCallbackDefinition{
        "Input.BeginMouseCapture",
        &HandleBeginMouseCapture},
    ScaleformCallbackDefinition{
        "Input.ClearGamepadButtons",
        &HandleClearGamepadButtons},
    ScaleformCallbackDefinition{
        "Input.ClearGamepadSuppressions",
        &HandleClearGamepadSuppressions},
    ScaleformCallbackDefinition{
        "Input.ClearKeySuppressions",
        &HandleClearKeySuppressions},
    ScaleformCallbackDefinition{"Input.ClearKeys", &HandleClearKeys},
    ScaleformCallbackDefinition{"Input.EndInput", &HandleEndInput},
    ScaleformCallbackDefinition{
        "Input.EndMouseCapture",
        &HandleEndMouseCapture},
    ScaleformCallbackDefinition{"Input.GetPressedKeys", &HandleGetPressedKeys},
    ScaleformCallbackDefinition{
        "Input.IsKeyPressed",
        &HandleIsKeyPressed},
    ScaleformCallbackDefinition{"Input.PollGamepad", &HandlePollGamepad},
    ScaleformCallbackDefinition{"Input.PollInput", &HandlePollInput},
    ScaleformCallbackDefinition{"Input.PollMouse", &HandlePollMouse},
    ScaleformCallbackDefinition{
        "Input.RegisterGamepadButtons",
        &HandleGamepadOperation<&InputState::RegisterGamepadButtons>},
    ScaleformCallbackDefinition{
        "Input.RegisterKey",
        &HandleKeyRegistration<true>},
    ScaleformCallbackDefinition{"Input.SetHotkey", &HandleSetHotkey},
    ScaleformCallbackDefinition{
        "Input.SuppressGamepadAnalog",
        &HandleGamepadAnalogOperation<&InputState::SuppressGamepadAnalog>},
    ScaleformCallbackDefinition{
        "Input.SuppressGamepadButtons",
        &HandleGamepadOperation<&InputState::SuppressGamepadButtons>},
    ScaleformCallbackDefinition{
        "Input.SuppressKey",
        &HandleKeyOperation<&InputState::SuppressKey>},
    ScaleformCallbackDefinition{
        "Input.UnregisterGamepadButtons",
        &HandleGamepadOperation<&InputState::UnregisterGamepadButtons>},
    ScaleformCallbackDefinition{
        "Input.UnregisterKey",
        &HandleKeyRegistration<false>},
    ScaleformCallbackDefinition{
        "Input.UnsuppressGamepadAnalog",
        &HandleGamepadAnalogOperation<&InputState::UnsuppressGamepadAnalog>},
    ScaleformCallbackDefinition{
        "Input.UnsuppressGamepadButtons",
        &HandleGamepadOperation<&InputState::UnsuppressGamepadButtons>},
    ScaleformCallbackDefinition{
        "Input.UnsuppressKey",
        &HandleKeyOperation<&InputState::UnsuppressKey>},
    ScaleformCallbackDefinition{"Perks.Equip", &HandlePerkCards<&modules::EquipPerkCards>},
    ScaleformCallbackDefinition{"Perks.Unequip", &HandlePerkCards<&modules::UnequipPerkCards>},
    ScaleformCallbackDefinition{
        "Server.GetPlatforms",
        &HandleServerRead<&datamanager::BuildPlatformsJson>},
    ScaleformCallbackDefinition{
        "Server.GetPlayers",
        &HandleServerRead<&datamanager::BuildPlayersJson>},
    ScaleformCallbackDefinition{
        "Server.GetWorldId",
        &HandleServerRead<&datamanager::BuildWorldIdJson>},
    ScaleformCallbackDefinition{"Server.Join", &HandleServerJoin},
    ScaleformCallbackDefinition{"Server.Leave", &HandleServerLeave},
    ScaleformCallbackDefinition{"Team.ChangeType", &HandleNumberEvent<kChangeTeamTypeEvent>},
    ScaleformCallbackDefinition{"Team.Create", &HandleNumberEvent<kCreateTeamEvent>},
    ScaleformCallbackDefinition{
        "Team.GetMembers",
        &HandleUiFeeds<&datamanager::ReadTeamMembers, kPendingTeamMembersPayload>},
    ScaleformCallbackDefinition{
        "Team.GetPublicTeams",
        &HandleUiFeeds<&datamanager::ReadPublicTeams, kPendingPublicTeamsPayload>},
    ScaleformCallbackDefinition{"Team.Join", &HandleNumberEvent<kJoinTeamEvent>},
    ScaleformCallbackDefinition{"Team.Leave", &HandleTeamLeave},
    ScaleformCallbackDefinition{"UI.IsMusicPlaying", &HandleIsMusicPlaying},
    ScaleformCallbackDefinition{"UI.PlayMusic", &HandlePlayMusic},
    ScaleformCallbackDefinition{"UI.PlaySound", &HandleTextEvent<kPlaySoundEvent>},
    ScaleformCallbackDefinition{"UI.ShowMessage", &HandleTextEvent<kShowMessageEvent>},
    ScaleformCallbackDefinition{"UI.StopMusic", &HandleStopMusic},
    ScaleformCallbackDefinition{"log", &LogChatMessage},
    ScaleformCallbackDefinition{
        "writeBlockFile",
        &HandleQueuedFileWrite<FileCommand::WriteBlockFile>},
    ScaleformCallbackDefinition{
        "writeBuffDataFile",
        &HandleQueuedFileWrite<FileCommand::WriteBuffDataFile>},
    ScaleformCallbackDefinition{
        "writeCampDataFile",
        &HandleQueuedFileWrite<FileCommand::WriteCampDataFile>},
    ScaleformCallbackDefinition{
        "writeCampSearchConfigFile",
        &HandleQueuedFileWrite<FileCommand::WriteCampSearchConfigFile>},
    ScaleformCallbackDefinition{
        "writeChallengeDataFile",
        &HandleQueuedFileWrite<FileCommand::WriteChallengeDataFile>},
    ScaleformCallbackDefinition{
        "writeCharacterDataFile",
        &HandleQueuedFileWrite<FileCommand::WriteCharacterDataFile>},
    ScaleformCallbackDefinition{
        "writeChatBlocklistFile",
        &HandleQueuedFileWrite<FileCommand::WriteChatBlocklistFile>},
    ScaleformCallbackDefinition{
        "writeChatConfigFile",
        &HandleQueuedFileWrite<FileCommand::WriteChatConfigFile>},
    ScaleformCallbackDefinition{
        "writeDPSMeterFile",
        &HandleQueuedFileWrite<FileCommand::WriteDPSMeterFile>},
    ScaleformCallbackDefinition{
        "writeItemsModFile",
        &HandleQueuedFileWrite<FileCommand::WriteItemsModFile>},
    ScaleformCallbackDefinition{
        "writeLegendaryModsFile",
        &HandleQueuedFileWrite<FileCommand::WriteLegendaryModsFile>},
    ScaleformCallbackDefinition{
        "writePerksFile",
        &HandleQueuedFileWrite<FileCommand::WritePerksFile>},
    ScaleformCallbackDefinition{
        "writeSaveEverythingFile",
        &HandleQueuedFileWrite<FileCommand::WriteSaveEverythingFile>},
    ScaleformCallbackDefinition{
        "writeVendorLogFile",
        &HandleQueuedFileWrite<FileCommand::WriteVendorLogFile>},
    // The old names of Game.GetTarget, GetEffects, GetMapPosition, GetStealth and Clock.
    ScaleformCallbackDefinition{"xsGetEnemyMeterData", &HandleEnemyMeter},
    ScaleformCallbackDefinition{"xsGetPipboySTATSEffects", &HandleStatsEffects},
    ScaleformCallbackDefinition{"xsGetPlayerMapPosition", &HandlePlayerMapPosition},
    ScaleformCallbackDefinition{"xsGetStealthMeterData", &HandleStealthMeter},
    ScaleformCallbackDefinition{
        "xsGetTimeData",
        &HandlePipBoyProvider<
            &datamanager::PipBoyProviders::time,
            kPendingTimeDataPayload>},
};

[[nodiscard]] constexpr bool CallbackNamesAreSorted() noexcept {
    for (std::size_t index = 1; index < kScaleformCallbacks.size(); ++index) {
        if (!(kScaleformCallbacks[index - 1].name <
              kScaleformCallbacks[index].name)) {
            return false;
        }
    }
    return true;
}

static_assert(CallbackNamesAreSorted());

[[nodiscard]] const ScaleformCallbackDefinition* FindCallback(
    std::string_view name) noexcept {
    const auto found = std::lower_bound(
        kScaleformCallbacks.begin(),
        kScaleformCallbacks.end(),
        name,
        [](const ScaleformCallbackDefinition& definition,
           std::string_view value) {
            return definition.name < value;
        });
    if (found == kScaleformCallbacks.end() || found->name != name) {
        return nullptr;
    }
    return &*found;
}

}

ScaleformCallbackRouter::ScaleformCallbackRouter(
    FileCommandService& fileCommands,
    InputState& input,
    datamanager::PipBoyStatsEffectsProvider& statsEffects,
    datamanager::PlayerMapPositionProvider& playerMapPosition,
    datamanager::PipBoyProviders& pipBoy,
    PluginScaleformDispatch pluginDispatch) noexcept
    : fileCommands_{fileCommands},
      input_{input},
      statsEffects_{statsEffects},
      playerMapPosition_{playerMapPosition},
      pipBoy_{pipBoy},
      pluginDispatch_{pluginDispatch != nullptr
          ? pluginDispatch
          : &plugins::DispatchScaleform} {}

void ScaleformCallbackRouter::SetTargetKind(TargetKind targetKind) noexcept {
    targetKind_.store(targetKind, std::memory_order_release);
}

bool ScaleformCallbackRouter::Dispatch(
    std::string_view name,
    const ScaleformCall& call) const noexcept {
    if (name.empty() || name.size() > kMaximumNameLength) {
        return false;
    }
    const ScaleformCallbackTargets targets{
        fileCommands_,
        input_,
        statsEffects_,
        playerMapPosition_,
        pipBoy_,
        targetKind_,
    };
    const auto* const callback = FindCallback(name);
    return callback != nullptr
        ? callback->callback(call, targets)
        : DispatchPluginScaleform(name, call, pluginDispatch_);
}

void ReadTargetJson(void* movieRoot, std::string& json) noexcept {
    EnemyMeterRequest request;
    // The HUD's texts, only when the game's own record can't be read.
    if (!enemy_meter::ReadNativeTarget(request.status, request.snapshot)) {
        (void)VisitTrackedMovieRoots(
            movieRoot,
            &ReadMeter<
                enemy_meter::ReadStatus,
                enemy_meter::Snapshot,
                &enemy_meter::ReadSnapshot>,
            &request);
    }
    if (request.status == enemy_meter::ReadStatus::Target &&
        enemy_meter::BuildPayload(request.snapshot, json)) {
        return;
    }
    json = kNoEnemyTargetPayload;
}

std::string_view CallNameAt(std::size_t index) noexcept {
    return index < kScaleformCallbacks.size() ? kScaleformCallbacks[index].name : std::string_view{};
}

std::size_t FindGameObjectSlot(std::string_view name) noexcept {
    const GameObjectSource* const source = FindGameObjectSource(name);
    return source != nullptr
        ? static_cast<std::size_t>(source - kGameObjectSources.data())
        : kGameObjectSlotCount;
}

bool ScaleformCallbackRouter::DispatchAsObject(
    std::string_view name,
    const ScaleformCall& call) const noexcept {
    const GameObjectSource* const source = FindGameObjectSource(name);
    if (source == nullptr) {
        return Dispatch(name, call);
    }
    const ScaleformCallbackTargets targets{
        fileCommands_,
        input_,
        statsEffects_,
        playerMapPosition_,
        pipBoy_,
        targetKind_,
    };
    return WriteGameObject(*source, call, targets, true);
}


namespace {

// These need the calling movie, or read AS3 objects in the HUD, which isn't
// safe from whatever thread a plugin calls on.
constexpr std::array kMovieOnlyCalls{
    std::string_view{"Activity.Execute"},
    std::string_view{"Game.GetAS3Object"},
    std::string_view{"Game.GetStealth"},
    std::string_view{"Game.GetTarget"},
    std::string_view{"Team.ChangeType"},
    std::string_view{"Team.Create"},
    std::string_view{"Team.Join"},
    std::string_view{"Team.Leave"},
    std::string_view{"UI.PlaySound"},
    std::string_view{"UI.ShowMessage"},
    std::string_view{"log"},
    std::string_view{"xsGetEnemyMeterData"},
    std::string_view{"xsGetStealthMeterData"},
};

std::atomic<const ScaleformCallbackRouter*> nativeCallRouter{};

[[nodiscard]] bool ToPluginValue(
    const ScaleformResult& result,
    XScalScaleformValue& value) noexcept {
    value = {};
    switch (result.kind) {
        case ScaleformResultKind::Undefined:
            value.type = XSCAL_SCALEFORM_VALUE_UNDEFINED;
            return true;
        case ScaleformResultKind::Boolean:
            value.type = XSCAL_SCALEFORM_VALUE_BOOLEAN;
            value.value.booleanValue = result.booleanValue ? 1 : 0;
            return true;
        case ScaleformResultKind::Int32:
            value.type = XSCAL_SCALEFORM_VALUE_INT32;
            value.value.int32Value = result.int32Value;
            return true;
        case ScaleformResultKind::UInt32:
            value.type = XSCAL_SCALEFORM_VALUE_UINT32;
            value.value.uint32Value = result.uint32Value;
            return true;
        case ScaleformResultKind::Number:
            value.type = XSCAL_SCALEFORM_VALUE_NUMBER;
            value.value.numberValue = result.numberValue;
            return true;
        case ScaleformResultKind::String:
            value.type = XSCAL_SCALEFORM_VALUE_STRING;
            value.stringLength = static_cast<std::uint32_t>(result.stringValue.size());
            value.value.stringValue = result.stringValue.c_str();
            return true;
        default:
            // an AS3 object; the movie-only list keeps those calls out
            return false;
    }
}

std::int32_t __cdecl NativeCall(
    void*,
    const char* name,
    const XScalScaleformValue* arguments,
    std::uint32_t argumentCount,
    XScalCallResultFn receive,
    void* userData) noexcept {
    const auto* const router = nativeCallRouter.load(std::memory_order_acquire);
    if (router == nullptr || name == nullptr) {
        return 0;
    }
    const std::size_t length =
        strnlen(name, ScaleformCallbackRouter::kMaximumNameLength + 1);
    ScaleformResult result;
    if (!router->DispatchNative({name, length}, arguments, argumentCount, result)) {
        return 0;
    }
    if (receive == nullptr) {
        return 1;
    }
    XScalScaleformValue value{};
    if (!ToPluginValue(result, value)) {
        return 0;
    }
    receive(userData, &value);
    return 1;
}

constexpr XScalCallsV1 kCallsInterface{
    sizeof(XScalCallsV1),
    XSCAL_CALLS_API_VERSION,
    nullptr,
    &NativeCall,
};

}

bool ScaleformCallbackRouter::DispatchNative(
    std::string_view name,
    const XScalScaleformValue* arguments,
    std::uint32_t argumentCount,
    ScaleformResult& result) const noexcept {
    if (name.empty() || name.size() > kMaximumNameLength ||
        argumentCount > XSCAL_SCALEFORM_MAX_ARGUMENTS ||
        (argumentCount != 0 && arguments == nullptr)) {
        return false;
    }
    if (std::find(kMovieOnlyCalls.begin(), kMovieOnlyCalls.end(), name) !=
        kMovieOnlyCalls.end()) {
        return false;
    }
    // Slot 0 holds the name so the handlers read argument N at index N, the
    // same as with game records.
    std::array<XScalScaleformValue, XSCAL_SCALEFORM_MAX_ARGUMENTS + 1> values{};
    values[0].type = XSCAL_SCALEFORM_VALUE_STRING;
    values[0].stringLength = static_cast<std::uint32_t>(name.size());
    values[0].value.stringValue = name.data();
    for (std::uint32_t index = 0; index < argumentCount; ++index) {
        const XScalScaleformValue& argument = arguments[index];
        // a null string pointer with a length would crash the first handler
        // that reads it
        if (argument.type == XSCAL_SCALEFORM_VALUE_STRING &&
            argument.stringLength != 0 && argument.value.stringValue == nullptr) {
            return false;
        }
        values[index + 1] = argument;
    }
    ScaleformCall call{};
    call.argumentCount = static_cast<std::size_t>(argumentCount) + 1;
    call.result = &result;
    call.values = values.data();
    return Dispatch(name, call);
}

void SetNativeCallRouter(const ScaleformCallbackRouter* router) noexcept {
    nativeCallRouter.store(router, std::memory_order_release);
}

InputState* NativeCallInput() noexcept {
    const auto* const router = nativeCallRouter.load(std::memory_order_acquire);
    return router != nullptr ? &router->Input() : nullptr;
}

std::string_view CallingMod(const void* thisObject, SwfName& name) noexcept {
    std::string_view caller = ReadCallingSwf(thisObject, name);
    if (caller.empty())
        caller = timing::CallerName();
    constexpr std::string_view kExtension = ".swf";
    if (caller.size() > kExtension.size() &&
        EqualsAsciiIgnoreCase(caller.substr(caller.size() - kExtension.size()), kExtension))
        caller.remove_suffix(kExtension.size());
    return caller.empty() ? "Other" : caller;
}

void EndMovieTextInput(void* movieRoot) noexcept {
    const auto* const router = nativeCallRouter.load(std::memory_order_acquire);
    if (router != nullptr) {
        router->Input().EndMovieTextInput(movieRoot);
    }
}

bool ReadStatusJson(std::string& json) noexcept {
    const auto* const router = nativeCallRouter.load(std::memory_order_acquire);
    return router != nullptr &&
        router->PipBoy().status.Request(json, true) == datamanager::GameProviderRequestStatus::Delivered;
}

bool ReadEffectsJson(std::string& json) noexcept {
    const auto* const router = nativeCallRouter.load(std::memory_order_acquire);
    std::shared_ptr<const std::string> effects;
    if (router == nullptr ||
        router->StatsEffects().Request(effects, true) != datamanager::StatsEffectsRequestStatus::Delivered) {
        return false;
    }
    try {
        json = *effects;
    } catch (...) {
        return false;
    }
    return true;
}

std::uint32_t FindStatusChangeNumber() noexcept {
    const auto* const router = nativeCallRouter.load(std::memory_order_acquire);
    return router != nullptr ? router->PipBoy().status.FindChangeNumber() : 0;
}

std::uint32_t FindEffectsChangeNumber() noexcept {
    const auto* const router = nativeCallRouter.load(std::memory_order_acquire);
    return router != nullptr ? router->StatsEffects().FindChangeNumber() : 0;
}

const XScalCallsV1* NativeCallsInterface() noexcept {
    return &kCallsInterface;
}

}
