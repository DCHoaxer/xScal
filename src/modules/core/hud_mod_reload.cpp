#include "modules/core/hud_mod_reload.hpp"

#include "api/scaleform_movie_interface.hpp"
#include "platform/diagnostics.hpp"
#include "plugins/plugins.hpp"
#include "xscal/address_ids.h"
#include "xscal/movie.hpp"
#include "xscal/plugin_api.h"

#include <Windows.h>

#include <atomic>
#include <cstdint>

namespace sf::modules {
namespace {

// UIMessageQueue::AddMessage(queue, BSFixedString* menu, type) (Steam 1.7.28.11
// 0x14324EAF0). UI::ProcessMessages (0x143245330) handles the queued messages
// on the next UI update. Type 4 takes the menu off the menu stack and destroys
// it, even a menu that a plain hide (3) keeps alive; type 1 then creates it
// again through its registered creator.
using AddMessageFn = void(__fastcall*)(void* queue, void** menuName, std::uint32_t type);
using MakeFixedStringFn = void*(__fastcall*)(void** out, const char* text);
using ReleaseFixedStringFn = void(__fastcall*)(void** string);

constexpr std::uint32_t kShowMessage = 1;
constexpr std::uint32_t kDestroyMessage = 4;

// Time after the last request before the HUD is rebuilt, so switching several
// mods in a row rebuilds it once.
constexpr std::uint64_t kRebuildDelayMs = 600;

struct GameFunctions final {
    AddMessageFn addMessage{};
    void* const* messageQueue{};
    MakeFixedStringFn makeFixedString{};
    ReleaseFixedStringFn releaseFixedString{};
};

GameFunctions game{};
bool resolved = false;
bool missing = false;

// GetTickCount64 of the last request, 0 when none is pending.
std::atomic<std::uint64_t> requestedAt{0};

template <class T>
[[nodiscard]] bool Resolve(const XScalAddressLibraryV1& library, std::uint64_t id, T& value) noexcept {
    std::uintptr_t address{};
    if (library.resolveAddress == nullptr || !library.resolveAddress(library.context, id, &address) ||
        address == 0)
        return false;
    value = reinterpret_cast<T>(address);
    return true;
}

[[nodiscard]] bool ResolveGame() noexcept {
    if (resolved || missing)
        return resolved;
    const XScalAddressLibraryV1* const library = plugins::AddressLibrary();
    resolved = library != nullptr &&
        Resolve(*library, XSCAL_ADDRESS_LOOK_EDITOR_UI_ADD_MESSAGE, game.addMessage) &&
        Resolve(*library, XSCAL_ADDRESS_LOOK_EDITOR_UI_MESSAGE_QUEUE, game.messageQueue) &&
        Resolve(*library, XSCAL_ADDRESS_FAVORITES_VISIBLE_CREATE_FIXED_STRING, game.makeFixedString) &&
        Resolve(*library, XSCAL_ADDRESS_FAVORITES_VISIBLE_RELEASE_FIXED_STRING, game.releaseFixedString);
    missing = !resolved;
    if (missing)
        DiagnosticLog("xScal HUD mods: no Address Library records for the UI message queue; HUD mod changes "
                      "apply when the HUD is made again");
    return resolved;
}

// Holds no C++ objects with destructors, for __try.
[[nodiscard]] bool PostRebuildMessages() noexcept {
    __try {
        void* const queue = *game.messageQueue;
        if (queue == nullptr)
            return false;
        void* name = nullptr;
        game.makeFixedString(&name, "HUDMenu");
        game.addMessage(queue, &name, kDestroyMessage);
        game.addMessage(queue, &name, kShowMessage);
        game.releaseFixedString(&name);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

class HudModReloadPatch final : public xscal::MoviePatch {
public:
    HudModReloadPatch() : MoviePatch("HUDMenu.swf", wantFrames) {}

    void onLoad(xscal::Movie& movie) override {
        movieIdentity_ = movie.identity();
        if (rebuildPosted_)
            DiagnosticLog("xScal HUD mods: the HUD was made again");
        rebuildPosted_ = false;
        // The new HUD reads hudmodloader.ini itself.
        requestedAt.store(0, std::memory_order_release);
    }

    void onUnload(xscal::Movie& movie) override {
        if (movie.identity() == movieIdentity_)
            movieIdentity_ = 0;
    }

    void onFrame(xscal::Movie& movie) override {
        const std::uint64_t at = requestedAt.load(std::memory_order_acquire);
        if (at == 0 || movie.identity() != movieIdentity_ || ::GetTickCount64() - at < kRebuildDelayMs)
            return;
        // A request made meanwhile moved the time; it is handled later.
        std::uint64_t expected = at;
        if (!requestedAt.compare_exchange_strong(expected, 0, std::memory_order_acq_rel))
            return;
        if (!ResolveGame())
            return;
        if (PostRebuildMessages()) {
            rebuildPosted_ = true;
            DiagnosticLog("xScal HUD mods: rebuilding the HUD");
        } else {
            DiagnosticLog("xScal HUD mods: could not queue the HUD rebuild");
        }
    }

private:
    std::uintptr_t movieIdentity_{};
    bool rebuildPosted_{};
};

HudModReloadPatch hudModReloadPatch;

}  // namespace

void RequestHudRebuild() noexcept {
    // 0 means no request, so a tick count of 0 is moved to 1.
    const std::uint64_t now = ::GetTickCount64();
    requestedAt.store(now != 0 ? now : 1, std::memory_order_release);
}

void InstallHudModReload() noexcept {
    (void)hudModReloadPatch.install(movieapi::Interface());
}

}  // namespace sf::modules
