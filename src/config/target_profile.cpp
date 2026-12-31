#include "config/target_profile.hpp"

#include "common/ascii_case.hpp"
#include "xscal/address_ids.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>

namespace sf {
namespace {

constexpr TargetDefinition kSteamTarget{
    .kind = TargetKind::Steam,
    .executableName = L"Fallout76.exe",
};

constexpr TargetDefinition kGamePassTarget{
    .kind = TargetKind::GamePass,
    .executableName = L"Project76_GamePass.exe",
};

[[nodiscard]] bool ReadRva(
    const XScalAddressLibraryV1& addresses,
    std::uint64_t id,
    std::uintptr_t& value) noexcept {
    if (addresses.lookupRva == nullptr) {
        return false;
    }
    std::uint64_t raw{};
    if (!addresses.lookupRva(addresses.context, id, &raw) ||
        raw > (std::numeric_limits<std::uintptr_t>::max)()) {
        return false;
    }
    value = static_cast<std::uintptr_t>(raw);
    return true;
}

[[nodiscard]] bool ReadConstant(
    const XScalAddressLibraryV1& addresses,
    std::uint64_t id,
    std::size_t& value) noexcept {
    if (addresses.lookupConstant == nullptr) {
        return false;
    }
    std::uint64_t raw{};
    if (!addresses.lookupConstant(addresses.context, id, &raw) ||
        raw > (std::numeric_limits<std::size_t>::max)()) {
        return false;
    }
    value = static_cast<std::size_t>(raw);
    return true;
}

[[nodiscard]] bool ReadEnabled(const XScalAddressLibraryV1& addresses, std::uint64_t id) noexcept {
    std::size_t value{};
    return ReadConstant(addresses, id, value) && value != 0;
}

// One Address Library value of a profile struct: its ID, the byte offset of
// the member, and how it is read. Databases for builds without a verified
// layout carry RequiredConstant values as 0, which disables the profile.
enum class FieldKind : std::uint8_t {
    Rva,
    Constant,
    RequiredConstant,
    RequiredRva,
};

struct ProfileField final {
    std::uint32_t id;
    std::uint16_t offset;
    FieldKind kind;
};

// One line per value in the tables below. Profile is the struct each table fills.
#define SF_FIELD(id, member, kind) \
    ProfileField { id, static_cast<std::uint16_t>(offsetof(Profile, member)), FieldKind::kind }
#define RVA(id, member) SF_FIELD(id, member, Rva)
#define REQUIRED_RVA(id, member) SF_FIELD(id, member, RequiredRva)
#define REQUIRED_RVA_AT(id, member, index) \
    ProfileField { id, static_cast<std::uint16_t>(offsetof(Profile, member) + (index) * sizeof(std::uintptr_t)), \
        FieldKind::RequiredRva }
#define CONSTANT(id, member) SF_FIELD(id, member, Constant)
#define REQUIRED_CONSTANT(id, member) SF_FIELD(id, member, RequiredConstant)
// For std::array<std::size_t, N> members.
#define REQUIRED_CONSTANT_AT(id, member, index) \
    ProfileField { id, static_cast<std::uint16_t>(offsetof(Profile, member) + (index) * sizeof(std::size_t)), \
        FieldKind::RequiredConstant }

static_assert(sizeof(std::uintptr_t) == sizeof(std::size_t));

// Profile members are uintptr_t or size_t, so every field is written as one
// pointer-sized value.
[[nodiscard]] bool ReadFields(
    const XScalAddressLibraryV1& addresses,
    const ProfileField* fields,
    std::size_t count,
    std::byte* profile) noexcept {
    for (std::size_t index = 0; index < count; ++index) {
        const auto& field = fields[index];
        std::size_t value{};
        if (field.kind == FieldKind::Rva || field.kind == FieldKind::RequiredRva) {
            std::uintptr_t rva{};
            if (!ReadRva(addresses, field.id, rva) ||
                (field.kind == FieldKind::RequiredRva && rva == 0)) {
                return false;
            }
            value = rva;
        } else if (!ReadConstant(addresses, field.id, value) ||
                   (field.kind == FieldKind::RequiredConstant && value == 0)) {
            return false;
        }
        std::memcpy(profile + field.offset, &value, sizeof(value));
    }
    return true;
}

// Zeroes the profile and fills it; it stays zeroed unless every field
// resolves. Not a template, so the nine instantiations below share one body.
void ReadProfileBytes(
    const XScalAddressLibraryV1& addresses,
    const ProfileField* fields,
    std::size_t count,
    std::byte* profile,
    std::size_t size) noexcept {
    std::memset(profile, 0, size);
    if (!ReadFields(addresses, fields, count, profile)) {
        std::memset(profile, 0, size);
    }
}

template <typename Profile, std::size_t Count>
void ReadProfileFields(
    const XScalAddressLibraryV1& addresses,
    const std::array<ProfileField, Count>& fields,
    Profile& profile) noexcept {
    static_assert(std::is_trivially_copyable_v<Profile>);
    ReadProfileBytes(
        addresses,
        fields.data(),
        Count,
        reinterpret_cast<std::byte*>(&profile),
        sizeof(Profile));
}

// Each optional feature reader leaves its profile zeroed unless every ID it
// needs is present. A zeroed profile makes that feature's Install() fail.
// The Pip-Boy SPECIAL and perks profiles read the full-name vtable offset as a
// RequiredConstant; slot 0 would call a different virtual function.
namespace statsEffects {
using Profile = config::NativeActiveEffectProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_GLOBAL, localPlayerGlobal),
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_PRIMARY_VTABLE, localPlayerPrimaryVtable),
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_MAGIC_TARGET_VTABLE, localPlayerMagicTargetVtable),
    CONSTANT(XSCAL_CONSTANT_ACTIVE_EFFECTS_VTABLE_OFFSET, getActiveEffectsVtableOffset),
    RVA(XSCAL_ADDRESS_ACTIVE_EFFECTS_RELEASE_LOCK, releaseActiveEffectsReadLock),
    RVA(XSCAL_ADDRESS_ACTIVE_EFFECT_IS_ELIGIBLE, isEligible),
    RVA(XSCAL_ADDRESS_ACTIVE_EFFECT_IS_DISPLAYABLE, isDisplayable),
    RVA(XSCAL_ADDRESS_ACTIVE_EFFECT_MAGNITUDE_INFO, getMagnitudeDisplayInfo),
    RVA(XSCAL_ADDRESS_ACTIVE_EFFECT_FORMAT_TEXT, formatEffectText),
    RVA(XSCAL_ADDRESS_GAME_DEALLOCATE, deallocate),
    CONSTANT(XSCAL_CONSTANT_LOCAL_PLAYER_MAGIC_TARGET_OFFSET, localPlayerMagicTargetOffset),
    CONSTANT(XSCAL_CONSTANT_LOCAL_PLAYER_SIZE, localPlayerSize),
    CONSTANT(XSCAL_CONSTANT_ACTIVE_EFFECTS_LOCK_OFFSET, activeEffectsLockOffset),
    CONSTANT(XSCAL_CONSTANT_ACTIVE_EFFECT_ARRAY_ELEMENT_SIZE, effectArrayElementSize),
    CONSTANT(XSCAL_CONSTANT_ACTIVE_EFFECT_SPELL_OFFSET, effectSpellOffset),
    CONSTANT(XSCAL_CONSTANT_ACTIVE_EFFECT_TARGET_OFFSET, effectTargetOffset),
    CONSTANT(XSCAL_CONSTANT_ACTIVE_EFFECT_ELAPSED_TIME_OFFSET, effectElapsedTimeOffset),
    CONSTANT(XSCAL_CONSTANT_ACTIVE_EFFECT_DURATION_OFFSET, effectDurationOffset),
    CONSTANT(XSCAL_CONSTANT_SPELL_FULL_NAME_OFFSET, spellFullNameOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_GET_FULL_NAME_VTABLE_OFFSET, getFullNameVtableOffset),
};
}

