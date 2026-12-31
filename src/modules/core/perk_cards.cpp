#include "modules/core/perk_cards.hpp"

#include "datamanager/local_player.hpp"
#include "datamanager/pip_boy_player_info_snapshot.hpp"
#include "modules/core/address_resolve.hpp"
#include "platform/diagnostics.hpp"
#include "platform/native_access.hpp"
#include "plugins/plugins.hpp"
#include "xscal/address_ids.h"

#include <Windows.h>

#include <algorithm>
#include <charconv>

namespace sf::modules {
namespace {

using datamanager::PipBoyPerkCard;

// 0x141AEDD80 and 0x141AEDDD0 on Steam 1.7.28.16
using ChangePerkCardFn = bool(__fastcall*)(std::uintptr_t player, std::uint16_t uniqueId, bool send);
// 0x141AEDC20
using SendPerkCardsFn = void(__fastcall*)(std::uintptr_t player);
// 0x140EE4B80
using GetPointLimitFn = std::uint8_t(__fastcall*)(std::uintptr_t player, std::uint8_t special);
using IsGhoulFn = bool(__fastcall*)(std::uintptr_t player);

ChangePerkCardFn equipCard{};
ChangePerkCardFn unequipCard{};
SendPerkCardsFn sendCards{};
GetPointLimitFn getPointLimit{};
IsGhoulFn isGhoulRace{};
datamanager::ResolvedPipBoyPerksRuntime perksRuntime{};
datamanager::ResolvedPipBoyPlayerInfoRuntime playerInfoRuntime{};
bool installed{};

constexpr std::string_view kUnavailable = R"json({"status":"unavailable"})json";
constexpr std::string_view kPending = R"json({"status":"pending","reason":"perks"})json";
constexpr std::string_view kSpecialLetters = "SPECIAL";
constexpr std::uint8_t kNuclearWinterMode = 1;
constexpr std::size_t kMaximumIds = 128;

[[nodiscard]] std::string CardError(std::string_view reason, std::uint16_t uniqueId) {
    std::string json = R"({"status":"error","reason":")";
    json += reason;
    json += R"(","uniqueId":)";
    json += std::to_string(uniqueId);
    json.push_back('}');
    return json;
}

[[nodiscard]] const PipBoyPerkCard* FindCard(
    const std::vector<PipBoyPerkCard>& cards, std::uint16_t uniqueId) noexcept {
    const auto found = std::find_if(cards.begin(), cards.end(),
        [uniqueId](const PipBoyPerkCard& card) { return card.uniqueId == uniqueId; });
    return found != cards.end() ? &*found : nullptr;
}

[[nodiscard]] bool ReadPlayerLimits(
    std::uintptr_t player, PerkPointLimits& limits, bool& isGhoul) noexcept {
    __try {
        for (std::uint8_t special = 0; special < limits.size(); ++special)
            limits[special] = getPointLimit(player, special);
        isGhoul = isGhoulRace(player);
        return true;
    } __except (platform::MemoryAccessExceptionFilter(GetExceptionCode())) {
        return false;
    }
}

[[nodiscard]] bool ChangeCard(
    ChangePerkCardFn change, std::uintptr_t player, std::uint16_t uniqueId) noexcept {
    __try {
        return change(player, uniqueId, false);
    } __except (platform::MemoryAccessExceptionFilter(GetExceptionCode())) {
        return false;
    }
}

[[nodiscard]] bool SendCards(std::uintptr_t player) noexcept {
    __try {
        sendCards(player);
        return true;
    } __except (platform::MemoryAccessExceptionFilter(GetExceptionCode())) {
        return false;
    }
}

[[nodiscard]] bool ReadPlayer(std::uintptr_t& player) noexcept {
    return datamanager::ReadLocalPlayer(
        perksRuntime.localPlayerGlobal, perksRuntime.localPlayerPrimaryVtable, player);
}

