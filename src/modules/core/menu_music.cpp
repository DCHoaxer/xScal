#include "modules/core/menu_music.hpp"

#include "modules/core/address_resolve.hpp"
#include "modules/core/music_location.hpp"
#include "platform/diagnostics.hpp"
#include "plugins/plugin_info.hpp"
#include "plugins/plugins.hpp"
#include "xscal/address_ids.h"
#include "xscal/plugin_api.h"

#include <Windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>

// The main menu starts its music by resource ID from the path in sMainMenuMusic whenever its
// BSSoundHandle is not playing, and reads that path again each time. Another track is played by
// pointing the setting at it and stopping the handle, so the menu itself starts that track; the
// menu's own path goes back the same way. The credits track and the tracks plugins name are the
// game's own files, so the resource index already has them. A track inside a plugin DLL is served by
// music_location.cpp.

namespace sf::modules {
namespace {

constexpr char kCreditsTrack[] = "Data\\Music\\Special\\MUS_76_Special_MainTheme_Nuka.xwm";

struct GameAddresses final {
    // char* value of the sMainMenuMusic:General setting.
    const char** mainMenuMusicPath;
    void* mainMenuMusicHandle;
    // BSSoundHandle::Stop(handle*): queues a stop command and keeps the sound ID.
    bool(__fastcall* stopSound)(void* handle);
};

std::mutex stateMutex;
GameAddresses addresses{};
bool addressesResolved = false;
bool addressesMissing = false;
// What the last call asked for.
bool lastCreditsOpen = false;
std::string lastPluginFile;
// How far the menu turns its music down, in 1/100 dB. The menu copies uMainMenuMusicAttnmB here when
// it opens and uses the copy for every track it starts. Null when it was not found.
std::uint16_t* menuAttenuation = nullptr;
bool attenuationSearched = false;
bool attenuationRemoved = false;
std::uint16_t normalAttenuation = 0;
// The path xScal put into the setting, null while the menu's own path is there.
const char* playedPath = nullptr;
const char* replacedPath = nullptr;

template <typename T>
bool resolve(const XScalAddressLibraryV1& library, std::uint64_t id, T& value) noexcept {
    std::uintptr_t address{};
    if (!ResolveAddressValue(library, id, address)) {
        return false;
    }
    value = reinterpret_cast<T>(address);
    return true;
}

bool resolveAddresses() noexcept {
    const XScalAddressLibraryV1* library = plugins::AddressLibrary();
    if (library == nullptr) {
        return false;
    }
    return resolve(*library, XSCAL_ADDRESS_ALL_THEMES_MAIN_MENU_MUSIC_VALUE, addresses.mainMenuMusicPath) &&
        resolve(*library, XSCAL_ADDRESS_MAIN_MENU_MUSIC_HANDLE, addresses.mainMenuMusicHandle) &&
        resolve(*library, XSCAL_ADDRESS_SOUND_HANDLE_STOP, addresses.stopSound);
}

// The returned path stays valid until process exit, because the setting points at it.
const char* pluginTrackPath(std::string_view pluginFile) {
    const std::span<const std::uint8_t> music = plugins::PluginMusic(pluginFile);
    std::string gameTrack =
        plugins::FindGameTrack({reinterpret_cast<const char*>(music.data()), music.size()});
    if (gameTrack.empty()) {
        return AddMusicTrack(music);
    }
    static std::set<std::string> gameTracks;
    return gameTracks.insert(std::move(gameTrack)).first->c_str();
}

bool isSeasonTheme(std::string_view path) noexcept {
    constexpr std::string_view kFolder = "\\challengepass\\";
    return std::search(path.begin(), path.end(), kFolder.begin(), kFolder.end(), [](char left, char right) {
        return (left >= 'A' && left <= 'Z' ? static_cast<char>(left - 'A' + 'a') : left) == right;
    }) != path.end();
}

std::uintptr_t ripTarget(const std::uint8_t* displacement) noexcept {
    std::int32_t offset{};
    std::memcpy(&offset, displacement, sizeof(offset));
    return reinterpret_cast<std::uintptr_t>(displacement) + sizeof(offset) + static_cast<std::intptr_t>(offset);
}

// The copy has no Address Library record. The menu's constructor fills it with
//   movzx eax, word [setting]      0F B7 05 rel32
//   mov word [copy], ax            66 89 05 rel32
// and the setting is two objects after sMainMenuMusic, 0x20 bytes each: {vtable, value, default, name}.
std::uint16_t* findMenuAttenuation() noexcept {
    const auto image = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + static_cast<std::uintptr_t>(dos->e_lfanew));
    const std::uintptr_t imageEnd = image + headers->OptionalHeader.SizeOfImage;
    constexpr char kSettingName[] = "uMainMenuMusicAttnmB:General";
    const std::uintptr_t setting = reinterpret_cast<std::uintptr_t>(addresses.mainMenuMusicPath) + 0x40;
    const std::uintptr_t name = *reinterpret_cast<const std::uintptr_t*>(setting + 0x10);
    if (name < image || name > imageEnd - sizeof(kSettingName) ||
        std::memcmp(reinterpret_cast<const void*>(name), kSettingName, sizeof(kSettingName)) != 0) {
        return nullptr;
    }
    constexpr std::size_t kCodeSize = 14;
    const std::uintptr_t codeStart = image + headers->OptionalHeader.BaseOfCode;
    const std::uintptr_t codeEnd = codeStart + headers->OptionalHeader.SizeOfCode;
    for (std::uintptr_t at = codeStart; at < codeEnd;) {
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQuery(reinterpret_cast<const void*>(at), &region, sizeof(region)) == 0) {
            break;
        }
        const std::uintptr_t regionEnd = (std::min)(
            reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize, codeEnd);
        constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (region.State == MEM_COMMIT && (region.Protect & kReadable) != 0 && (region.Protect & PAGE_GUARD) == 0) {
            const auto* const end = reinterpret_cast<const std::uint8_t*>(regionEnd);
            for (const auto* code = reinterpret_cast<const std::uint8_t*>(at); code + kCodeSize <= end; ++code) {
                if (code[0] != 0x0F || code[1] != 0xB7 || code[2] != 0x05 || code[7] != 0x66 ||
                    code[8] != 0x89 || code[9] != 0x05 || ripTarget(code + 3) != setting) {
                    continue;
                }
                const std::uintptr_t copy = ripTarget(code + 10);
                // Has to be the game's data, after its code.
                return copy >= codeEnd && copy < imageEnd - sizeof(std::uint16_t)
                    ? reinterpret_cast<std::uint16_t*>(copy) : nullptr;
            }
        }
        at = regionEnd;
    }
    return nullptr;
}