namespace enemyMeter {
using Profile = config::NativeEnemyMeterProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_TARGET_EVENT_SOURCE_GLOBAL, targetEventSourceGlobal),
    RVA(XSCAL_ADDRESS_TARGET_MODEL_VTABLE, targetModelVtable),
    RVA(XSCAL_ADDRESS_RESOLVE_OBJECT_HANDLE, resolveObjectHandle),
    RVA(XSCAL_ADDRESS_VATS_COLLECT_RESISTANCES, vatsCollectResistances),
    CONSTANT(XSCAL_CONSTANT_TARGET_EVENT_SOURCE_SINKS_OFFSET, targetEventSourceSinksOffset),
};
}

// Offset 0 of a TESGlobal holds the vtable compared against tesGlobalVtable,
// and the Pip-Boy status profile reads the hour offset as a RequiredConstant,
// so neither offset can be 0.
namespace timeData {
using Profile = config::NativeTimeDataProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_CALENDAR_SINGLETON_GLOBAL, calendarSingletonGlobal),
    RVA(XSCAL_ADDRESS_TES_GLOBAL_VTABLE, tesGlobalVtable),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_CALENDAR_GAME_HOUR_OFFSET, calendarGameHourOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_TES_GLOBAL_VALUE_OFFSET, tesGlobalValueOffset),
};
}

// A database for a build whose layout was not verified carries every value
// of this profile as 0.
namespace archiveStream {
using Profile = config::ArchiveStreamProfile;
constexpr std::array kFields{
    REQUIRED_RVA(XSCAL_ADDRESS_ARCHIVE_READER_STREAM_VTABLE, readerStreamVtable),
    REQUIRED_RVA(XSCAL_ADDRESS_ARCHIVE_READER_STREAM_READ, read),
    REQUIRED_RVA(XSCAL_ADDRESS_ARCHIVE_READER_STREAM_SEEK, seek),
    REQUIRED_RVA(XSCAL_ADDRESS_ARCHIVE_READER_STREAM_CLOSE, close),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_READ_SLOT, readSlot),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_SEEK_SLOT, seekSlot),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_CLOSE_SLOT, closeSlot),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_BACKING_OFFSET, backingOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_STATE_OFFSET, stateOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_ENTRY_OFFSET_OFFSET, entryOffsetOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_PACKED_SIZE_OFFSET, packedSizeOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_UNPACKED_SIZE_OFFSET, unpackedSizeOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_FLAGS_OFFSET, flagsOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_ZLIB_FLAG, zlibFlag),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_UNSUPPORTED_FLAGS, unsupportedFlags),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_BACKING_ERROR_OFFSET, backingErrorOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_BACKING_READ_SLOT, backingReadSlot),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STATE_DECODED_WAITING_OFFSET, decodedWaitingOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STATE_PACKED_UNFED_OFFSET, packedUnfedOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STATE_PACKED_UNREQUESTED_OFFSET, packedUnrequestedOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STATE_ISSUE_INDEX_OFFSET, issueIndexOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STATE_WAIT_INDEX_OFFSET, waitIndexOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STATE_DELIVERED_OFFSET, deliveredOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARCHIVE_STREAM_UNSUPPORTED_RESULT, unsupportedResult),
};
}

