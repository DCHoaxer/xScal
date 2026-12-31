#pragma once

#include "datamanager/pip_boy_perks_snapshot.hpp"
#include "datamanager/pip_boy_player_info_snapshot.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sf::modules {

using PerkPointLimits = std::array<std::uint8_t, 7>;

[[nodiscard]] bool ParsePerkCardIds(std::string_view text, std::vector<std::uint16_t>& ids);

[[nodiscard]] std::string CheckPerkCardsToEquip(
    const std::vector<datamanager::PipBoyPerkCard>& cards,
    std::uint32_t playerLevel,
    bool isGhoul,
    const PerkPointLimits& limits,
    std::vector<std::uint16_t>& ids);

[[nodiscard]] std::string EquipPerkCards(std::vector<std::uint16_t> ids) noexcept;
[[nodiscard]] std::string UnequipPerkCards(std::vector<std::uint16_t> ids) noexcept;

void InstallPerkCards(
    const datamanager::ResolvedPipBoyPerksRuntime& perks,
    const datamanager::ResolvedPipBoyPlayerInfoRuntime& playerInfo) noexcept;

}  // namespace sf::modules
