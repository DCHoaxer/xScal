#include "sync/joined_server.hpp"

#include "hook/vtable_hook.hpp"
#include "platform/diagnostics.hpp"
#include "platform/native_access.hpp"

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstring>

namespace sf::sync {
namespace {

// Notification fields, same on Steam and Game Pass. The rest of it holds the
// connection ticket and key, which xScal never reads.
constexpr std::size_t kWorldIdOffset = 0x20;
constexpr std::size_t kWorldTypeOffset = 0x8C;
constexpr std::size_t kRegionOffset = 0x90;
constexpr std::size_t kWorldRegionOffset = 0x91;
constexpr std::size_t kIsOwnerOffset = 0x92;

using MatchMakeSuccessFn = std::uint64_t(__fastcall*)(void*, const std::uint8_t*);

config::MatchMakeProfile g_profile{};
std::uintptr_t g_moduleBase{};
VtableHook g_hook;
std::atomic<MatchMakeSuccessFn> g_next{};
std::atomic<bool> g_active{};

SRWLOCK g_serverLock = SRWLOCK_INIT;
JoinedServer g_server{};
bool g_hasServer{};

std::uint64_t __fastcall OnMatchMakeSuccess(void* functor, const std::uint8_t* notification) {
    std::array<std::uint8_t, kIsOwnerOffset + 1> raw{};
    if (notification != nullptr && platform::TryCopyBytes(notification, raw.data(), raw.size())) {
        JoinedServer server;
        std::memcpy(&server.worldId, raw.data() + kWorldIdOffset, sizeof(server.worldId));
        std::memcpy(&server.worldType, raw.data() + kWorldTypeOffset, sizeof(server.worldType));
        server.region = raw[kRegionOffset];
        server.worldRegion = raw[kWorldRegionOffset];
        server.isOwner = raw[kIsOwnerOffset] != 0;
        ::AcquireSRWLockExclusive(&g_serverLock);
        g_server = server;
        g_hasServer = true;
        ::ReleaseSRWLockExclusive(&g_serverLock);
    }
    return g_next.load(std::memory_order_acquire)(functor, notification);
}

// The game's own _Do_call, or a detour from outside the game image (a plugin
// that chains to it). Anything else in the slot means the IDs are wrong.
[[nodiscard]] bool IsChainableTarget(std::uintptr_t target, std::uintptr_t gameFunction) noexcept {
    if (target == gameFunction) {
        return true;
    }
    MEMORY_BASIC_INFORMATION memory{};
    if (target == 0 ||
        ::VirtualQuery(reinterpret_cast<const void*>(target), &memory, sizeof(memory)) == 0) {
        return false;
    }
    return reinterpret_cast<std::uintptr_t>(memory.AllocationBase) != g_moduleBase;
}

}  // namespace

void ConfigureJoinedServerHook(
    const config::MatchMakeProfile& profile, std::uintptr_t moduleBase) noexcept {
    g_profile = profile;
    g_moduleBase = moduleBase;
}

void InstallJoinedServerHook() noexcept {
    if (g_active.load() || g_moduleBase == 0) {
        return;
    }
    if (g_profile.successSlot == 0 || g_profile.successDoCall == 0) {
        DiagnosticLog("xScal Server: no match-make records in the Address Library; world IDs come from WorldDataModel");
        return;
    }
    const std::uintptr_t slot = g_moduleBase + g_profile.successSlot;
    const std::uintptr_t gameFunction = g_moduleBase + g_profile.successDoCall;
    std::uintptr_t current{};
    if (!platform::TryCopyBytes(reinterpret_cast<const void*>(slot), &current, sizeof(current)) ||
        !IsChainableTarget(current, gameFunction)) {
        DiagnosticLog("xScal Server: unexpected match-make slot; world IDs come from WorldDataModel");
        return;
    }
    // Set before the swap so a call right after it has somewhere to go.
    g_next.store(reinterpret_cast<MatchMakeSuccessFn>(current), std::memory_order_release);
    const VtableHookStatus status = g_hook.InstallSlot(
        g_profile.successSlot, g_moduleBase, reinterpret_cast<void*>(&OnMatchMakeSuccess));
    if (status != VtableHookStatus::Installed) {
        DiagnosticLogFormat("xScal Server: match-make hook failed: %s", VtableHookStatusName(status));
        return;
    }
    if (reinterpret_cast<std::uintptr_t>(g_hook.Original()) != current) {
        (void)g_hook.Restore();
        DiagnosticLog("xScal Server: match-make slot changed during install");
        return;
    }
    g_active.store(true);
    DiagnosticLog(current == gameFunction ?
        "xScal Server: match-make hook installed" :
        "xScal Server: match-make hook installed, chained to a plugin's hook");
}

bool IsJoinedServerHookActive() noexcept {
    return g_active.load();
}

bool ReadJoinedServer(JoinedServer& server) noexcept {
    ::AcquireSRWLockShared(&g_serverLock);
    const bool hasServer = g_hasServer;
    server = g_server;
    ::ReleaseSRWLockShared(&g_serverLock);
    return hasServer;
}

}