namespace textureStream {
using Profile = config::TextureStreamProfile;
constexpr std::array kFields{
    REQUIRED_RVA(XSCAL_ADDRESS_TEXTURE_STREAM_VTABLE, streamVtable),
    REQUIRED_RVA(XSCAL_ADDRESS_TEXTURE_STREAM_INFLATE, inflate),
    REQUIRED_RVA(XSCAL_ADDRESS_SHADER_RESOURCE_MANAGER_VTABLE, managerVtable),
    REQUIRED_RVA(XSCAL_ADDRESS_SHADER_RESOURCE_MANAGER_UPLOAD, upload),
    REQUIRED_RVA(XSCAL_ADDRESS_SHADER_RESOURCE_MANAGER_UPLOAD_SLICE, uploadSlice),
};
}

// Plugins can use some of these records too.
namespace loadingScreen {
using Profile = config::LoadingScreenProfile;
constexpr std::array kFields{
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_LOAD_ACTIVE, loadActive),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_LOAD_ACTIVE_SET, loadActiveSet),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_FADE_IN_SECONDS, fadeInSeconds),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_FADE_IN_SECONDS_READ, fadeInSecondsRead),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_FADE_SECONDS, fadeSeconds),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_FADE_SECONDS_READ, fadeSecondsRead),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_IO_MANAGER, manager),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_IO_MANAGER_READ, managerRead),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_IO_MODE_CHECK, modeCheck),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_IO_IN_FLIGHT_READ, inFlightRead),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_IO_PENDING_READ, pendingRead),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_IO_THREAD_READ, threadRead),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_IO_THREAD_ID_CHECK, threadIdCheck),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_WAIT_CALLBACK_READ, callbackRead),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_WAIT_CALLBACK_CALL, callbackCall),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_WAIT_DRAIN_CALL, drainCall),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_DRAIN, drain),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_STOCK_CALLBACK, gameCallback),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_STOCK_CALLBACK_LOAD, gameCallbackLoad),
    REQUIRED_RVA(XSCAL_ADDRESS_FAST_LOAD_STOCK_CALLBACK_STORE, gameCallbackStore),
};
}

// A database for a build whose layout was not verified carries these IDs with
// value 0, so a zero constant means unavailable. sceneGraphGlobal is optional
// and read separately.
namespace playerMapPosition {
using Profile = config::NativePlayerMapPositionProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_GLOBAL, localPlayerGlobal),
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_PRIMARY_VTABLE, localPlayerPrimaryVtable),
    RVA(XSCAL_ADDRESS_MAP_WORLD_BOUNDS_GLOBAL, mapWorldBoundsGlobal),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_REFERENCE_POSITION_OFFSET, referencePositionOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_REFERENCE_PARENT_CELL_OFFSET, referenceParentCellOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_CELL_FLAGS_OFFSET, cellFlagsOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_CELL_WORLD_SPACE_OFFSET, cellWorldSpaceOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_WORLD_SPACE_MAP_SCALE_OFFSET, worldSpaceMapScaleOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_WORLD_SPACE_MAP_OFFSET_OFFSET, worldSpaceMapOffsetOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_WORLD_SPACE_MAP_BOUNDS_OFFSET, worldSpaceMapBoundsOffset),
};
}

void ReadPlayerMapPositionProfile(
    const XScalAddressLibraryV1& addresses,
    config::NativePlayerMapPositionProfile& position) noexcept {
    ReadProfileFields(addresses, playerMapPosition::kFields, position);
    // referencePositionOffset is a RequiredConstant, so it is 0 unless the
    // whole table resolved.
    if (position.referencePositionOffset != 0 &&
        !ReadRva(addresses, XSCAL_ADDRESS_LOOK_EDITOR_SCENE_GRAPH, position.sceneGraphGlobal)) {
        position.sceneGraphGlobal = 0;
    }
}

namespace actorValue {
using Profile = config::NativeActorValueProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_GLOBAL, localPlayerGlobal),
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_PRIMARY_VTABLE, localPlayerPrimaryVtable),
    RVA(XSCAL_ADDRESS_ACTOR_VALUE_REGISTRY, actorValueRegistry),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ACTOR_VALUE_OWNER_OFFSET, actorValueOwnerOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_GET_CURRENT_ACTOR_VALUE_VTABLE_OFFSET, getCurrentActorValueVtableOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_FORM_ID_OFFSET, formIdOffset),
};
}

namespace pipBoySpecial {
using Profile = config::NativePipBoySpecialProfile;
constexpr std::array kFields{
    REQUIRED_CONSTANT(XSCAL_CONSTANT_STRENGTH_REGISTRY_OFFSET, registryOffsets),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_PERCEPTION_REGISTRY_OFFSET, registryOffsets, 1),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_ENDURANCE_REGISTRY_OFFSET, registryOffsets, 2),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_CHARISMA_REGISTRY_OFFSET, registryOffsets, 3),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_INTELLIGENCE_REGISTRY_OFFSET, registryOffsets, 4),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_AGILITY_REGISTRY_OFFSET, registryOffsets, 5),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_LUCK_REGISTRY_OFFSET, registryOffsets, 6),
    RVA(XSCAL_ADDRESS_GET_SPECIAL_BONUS_VALUE, getSpecialBonusValue),
    RVA(XSCAL_ADDRESS_GAME_DEALLOCATE, deallocate),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ACTOR_VALUE_FULL_NAME_OFFSET, actorValueFullNameOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_GET_FULL_NAME_VTABLE_OFFSET, getFullNameVtableOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ACTOR_VALUE_DESCRIPTION_OFFSET, actorValueDescriptionOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_GET_DESCRIPTION_VTABLE_OFFSET, getDescriptionVtableOffset),
};
}

