#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

// Turns BA2 mods on and off and changes their load order while the game runs.
// The order and the archives that are on are written to sResourceArchive2List in
// Fallout76Custom.ini (Project76Custom.ini on Game Pass); archives that are off are kept in Data\XSCAL\Ba2Mods.ini
// so they keep their place. See RE/ba2_runtime_archives.md.
namespace sf::modules {

struct Ba2ModRow final {
    // File name without .ba2.
    std::string name;
    bool enabled{};
    // The file is not in Data; the archive is off and cannot be turned on.
    bool missing{};
};

// The mod archives in load order: the archives of sResourceArchive2List that are
// not the game's own, the ones turned off from the panel, then other .ba2 files
// in Data that no INI lists.
[[nodiscard]] std::vector<Ba2ModRow> ListBa2Mods();

[[nodiscard]] std::vector<std::string> ListUnlistedArchives();

[[nodiscard]] std::vector<std::wstring> ListLoadedModArchives();

// Empty, or what the last change is doing or why it failed, for the panel. failed is set when
// the text is an error.
[[nodiscard]] std::string Ba2ModStatus(bool& failed);

// Turns the archive at index of ListBa2Mods on or off. An archive whose file is not in Data is
// not turned on; Ba2ModStatus then names it. False when nothing changed.
bool ToggleBa2Mod(std::size_t index) noexcept;

// Moves the archive at index one place up (-1) or down (1) in the load order.
// False when nothing changed.
bool MoveBa2Mod(std::size_t index, int step) noexcept;

// Adds an archive to the end of the load order, turned on, or turned off when its file is not
// in Data; ".ba2" is added when the name has no extension. An archive already in the list is
// turned on instead, when its file is in Data. row is its index in
// ListBa2Mods. False with the reason in Ba2ModStatus when the name cannot be used or the INI
// cannot be written.
bool AddBa2Mod(std::string_view name, std::size_t& row) noexcept;

// Takes the archive at index of ListBa2Mods out of the list and sResourceArchive2List. It is kept
// as a "-" line in Ba2Mods.ini, so its file in Data is not listed again until AddBa2Mod adds the
// name back. False when nothing changed.
bool DeleteBa2Mod(std::size_t index) noexcept;

// Called every frame on the thread that presents (the game's render thread):
// registers archives that were turned on and rewrites the game's file index
// entries that a change affects, a batch per frame. All game calls of this
// module run here.
void ApplyBa2ModChanges() noexcept;

}  // namespace sf::modules