// one refused card doesn't ruin it for the rest
[[nodiscard]] std::string ChangeCards(
    ChangePerkCardFn change,
    const char* what,
    std::uintptr_t player,
    const std::vector<std::uint16_t>& ids,
    const PerkPointLimits& limits) {
    std::size_t changed = 0;
    std::uint16_t refused = 0;
    for (const std::uint16_t id : ids) {
        if (ChangeCard(change, player, id))
            ++changed;
        else if (refused == 0)
            refused = id;
    }
    const bool sent = changed == 0 || SendCards(player);
    if (!ids.empty())
        DiagnosticLogFormat("xScal %s: %u of %u cards%s", what, static_cast<unsigned>(changed),
            static_cast<unsigned>(ids.size()), sent ? "" : ", could not send them");
    if (refused != 0)
        return CardError("refused", refused);
    if (!sent)
        return R"json({"status":"error","reason":"not_sent"})json";

    std::string json = R"({"status":"ok","changed":)" + std::to_string(changed) + R"(,"limits":[)";
    for (std::size_t special = 0; special < limits.size(); ++special) {
        if (special != 0)
            json.push_back(',');
        json += std::to_string(limits[special]);
    }
    json += "]}";
    return json;
}

}  // namespace

bool ParsePerkCardIds(std::string_view text, std::vector<std::uint16_t>& ids) {
    ids.clear();
    const char* position = text.data();
    const char* const end = position + text.size();
    while (position != end) {
        std::uint16_t id{};
        const auto parsed = std::from_chars(position, end, id);
        if (parsed.ec != std::errc{} || id == 0 || ids.size() == kMaximumIds ||
            std::find(ids.begin(), ids.end(), id) != ids.end())
            return false;
        ids.push_back(id);
        position = parsed.ptr;
        if (position == end)
            return true;
        if (*position != ',' || ++position == end)
            return false;
    }
    return true;
}

std::string CheckPerkCardsToEquip(
    const std::vector<PipBoyPerkCard>& cards,
    std::uint32_t playerLevel,
    bool isGhoul,
    const PerkPointLimits& limits,
    std::vector<std::uint16_t>& ids) {
    std::vector<const PipBoyPerkCard*> added;
    std::vector<std::uint16_t> left;
    for (const std::uint16_t id : ids) {
        const PipBoyPerkCard* const card = FindCard(cards, id);
        if (card == nullptr)
            return CardError("not_owned", id);
        if (card->gameMode == kNuclearWinterMode || card->special >= limits.size() ||
            card->raceRestriction == (isGhoul ? 1 : 2))
            return CardError("wrong_character", id);
        if (card->levelRequirement > playerLevel)
            return CardError("level_too_low", id);
        if (std::any_of(added.begin(), added.end(),
                [card](const PipBoyPerkCard* other) { return other->perkId == card->perkId; }))
            return CardError("same_card_twice", id);
        added.push_back(card);
        if (!card->equipped)
            left.push_back(id);
    }

    // equipping a card takes off its other copies, those are free
    std::array<std::int32_t, 7> points{};
    for (const PipBoyPerkCard* const card : added)
        points[card->special] += card->pointCost;
    for (const PipBoyPerkCard& card : cards) {
        if (!card.equipped || card.gameMode == kNuclearWinterMode || card.special >= points.size() ||
            std::any_of(added.begin(), added.end(),
                [&card](const PipBoyPerkCard* other) { return other->perkId == card.perkId; }))
            continue;
        points[card.special] += card.pointCost;
    }
    for (std::size_t special = 0; special < points.size(); ++special) {
        const bool changes = std::any_of(added.begin(), added.end(),
            [special](const PipBoyPerkCard* card) { return card->special == special && !card->equipped; });
        if (!changes || points[special] <= limits[special])
            continue;
        std::string json = R"({"status":"error","reason":"over_limit","special":")";
        json.push_back(kSpecialLetters[special]);
        json += R"(","needed":)" + std::to_string(points[special]) +
            R"(,"limit":)" + std::to_string(limits[special]) + "}";
        return json;
    }
    ids = std::move(left);
    return {};
}