namespace pipBoyPlayerInfo {
using Profile = config::NativePipBoyPlayerInfoProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_GET_TOTAL_EXPERIENCE_FOR_LEVEL, getTotalExperienceForLevel),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PLAYER_LEVEL_REGISTRY_OFFSET, playerLevelRegistryOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_EXPERIENCE_REGISTRY_OFFSET, experienceRegistryOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_GET_DISPLAY_NAME_VTABLE_OFFSET, getDisplayNameVtableOffset),
};
}

namespace pipBoyPerks {
using Profile = config::NativePipBoyPerksProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_GLOBAL, localPlayerGlobal),
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_PRIMARY_VTABLE, localPlayerPrimaryVtable),
    RVA(XSCAL_ADDRESS_GET_PLAYER_GAME_MODE_INDEX, getPlayerGameModeIndex),
    RVA(XSCAL_ADDRESS_GET_PERK_CARD_RANK_PERK, getPerkCardRankPerk),
    RVA(XSCAL_ADDRESS_GET_PERK_DESCRIPTION_TEXT, getPerkDescriptionText),
    RVA(XSCAL_ADDRESS_GAME_DEALLOCATE, deallocate),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PLAYER_PERK_CARD_TREE_OFFSET, playerPerkCardTreeOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_NODE_CARD_OFFSET, nodeCardOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_NODE_UNIQUE_ID_OFFSET, nodeUniqueIdOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_NODE_RANK_OFFSET, nodeRankOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_NODE_EQUIPPED_OFFSET, nodeEquippedOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_NODE_ANIMATED_OFFSET, nodeAnimatedOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_DESCRIPTION_OFFSET, cardDescriptionOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_RANK_COUNT_OFFSET, cardRankCountOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_LEVEL_REQUIREMENT_OFFSET, cardLevelRequirementOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_SPECIAL_OFFSET, cardSpecialOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_RACE_RESTRICTION_OFFSET, cardRaceRestrictionOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_GAME_MODE_OFFSET, cardGameModeOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_RANKS_OFFSET, cardRanksOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_RANK_COST_GLOBAL_OFFSET, rankCostGlobalOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_RANK_COST_OFFSET, rankCostOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_TES_GLOBAL_VALUE_OFFSET, globalValueOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_FULL_NAME_OFFSET, perkFullNameOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_GET_FULL_NAME_VTABLE_OFFSET, getFullNameVtableOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_GET_DESCRIPTION_VTABLE_OFFSET, getDescriptionVtableOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_FORM_ID_OFFSET, formIdOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_FORM_TYPE_OFFSET, formTypeOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PERK_CARD_FORM_TYPE, perkCardFormType),
};
}

namespace pipBoyStatus {
using Profile = config::NativePipBoyStatusProfile;
constexpr std::array kFields{
    REQUIRED_CONSTANT(XSCAL_CONSTANT_HEAD_CONDITION_REGISTRY_OFFSET, limbConditionRegistryOffsets),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_LEFT_ARM_CONDITION_REGISTRY_OFFSET, limbConditionRegistryOffsets, 1),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_RIGHT_ARM_CONDITION_REGISTRY_OFFSET, limbConditionRegistryOffsets, 2),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_LEFT_LEG_CONDITION_REGISTRY_OFFSET, limbConditionRegistryOffsets, 3),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_RIGHT_LEG_CONDITION_REGISTRY_OFFSET, limbConditionRegistryOffsets, 4),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_DAMAGE_RESIST_REGISTRY_OFFSET, resistRegistryOffsets),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_POISON_RESIST_REGISTRY_OFFSET, resistRegistryOffsets, 1),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_FIRE_RESIST_REGISTRY_OFFSET, resistRegistryOffsets, 2),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_ELECTRIC_RESIST_REGISTRY_OFFSET, resistRegistryOffsets, 3),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_FROST_RESIST_REGISTRY_OFFSET, resistRegistryOffsets, 4),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_MAGIC_RESIST_REGISTRY_OFFSET, resistRegistryOffsets, 5),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_RAD_RESIST_INGESTION_REGISTRY_OFFSET, resistRegistryOffsets, 6),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_RAD_RESIST_EXPOSURE_REGISTRY_OFFSET, resistRegistryOffsets, 7),
    REQUIRED_CONSTANT_AT(XSCAL_CONSTANT_ENERGY_RESIST_REGISTRY_OFFSET, resistRegistryOffsets, 8),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_CALENDAR_GAME_MONTH_OFFSET, calendarMonthOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_CALENDAR_GAME_DAY_OFFSET, calendarDayOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_CALENDAR_GAME_HOUR_OFFSET, calendarHourOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_TES_GLOBAL_VALUE_OFFSET, globalValueOffset),
    RVA(XSCAL_ADDRESS_GET_ACTOR_VALUE_MODIFIER_BY_TYPE, getActorValueModifierByType),
    RVA(XSCAL_ADDRESS_GET_ACTOR_CARRY_WEIGHT_VALUES, getActorCarryWeightValues),
    RVA(XSCAL_ADDRESS_GET_PLAYER_CAPS_COUNT, getPlayerCapsCount),
    RVA(XSCAL_ADDRESS_IS_ACTOR_GHOUL_RACE, isActorGhoulRace),
    RVA(XSCAL_ADDRESS_IS_PIP_BOY_LIGHT_ON, isPipBoyLightOn),
    // This ID is the actor sex getter. It keeps its SDK name, which predates
    // that finding.
    RVA(XSCAL_ADDRESS_GET_PLAYER_GAME_MODE_INDEX, getActorSex),
    RVA(XSCAL_ADDRESS_CALENDAR_SINGLETON_GLOBAL, gameCalendarGlobal),
    RVA(XSCAL_ADDRESS_GAME_YEAR_SETTING_VALUE, gameYearSettingValue),
    RVA(XSCAL_ADDRESS_LETHAL_RADS_SETTING_VALUE, lethalRadsSettingValue),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_HEALTH_REGISTRY_OFFSET, healthRegistryOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_RAD_HEALTH_MAX_REGISTRY_OFFSET, radHealthMaxRegistryOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ACTION_POINTS_REGISTRY_OFFSET, actionPointsRegistryOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_RADS_REGISTRY_OFFSET, radsRegistryOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_FOOD_REGISTRY_OFFSET, foodRegistryOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_WATER_REGISTRY_OFFSET, waterRegistryOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_DAMAGE_MODIFIER_TYPE, damageModifierType),
};
}