// The season themes are about 12 dB quieter than the menu themes. Without the menu's attenuation, 8 dB
// by default, they come close; the game has no way to play a track louder than its file.
void removeAttenuation(bool remove) noexcept {
    if (remove == attenuationRemoved) {
        return;
    }
    if (!attenuationSearched) {
        attenuationSearched = true;
        menuAttenuation = findMenuAttenuation();
        if (menuAttenuation == nullptr) {
            DiagnosticLog("xScal menu music: menu volume not found, season themes play at the menu's volume");
        }
    }
    if (menuAttenuation == nullptr) {
        return;
    }
    if (remove) {
        normalAttenuation = *menuAttenuation;
    }
    *menuAttenuation = remove ? std::uint16_t{0} : normalAttenuation;
    attenuationRemoved = remove;
}

// path is null for the menu's own music.
void playPath(const char* path) noexcept {
    if (path == playedPath) {
        return;
    }
    if (path != nullptr && !addressesResolved) {
        if (addressesMissing) {
            return;
        }
        addressesResolved = resolveAddresses();
        if (!addressesResolved) {
            addressesMissing = true;
            DiagnosticLog("xScal menu music: the Address Library has no records for this game build");
            return;
        }
    }
    // Something else replaced the setting while xScal's track was in it, so its value stays.
    if (playedPath != nullptr && *addresses.mainMenuMusicPath != playedPath) {
        playedPath = nullptr;
        replacedPath = nullptr;
        removeAttenuation(false);
        if (path == nullptr) {
            return;
        }
    }
    if (playedPath == nullptr) {
        replacedPath = *addresses.mainMenuMusicPath;
    }
    *addresses.mainMenuMusicPath = path != nullptr ? path : replacedPath;
    removeAttenuation(path != nullptr && isSeasonTheme(path));
    // Stop keeps the handle's sound ID. Once the audio thread has removed the sound, the menu's
    // per-frame update sees the handle idle and starts the new path on it.
    addresses.stopSound(addresses.mainMenuMusicHandle);
    playedPath = path;
}

}  // namespace

void SetMenuMusic(bool creditsOpen, std::string_view pluginFile) noexcept {
    const std::lock_guard lock{stateMutex};
    if (creditsOpen == lastCreditsOpen && pluginFile == lastPluginFile) {
        return;
    }
    try {
        lastPluginFile = pluginFile;
        lastCreditsOpen = creditsOpen;
        playPath(creditsOpen ? kCreditsTrack
            : pluginFile.empty() ? nullptr : pluginTrackPath(pluginFile));
    } catch (...) {
        playPath(nullptr);
    }
}

}  // namespace sf::modules
