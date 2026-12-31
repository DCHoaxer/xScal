#include "api/internal/enemy_meter_data.hpp"

#include "platform/diagnostics.hpp"
#include "platform/native_access.hpp"
#include "platform/windows_memory.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <string>

namespace sf::enemy_meter {
namespace {

struct VatsArrayView final {
    std::uintptr_t allocator{};
    std::uintptr_t data{};
    std::uint32_t capacity{};
    std::uint32_t capacityPad{};
    std::uint32_t size{};
    std::uint32_t sizePad{};
};
static_assert(offsetof(VatsArrayView, data) == 0x08);
static_assert(offsetof(VatsArrayView, size) == 0x18);
static_assert(sizeof(VatsArrayView) == 0x20);

struct VatsResistanceEntry final {
    float value{};
    bool immune{};
    std::array<std::byte, 3> pad{};
};
static_assert(sizeof(VatsResistanceEntry) == 0x08);

struct VatsCollectorContext final {
    VatsArrayView* damageTypes{};
    VatsArrayView* resistances{};
    std::uintptr_t* target{};
};
static_assert(sizeof(VatsCollectorContext) == 0x18);

// Layout of the stock reference-control object and the form that the target
// handle resolves to. These values are fixed for the supported executable
// build and are not part of config::NativeEnemyMeterProfile.
struct NativeObjectLayout final {
    std::size_t referenceControlOffset{0x28};
    std::size_t referenceCountOffset{0x30};
    std::size_t formTypeOffset{0x26};
    std::uint8_t actorFormTypeA{0x55};
    std::uint8_t actorFormTypeB{0xB9};
};

constexpr NativeObjectLayout kObjectLayout{};

// What the game hands to the HUD's enemy meter. The first three are string pool entries.
struct TargetRecord final {
    std::uintptr_t name;
    std::array<std::uintptr_t, 2> extraNames;
    float healthPercent;
    float secondPercent;
    std::uint32_t level;
    std::uint8_t unknown24;
    std::uint8_t starCount;
    std::uint8_t hasSymbol;
    std::uint8_t showsRepairIcon;
    std::uint8_t isHostile;
    std::uint8_t isFriendly;
    std::uint8_t isBoss;
    std::uint8_t pad2B;
    std::int32_t encounterType;
    std::int32_t encounterLevel;
    std::uint32_t pad34;
    std::uintptr_t ownerName;
    std::uintptr_t ownerAvatar;
    std::int32_t wantedLevel;
    std::uint32_t unknown4C;
    // Only set for actors.
    std::uint32_t handle;
    std::uint8_t hasHandle;
    std::array<std::uint8_t, 3> pad55;
};
static_assert(offsetof(TargetRecord, healthPercent) == 0x18);
static_assert(offsetof(TargetRecord, level) == 0x20);
static_assert(offsetof(TargetRecord, isHostile) == 0x28);
static_assert(offsetof(TargetRecord, encounterType) == 0x2C);
static_assert(offsetof(TargetRecord, wantedLevel) == 0x48);
static_assert(sizeof(TargetRecord) == TargetWatch::kRecordSize);

// In the target model.
constexpr std::size_t kTargetRecordOffset = 0xE0;
constexpr std::size_t kHasTargetRecordOffset = 0x138;
constexpr std::size_t kTargetLockOffset = 0x140;
constexpr LONG kLockedForWriting = static_cast<LONG>(0x80000000);

struct TargetCopy final {
    bool hasTarget;
    TargetRecord record;
    // The name and the two extra names.
    std::array<std::array<char, 256>, 3> texts;
};

enum class CopyStatus : std::uint8_t {
    Failed,
    // A game thread is changing it.
    Busy,
    Copied,
};

struct NativeRuntime final {
    config::NativeEnemyMeterProfile profile{};
    std::uintptr_t targetEventSourceGlobal{};
    std::uintptr_t targetModelVtable{};
    std::uintptr_t resolver{};
    std::uintptr_t vatsCollectResistances{};
    std::uintptr_t referenceControlVtable{};
    std::uintptr_t referenceDestroy{};
    bool active{};
    // The target the resistances belong to. They are read once per target.
    std::uint32_t resistancesHandle{};
    Resistances resistances{};
    // Used when the game is busy with the record.
    TargetCopy lastTarget{};
    TargetWatch watch{};
};

NativeRuntime runtime;
std::mutex runtimeMutex;

constexpr std::uint32_t kMaxTargetEventSinks = 32;

struct EventSinkArray final {
    std::uintptr_t data;
    std::uint32_t capacity;
    std::uint32_t pad;
    std::uint32_t size;
    std::uint32_t pad2;
};
static_assert(sizeof(EventSinkArray) == 0x18);

[[nodiscard]] bool ReadPointer(
    std::uintptr_t address,
    std::uintptr_t& value) noexcept {
    value = 0;
    return address != 0 &&
        platform::TryCopyBytes(
            reinterpret_cast<const void*>(address),
            &value,
            sizeof(value));
}

// 0 when the HUD isn't loaded.
[[nodiscard]] std::uintptr_t FindTargetModel(const NativeRuntime& state) noexcept {
    std::uintptr_t eventSource{};
    EventSinkArray sinks{};
    if (!ReadPointer(state.targetEventSourceGlobal, eventSource) ||
        !platform::TryCopyBytes(
            reinterpret_cast<const void*>(eventSource + state.profile.targetEventSourceSinksOffset),
            &sinks, sizeof(sinks)) ||
        sinks.data == 0 || sinks.size > sinks.capacity || sinks.size > kMaxTargetEventSinks) {
        return 0;
    }
    for (std::uint32_t index = 0; index < sinks.size; ++index) {
        std::uintptr_t candidate{};
        std::uintptr_t vtable{};
        if (ReadPointer(sinks.data + index * sizeof(std::uintptr_t), candidate) &&
            ReadPointer(candidate, vtable) && vtable == state.targetModelVtable) {
            return candidate;
        }
    }
    return 0;
}

using ResolveObjectHandle = void*(__fastcall*)(
    std::uintptr_t* result,
    const std::uint32_t* handle);
using CollectVatsResistances = void(__fastcall*)(
    VatsCollectorContext* context);
using DestroyReference = void(__fastcall*)(void* referenceControl);

void ReleaseTarget(
    NativeRuntime& state,
    std::uintptr_t target) noexcept;

[[nodiscard]] int MemoryAccessExceptionFilter(
    unsigned long exceptionCode) noexcept {
    return exceptionCode == EXCEPTION_ACCESS_VIOLATION ||
            exceptionCode == EXCEPTION_IN_PAGE_ERROR
        ? EXCEPTION_EXECUTE_HANDLER
        : EXCEPTION_CONTINUE_SEARCH;
}

// Only inside __try.
void CopyPoolText(std::uintptr_t entry, std::span<char> text) {
    constexpr std::uint32_t kIsLink = 1u << 14;
    text[0] = '\0';
    for (int links = 0; entry != 0 && links < 8 &&
            (*reinterpret_cast<const std::uint32_t*>(entry + 0x8) & kIsLink) != 0; ++links) {
        entry = *reinterpret_cast<const std::uintptr_t*>(entry + 0x10);
    }
    if (entry == 0) {
        return;
    }
    const auto* const characters = reinterpret_cast<const char*>(entry + 0x18);
    std::size_t length = ::strnlen(characters, text.size());
    if (length == text.size()) {
        --length;
        // Not in the middle of a character.
        while (length != 0 && (static_cast<std::uint8_t>(characters[length]) & 0xC0) == 0x80) {
            --length;
        }
    }
    std::memcpy(text.data(), characters, length);
    text[length] = '\0';
}

// This one is a spin lock. Taking it like the lock of the feeds would leave it
// locked for good.
[[nodiscard]] CopyStatus CopyTarget(std::uintptr_t model, bool copiesTexts, TargetCopy& copy) noexcept {
    auto* const owner = reinterpret_cast<volatile LONG*>(model + kTargetLockOffset);
    auto* const state = owner + 1;
    const auto thread = static_cast<LONG>(::GetCurrentThreadId());
    CopyStatus status = CopyStatus::Failed;
    bool isLocked = false;
    __try {
        if (*owner != thread) {
            isLocked = ::InterlockedCompareExchange(state, kLockedForWriting, 0) == 0;
            if (isLocked) {
                *owner = thread;
            } else {
                status = CopyStatus::Busy;
            }
        }
        if (status != CopyStatus::Busy) {
            copy.hasTarget = *reinterpret_cast<const std::uint8_t*>(model + kHasTargetRecordOffset) != 0;
            if (copy.hasTarget) {
                std::memcpy(
                    &copy.record, reinterpret_cast<const void*>(model + kTargetRecordOffset), sizeof(copy.record));
                if (copiesTexts) {
                    CopyPoolText(copy.record.name, copy.texts[0]);
                    CopyPoolText(copy.record.extraNames[0], copy.texts[1]);
                    CopyPoolText(copy.record.extraNames[1], copy.texts[2]);
                }
            }
            status = CopyStatus::Copied;
        }
    } __except (MemoryAccessExceptionFilter(GetExceptionCode())) {
        status = CopyStatus::Failed;
    }
    if (isLocked) {
        *owner = 0;
        ::InterlockedExchange(state, 0);
    }
    return status;
}

// The text the HUD shows, with its symbol for legendary stars.
[[nodiscard]] std::string BuildTargetName(const TargetCopy& target) {
    std::string name{target.texts[0].data()};
    if (target.texts[1][0] != '\0' || target.texts[2][0] != '\0') {
        name += " |";
        for (std::size_t index = 1; index < target.texts.size(); ++index) {
            if (target.texts[index][0] != '\0') {
                name += ' ';
                name += target.texts[index].data();
            }
        }
    }
    if (target.record.hasSymbol != 0 || target.record.starCount != 0) {
        name += ' ';
        if (target.record.hasSymbol != 0) {
            name += "\xC2\xA4";
        }
        for (int star = 0; star < (std::min)(int{target.record.starCount}, 8); ++star) {
            name += "\xC2\xAC";
        }
    }
    return name;
}

// Turns the native reads off after a fault in a game function. Without this,
// every frame would call the same faulting function again.
void DisableAfterFault(NativeRuntime& state, const char* site) noexcept {
    if (!state.active) {
        return;
    }
    state.active = false;
    DiagnosticLogFormat(
        "xScal enemy meter: access violation in native %s, reads disabled",
        site);
}

[[nodiscard]] bool TryResolveTarget(
    NativeRuntime& state,
    std::uint32_t handle,
    std::uintptr_t& target) noexcept {
    target = 0;
    __try {
        reinterpret_cast<ResolveObjectHandle>(state.resolver)(
            &target, &handle);
    } __except (MemoryAccessExceptionFilter(GetExceptionCode())) {
        DisableAfterFault(state, "object handle resolver");
        target = 0;
        return false;
    }
    return target != 0;
}

[[nodiscard]] bool ReadStockVatsResistances(
    NativeRuntime& state,
    std::uintptr_t target,
    Resistances& values) noexcept {
    std::array<std::uint32_t, 6> damageTypes{1, 2, 3, 4, 5, 6};
    std::array<VatsResistanceEntry, 10> entries{};
    VatsArrayView damageTypeView{
        0,
        reinterpret_cast<std::uintptr_t>(damageTypes.data()),
        static_cast<std::uint32_t>(damageTypes.size()),
        0,
        static_cast<std::uint32_t>(damageTypes.size()),
        0};
    VatsArrayView resistanceView{
        0,
        reinterpret_cast<std::uintptr_t>(entries.data()),
        static_cast<std::uint32_t>(entries.size()),
        0,
        static_cast<std::uint32_t>(entries.size()),
        0};
    auto targetSlot = target;
    VatsCollectorContext context{
        &damageTypeView, &resistanceView, &targetSlot};

    __try {
        reinterpret_cast<CollectVatsResistances>(
            state.vatsCollectResistances)(&context);
    } __except (MemoryAccessExceptionFilter(GetExceptionCode())) {
        DisableAfterFault(state, "VATS resistance collector");
        return false;
    }

    // Entries are indexed by stock damage type: 1 damage, 2 poison, 3 fire,
    // 4 energy, 5 cryo, 6 radiation. Resistances stores damage, energy,
    // radiation, fire, poison, cryo.
    constexpr std::array<std::size_t, 6> kEntryIndices{1, 4, 6, 3, 2, 5};
    for (const std::size_t entryIndex : kEntryIndices) {
        if (!std::isfinite(entries[entryIndex].value)) {
            return false;
        }
    }

    // Match the stock VATS producer's CVTTSS2SI display conversion.
    for (std::size_t index = 0; index < kEntryIndices.size(); ++index) {
        const auto& entry = entries[kEntryIndices[index]];
        values.values[index] = std::trunc(entry.value);
        values.immune[index] = entry.immune;
    }

    return true;
}

// Always decrements the reference count. The destroy function runs only when
// this call drops the last reference. If its address is not executable, the
// destroy call is skipped and the object is not freed.
void ReleaseTarget(
    NativeRuntime& state,
    std::uintptr_t target) noexcept {
    __try {
        const auto control = target + kObjectLayout.referenceControlOffset;
        const auto vtable =
            *reinterpret_cast<const std::uintptr_t*>(control);
        const auto destroy =
            *reinterpret_cast<const std::uintptr_t*>(
                vtable + sizeof(std::uintptr_t));
        const auto previousCount = InterlockedExchangeAdd(
            reinterpret_cast<volatile LONG*>(
                target + kObjectLayout.referenceCountOffset),
            -1);
        if (previousCount != 1) {
            return;
        }

        const bool destroyCached =
            vtable == state.referenceControlVtable &&
            destroy == state.referenceDestroy;
        if (!destroyCached) {
            if (!platform::IsExecutableAddress(
                    &::VirtualQuery,
                    reinterpret_cast<const void*>(destroy))) {
                return;
            }
            state.referenceControlVtable = vtable;
            state.referenceDestroy = destroy;
        }
        reinterpret_cast<DestroyReference>(destroy)(
            reinterpret_cast<void*>(control));
    } __except (MemoryAccessExceptionFilter(GetExceptionCode())) {
        DisableAfterFault(state, "reference release");
    }
}

[[nodiscard]] std::optional<Resistances> ReadResistances(
    NativeRuntime& state,
    std::uint32_t handle) noexcept {
    if (handle == state.resistancesHandle) {
        return state.resistances;
    }
    std::uintptr_t target{};
    if (!TryResolveTarget(state, handle, target)) {
        return std::nullopt;
    }
    std::uint8_t formType{};
    Resistances values{};
    const bool isRead =
        platform::TryCopyBytes(
            reinterpret_cast<const void*>(target + kObjectLayout.formTypeOffset),
            &formType, sizeof(formType)) &&
        (formType == kObjectLayout.actorFormTypeA || formType == kObjectLayout.actorFormTypeB) &&
        ReadStockVatsResistances(state, target, values);
    ReleaseTarget(state, target);
    if (!isRead) {
        return std::nullopt;
    }
    state.resistancesHandle = handle;
    state.resistances = values;
    return values;
}

}  // namespace

void ConfigureNativeRuntime(
    const config::NativeEnemyMeterProfile& profile,
    std::uintptr_t moduleBase) noexcept {
    std::scoped_lock lock{runtimeMutex};
    runtime = {};
    runtime.profile = profile;
    if (!platform::ResolveRequiredRvas(moduleBase, {
            {profile.targetEventSourceGlobal,
             &runtime.targetEventSourceGlobal},
            {profile.targetModelVtable, &runtime.targetModelVtable},
            {profile.resolveObjectHandle, &runtime.resolver},
            {profile.vatsCollectResistances,
             &runtime.vatsCollectResistances}})) {
        runtime = {};
        return;
    }
    runtime.active = platform::AreExecutableAddresses(
        &::VirtualQuery,
        {runtime.vatsCollectResistances, runtime.resolver});
}

void ResetNativeRuntime() noexcept {
    std::scoped_lock lock{runtimeMutex};
    runtime = {};
}

bool ReadNativeTarget(ReadStatus& status, Snapshot& snapshot) noexcept {
    try {
        const std::scoped_lock lock{runtimeMutex};
        const std::uintptr_t model = runtime.active ? FindTargetModel(runtime) : 0;
        if (model == 0) {
            return false;
        }
        TargetCopy target{};
        switch (CopyTarget(model, true, target)) {
            case CopyStatus::Failed:
                DisableAfterFault(runtime, "target record");
                return false;
            case CopyStatus::Busy:
                break;
            case CopyStatus::Copied:
                runtime.lastTarget = target;
                break;
        }
        const TargetCopy& last = runtime.lastTarget;
        snapshot = {};
        snapshot.name = last.hasTarget ? BuildTargetName(last) : std::string{};
        if (snapshot.name.empty()) {
            runtime.resistancesHandle = 0;
            status = ReadStatus::NoTarget;
            return true;
        }
        const TargetRecord& record = last.record;
        if (record.level != 0) {
            snapshot.level = record.level;
        }
        if (std::isfinite(record.healthPercent)) {
            snapshot.health = std::clamp(record.healthPercent / 100.0, 0.0, 1.0);
        }
        snapshot.kind = record.isHostile != 0 || record.wantedLevel > 1
            ? TargetKind::Enemy
            : TargetKind::Friendly;
        if (record.encounterType > 0 && record.encounterLevel >= 1 && record.encounterLevel <= 3) {
            snapshot.bossType = static_cast<std::uint32_t>(record.encounterLevel);
        }
        if (record.hasHandle != 0 && record.handle != 0) {
            snapshot.resistances = ReadResistances(runtime, record.handle);
        }
        status = ReadStatus::Target;
        return true;
    } catch (...) {
        return false;
    }
}

std::uint32_t TargetWatch::Update(std::span<const std::byte> record) noexcept {
    const bool hasTarget = record.size() == kRecordSize;
    if (hasTarget != hasTarget_ || (hasTarget && !std::ranges::equal(record, record_))) {
        hasTarget_ = hasTarget;
        if (hasTarget) {
            std::ranges::copy(record, record_.begin());
        }
        ++number_;
    }
    return number_ != 0 ? number_ : ++number_;
}

std::uint32_t FindTargetChangeNumber() noexcept {
    const std::scoped_lock lock{runtimeMutex};
    if (!runtime.active) {
        return 0;
    }
    const std::uintptr_t model = FindTargetModel(runtime);
    TargetCopy target;
    target.hasTarget = false;
    switch (model != 0 ? CopyTarget(model, false, target) : CopyStatus::Copied) {
        case CopyStatus::Failed:
            DisableAfterFault(runtime, "target record");
            return 0;
        case CopyStatus::Busy:
            return runtime.watch.Number();
        case CopyStatus::Copied:
            break;
    }
    return runtime.watch.Update(
        target.hasTarget ? std::as_bytes(std::span{&target.record, 1}) : std::span<const std::byte>{});
}

}  // namespace sf::enemy_meter