namespace pipBoyQuests {
using Profile = config::NativePipBoyQuestsProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_OBJECTIVE_STATE_ENTRIES_GLOBAL, objectiveStateEntriesGlobal),
    RVA(XSCAL_ADDRESS_GET_QUEST_FROM_HANDLE, getQuestFromHandle),
    RVA(XSCAL_ADDRESS_GET_QUEST_OBJECTIVE_BY_ID, getQuestObjectiveById),
    RVA(XSCAL_ADDRESS_GET_FIXED_STRING_TEXT, getFixedStringText),
    RVA(XSCAL_ADDRESS_ASSIGN_GAME_STRING, assignGameString),
    RVA(XSCAL_ADDRESS_FORMAT_QUEST_TEXT, formatQuestText),
    RVA(XSCAL_ADDRESS_GAME_DEALLOCATE, deallocate),
    RVA(XSCAL_ADDRESS_QUEST_STATE_ENTRIES_GLOBAL, questStateEntriesGlobal),
    RVA(XSCAL_ADDRESS_GET_FIXED_STRING_CHARACTERS, getFixedStringCharacters),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_OBJECTIVE_STATE_ENTRY_SIZE, objectiveStateEntrySize),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_OBJECTIVE_STATE_CHAIN_OFFSET, objectiveStateChainOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_OBJECTIVE_STATE_VALUE_OFFSET, objectiveStateValueOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_QUEST_NAME_OFFSET, questNameOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_QUEST_TYPE_OFFSET, questTypeOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_HIDDEN_QUEST_TYPE, hiddenQuestType),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_QUEST_FLAGS_OFFSET, questFlagsOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_OBJECTIVE_FLAGS_OFFSET, objectiveFlagsOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_QUEST_STATE_ENTRY_SIZE, questStateEntrySize),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_QUEST_STATE_CHAIN_OFFSET, questStateChainOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_QUEST_STATE_FLAGS_OFFSET, questStateFlagsOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_QUEST_SWF_FILE_OFFSET, questSwfFileOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_STATE_TABLE_CAPACITY_OFFSET, stateTableCapacityOffset),
};
}

void ReadPipBoyQuestsProfile(
    const XScalAddressLibraryV1& addresses,
    config::NativePipBoyQuestsProfile& quests) noexcept {
    ReadProfileFields(addresses, pipBoyQuests::kFields, quests);
    // Both state tables keep their capacity next to the entries pointer, so
    // the capacity globals need no Address Library entries of their own.
    if (quests.objectiveStateEntriesGlobal != 0 &&
        quests.questStateEntriesGlobal != 0) {
        quests.objectiveStateCapacityGlobal =
            quests.objectiveStateEntriesGlobal + quests.stateTableCapacityOffset;
        quests.questStateCapacityGlobal =
            quests.questStateEntriesGlobal + quests.stateTableCapacityOffset;
    }
}

namespace pipBoyCollections {
using Profile = config::NativePipBoyCollectionsProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_GLOBAL, localPlayerGlobal),
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_PRIMARY_VTABLE, localPlayerPrimaryVtable),
    RVA(XSCAL_ADDRESS_COLLECTION_MANAGER_GLOBAL, collectionManagerGlobal),
    RVA(XSCAL_ADDRESS_GET_FORM_COMPONENT, getFormComponent),
    RVA(XSCAL_ADDRESS_GET_COLLECTION_OWNED_COUNT, getCollectionOwnedCount),
    RVA(XSCAL_ADDRESS_IS_COLLECTION_GATE_OPEN, isCollectionGateOpen),
    RVA(XSCAL_ADDRESS_COLLECTION_GATE_OBJECT, collectionGateObject),
    RVA(XSCAL_ADDRESS_GET_FIXED_STRING_TEXT, getFixedStringText),
    RVA(XSCAL_ADDRESS_GAME_DEALLOCATE, deallocate),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_COLLECTION_FORMS_OFFSET, collectionFormsOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_COLLECTION_FORM_COUNT_OFFSET, collectionFormCountOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_COLLECTION_FORM_TYPE, collectionFormType),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_COLLECTION_NAME_OFFSET, collectionNameOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_COLLECTION_CAPACITY_OFFSET, collectionCapacityOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_COLLECTION_CATEGORY_OFFSET, collectionCategoryOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_COLLECTION_GATED_CATEGORY, collectionGatedCategory),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_COLLECTION_DESCRIPTION_SIGNATURE, collectionDescriptionSignature),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_FORM_ID_OFFSET, formIdOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_FORM_TYPE_OFFSET, formTypeOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_GET_DESCRIPTION_VTABLE_OFFSET, getDescriptionVtableOffset),
};
}

