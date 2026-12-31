#include "api/internal/enemy_meter_data.hpp"

#include "api/internal/meter_members.hpp"
#include "common/json.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace sf::enemy_meter {
namespace {

using meter_members::ReadMember;

constexpr char kMeterPath[] =
    "root1.TopCenterGroup_mc.EnemyHealthMeter_mc";
constexpr char kRolloverPath[] =
    "root1.CenterGroup_mc.RolloverWidget_mc";

constexpr std::array<const char*, 6> kResistanceNames{
    "damage",
    "energy",
    "radiation",
    "fire",
    "poison",
    "cryo",
};

constexpr const char* kHostilityPaths[] = {
    "root1.CenterGroup_mc.HUDCrosshair_mc.CrosshairBase_mc.targetIsHostile",
    "root1.HUDCrosshair_mc.CrosshairBase_mc.targetIsHostile",
    "root1.Crosshair_mc.CrosshairBase_mc.targetIsHostile",
};

[[nodiscard]] bool IsAsciiSpace(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

void TrimAscii(std::string& value) {
    const auto first = std::find_if_not(
        value.begin(), value.end(), IsAsciiSpace);
    const auto last = std::find_if_not(
        value.rbegin(), value.rend(), IsAsciiSpace).base();
    if (first >= last) {
        value.clear();
        return;
    }
    value.assign(first, last);
}

[[nodiscard]] char AsciiLower(char value) noexcept {
    return value >= 'A' && value <= 'Z'
        ? static_cast<char>(value + ('a' - 'A'))
        : value;
}

[[nodiscard]] bool EqualsAsciiInsensitive(
    std::string_view left,
    std::string_view right) noexcept {
    return left.size() == right.size() &&
        std::equal(
            left.begin(),
            left.end(),
            right.begin(),
            [](char lhs, char rhs) {
                return AsciiLower(lhs) == AsciiLower(rhs);
            });
}

[[nodiscard]] std::optional<std::uint32_t> ParseLevel(
    std::string value) {
    TrimAscii(value);
    if (value.empty() || value.front() == '_' || value.back() == '_') {
        return std::nullopt;
    }

    std::string digits;
    digits.reserve(value.size());
    for (char character : value) {
        if (character == '_') {
            continue;
        }
        if (character < '0' || character > '9') {
            return std::nullopt;
        }
        digits.push_back(character);
    }

    std::uint32_t level{};
    const auto parsed = std::from_chars(
        digits.data(), digits.data() + digits.size(), level);
    if (parsed.ec != std::errc{} ||
        parsed.ptr != digits.data() + digits.size()) {
        return std::nullopt;
    }
    return level;
}

[[nodiscard]] const char* KindName(TargetKind kind) noexcept {
    switch (kind) {
        case TargetKind::Enemy: return "enemy";
        case TargetKind::Friendly: return "friendly";
        case TargetKind::Neutral: return "neutral";
    }
    return "neutral";
}

[[nodiscard]] std::uint32_t ReadEncounterType(
    const MovieRootContext& context,
    ScaleformValue& meter) {
    bool holderVisible{};
    double frame{};
    if (!ReadMember(context, meter, holderVisible, "EncounterHolder_mc", "visible") ||
        !holderVisible ||
        !ReadMember(context, meter, frame, "EncounterHolder_mc", "Encounter_mc", "currentFrame") ||
        (frame != 1.0 && frame != 2.0 && frame != 3.0)) {
        return 0;
    }
    return static_cast<std::uint32_t>(frame);
}

[[nodiscard]] bool ReadHostility(
    const MovieRootContext& context,
    bool& hostile) noexcept {
    for (const char* path : kHostilityPaths) {
        if (GetScaleformBoolean(context, path, hostile)) {
            return true;
        }
    }
    return false;
}

}

ReadStatus ReadSnapshot(
    const MovieRootContext& context,
    Snapshot& snapshot) noexcept {
    snapshot = {};
    try {
        // if (!HasScaleformObject(context, kMeterPath)) {
        //     return ReadStatus::MeterUnavailable;
        // }
        ScaleformValue meter{};
        ScopedScaleformValue releaseMeter{context, meter};
        if (!GetScaleformVariable(context, kMeterPath, meter) ||
            !IsObjectLikeScaleformValue(meter)) {
            return ReadStatus::MeterUnavailable;
        }

        bool meterVisible{};
        (void)ReadMember(context, meter, meterVisible, "visible");

        ScaleformValue rollover{};
        ScopedScaleformValue releaseRollover{context, rollover};
        if (!meterVisible) {
            bool rolloverVisible{};
            if (!GetScaleformVariable(context, kRolloverPath, rollover) ||
                !IsObjectLikeScaleformValue(rollover) ||
                !ReadMember(context, rollover, rolloverVisible, "visible") ||
                !rolloverVisible) {
                return ReadStatus::NoTarget;
            }
        }

        std::string name;
        if (!ReadMember(context, meter, name, "DisplayText_mc", "DisplayText_tf", "text")) {
            return ReadStatus::NoTarget;
        }
        TrimAscii(name);
        if (name.empty()) {
            return ReadStatus::NoTarget;
        }

        if (!meterVisible) {
            std::string rolloverName;
            if (!ReadMember(context, rollover, rolloverName, "RolloverName_tf", "text")) {
                return ReadStatus::NoTarget;
            }
            TrimAscii(rolloverName);
            if (!EqualsAsciiInsensitive(name, rolloverName)) {
                return ReadStatus::NoTarget;
            }
        }

        // Each stays false when the bar can't be read.
        bool enemyBarVisible{};
        (void)ReadMember(context, meter, enemyBarVisible, "MeterBarEnemy_mc", "visible");
        bool friendlyBarVisible{};
        (void)ReadMember(context, meter, friendlyBarVisible, "MeterBarFriendly_mc", "visible");
        bool genericBarVisible{};
        (void)ReadMember(context, meter, genericBarVisible, "MeterBar_mc", "visible");

        TargetKind kind{};
        if (friendlyBarVisible) {
            kind = TargetKind::Friendly;
        } else if (genericBarVisible) {
            bool hostile{};
            const bool hasHostility = ReadHostility(context, hostile);
            kind = hasHostility && !hostile
                ? TargetKind::Friendly
                : TargetKind::Neutral;
        } else if (enemyBarVisible) {
            kind = TargetKind::Enemy;
        } else {
            bool hostile{};
            if (!ReadHostility(context, hostile)) {
                return ReadStatus::NoTarget;
            }
            kind = hostile ? TargetKind::Enemy : TargetKind::Friendly;
        }

        std::string levelText;
        std::optional<std::uint32_t> level;
        if (ReadMember(context, meter, levelText, "LevelText_mc", "LevelText_tf", "text")) {
            level = ParseLevel(std::move(levelText));
        }

        const std::uint32_t bossType = ReadEncounterType(context, meter);

        double percent{};
        bool hasPercent{};
        if (kind == TargetKind::Enemy) {
            hasPercent = ReadMember(context, meter, percent, "MeterBarEnemy_mc", "Percent");
        } else {
            hasPercent = ReadMember(context, meter, percent, "MeterBar_mc", "Percent");
            if (!hasPercent && kind == TargetKind::Friendly) {
                hasPercent = ReadMember(context, meter, percent, "MeterBarFriendly_mc", "Percent");
            }
        }

        snapshot.name = std::move(name);
        snapshot.level = level;
        snapshot.kind = kind;
        snapshot.bossType = bossType;
        if (hasPercent) {
            snapshot.health = std::clamp(percent, 0.0, 1.0);
        }
        return ReadStatus::Target;
    } catch (...) {
        snapshot = {};
        return ReadStatus::NoTarget;
    }
}

bool BuildPayload(
    const Snapshot& snapshot,
    std::string& payload) noexcept {
    payload.clear();
    try {
        payload.reserve(snapshot.name.size() + 280);
        payload.append(R"json({"data":{"name":)json");
        json::AppendString(
            snapshot.name, payload);
        payload.append(R"json(,"level":)json");
        if (snapshot.level.has_value()) {
            payload.append(std::to_string(*snapshot.level));
        } else {
            payload.append("null");
        }
        payload.append(R"json(,"health":)json");
        // std::clamp passes NaN through, so a NaN health is written as null.
        // MSVC 14.29's double overload pulls roughly 120 KiB of formatting
        // tables into the DLL. HUD health is clamped to [0, 1], so the value
        // goes through the float serializer.
        if (snapshot.health.has_value() &&
            std::isfinite(*snapshot.health)) {
            if (!json::AppendFloat(
                    static_cast<float>(*snapshot.health), payload)) {
                return false;
            }
        } else {
            payload.append("null");
        }
        payload.append(
            snapshot.kind == TargetKind::Enemy
                ? R"json(,"hostile":true)json"
                : R"json(,"hostile":false)json");
        payload.append(
            snapshot.kind == TargetKind::Friendly
                ? R"json(,"friendly":true,"kind":")json"
                : R"json(,"friendly":false,"kind":")json");
        payload.append(KindName(snapshot.kind));
        payload.append(R"json(","bosstype":)json");
        payload.append(std::to_string(snapshot.bossType));
        if (snapshot.resistances.has_value()) {
            const auto& resistances = *snapshot.resistances;
            payload.append(R"json(,"resistances":{)json");
            for (std::size_t index = 0; index < kResistanceNames.size();
                 ++index) {
                if (index != 0) {
                    payload.push_back(',');
                }
                payload.push_back('"');
                payload.append(kResistanceNames[index]);
                payload.append(R"json(":)json");
                if (!json::AppendFloat(resistances.values[index], payload)) {
                    return false;
                }
            }
            if (std::find(
                    resistances.immune.begin(),
                    resistances.immune.end(),
                    true) != resistances.immune.end()) {
                payload.append(R"json(,"immune":{)json");
                for (std::size_t index = 0; index < kResistanceNames.size();
                     ++index) {
                    if (index != 0) {
                        payload.push_back(',');
                    }
                    payload.push_back('"');
                    payload.append(kResistanceNames[index]);
                    payload.append(R"json(":)json");
                    payload.append(
                        resistances.immune[index] ? "true" : "false");
                }
                payload.push_back('}');
            }
            payload.push_back('}');
        }
        payload.append("}}");
        return true;
    } catch (...) {
        payload.clear();
        return false;
    }
}

}
