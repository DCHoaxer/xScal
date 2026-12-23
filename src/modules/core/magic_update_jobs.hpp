#pragma once

#include <cstdint>

namespace sf::modules {

// Keeps the address of the game's bJobifyMagicUpdate value. Zero turns the write off.
void SetMagicUpdateSetting(std::uintptr_t valueAddress) noexcept;

// Sets bJobifyMagicUpdate to 1, so magic effects update on the job threads.
// Fallout76.ini sets it to 0, so call this after the game has read its INI files.
void TurnOnMagicUpdateJobs() noexcept;

}  // namespace sf::modules