namespace pipBoyInventory {
using Profile = config::NativePipBoyInventoryProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_GLOBAL, localPlayerGlobal),
    RVA(XSCAL_ADDRESS_LOCAL_PLAYER_PRIMARY_VTABLE, localPlayerPrimaryVtable),
    RVA(XSCAL_ADDRESS_TRY_ACQUIRE_READ_LOCK, tryAcquireReadLock),
    RVA(XSCAL_ADDRESS_ACTIVE_EFFECTS_RELEASE_LOCK, releaseReadLock),
    RVA(XSCAL_ADDRESS_GET_INVENTORY_ITEM_DISPLAY_NAME, getItemDisplayName),
    RVA(XSCAL_ADDRESS_RELEASE_FIXED_STRING, releaseFixedString),
    RVA(XSCAL_ADDRESS_GET_INVENTORY_ITEM_UNIT_WEIGHT, getItemUnitWeight),
    RVA(XSCAL_ADDRESS_GET_INVENTORY_ITEM_VALUE, getItemValue),
    RVA(XSCAL_ADDRESS_GET_INVENTORY_ITEM_EQUIP_STATE, getItemEquipState),
    RVA(XSCAL_ADDRESS_GET_INVENTORY_ITEM_FILTER_FLAGS, getItemFilterFlags),
    RVA(XSCAL_ADDRESS_GET_INVENTORY_ITEM_LEGENDARY_DATA, getItemLegendaryData),
    RVA(XSCAL_ADDRESS_GET_INVENTORY_ITEM_LEGENDARY_STARS, getItemLegendaryStars),
    RVA(XSCAL_ADDRESS_IS_INVENTORY_ITEM_TRANSFER_LOCKED, isItemTransferLocked),
    RVA(XSCAL_ADDRESS_CAN_INVENTORY_ITEM_BE_TRANSFER_LOCKED, canItemBeTransferLocked),
    RVA(XSCAL_ADDRESS_IS_INVENTORY_ITEM_QUEST_ITEM, isQuestItem),
    RVA(XSCAL_ADDRESS_CAN_DROP_OR_DESTROY_INVENTORY_ITEM, canDropOrDestroyItem),
    RVA(XSCAL_ADDRESS_HAS_INVENTORY_ITEM_UNIQUE_EFFECT, hasItemUniqueEffect),
    RVA(XSCAL_ADDRESS_BUILD_WEAPON_DAMAGE_LIST, buildWeaponDamageList),
    RVA(XSCAL_ADDRESS_RELEASE_GAME_ARRAY, releaseGameArray),
    RVA(XSCAL_ADDRESS_RESOLVE_OBJECT_INSTANCE, resolveObjectInstance),
    RVA(XSCAL_ADDRESS_GET_WEAPON_RATE_OF_FIRE, getWeaponRateOfFire),
    RVA(XSCAL_ADDRESS_GET_WEAPON_RANGE, getWeaponRange),
    RVA(XSCAL_ADDRESS_GET_WEAPON_ACCURACY, getWeaponAccuracy),
    RVA(XSCAL_ADDRESS_GET_WEAPON_INSTANCE_VALUE, getWeaponInstanceValue),
    RVA(XSCAL_ADDRESS_GET_WEAPON_AP_COST_FIELD, getWeaponApCostField),
    RVA(XSCAL_ADDRESS_BUILD_ARMOR_RESISTANCE_LIST, buildArmorResistanceList),
    RVA(XSCAL_ADDRESS_GET_INVENTORY_ITEM_LEVEL, getItemLevel),
    RVA(XSCAL_ADDRESS_GET_INVENTORY_ITEM_DURABILITY, getItemDurability),
    RVA(XSCAL_ADDRESS_GET_INVENTORY_ITEM_CURRENT_CONDITION, getItemCurrentCondition),
    RVA(XSCAL_ADDRESS_GET_INVENTORY_ITEM_MAXIMUM_CONDITION, getItemMaximumCondition),
    RVA(XSCAL_ADDRESS_CAN_FAVORITE_FORM, canFavoriteForm),
    RVA(XSCAL_ADDRESS_IS_FORM_TAGGED_FOR_SEARCH, isFormTaggedForSearch),
    RVA(XSCAL_ADDRESS_SEARCH_TAG_LIST_GLOBAL, searchTagListGlobal),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_REFERENCE_INVENTORY_LIST_OFFSET, inventoryListOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_REFERENCE_INVENTORY_LOCK_OFFSET, inventoryLockOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_INVENTORY_ITEMS_BEGIN_OFFSET, itemsBeginOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_INVENTORY_ITEM_SIZE, itemSize),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_INVENTORY_ITEM_STACKS_BEGIN_OFFSET, itemStacksBeginOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_INVENTORY_STACK_SIZE, stackSize),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_INVENTORY_STACK_COUNT_OFFSET, stackCountOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_INVENTORY_ITEM_FAVORITE_OFFSET, itemFavoriteOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_INVENTORY_ITEM_HANDLE_OFFSET, itemHandleOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_FORM_TYPE_OFFSET, formTypeOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_WEAPON_FORM_TYPE, weaponFormType),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARMOR_FORM_TYPE, armorFormType),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_WEAPON_TYPE_OFFSET, weaponTypeOffset),
};
}

