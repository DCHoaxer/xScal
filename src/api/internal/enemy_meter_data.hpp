#pragma once

#include "config/target_profile.hpp"
#include "scaleform/value.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace sf::enemy_meter {

enum class TargetKind {
    Enemy,
    Friendly,
    Neutral,
};

// Index order is damage, energy, radiation, fire, poison, cryo. The JSON
// payload writes the entries in the same order.
struct Resistances final {
    std::array<float, 6> values{};
    std::array<bool, 6> immune{};
};

struct Snapshot final {
    std::string name;
    std::optional<std::uint32_t> level;
    std::optional<double> health;
    TargetKind kind{TargetKind::Neutral};
    std::uint32_t bossType{};
    std::optional<Resistances> resistances;
};

enum class ReadStatus {
    MeterUnavailable,
    NoTarget,
    Target,
};

[[nodiscard]] ReadStatus ReadSnapshot(
    const MovieRootContext& context,
    Snapshot& snapshot) noexcept;

[[nodiscard]] bool BuildPayload(
    const Snapshot& snapshot,
    std::string& payload) noexcept;

void ConfigureNativeRuntime(
    const config::NativeEnemyMeterProfile& profile,
    std::uintptr_t moduleBase) noexcept;

void ResetNativeRuntime() noexcept;

// The target as the game gives it to the HUD, with its resistances. False when it can't be read.
[[nodiscard]] bool ReadNativeTarget(ReadStatus& status, Snapshot& snapshot) noexcept;

// Compares the game's target record with the last one.
class TargetWatch final {
public:
    static constexpr std::size_t kRecordSize = 0x58;

    // Goes up when the record changes. Empty means no target.
    [[nodiscard]] std::uint32_t Update(std::span<const std::byte> record) noexcept;

    [[nodiscard]] std::uint32_t Number() const noexcept { return number_; }

private:
    std::array<std::byte, kRecordSize> record_{};
    bool hasTarget_{};
    std::uint32_t number_{1};
};

// TargetWatch for the player's target. 0 when the game's target can't be read.
[[nodiscard]] std::uint32_t FindTargetChangeNumber() noexcept;

}
