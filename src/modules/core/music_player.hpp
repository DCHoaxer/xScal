#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace sf::modules {

enum class MusicResult {
    Playing,
    // no addresses for this game build
    Unavailable,
    // the game has not loaded its sound categories yet
    NotReady,
};

// Turns "Data/Music/76/a.xwm" into "Music\76\a.xwm". False for anything that isn't an .xwm in Music.
[[nodiscard]] bool ReadMusicPath(std::string_view text, std::string& path);

// Any thread. Fades out the track of the last call. path comes from ReadMusicPath, volume is 0 to 1.
// muteGameMusic silences the game's own music until the track ends.
[[nodiscard]] MusicResult PlayMusic(
    const std::string& path, float volume, bool loop, bool muteGameMusic) noexcept;

// Any thread. False when nothing was playing.
bool StopMusic(std::uint16_t fadeMilliseconds) noexcept;

// Any thread.
[[nodiscard]] bool IsMusicPlaying() noexcept;

void UpdateMusic() noexcept;

}  // namespace sf::modules