namespace protoSync {
using Profile = config::ProtoSyncProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_PLAYER_MANAGER_GLOBAL, playerManagerGlobal),
    // RVA(XSCAL_ADDRESS_PLAYER_RECORD_OWNER_GLOBAL, recordOwnerGlobal),
    RVA(XSCAL_ADDRESS_WORLD_SESSION_GLOBAL, recordOwnerGlobal),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_WORLD_SESSION_RECORDS_OFFSET, recordOwnerOffset),
    RVA(XSCAL_ADDRESS_WORLD_DATA_MODEL_GLOBAL, worldDataModelGlobal),
    RVA(XSCAL_ADDRESS_WORLD_DATA_MODEL_VTABLE, worldDataModelVtable),
    RVA(XSCAL_ADDRESS_TRY_ACQUIRE_READ_LOCK, tryAcquireReadLock),
    RVA(XSCAL_ADDRESS_ACTIVE_EFFECTS_RELEASE_LOCK, releaseReadLock),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_WORLD_DATA_MODEL_JOINED_WORLD_OFFSET, joinedWorldOffset),
};
}

namespace uiFeeds {
using Profile = config::UiFeedProfile;
constexpr std::array kFields{
    RVA(XSCAL_ADDRESS_UI_FEED_MANAGER_GLOBAL, managerGlobal),
    RVA(XSCAL_ADDRESS_TRY_ACQUIRE_READ_LOCK, tryAcquireReadLock),
    RVA(XSCAL_ADDRESS_ACTIVE_EFFECTS_RELEASE_LOCK, releaseReadLock),
};
}

namespace feedChanges {
using Profile = config::FeedChangesProfile;
constexpr std::array kFields{
    REQUIRED_RVA(XSCAL_ADDRESS_UI_FEED_MANAGER_GLOBAL, managerGlobal),
    REQUIRED_RVA(XSCAL_ADDRESS_UI_FEED_REGISTER, registerFeed),
};
}

// These are in the core ID range.
namespace matchMake {
using Profile = config::MatchMakeProfile;
constexpr std::array kFields{
    REQUIRED_RVA(XSCAL_ADDRESS_BROWSER_HISTORY_MATCH_MAKE_SUCCESS_SLOT, successSlot),
    REQUIRED_RVA(XSCAL_ADDRESS_BROWSER_HISTORY_MATCH_MAKE_SUCCESS_DO_CALL, successDoCall),
};
}

namespace playerPlatforms {
using Profile = config::PlayerPlatformsProfile;
constexpr std::array kFields{
    REQUIRED_RVA_AT(XSCAL_ADDRESS_FRIEND_STATUS_SLOT, friendCallbackSlots, 0),
    REQUIRED_RVA_AT(XSCAL_ADDRESS_FRIEND_LIST_SLOT_1, friendCallbackSlots, 1),
    REQUIRED_RVA_AT(XSCAL_ADDRESS_FRIEND_LIST_SLOT_2, friendCallbackSlots, 2),
    REQUIRED_RVA_AT(XSCAL_ADDRESS_FRIEND_LIST_SLOT_3, friendCallbackSlots, 3),
    REQUIRED_RVA_AT(XSCAL_ADDRESS_FRIEND_LIST_SLOT_4, friendCallbackSlots, 4),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PLAYER_RECORD_PLATFORM_ID_OFFSET, recordPlatformIdOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PLAYER_RECORD_ACCOUNT_GUID_OFFSET, recordAccountGuidOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_PLAYER_RECORDS_ACCOUNT_MAP_OFFSET, recordsAccountMapOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_FRIEND_ACCOUNT_GUID_OFFSET, friendAccountGuidOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_FRIEND_STATUS_OFFSET, friendStatusOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_FRIEND_SIZE, friendSize),
};
}

namespace itemClass {
using Profile = config::NativeItemClassProfile;
constexpr std::array kFields{
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARMOR_BIPED_SLOTS_OFFSET, armorBipedSlotsOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_WEAPON_KEYWORD_FORM_OFFSET, weaponKeywordFormOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_ARMOR_KEYWORD_FORM_OFFSET, armorKeywordFormOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_KEYWORD_FORM_KEYWORDS_BEGIN_OFFSET, keywordsBeginOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_KEYWORD_FORM_KEYWORDS_END_OFFSET, keywordsEndOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_KEYWORD_FORM_LOCK_OFFSET, keywordLockOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_KEYWORD_FORM_PARENT_OFFSET, keywordParentOffset),
    REQUIRED_CONSTANT(XSCAL_CONSTANT_FORM_ID_OFFSET, formIdOffset),
};
}

#undef REQUIRED_CONSTANT_AT
#undef REQUIRED_RVA_AT
#undef REQUIRED_CONSTANT
#undef CONSTANT
#undef REQUIRED_RVA
#undef RVA
#undef SF_FIELD

}

const TargetDefinition* SelectTarget(
    std::wstring_view executableName) noexcept {
    if (EqualsAsciiIgnoreCase(executableName, kSteamTarget.executableName)) {
        return &kSteamTarget;
    }
    if (EqualsAsciiIgnoreCase(executableName, kGamePassTarget.executableName)) {
        return &kGamePassTarget;
    }
    return nullptr;
}

