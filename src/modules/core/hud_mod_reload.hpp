#pragma once

namespace sf::modules {

// Rebuilds the HUD so HUD Mod Loader loads the mods hudmodloader.ini lists
// now. The HUD menu is destroyed and opened again; the new HUD loads its SWF
// and every HUD mod from scratch, so nothing a switched-off mod changed in the
// HUD is left. Requests are combined: the HUD is rebuilt once, 600 ms
// after the last one, on the HUD movie's frame. A request made while there is
// no HUD does nothing: the next HUD reads hudmodloader.ini itself. Callable
// from any thread. See RE/hud_mod_switch.md.
void RequestHudRebuild() noexcept;

void InstallHudModReload() noexcept;

}  // namespace sf::modules