std::string EquipPerkCards(std::vector<std::uint16_t> ids) noexcept {
    try {
        if (!installed)
            return std::string{kUnavailable};
        std::uintptr_t player{};
        std::vector<PipBoyPerkCard> cards;
        datamanager::PipBoyPlayerInfo info;
        PerkPointLimits limits{};
        bool isGhoul{};
        if (!ReadPlayer(player) || !datamanager::ReadPipBoyPerkCards(perksRuntime, cards) ||
            !datamanager::ReadPipBoyPlayerInfo(playerInfoRuntime, info) ||
            !ReadPlayerLimits(player, limits, isGhoul))
            return std::string{kPending};
        std::string error = CheckPerkCardsToEquip(cards, info.level, isGhoul, limits, ids);
        if (!error.empty())
            return error;
        return ChangeCards(equipCard, "Perks.Equip", player, ids, limits);
    } catch (...) {
        return {};
    }
}

std::string UnequipPerkCards(std::vector<std::uint16_t> ids) noexcept {
    try {
        if (!installed)
            return std::string{kUnavailable};
        std::uintptr_t player{};
        std::vector<PipBoyPerkCard> cards;
        PerkPointLimits limits{};
        bool isGhoul{};
        if (!ReadPlayer(player) || !datamanager::ReadPipBoyPerkCards(perksRuntime, cards) ||
            !ReadPlayerLimits(player, limits, isGhoul))
            return std::string{kPending};
        for (const std::uint16_t id : ids) {
            const PipBoyPerkCard* const card = FindCard(cards, id);
            if (card == nullptr || card->gameMode == kNuclearWinterMode)
                return CardError("not_owned", id);
        }
        std::erase_if(ids, [&cards](std::uint16_t id) { return !FindCard(cards, id)->equipped; });
        return ChangeCards(unequipCard, "Perks.Unequip", player, ids, limits);
    } catch (...) {
        return {};
    }
}

void InstallPerkCards(
    const datamanager::ResolvedPipBoyPerksRuntime& perks,
    const datamanager::ResolvedPipBoyPlayerInfoRuntime& playerInfo) noexcept {
    const XScalAddressLibraryV1* const library = plugins::AddressLibrary();
    std::uintptr_t equip{};
    std::uintptr_t unequip{};
    std::uintptr_t send{};
    std::uintptr_t limit{};
    std::uintptr_t ghoul{};
    if (library == nullptr ||
        !ResolveAddressValue(*library, XSCAL_ADDRESS_EQUIP_PERK_CARD, equip) ||
        !ResolveAddressValue(*library, XSCAL_ADDRESS_UNEQUIP_PERK_CARD, unequip) ||
        !ResolveAddressValue(*library, XSCAL_ADDRESS_SEND_PERK_CARDS, send) ||
        !ResolveAddressValue(*library, XSCAL_ADDRESS_GET_PERK_POINT_LIMIT, limit) ||
        !ResolveAddressValue(*library, XSCAL_ADDRESS_IS_ACTOR_GHOUL_RACE, ghoul)) {
        DiagnosticLog("xScal Perks: no Address Library records for this game build");
        return;
    }
    if (perks.localPlayerGlobal == 0 || playerInfo.reader.localPlayerGlobal == 0) {
        DiagnosticLog("xScal Perks: the perk cards cannot be read on this game build");
        return;
    }
    perksRuntime = perks;
    playerInfoRuntime = playerInfo;
    equipCard = reinterpret_cast<ChangePerkCardFn>(equip);
    unequipCard = reinterpret_cast<ChangePerkCardFn>(unequip);
    sendCards = reinterpret_cast<SendPerkCardsFn>(send);
    getPointLimit = reinterpret_cast<GetPointLimitFn>(limit);
    isGhoulRace = reinterpret_cast<IsGhoulFn>(ghoul);
    installed = true;
}

}  // namespace sf::modules