bool ReadTargetProfile(
    const TargetDefinition& target,
    const config::RuntimeVersion& runtime,
    const XScalAddressLibraryV1& addresses,
    TargetProfile& profile) noexcept {
    if (addresses.size < sizeof(XScalAddressLibraryV1) ||
        addresses.version != XSCAL_ADDRESS_LIBRARY_API_VERSION) {
        return false;
    }

    // Core IDs are needed by the Scaleform bridge and the MovieRoot hook.
    TargetProfile result{};
    result.kind = target.kind;
    result.executableName = target.executableName;
    result.runtimeVersion = runtime;
    std::uintptr_t primaryVtable{};
    std::size_t getVariableSlot{};
    const bool core =
        ReadRva(addresses, XSCAL_ADDRESS_MOVIE_ROOT_PRIMARY_VTABLE, primaryVtable) &&
        ReadConstant(addresses, XSCAL_CONSTANT_MOVIE_ROOT_GET_VARIABLE_SLOT, getVariableSlot) &&
        primaryVtable <= (std::numeric_limits<std::uintptr_t>::max)() - getVariableSlot &&
        ReadRva(addresses, XSCAL_ADDRESS_SCALEFORM_GET_MEMBER, result.getMemberOffset) &&
        ReadRva(addresses, XSCAL_ADDRESS_SCALEFORM_SET_MEMBER, result.setMemberOffset) &&
        ReadRva(addresses, XSCAL_ADDRESS_SCALEFORM_RELEASE_VALUE, result.releaseValueOffset);
    if (!core) {
        return false;
    }
    result.primaryGetVariableSlotOffset = primaryVtable + getVariableSlot;

    // Optional: without it XScalScaleformMovieV2::invokeMember fails.
    if (!ReadRva(addresses, XSCAL_ADDRESS_SCALEFORM_INVOKE, result.invokeOffset)) {
        result.invokeOffset = 0;
    }
    // Optional: without it events can't copy objects to another movie.
    if (!ReadRva(addresses, XSCAL_ADDRESS_SCALEFORM_VISIT_MEMBERS, result.visitMembersOffset)) {
        result.visitMembersOffset = 0;
    }
    if (!ReadRva(
            addresses,
            XSCAL_ADDRESS_SCE_PAD_BLUETOOTH_ENABLED_GLOBAL,
            result.scePadBluetoothFlagOffset)) {
        result.scePadBluetoothFlagOffset = 0;
    }
    if (!ReadRva(addresses, XSCAL_ADDRESS_JOBIFY_MAGIC_UPDATE_SETTING, result.magicUpdateSettingOffset)) {
        result.magicUpdateSettingOffset = 0;
    }

    ReadProfileFields(addresses, statsEffects::kFields, result.dataManager.pipBoyStatsEffects);
    ReadProfileFields(addresses, enemyMeter::kFields, result.dataManager.enemyMeter);
    ReadProfileFields(addresses, timeData::kFields, result.dataManager.timeData);
    ReadPlayerMapPositionProfile(addresses, result.dataManager.playerMapPosition);
    ReadProfileFields(addresses, actorValue::kFields, result.dataManager.actorValues);
    ReadProfileFields(addresses, pipBoySpecial::kFields, result.dataManager.pipBoySpecial);
    ReadProfileFields(addresses, pipBoyPlayerInfo::kFields, result.dataManager.pipBoyPlayerInfo);
    ReadProfileFields(addresses, pipBoyPerks::kFields, result.dataManager.pipBoyPerks);
    ReadProfileFields(addresses, pipBoyStatus::kFields, result.dataManager.pipBoyStatus);
    ReadPipBoyQuestsProfile(addresses, result.dataManager.pipBoyQuests);
    ReadProfileFields(addresses, pipBoyInventory::kFields, result.dataManager.pipBoyInventory);
    ReadProfileFields(addresses, itemClass::kFields, result.dataManager.itemClass);
    ReadProfileFields(addresses, pipBoyCollections::kFields, result.dataManager.pipBoyCollections);
    ReadProfileFields(addresses, archiveStream::kFields, result.archiveStream);
    ReadProfileFields(addresses, textureStream::kFields, result.textureStream);
    ReadProfileFields(addresses, loadingScreen::kFields, result.loadingScreen);
    ReadProfileFields(addresses, protoSync::kFields, result.protoSync);
    ReadProfileFields(addresses, uiFeeds::kFields, result.uiFeeds);
    ReadProfileFields(addresses, feedChanges::kFields, result.feedChanges);
    ReadProfileFields(addresses, matchMake::kFields, result.matchMake);
    ReadProfileFields(addresses, playerPlatforms::kFields, result.playerPlatforms);

    result.pipBoyStatsEffectsEnabled = ReadEnabled(addresses, XSCAL_CONSTANT_PIPBOY_STATS_EFFECTS_ENABLED);
    result.pipBoySpecialEnabled = ReadEnabled(addresses, XSCAL_CONSTANT_PIPBOY_SPECIAL_ENABLED);
    result.pipBoyPlayerInfoEnabled = ReadEnabled(addresses, XSCAL_CONSTANT_PIPBOY_PLAYER_INFO_ENABLED);
    result.pipBoyPerksEnabled = ReadEnabled(addresses, XSCAL_CONSTANT_PIPBOY_PERKS_ENABLED);
    result.pipBoyStatusEnabled = ReadEnabled(addresses, XSCAL_CONSTANT_PIPBOY_STATUS_ENABLED);
    result.pipBoyQuestsEnabled = ReadEnabled(addresses, XSCAL_CONSTANT_PIPBOY_QUESTS_ENABLED);
    result.pipBoyInventoryEnabled = ReadEnabled(addresses, XSCAL_CONSTANT_PIPBOY_INVENTORY_ENABLED);
    result.pipBoyCollectionsEnabled = ReadEnabled(addresses, XSCAL_CONSTANT_PIPBOY_COLLECTIONS_ENABLED);
    profile = result;
    return true;
}

}
