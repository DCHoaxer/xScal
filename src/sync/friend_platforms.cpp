#include "sync/friend_platforms.hpp"

#include "hook/vtable_hook.hpp"
#include "platform/diagnostics.hpp"
#include "platform/native_access.hpp"

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <tuple>

namespace sf::sync {
namespace {

constexpr std::size_t kGuidLength = 36;
constexpr std::size_t kMaximumCustomData = 2048;
constexpr std::size_t kMaximumFriends = 512;
constexpr std::size_t kMaximumListed = 4096;

using CallbackFn = std::uint64_t(__fastcall*)(void*, const std::uint8_t*, const std::uint8_t*);

struct FriendPlatform final {
    std::uint64_t accountKey{};
    PlatformIdFormat format{};
};

config::PlayerPlatformsProfile g_profile{};
std::uintptr_t g_moduleBase{};

struct CallbackHook final {
    VtableHook hook;
    std::atomic<CallbackFn> next{};
    bool active{};
};

std::array<CallbackHook, std::tuple_size_v<decltype(g_profile.friendCallbackSlots)>> g_callbacks;

SRWLOCK g_friendsLock = SRWLOCK_INIT;
std::array<FriendPlatform, kMaximumFriends> g_friends{};
std::size_t g_friendCount{};
std::size_t g_nextReplaced{};

// the case differs between sources
[[nodiscard]] std::uint64_t AccountGuidKey(std::string_view guid) noexcept {
    if (guid.size() != kGuidLength) {
        return 0;
    }
    std::array<char, kGuidLength> lower{};
    for (std::size_t index = 0; index < kGuidLength; ++index) {
        const char c = guid[index];
        lower[index] = c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    return NameKey(std::string_view(lower.data(), lower.size()));
}

void StoreFriendPlatform(std::uint64_t accountKey, PlatformIdFormat format) noexcept {
    ::AcquireSRWLockExclusive(&g_friendsLock);
    std::size_t index = 0;
    while (index < g_friendCount && g_friends[index].accountKey != accountKey) {
        ++index;
    }
    if (index == g_friendCount) {
        if (g_friendCount < kMaximumFriends) {
            ++g_friendCount;
        } else {
            index = g_nextReplaced;
            g_nextReplaced = (g_nextReplaced + 1) % kMaximumFriends;
        }
    }
    g_friends[index] = {accountKey, format};
    ::ReleaseSRWLockExclusive(&g_friendsLock);
}

void ReadFriendUpdate(const std::uint8_t* update) noexcept {
    struct MsvcString final {
        std::array<char, 16> buffer;
        std::size_t size;
        std::size_t capacity;
    } value{};
    const char* guidText{};
    std::array<char, kGuidLength + 1> guid{};
    if (update == nullptr ||
        !platform::TryCopyBytes(update + g_profile.friendAccountGuidOffset, &guidText, sizeof(guidText)) ||
        guidText == nullptr || !platform::TryCopyBytes(guidText, guid.data(), guid.size()) ||
        guid[kGuidLength] != '\0' ||
        !platform::TryCopyBytes(update + g_profile.friendStatusOffset, &value, sizeof(value)) ||
        value.capacity <= 15 || value.capacity < value.size || value.size == 0 ||
        value.size > kMaximumCustomData) {
        return;
    }
    const std::uint64_t accountKey = AccountGuidKey({guid.data(), kGuidLength});
    const char* data{};
    std::memcpy(&data, value.buffer.data(), sizeof(data));
    std::array<char, kMaximumCustomData> text;
    if (accountKey == 0 || data == nullptr ||
        !platform::TryCopyBytes(data, text.data(), value.size)) {
        return;
    }
    const PlatformIdFormat format = ReadStatusPlatform({text.data(), value.size});
    if (format == PlatformIdFormat::SteamId64 || format == PlatformIdFormat::Hex40) {
        StoreFriendPlatform(accountKey, format);
    }
}

// read first, the game's function may move the strings out
std::uint64_t __fastcall OnFriendUpdate(
    void* functor, const std::uint8_t* update, const std::uint8_t* unused) {
    ReadFriendUpdate(update);
    return g_callbacks[0].next.load(std::memory_order_acquire)(functor, update, unused);
}

template <std::size_t kIndex>
std::uint64_t __fastcall OnFriendsList(
    void* functor, const std::uint8_t* response, const std::uint8_t* friends) {
    std::array<std::uintptr_t, 2> range{};
    if (friends != nullptr && platform::TryCopyBytes(friends, range.data(), sizeof(range)) &&
        range[0] != 0 && range[1] > range[0] && (range[1] - range[0]) % g_profile.friendSize == 0 &&
        (range[1] - range[0]) / g_profile.friendSize <= kMaximumListed) {
        for (std::uintptr_t entry = range[0]; entry != range[1]; entry += g_profile.friendSize) {
            ReadFriendUpdate(reinterpret_cast<const std::uint8_t*>(entry));
        }
    }
    return g_callbacks[kIndex].next.load(std::memory_order_acquire)(functor, response, friends);
}

constexpr std::array<CallbackFn, std::tuple_size_v<decltype(g_callbacks)>> kReplacements{
    &OnFriendUpdate, &OnFriendsList<1>, &OnFriendsList<2>, &OnFriendsList<3>, &OnFriendsList<4>};

[[nodiscard]] bool IsCode(std::uintptr_t address) noexcept {
    MEMORY_BASIC_INFORMATION memory{};
    return address != 0 &&
        ::VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != 0 &&
        memory.State == MEM_COMMIT &&
        (memory.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                              PAGE_EXECUTE_WRITECOPY)) != 0;
}

void InstallCallbackHook(
    CallbackHook& callback, std::uintptr_t slotOffset, CallbackFn replacement) noexcept {
    std::uintptr_t current{};
    if (callback.active ||
        !platform::TryCopyBytes(reinterpret_cast<const void*>(g_moduleBase + slotOffset),
            &current, sizeof(current)) ||
        !IsCode(current)) {
        return;
    }
    // set before the swap so a call right after it has somewhere to go
    callback.next.store(reinterpret_cast<CallbackFn>(current), std::memory_order_release);
    const VtableHookStatus status = callback.hook.InstallSlot(
        slotOffset, g_moduleBase, reinterpret_cast<void*>(replacement));
    if (status != VtableHookStatus::Installed) {
        DiagnosticLogFormat("xScal Server: friend update hook failed: %s", VtableHookStatusName(status));
        return;
    }
    if (reinterpret_cast<std::uintptr_t>(callback.hook.Original()) != current) {
        (void)callback.hook.Restore();
        DiagnosticLog("xScal Server: friend update slot changed during install");
        return;
    }
    callback.active = true;
}

}  // namespace

PlatformIdFormat ReadStatusPlatform(std::string_view customData) noexcept {
    constexpr std::string_view kKey = R"("PlatformAccountId")";
    const std::size_t key = customData.find(kKey);
    if (key == std::string_view::npos) {
        return PlatformIdFormat::None;
    }
    std::string_view rest = customData.substr(key + kKey.size());
    const std::size_t value = rest.find_first_not_of(" \t\r\n:");
    if (value == std::string_view::npos || rest[value] != '"') {
        return PlatformIdFormat::None;
    }
    rest.remove_prefix(value + 1);
    const std::size_t end = rest.find('"');
    return end == std::string_view::npos ? PlatformIdFormat::None
                                         : ClassifyPlatformId(rest.substr(0, end));
}

PlatformIdFormat FindFriendPlatform(std::string_view accountGuid) noexcept {
    const std::uint64_t accountKey = AccountGuidKey(accountGuid);
    PlatformIdFormat format{};
    if (accountKey == 0) {
        return format;
    }
    ::AcquireSRWLockShared(&g_friendsLock);
    for (std::size_t index = 0; index < g_friendCount; ++index) {
        if (g_friends[index].accountKey == accountKey) {
            format = g_friends[index].format;
            break;
        }
    }
    ::ReleaseSRWLockShared(&g_friendsLock);
    return format;
}

void ConfigureFriendPlatformsHook(
    const config::PlayerPlatformsProfile& profile, std::uintptr_t moduleBase) noexcept {
    g_profile = profile;
    g_moduleBase = moduleBase;
}

void InstallFriendPlatformsHook() noexcept {
    if (g_moduleBase == 0) {
        return;
    }
    if (g_profile.friendSize == 0) {
        DiagnosticLog("xScal Server: no player platform records in the Address Library; platforms are unknown");
        return;
    }
    for (std::size_t index = 0; index < g_callbacks.size(); ++index) {
        InstallCallbackHook(g_callbacks[index], g_profile.friendCallbackSlots[index], kReplacements[index]);
    }
}

}  // namespace sf::sync
