#include "modules/core/music_player.hpp"

#include "modules/core/address_resolve.hpp"
#include "platform/diagnostics.hpp"
#include "plugins/plugins.hpp"
#include "xscal/address_ids.h"
#include "xscal/plugin_api.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

// Plays tracks the way the main menu and the radio do.

namespace sf::modules {
namespace {

// AudioCategoryMUS in SeventySix.esm, the one behind the Music slider.
constexpr std::uint32_t kMusicCategoryForm = 0x00071E64;
constexpr std::size_t kCategoryInterfaceOffset = 0x38;
// in the interface: the slider's value, 0 to 1
constexpr std::size_t kCategoryVolumeOffset = 0x18;
// what the main menu passes for its music
constexpr std::uint32_t kSoundFlags = 0x30;
constexpr std::uint8_t kSoundPriority = 0x80;
constexpr std::uint16_t kReplaceFadeMilliseconds = 500;
constexpr ULONGLONG kLoopCheckMilliseconds = 15;
// A track that ends sooner than this is missing or broken.
constexpr ULONGLONG kShortestLoopMilliseconds = 500;
constexpr ULONGLONG kMuteStepMilliseconds = 50;
constexpr float kMuteFadeMilliseconds = 400.0F;
constexpr float kUnmuteFadeMilliseconds = 1500.0F;

struct SoundHandle final {
    std::int32_t id = -1;
    std::uint8_t unknown = 0;
    std::uint8_t state = 0;
    std::uint16_t padding = 0;
};
static_assert(sizeof(SoundHandle) == 8);

struct ResourceId final {
    std::uint32_t values[4]{};
};

struct GameAddresses final {
    void* const* soundManager;
    void*(__fastcall* lookupForm)(std::uint32_t formId);
    void*(__fastcall* buildResourceId)(ResourceId* id, const char* path);
    void(__fastcall* createSound)(void* manager, SoundHandle* handle, const ResourceId* id,
                                  std::uint32_t flags, std::uint8_t priority, const char* path);
    bool(__fastcall* play)(SoundHandle* handle);
    bool(__fastcall* isRegistered)(const SoundHandle* handle);
    void(__fastcall* setCategory)(SoundHandle* handle, void* category, std::uint16_t milliseconds);
    bool(__fastcall* setVolume)(SoundHandle* handle, float volume);
    // The game makes fades shorter than 100 ms last 100 ms. Clears the handle.
    bool(__fastcall* fadeOutAndRelease)(SoundHandle* handle, std::uint16_t milliseconds);
    void(__fastcall* setCategoryVolume)(void* const* category, float volume);
};

struct GameMusicMute final {
    // the player's slider
    float slider = 1.0F;
    // what we set last
    float written = 1.0F;
    float level = 1.0F;
    bool wanted = false;
    ULONGLONG nextStep = 0;
};

std::mutex musicMutex;
GameAddresses addresses{};
bool addressesResolved = false;
bool addressesMissing = false;
SoundHandle music;
std::string musicPath;
float musicVolume = 1.0F;
bool usesMusicCategory = true;
GameMusicMute mute;
std::atomic<bool> muteActive{false};
ULONGLONG startedAt = 0;
std::atomic<bool> looping{false};
std::atomic<ULONGLONG> nextLoopCheck{0};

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
    if (addressesResolved || addressesMissing) {
        return addressesResolved;
    }
    const XScalAddressLibraryV1* library = plugins::AddressLibrary();
    if (library == nullptr) {
        return false;
    }
    addressesResolved =
        resolve(*library, XSCAL_ADDRESS_SOUND_MANAGER_SLOT, addresses.soundManager) &&
        resolve(*library, XSCAL_ADDRESS_LOOKUP_FORM_BY_RUNTIME_ID, addresses.lookupForm) &&
        resolve(*library, XSCAL_ADDRESS_BUILD_RESOURCE_ID, addresses.buildResourceId) &&
        resolve(*library, XSCAL_ADDRESS_CREATE_SOUND_FROM_RESOURCE_ID, addresses.createSound) &&
        resolve(*library, XSCAL_ADDRESS_SOUND_HANDLE_PLAY, addresses.play) &&
        resolve(*library, XSCAL_ADDRESS_SOUND_HANDLE_IS_REGISTERED, addresses.isRegistered) &&
        resolve(*library, XSCAL_ADDRESS_SOUND_HANDLE_SET_CATEGORY, addresses.setCategory) &&
        resolve(*library, XSCAL_ADDRESS_SOUND_HANDLE_SET_VOLUME, addresses.setVolume) &&
        resolve(*library, XSCAL_ADDRESS_SOUND_HANDLE_FADE_OUT, addresses.fadeOutAndRelease);
    if (!resolve(*library, XSCAL_ADDRESS_SET_SOUND_CATEGORY_VOLUME, addresses.setCategoryVolume)) {
        addresses.setCategoryVolume = nullptr;
    }
    if (!addressesResolved) {
        addressesMissing = true;
        DiagnosticLog("xScal music: the Address Library has no records for this game build");
    }
    return addressesResolved;
}

// Without the category the track would ignore the Music slider.
void* musicCategory() noexcept {
    auto* const form = static_cast<std::byte*>(addresses.lookupForm(kMusicCategoryForm));
    return form != nullptr ? form + kCategoryInterfaceOffset : nullptr;
}

float readMusicSlider(const void* category) noexcept {
    return *reinterpret_cast<const float*>(
        static_cast<const std::byte*>(category) + kCategoryVolumeOffset);
}

bool startMute() noexcept {
    if (!muteActive.load(std::memory_order_relaxed)) {
        const float slider = readMusicSlider(musicCategory());
        if (addresses.setCategoryVolume == nullptr || !(slider >= 0.0F && slider <= 1.0F)) {
            return false;
        }
        mute = {};
        mute.slider = slider;
        mute.written = slider;
        muteActive.store(true, std::memory_order_relaxed);
    }
    mute.wanted = true;
    return true;
}

void updateMute(ULONGLONG now, bool trackPlaying) noexcept {
    if (now < mute.nextStep) {
        return;
    }
    mute.nextStep = now + kMuteStepMilliseconds;
    void* const category = musicCategory();
    // someone moved the slider, it's theirs now
    if (category == nullptr || readMusicSlider(category) != mute.written) {
        muteActive.store(false, std::memory_order_relaxed);
        return;
    }
    const bool silent = mute.wanted && trackPlaying;
    const float step = static_cast<float>(kMuteStepMilliseconds) /
        (silent ? -kMuteFadeMilliseconds : kUnmuteFadeMilliseconds);
    const float level = std::clamp(mute.level + step, 0.0F, 1.0F);
    if (level != mute.level) {
        mute.level = level;
        mute.written = level == 1.0F ? mute.slider : mute.slider * level;
        addresses.setCategoryVolume(&category, mute.written);
    }
    if (!silent && level == 1.0F) {
        muteActive.store(false, std::memory_order_relaxed);
    }
}

bool startTrack() noexcept {
    void* const manager = *addresses.soundManager;
    void* const category = manager != nullptr ? musicCategory() : nullptr;
    if (category == nullptr) {
        return false;
    }
    ResourceId id;
    addresses.buildResourceId(&id, musicPath.c_str());
    addresses.createSound(manager, &music, &id, kSoundFlags, kSoundPriority, nullptr);
    if (usesMusicCategory) {
        addresses.setCategory(&music, category, 0);
    }
    addresses.setVolume(&music, musicVolume);
    addresses.play(&music);
    startedAt = GetTickCount64();
    return true;
}

char lowerCase(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

bool equalsIgnoringCase(std::string_view left, std::string_view right) noexcept {
    return std::equal(left.begin(), left.end(), right.begin(), right.end(),
        [](char a, char b) { return lowerCase(a) == lowerCase(b); });
}

}  // namespace

bool ReadMusicPath(std::string_view text, std::string& path) {
    constexpr std::string_view kDataFolder = "Data\\";
    constexpr std::string_view kMusicFolder = "Music\\";
    constexpr std::string_view kExtension = ".xwm";
    path.assign(text);
    std::replace(path.begin(), path.end(), '/', '\\');
    if (equalsIgnoringCase(std::string_view{path}.substr(0, kDataFolder.size()), kDataFolder)) {
        path.erase(0, kDataFolder.size());
    }
    const std::string_view view{path};
    return view.size() > kMusicFolder.size() + kExtension.size() && view.size() < MAX_PATH &&
        equalsIgnoringCase(view.substr(0, kMusicFolder.size()), kMusicFolder) &&
        equalsIgnoringCase(view.substr(view.size() - kExtension.size()), kExtension) &&
        view.find("..") == std::string_view::npos;
}

MusicResult PlayMusic(
    const std::string& path, float volume, bool loop, bool muteGameMusic) noexcept {
    const std::lock_guard lock{musicMutex};
    if (!resolveAddresses()) {
        return MusicResult::Unavailable;
    }
    if (*addresses.soundManager == nullptr || musicCategory() == nullptr) {
        return MusicResult::NotReady;
    }
    looping.store(false, std::memory_order_relaxed);
    addresses.fadeOutAndRelease(&music, kReplaceFadeMilliseconds);
    music = {};
    try {
        musicPath = path;
    } catch (...) {
        return MusicResult::NotReady;
    }
    if (!muteGameMusic || !startMute()) {
        mute.wanted = false;
    }
    // the category gets silenced, so play outside it with the slider's value
    usesMusicCategory = !muteActive.load(std::memory_order_relaxed);
    musicVolume = usesMusicCategory ? volume : volume * mute.slider;
    if (!startTrack()) {
        return MusicResult::NotReady;
    }
    looping.store(loop, std::memory_order_relaxed);
    return MusicResult::Playing;
}

bool StopMusic(std::uint16_t fadeMilliseconds) noexcept {
    const std::lock_guard lock{musicMutex};
    looping.store(false, std::memory_order_relaxed);
    if (!addressesResolved || !addresses.isRegistered(&music)) {
        return false;
    }
    addresses.fadeOutAndRelease(&music, fadeMilliseconds);
    music = {};
    return true;
}

bool IsMusicPlaying() noexcept {
    const std::lock_guard lock{musicMutex};
    // a looped track is between two rounds when its sound is gone
    return addressesResolved &&
        (looping.load(std::memory_order_relaxed) || addresses.isRegistered(&music));
}

void UpdateMusic() noexcept {
    if (!looping.load(std::memory_order_relaxed) && !muteActive.load(std::memory_order_relaxed)) {
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (now < nextLoopCheck.load(std::memory_order_relaxed)) {
        return;
    }
    const std::unique_lock lock{musicMutex, std::try_to_lock};
    if (!lock.owns_lock()) {
        return;
    }
    nextLoopCheck.store(now + kLoopCheckMilliseconds, std::memory_order_relaxed);
    const bool registered = addresses.isRegistered(&music);
    const bool looped = looping.load(std::memory_order_relaxed);
    if (muteActive.load(std::memory_order_relaxed)) {
        updateMute(now, registered || looped);
    }
    if (registered || !looped) {
        return;
    }
    if (now - startedAt < kShortestLoopMilliseconds) {
        looping.store(false, std::memory_order_relaxed);
        DiagnosticLog("xScal music: a looped track ended right after it started, check its path");
        return;
    }
    if (!startTrack()) {
        looping.store(false, std::memory_order_relaxed);
    }
}

}  // namespace sf::modules
