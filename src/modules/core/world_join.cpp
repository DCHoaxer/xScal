#include "modules/core/world_join.hpp"

#include "api/scaleform_movie_interface.hpp"
#include "api/ui_events.hpp"
#include "datamanager/server_info.hpp"
#include "modules/core/address_resolve.hpp"
#include "platform/diagnostics.hpp"
#include "plugins/plugins.hpp"
#include "sync/joined_server.hpp"
#include "xscal/address_ids.h"
#include "xscal/movie.hpp"

#include <Windows.h>

#include <atomic>
#include <charconv>
#include <cstdint>
#include <string>

namespace sf::modules {
namespace {

// 0x1414F56F0 on Steam 1.7.28.16, same arguments the server list ends up with.
using StartJoinFn = void(__fastcall*)(void* model, void* character, std::int32_t action,
    std::uint32_t worldType, bool, bool ignoreTeam, std::uint64_t worldId, std::uint8_t worldRegion);
constexpr std::int32_t kJoinByWorldId = 4;

StartJoinFn startJoin{};
const std::uintptr_t* modelGlobal{};
std::uintptr_t modelVtable{};
std::uintptr_t joinedWorldOffset{};

// 0x1419965D0 on Steam. Only sets a flag, the main loop leaves on its next pass.
using QuitToMenuFn = void(__fastcall*)(void* session);
QuitToMenuFn quitToMenu{};
const std::uintptr_t* sessionGlobal{};

std::atomic<bool> hudLoaded{};
std::atomic<bool> mainMenuLoaded{};

// Nobody wants to get moved long after clicking.
constexpr std::uint64_t kRequestLifetimeMs = 10'000;
// Stops double clicks, still lets you try another world when one is full.
constexpr std::uint64_t kSentDelayMs = 3'000;

struct JoinRequest final {
    std::uint64_t worldId{};
    std::uint32_t worldType{};
    std::uint8_t worldRegion{};
    std::uint64_t requestedAt{};
};

SRWLOCK requestLock = SRWLOCK_INIT;
JoinRequest request{};
bool hasRequest{};
std::uint64_t sentAt{};

[[nodiscard]] bool ReadRequest(JoinRequest& pending) noexcept {
    ::AcquireSRWLockShared(&requestLock);
    const bool found = hasRequest;
    pending = request;
    ::ReleaseSRWLockShared(&requestLock);
    return found;
}

void EndRequest(bool sent) noexcept {
    ::AcquireSRWLockExclusive(&requestLock);
    hasRequest = false;
    if (sent)
        sentAt = ::GetTickCount64();
    ::ReleaseSRWLockExclusive(&requestLock);
}

// a team leader lands in any world with room, so quit the team first. Nothing personal
[[nodiscard]] bool LeaveTeam(xscal::Movie& movie) noexcept {
    const std::uint64_t accountId = datamanager::ReadTeamAccountId();
    if (accountId == 0)
        return false;
    std::string json;
    const bool left = BuildLeaveTeamEventJson(accountId, json) &&
        SendUiEvent(movieapi::MovieRootOf(movie.identity()), json) == UiEventResult::Sent;
    DiagnosticLog(left ? "xScal Server.Join: left the team" : "xScal Server.Join: could not leave the team");
    return true;
}

[[nodiscard]] bool StartJoin(const JoinRequest& pending, bool ignoreTeam) noexcept {
    __try {
        const std::uintptr_t model = *modelGlobal;
        if (model == 0 || *reinterpret_cast<const std::uintptr_t*>(model) != modelVtable)
            return false;
        // The game skips the last world you picked, even if you left it since.
        auto* const lastPicked = reinterpret_cast<std::uint64_t*>(model + joinedWorldOffset);
        if (*lastPicked == pending.worldId)
            *lastPicked = 0;
        startJoin(reinterpret_cast<void*>(model), nullptr, kJoinByWorldId,
            pending.worldType, false, ignoreTeam, pending.worldId, pending.worldRegion);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

[[nodiscard]] bool QuitToMenu() noexcept {
    __try {
        const std::uintptr_t session = *sessionGlobal;
        if (session == 0)
            return false;
        quitToMenu(reinterpret_cast<void*>(session));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Call with requestLock held.
[[nodiscard]] bool IsJoinPendingLocked(std::uint64_t now) noexcept {
    const bool waiting = hasRequest && now - request.requestedAt <= kRequestLifetimeMs;
    const bool justSent = sentAt != 0 && now - sentAt < kSentDelayMs;
    return waiting || justSent;
}

// The game joins from the movie's thread, so we wait for a frame too.
class WorldJoinPatch final : public xscal::MoviePatch {
public:
    WorldJoinPatch(const char* swfName, std::atomic<bool>& loaded)
        : MoviePatch(swfName, wantFrames), loaded_(loaded) {}

    void onLoad(xscal::Movie& movie) override {
        movieIdentity_ = movie.identity();
        loaded_.store(true);
    }

    void onUnload(xscal::Movie& movie) override {
        if (movie.identity() == movieIdentity_)
            loaded_.store(false);
    }

    void onFrame(xscal::Movie& movie) override {
        JoinRequest pending;
        if (!ReadRequest(pending))
            return;
        const bool expired = ::GetTickCount64() - pending.requestedAt > kRequestLifetimeMs;
        // const bool sent = !expired && StartJoin(pending);
        const bool sent = !expired && StartJoin(pending, LeaveTeam(movie));
        EndRequest(sent);
        DiagnosticLogFormat("xScal Server.Join: %s, type %u, region %u",
            sent ? "joining" : expired ? "too late to join" : "could not join",
            static_cast<unsigned>(pending.worldType),
            static_cast<unsigned>(pending.worldRegion));
    }

private:
    std::atomic<bool>& loaded_;
    std::uintptr_t movieIdentity_{};
};

WorldJoinPatch hudJoin{"HUDMenu.swf", hudLoaded};
WorldJoinPatch mainMenuJoin{"seventysixmenu.swf", mainMenuLoaded};

}  // namespace

bool ParseWorldId(std::string_view text, std::uint64_t& worldId) noexcept {
    worldId = 0;
    if (text.empty() || text.size() > 16)
        return false;
    const char* const end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, worldId, 16);
    return parsed.ec == std::errc{} && parsed.ptr == end && worldId != 0;
}

WorldJoinResult RequestWorldJoin(
    std::uint64_t worldId,
    std::uint32_t worldType,
    std::optional<std::uint8_t> worldRegion,
    bool rejoin) noexcept {
    if (startJoin == nullptr)
        return WorldJoinResult::Unavailable;
    const bool onMainMenu = mainMenuLoaded.load();
    if (!onMainMenu && !hudLoaded.load())
        return WorldJoinResult::NotReady;
    sync::JoinedServer server;
    const bool hasServer = sync::ReadJoinedServer(server);
    if (hasServer && !onMainMenu && server.worldId == worldId && !rejoin)
        return WorldJoinResult::AlreadyInWorld;

    const std::uint64_t now = ::GetTickCount64();
    WorldJoinResult result = WorldJoinResult::Busy;
    ::AcquireSRWLockExclusive(&requestLock);
    // const bool waiting = hasRequest && now - request.requestedAt <= kRequestLifetimeMs;
    // const bool justSent = sentAt != 0 && now - sentAt < kSentDelayMs;
    if (!IsJoinPendingLocked(now)) {
        request = {worldId, worldType, worldRegion.value_or(server.worldRegion), now};
        hasRequest = true;
        result = WorldJoinResult::Queued;
    }
    ::ReleaseSRWLockExclusive(&requestLock);
    return result;
}

bool IsWorldJoinPending() noexcept {
    ::AcquireSRWLockShared(&requestLock);
    const bool pending = IsJoinPendingLocked(::GetTickCount64());
    ::ReleaseSRWLockShared(&requestLock);
    return pending;
}

bool CanLeaveWorld() noexcept {
    return quitToMenu != nullptr;
}

bool RequestWorldLeave() noexcept {
    const bool leaving = quitToMenu != nullptr && QuitToMenu();
    DiagnosticLog(leaving ? "xScal Server.Leave: leaving" : "xScal Server.Leave: could not leave");
    return leaving;
}

void InstallWorldJoin() noexcept {
    const XScalAddressLibraryV1* const library = plugins::AddressLibrary();
    std::uintptr_t quit{};
    std::uintptr_t session{};
    if (library != nullptr &&
        ResolveAddressValue(*library, XSCAL_ADDRESS_WORLD_SESSION_QUIT_TO_MENU, quit) &&
        ResolveAddressValue(*library, XSCAL_ADDRESS_WORLD_SESSION_GLOBAL, session)) {
        sessionGlobal = reinterpret_cast<const std::uintptr_t*>(session);
        quitToMenu = reinterpret_cast<QuitToMenuFn>(quit);
    } else {
        DiagnosticLog("xScal Server.Leave: no Address Library records for this game build");
    }
    std::uintptr_t start{};
    std::uintptr_t global{};
    std::uint64_t offset{};
    if (library == nullptr ||
        !ResolveAddressValue(*library, XSCAL_ADDRESS_WORLD_DATA_MODEL_START_JOIN, start) ||
        !ResolveAddressValue(*library, XSCAL_ADDRESS_WORLD_DATA_MODEL_GLOBAL, global) ||
        !ResolveAddressValue(*library, XSCAL_ADDRESS_WORLD_DATA_MODEL_VTABLE, modelVtable) ||
        library->lookupConstant == nullptr ||
        !library->lookupConstant(
            library->context, XSCAL_CONSTANT_WORLD_DATA_MODEL_JOINED_WORLD_OFFSET, &offset)) {
        DiagnosticLog("xScal Server.Join: no Address Library records for this game build");
        return;
    }
    modelGlobal = reinterpret_cast<const std::uintptr_t*>(global);
    joinedWorldOffset = static_cast<std::uintptr_t>(offset);
    startJoin = reinterpret_cast<StartJoinFn>(start);
    (void)hudJoin.install(movieapi::Interface());
    (void)mainMenuJoin.install(movieapi::Interface());
}

}  // namespace sf::modules
