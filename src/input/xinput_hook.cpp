#include "input/xinput_hook.hpp"

#include "common/ascii_case.hpp"
#include "input/gamepad_suppression.hpp"
#include "input/scepad_report.hpp"
#include "platform/diagnostics.hpp"
#include "platform/mutex_lock.hpp"
#include "platform/native_access.hpp"
#include "platform/windows_memory.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

#include <hidsdi.h>

namespace sf {
namespace {

template <typename T>
[[nodiscard]] bool ReadRva(
    VtableHookPlatform::VirtualQueryFn virtualQuery,
    std::uintptr_t moduleBase,
    std::uint32_t imageSize,
    std::uint64_t rva,
    T& value) noexcept {
    if (rva > imageSize || sizeof(T) > imageSize - rva) {
        return false;
    }
    std::uintptr_t address{};
    return platform::TryAddAddress(moduleBase, rva, address) &&
        platform::ReadBytes(
            virtualQuery,
            reinterpret_cast<const void*>(address),
            &value,
            sizeof(T));
}

// Compares the NUL-terminated import name at rva with expected. The name and
// its terminator are read with one range check.
[[nodiscard]] bool RvaStringEquals(
    VtableHookPlatform::VirtualQueryFn virtualQuery,
    std::uintptr_t moduleBase,
    std::uint32_t imageSize,
    std::uint32_t rva,
    std::string_view expected,
    bool ignoreCase) noexcept {
    constexpr std::size_t kMaximumNameLength = 64;
    const std::size_t length = expected.size() + 1;
    if (length > kMaximumNameLength || rva > imageSize ||
        length > imageSize - rva) {
        return false;
    }

    std::uintptr_t address{};
    std::array<char, kMaximumNameLength> current{};
    if (!platform::TryAddAddress(moduleBase, rva, address) ||
        !platform::ReadBytes(
            virtualQuery,
            reinterpret_cast<const void*>(address),
            current.data(),
            length)) {
        return false;
    }
    for (std::size_t index = 0; index < expected.size(); ++index) {
        const char wanted = ignoreCase
            ? AsciiLower(expected[index])
            : expected[index];
        const char actual = ignoreCase
            ? AsciiLower(current[index])
            : current[index];
        if (actual != wanted) {
            return false;
        }
    }
    return current[expected.size()] == '\0';
}

[[nodiscard]] std::string_view XInputFunctionName(
    XInputFunction function) noexcept {
    switch (function) {
    case XInputFunction::GetState: return "XInputGetState";
    case XInputFunction::SetState: return "XInputSetState";
    case XInputFunction::GetCapabilities: return "XInputGetCapabilities";
    }
    return {};
}

constexpr std::array kXInputModuleNames{
    std::string_view{"xinput1_4.dll"},
    std::string_view{"xinput1_3.dll"},
    std::string_view{"xinput9_1_0.dll"},
    std::string_view{"xinputuap.dll"},
};

[[nodiscard]] bool IsImportModuleNamed(
    VtableHookPlatform::VirtualQueryFn virtualQuery,
    std::uintptr_t moduleBase,
    std::uint32_t imageSize,
    std::uint32_t nameRva,
    std::span<const std::string_view> names) noexcept {
    return std::any_of(
        names.begin(),
        names.end(),
        [&](std::string_view name) {
            return RvaStringEquals(
                virtualQuery,
                moduleBase,
                imageSize,
                nameRva,
                name,
                true);
        });
}

GamepadSuppressionState activeSuppression;
// Hold the game's original XInput functions after install. They are kept
// after Restore so a game thread that loaded them before the restore can
// still call them.
std::atomic<XInputGetStateFn> activeXInputGetState;
std::atomic<XInputGetCapabilitiesFn> activeXInputGetCapabilities;
std::atomic<XInputSetStateFn> activeXInputSetState;
// xinput1_4.dll functions asked for the indices the game's XInput reports
// empty. Null when the game already calls xinput1_4.
std::atomic<XInputGetStateFn> xinput14GetState;
std::atomic<XInputGetCapabilitiesFn> xinput14GetCapabilities;
std::atomic<XInputSetStateFn> xinput14SetState;
// One each, because a device can answer one of the two calls and not the other.
EmptyIndexTimer xinput14StateTimer;
EmptyIndexTimer xinput14CapabilitiesTimer;
std::atomic<bool> activeFilterInstalled;
std::mutex activeFilterLifecycleMutex;
std::atomic<ForwardedGamepadQuery> activeForwardedGamepadQuery;
std::atomic<std::uint32_t*> activeScePadBluetoothFlag;

// Whether the game's XInput reported a controller at each index in the most
// recent XInputGetState or XInputGetCapabilities call. Fallout checks the
// indices in order, so the lower indices are current when a higher one is
// checked.
std::array<std::atomic<bool>, XUSER_MAX_COUNT> gameXInputConnected{};

// Packet numbers of forwarded gamepads. XInput changes the packet number
// only when the state changes.
struct ForwardedPacket final {
    XINPUT_GAMEPAD gamepad{};
    DWORD number{};
};
std::mutex forwardedPacketMutex;
std::array<ForwardedPacket, XUSER_MAX_COUNT> forwardedPackets{};

[[nodiscard]] bool IsWritableDword(
    VtableHookPlatform::VirtualQueryFn virtualQuery,
    std::uintptr_t address) noexcept {
    if (address == 0 || address % alignof(std::uint32_t) != 0) {
        return false;
    }
    const auto* pointer = reinterpret_cast<const void*>(address);
    MEMORY_BASIC_INFORMATION region{};
    if (virtualQuery(pointer, &region, sizeof(region)) == 0 ||
        region.State != MEM_COMMIT ||
        (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0 ||
        !platform::RegionContains(region, pointer, sizeof(std::uint32_t))) {
        return false;
    }
    switch (region.Protect & 0xFFU) {
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

// Returns the function in an import slot, or nullptr when the module does not
// import it or the slot cannot be read.
[[nodiscard]] void* ReadImportSlot(
    VtableHookPlatform::VirtualQueryFn virtualQuery,
    std::uintptr_t moduleBase,
    std::uintptr_t slotOffset) noexcept {
    std::uintptr_t slotAddress{};
    if (slotOffset == 0 ||
        !platform::TryAddAddress(moduleBase, slotOffset, slotAddress)) {
        return nullptr;
    }
    auto** slot = reinterpret_cast<void**>(slotAddress);
    if (!platform::IsReadableRange(virtualQuery, slot, sizeof(*slot))) {
        return nullptr;
    }
    return *slot;
}

// libScePad accepts Bluetooth controllers only while the flag is 1. The game
// calls XInputGetCapabilities for a controller index right before it opens
// a ScePad device for that index, so the flag is set before every open.
void SetScePadBluetoothFlag() noexcept {
    std::uint32_t* const flag =
        activeScePadBluetoothFlag.load(std::memory_order_acquire);
    if (flag == nullptr) {
        return;
    }
    std::atomic_ref<std::uint32_t> value{*flag};
    if (value.load(std::memory_order_relaxed) != 1) {
        value.store(1, std::memory_order_relaxed);
    }
}

void RecordGameXInputResult(DWORD userIndex, DWORD status) noexcept {
    if (userIndex < gameXInputConnected.size()) {
        gameXInputConnected[userIndex].store(
            status == ERROR_SUCCESS, std::memory_order_relaxed);
    }
}

// Forwarded gamepads take the indices the game's XInput leaves empty, in
// order.
[[nodiscard]] bool ReadForwardedGamepad(
    DWORD userIndex,
    XINPUT_GAMEPAD& gamepad) noexcept {
    const ForwardedGamepadQuery query =
        activeForwardedGamepadQuery.load(std::memory_order_acquire);
    if (query == nullptr || userIndex >= gameXInputConnected.size()) {
        return false;
    }
    std::size_t padIndex{};
    for (DWORD lowerIndex = 0; lowerIndex < userIndex; ++lowerIndex) {
        if (!gameXInputConnected[lowerIndex].load(std::memory_order_relaxed)) {
            ++padIndex;
        }
    }
    InputState::GamepadSnapshot snapshot;
    if (!query(padIndex, snapshot)) {
        return false;
    }
    gamepad = {};
    gamepad.wButtons = snapshot.buttons;
    gamepad.bLeftTrigger = snapshot.leftTrigger;
    gamepad.bRightTrigger = snapshot.rightTrigger;
    gamepad.sThumbLX = snapshot.leftX;
    gamepad.sThumbLY = snapshot.leftY;
    gamepad.sThumbRX = snapshot.rightX;
    gamepad.sThumbRY = snapshot.rightY;
    return true;
}

[[nodiscard]] DWORD NextForwardedPacketNumber(
    DWORD userIndex,
    const XINPUT_GAMEPAD& gamepad) noexcept {
    platform::MutexLock lock{forwardedPacketMutex};
    ForwardedPacket& packet = forwardedPackets[userIndex];
    if (std::memcmp(&packet.gamepad, &gamepad, sizeof(gamepad)) != 0) {
        packet.gamepad = gamepad;
        ++packet.number;
    }
    return packet.number;
}

using ReadFileFn =
    BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using GetOverlappedResultExFn =
    BOOL(WINAPI*)(HANDLE, LPOVERLAPPED, LPDWORD, DWORD, BOOL);
using HidDGetAttributesFn = BOOLEAN(__stdcall*)(HANDLE, PHIDD_ATTRIBUTES);

std::atomic<ReadFileFn> activeReadFile;
std::atomic<GetOverlappedResultExFn> activeGetOverlappedResultEx;
std::atomic<HidDGetAttributesFn> activeHidDGetAttributes;

// A HID handle Fallout's libScePad opened for a PlayStation pad. The
// enumerator asks HidD_GetAttributes for the IDs of every handle it opens,
// and the pad's reader thread then reads reports from it with overlapped
// ReadFile and GetOverlappedResultEx (RE/scepad_bluetooth_controllers.md).
// pad is written before handle is published. The pending fields are used
// only by the pad's reader thread.
struct ScePadDevice final {
    std::atomic<HANDLE> handle{};
    std::atomic<ULONGLONG> lastReadTick{};
    PlayStationPad pad{};
    LPOVERLAPPED pendingOverlapped{};
    std::uint8_t* pendingBuffer{};
    DWORD pendingSize{};
};
constexpr std::size_t kMaxScePadDevices = 8;
// A pad that has read nothing for this long does not take a user index.
// libScePad reads continuously and gives up a read after 100 ms.
constexpr ULONGLONG kScePadIdleMs = 1'000;
std::array<ScePadDevice, kMaxScePadDevices> scePadDevices{};
std::mutex scePadDeviceMutex;

[[nodiscard]] ScePadDevice* FindScePadDevice(HANDLE handle) noexcept {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    for (ScePadDevice& device : scePadDevices) {
        if (device.handle.load(std::memory_order_acquire) == handle) {
            return &device;
        }
    }
    return nullptr;
}

// Adds or removes handle as a PlayStation pad after the enumerator read its
// IDs. Closed handles are not seen, so a full list replaces the pad that read
// least recently.
void RecordScePadDevice(
    HANDLE handle,
    std::optional<PlayStationPad> pad,
    const HIDD_ATTRIBUTES& attributes) noexcept {
    platform::MutexLock lock{scePadDeviceMutex};
    ScePadDevice* device = FindScePadDevice(handle);
    if (!pad) {
        if (device != nullptr) {
            device->handle.store(nullptr, std::memory_order_release);
        }
        return;
    }
    if (device != nullptr) {
        device->pad = *pad;
        return;
    }
    device = &scePadDevices[0];
    for (ScePadDevice& candidate : scePadDevices) {
        if (candidate.handle.load(std::memory_order_acquire) == nullptr) {
            device = &candidate;
            break;
        }
        if (candidate.lastReadTick.load(std::memory_order_relaxed) <
            device->lastReadTick.load(std::memory_order_relaxed)) {
            device = &candidate;
        }
    }
    device->handle.store(nullptr, std::memory_order_release);
    device->pad = *pad;
    device->pendingOverlapped = nullptr;
    device->pendingBuffer = nullptr;
    device->pendingSize = 0;
    device->lastReadTick.store(::GetTickCount64(), std::memory_order_relaxed);
    device->handle.store(handle, std::memory_order_release);
    DiagnosticLogFormat(
        "xScal GamepadInputFilter: libScePad opened %s %04X:%04X",
        *pad == PlayStationPad::DualSense ? "DualSense" : "DualShock 4",
        attributes.VendorID,
        attributes.ProductID);
}

void ForgetScePadDevice(ScePadDevice& device) noexcept {
    platform::MutexLock lock{scePadDeviceMutex};
    device.handle.store(nullptr, std::memory_order_release);
}

// PlayStation pads take the indices the game's XInput leaves empty, in the
// order libScePad opened them, like the pads Input.PollGamepad reads.
[[nodiscard]] std::optional<std::uint32_t> FindScePadUserIndex(
    const ScePadDevice& device,
    ULONGLONG now) noexcept {
    std::size_t padIndex = 0;
    for (const ScePadDevice& other : scePadDevices) {
        if (&other == &device) {
            break;
        }
        if (other.handle.load(std::memory_order_acquire) != nullptr &&
            now - other.lastReadTick.load(std::memory_order_relaxed) <
                kScePadIdleMs) {
            ++padIndex;
        }
    }
    for (std::uint32_t userIndex = 0; userIndex < gameXInputConnected.size();
         ++userIndex) {
        if (gameXInputConnected[userIndex].load(std::memory_order_relaxed)) {
            continue;
        }
        if (padIndex == 0) {
            return userIndex;
        }
        --padIndex;
    }
    return std::nullopt;
}

// Hides suppressed buttons, and with analog suppression the sticks and
// triggers, in every report of one finished read.
void FilterScePadRead(
    ScePadDevice& device,
    std::uint8_t* buffer,
    DWORD length,
    bool bluetooth) noexcept {
    const ULONGLONG now = ::GetTickCount64();
    device.lastReadTick.store(now, std::memory_order_relaxed);
    const std::optional<std::uint32_t> userIndex =
        FindScePadUserIndex(device, now);
    if (!userIndex || buffer == nullptr) {
        return;
    }
    const bool centerAnalog = activeSuppression.IsAnalogSuppressed(*userIndex);
    const std::size_t reportSize =
        bluetooth ? kScePadBluetoothReportSize : kScePadUsbReportSize;
    for (std::size_t at = 0; at + reportSize <= length; at += reportSize) {
        const std::span<std::uint8_t> report{buffer + at, reportSize};
        const std::optional<std::uint16_t> pressed =
            ReadScePadReportButtons(device.pad, bluetooth, report);
        if (!pressed) {
            continue;
        }
        const std::uint16_t hidden =
            activeSuppression.TakeHiddenButtons(*userIndex, *pressed);
        if ((hidden & *pressed) != 0 || centerAnalog) {
            (void)ClearScePadReportInput(
                device.pad, bluetooth, report, hidden, centerAnalog);
        }
    }
}

[[nodiscard]] bool IsScePadReadSize(DWORD size) noexcept {
    return size == kScePadUsbReadSize || size == kScePadBluetoothReadSize;
}

// Every ReadFile of the game passes here. Only a read of libScePad's buffer
// size into a known pad handle is looked at: a read that finishes at once is
// filtered here, a pending one when GetOverlappedResultEx reports it done.
BOOL WINAPI HookedReadFile(
    HANDLE file,
    LPVOID buffer,
    DWORD size,
    LPDWORD bytesRead,
    LPOVERLAPPED overlapped) noexcept {
    const ReadFileFn original = activeReadFile.load(std::memory_order_acquire);
    if (original == nullptr) {
        ::SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    ScePadDevice* const device =
        overlapped != nullptr && buffer != nullptr && IsScePadReadSize(size)
        ? FindScePadDevice(file)
        : nullptr;
    const BOOL result = original(file, buffer, size, bytesRead, overlapped);
    if (device == nullptr) {
        return result;
    }
    const DWORD error = result ? ERROR_SUCCESS : ::GetLastError();
    const bool bluetooth = size == kScePadBluetoothReadSize;
    if (result) {
        const DWORD length = bytesRead != nullptr
            ? *bytesRead
            : static_cast<DWORD>(overlapped->InternalHigh);
        FilterScePadRead(
            *device, static_cast<std::uint8_t*>(buffer), (std::min)(length, size),
            bluetooth);
    } else if (error == ERROR_IO_PENDING) {
        device->pendingOverlapped = overlapped;
        device->pendingBuffer = static_cast<std::uint8_t*>(buffer);
        device->pendingSize = size;
    } else if (error == ERROR_DEVICE_NOT_CONNECTED ||
        error == ERROR_INVALID_HANDLE) {
        ForgetScePadDevice(*device);
    }
    if (!result) {
        ::SetLastError(error);
    }
    return result;
}

BOOL WINAPI HookedGetOverlappedResultEx(
    HANDLE file,
    LPOVERLAPPED overlapped,
    LPDWORD bytesTransferred,
    DWORD milliseconds,
    BOOL alertable) noexcept {
    const GetOverlappedResultExFn original =
        activeGetOverlappedResultEx.load(std::memory_order_acquire);
    if (original == nullptr) {
        ::SetLastError(ERROR_INVALID_FUNCTION);
        return FALSE;
    }
    const BOOL result =
        original(file, overlapped, bytesTransferred, milliseconds, alertable);
    if (!result || overlapped == nullptr || bytesTransferred == nullptr) {
        return result;
    }
    ScePadDevice* const device = FindScePadDevice(file);
    if (device == nullptr || device->pendingOverlapped != overlapped) {
        return result;
    }
    device->pendingOverlapped = nullptr;
    FilterScePadRead(
        *device,
        device->pendingBuffer,
        (std::min)(*bytesTransferred, device->pendingSize),
        device->pendingSize == kScePadBluetoothReadSize);
    return result;
}

BOOLEAN __stdcall HookedHidDGetAttributes(
    HANDLE device,
    PHIDD_ATTRIBUTES attributes) noexcept {
    const HidDGetAttributesFn original =
        activeHidDGetAttributes.load(std::memory_order_acquire);
    if (original == nullptr) {
        return FALSE;
    }
    const BOOLEAN result = original(device, attributes);
    if (result && attributes != nullptr) {
        RecordScePadDevice(
            device,
            FindPlayStationPad(attributes->VendorID, attributes->ProductID),
            *attributes);
    }
    return result;
}

void ClearScePadState() noexcept {
    activeReadFile.store(nullptr, std::memory_order_release);
    activeGetOverlappedResultEx.store(nullptr, std::memory_order_release);
    activeHidDGetAttributes.store(nullptr, std::memory_order_release);
    platform::MutexLock lock{scePadDeviceMutex};
    for (ScePadDevice& device : scePadDevices) {
        device.handle.store(nullptr, std::memory_order_release);
    }
}

void ClearForwardingState() noexcept {
    activeForwardedGamepadQuery.store(nullptr, std::memory_order_release);
    activeScePadBluetoothFlag.store(nullptr, std::memory_order_release);
    xinput14GetState.store(nullptr, std::memory_order_release);
    xinput14GetCapabilities.store(nullptr, std::memory_order_release);
    xinput14SetState.store(nullptr, std::memory_order_release);
    for (auto& connected : gameXInputConnected) {
        connected.store(false, std::memory_order_relaxed);
    }
}

}  // namespace

namespace {

// The RVA of the import slot of functionName (or of ordinal, when not 0) in
// an import descriptor of one of moduleNames, or 0 when there is none.
[[nodiscard]] std::uintptr_t FindImportSlotRva(
    std::uintptr_t moduleBase,
    VtableHookPlatform::VirtualQueryFn virtualQuery,
    std::span<const std::string_view> moduleNames,
    WORD ordinal,
    std::string_view functionName) noexcept {
    if (moduleBase == 0 || virtualQuery == nullptr) {
        return 0;
    }

    IMAGE_DOS_HEADER dos{};
    if (!platform::ReadBytes(
            virtualQuery,
            reinterpret_cast<const void*>(moduleBase),
            &dos,
            sizeof(dos)) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE ||
        dos.e_lfanew < 0) {
        return 0;
    }

    std::uintptr_t ntAddress{};
    IMAGE_NT_HEADERS64 nt{};
    if (!platform::TryAddAddress(
            moduleBase,
            static_cast<std::uint32_t>(dos.e_lfanew),
            ntAddress) ||
        !platform::ReadBytes(
            virtualQuery,
            reinterpret_cast<const void*>(ntAddress),
            &nt,
            sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt.OptionalHeader.SizeOfImage == 0 ||
        nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) {
        return 0;
    }

    const auto imageSize = nt.OptionalHeader.SizeOfImage;
    const auto directory =
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress == 0 ||
        directory.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR) ||
        directory.VirtualAddress > imageSize ||
        directory.Size > imageSize - directory.VirtualAddress) {
        return 0;
    }

    const auto descriptorCount = std::min<std::size_t>(
        directory.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR),
        1024);
    for (std::size_t descriptorIndex = 0;
         descriptorIndex < descriptorCount;
         ++descriptorIndex) {
        IMAGE_IMPORT_DESCRIPTOR descriptor{};
        const auto descriptorRva =
            static_cast<std::uint64_t>(directory.VirtualAddress) +
            descriptorIndex * sizeof(descriptor);
        if (!ReadRva(
                virtualQuery,
                moduleBase,
                imageSize,
                descriptorRva,
                descriptor)) {
            return 0;
        }
        if (descriptor.Name == 0 && descriptor.FirstThunk == 0) {
            break;
        }
        if (descriptor.Name == 0 || descriptor.FirstThunk == 0 ||
            descriptor.OriginalFirstThunk == 0 ||
            !IsImportModuleNamed(
                virtualQuery,
                moduleBase,
                imageSize,
                descriptor.Name,
                moduleNames)) {
            continue;
        }

        constexpr std::size_t kMaximumImportsPerModule = 4096;
        for (std::size_t thunkIndex = 0;
             thunkIndex < kMaximumImportsPerModule;
             ++thunkIndex) {
            IMAGE_THUNK_DATA64 originalThunk{};
            const auto thunkByteOffset =
                static_cast<std::uint64_t>(thunkIndex) * sizeof(originalThunk);
            if (!ReadRva(
                    virtualQuery,
                    moduleBase,
                    imageSize,
                    static_cast<std::uint64_t>(
                        descriptor.OriginalFirstThunk) + thunkByteOffset,
                    originalThunk)) {
                break;
            }
            if (originalThunk.u1.AddressOfData == 0) {
                break;
            }
            if (IMAGE_SNAP_BY_ORDINAL64(originalThunk.u1.Ordinal)) {
                // if (IMAGE_ORDINAL64(originalThunk.u1.Ordinal) !=
                //     static_cast<WORD>(function)) {
                if (ordinal == 0 ||
                    IMAGE_ORDINAL64(originalThunk.u1.Ordinal) != ordinal) {
                    continue;
                }
            } else {
                if (originalThunk.u1.AddressOfData >
                    (std::numeric_limits<std::uint32_t>::max)()) {
                    continue;
                }

                const auto nameRva = static_cast<std::uint64_t>(
                    originalThunk.u1.AddressOfData) +
                    offsetof(IMAGE_IMPORT_BY_NAME, Name);
                if (nameRva > (std::numeric_limits<std::uint32_t>::max)() ||
                    !RvaStringEquals(
                        virtualQuery,
                        moduleBase,
                        imageSize,
                        static_cast<std::uint32_t>(nameRva),
                        functionName,
                        false)) {
                    continue;
                }
            }

            const auto slotRva =
                static_cast<std::uint64_t>(descriptor.FirstThunk) +
                thunkByteOffset;
            void* slotValue{};
            if (!ReadRva(
                    virtualQuery,
                    moduleBase,
                    imageSize,
                    slotRva,
                    slotValue)) {
                return 0;
            }
            return static_cast<std::uintptr_t>(slotRva);
        }
    }
    return 0;
}

}  // namespace

std::uintptr_t FindXInputImport(
    std::uintptr_t moduleBase,
    VtableHookPlatform::VirtualQueryFn virtualQuery,
    XInputFunction function) noexcept {
    return FindImportSlotRva(
        moduleBase,
        virtualQuery,
        kXInputModuleNames,
        static_cast<WORD>(function),
        XInputFunctionName(function));
}

std::uintptr_t FindNamedImport(
    std::uintptr_t moduleBase,
    VtableHookPlatform::VirtualQueryFn virtualQuery,
    std::string_view moduleName,
    std::string_view functionName) noexcept {
    const std::array names{moduleName};
    return FindImportSlotRva(moduleBase, virtualQuery, names, 0, functionName);
}

GamepadInputFilterController::GamepadInputFilterController(
    VtableHookPlatform platform,
    XInputImportResolver resolver,
    ForwardedGamepadQuery forwardedGamepadQuery) noexcept
    : platform_{platform},
      resolver_{resolver},
      forwardedGamepadQuery_{forwardedGamepadQuery},
      getStateHook_{platform},
      getCapabilitiesHook_{platform},
      setStateHook_{platform},
      readFileHook_{platform},
      overlappedResultHook_{platform},
      hidAttributesHook_{platform} {}

VtableHookStatus GamepadInputFilterController::Install(
    std::uintptr_t moduleBase) noexcept {
    platform::MutexLock lock{lifecycleMutex_};
    platform::MutexLock activeLock{activeFilterLifecycleMutex};
    if (getStateHook_.IsActive() ||
        activeFilterInstalled.load(std::memory_order_acquire)) {
        return VtableHookStatus::AlreadyActive;
    }
    if (moduleBase == 0 || resolver_ == nullptr ||
        platform_.virtualQuery == nullptr) {
        return VtableHookStatus::InvalidArgument;
    }

    const auto slotOffset =
        resolver_(moduleBase, platform_.virtualQuery, XInputFunction::GetState);
    std::uintptr_t slotAddress{};
    if (slotOffset == 0 || !platform::TryAddAddress(
            moduleBase, slotOffset, slotAddress)) {
        return VtableHookStatus::InvalidArgument;
    }
    auto** slot = reinterpret_cast<void**>(slotAddress);
    if (!platform::IsReadableRange(
            platform_.virtualQuery, slot, sizeof(*slot))) {
        return VtableHookStatus::SlotNotReadable;
    }

    const auto original = reinterpret_cast<XInputGetStateFn>(*slot);
    if (original == nullptr) {
        return VtableHookStatus::InvalidArgument;
    }
    activeSuppression.Reset();
    ClearForwardingState();
    activeXInputGetState.store(original, std::memory_order_release);
    activeFilterInstalled.store(true, std::memory_order_release);

    const auto status = getStateHook_.InstallSlot(
        slotOffset,
        moduleBase,
        reinterpret_cast<void*>(&HookedXInputGetState));
    if (status != VtableHookStatus::Installed) {
        activeFilterInstalled.store(false, std::memory_order_release);
        activeSuppression.Reset();
        return status;
    }

    // The game's view of these two functions only changes for forwarded
    // gamepads, so the filter works without them.
    const auto installOptionalSlot = [&](
        VtableHook& hook,
        XInputFunction function,
        auto& activeOriginal,
        void* replacement) {
        const auto optionalSlotOffset =
            resolver_(moduleBase, platform_.virtualQuery, function);
        void* const optionalOriginal = ReadImportSlot(
            platform_.virtualQuery, moduleBase, optionalSlotOffset);
        if (optionalOriginal == nullptr) {
            return;
        }
        using Function = std::remove_reference_t<decltype(activeOriginal)>::value_type;
        activeOriginal.store(
            reinterpret_cast<Function>(optionalOriginal),
            std::memory_order_release);
        const auto optionalStatus =
            hook.InstallSlot(optionalSlotOffset, moduleBase, replacement);
        if (optionalStatus != VtableHookStatus::Installed) {
            DiagnosticLogFormat(
                "xScal GamepadInputFilter: %s slot %s",
                XInputFunctionName(function).data(),
                VtableHookStatusName(optionalStatus));
        }
    };
    installOptionalSlot(
        getCapabilitiesHook_,
        XInputFunction::GetCapabilities,
        activeXInputGetCapabilities,
        reinterpret_cast<void*>(&HookedXInputGetCapabilities));
    installOptionalSlot(
        setStateHook_,
        XInputFunction::SetState,
        activeXInputSetState,
        reinterpret_cast<void*>(&HookedXInputSetState));
    InstallScePadSlots(moduleBase);
    return status;
}

// Fallout reads PlayStation pads with its own libScePad, which reads HID
// reports directly. These three slots let the suppressed buttons be removed
// from those reports too. They are replaced together or not at all.
void GamepadInputFilterController::InstallScePadSlots(
    std::uintptr_t moduleBase) noexcept {
    struct NamedSlot final {
        VtableHook& hook;
        std::string_view module;
        std::string_view function;
        void* replacement;
        std::uintptr_t offset{};
        void* original{};
    };
    std::array<NamedSlot, 3> slots{{
        {readFileHook_, "kernel32.dll", "ReadFile",
            reinterpret_cast<void*>(&HookedReadFile)},
        {overlappedResultHook_, "kernel32.dll", "GetOverlappedResultEx",
            reinterpret_cast<void*>(&HookedGetOverlappedResultEx)},
        {hidAttributesHook_, "hid.dll", "HidD_GetAttributes",
            reinterpret_cast<void*>(&HookedHidDGetAttributes)},
    }};
    for (NamedSlot& slot : slots) {
        slot.offset = FindNamedImport(
            moduleBase, platform_.virtualQuery, slot.module, slot.function);
        slot.original =
            ReadImportSlot(platform_.virtualQuery, moduleBase, slot.offset);
        if (slot.original == nullptr) {
            DiagnosticLogFormat(
                "xScal GamepadInputFilter: no %.*s import; PlayStation pads read by the game are not filtered",
                static_cast<int>(slot.function.size()),
                slot.function.data());
            return;
        }
    }
    activeReadFile.store(
        reinterpret_cast<ReadFileFn>(slots[0].original),
        std::memory_order_release);
    activeGetOverlappedResultEx.store(
        reinterpret_cast<GetOverlappedResultExFn>(slots[1].original),
        std::memory_order_release);
    activeHidDGetAttributes.store(
        reinterpret_cast<HidDGetAttributesFn>(slots[2].original),
        std::memory_order_release);
    for (NamedSlot& slot : slots) {
        const VtableHookStatus status =
            slot.hook.InstallSlot(slot.offset, moduleBase, slot.replacement);
        if (status != VtableHookStatus::Installed) {
            DiagnosticLogFormat(
                "xScal GamepadInputFilter: %.*s slot %s",
                static_cast<int>(slot.function.size()),
                slot.function.data(),
                VtableHookStatusName(status));
            RestoreScePadSlots();
            return;
        }
    }
    DiagnosticLog(
        "xScal GamepadInputFilter: libScePad HID reads pass through xScal");
}

void GamepadInputFilterController::RestoreScePadSlots() noexcept {
    for (VtableHook* hook :
        {&readFileHook_, &overlappedResultHook_, &hidAttributesHook_}) {
        if (hook->IsActive()) {
            (void)hook->Restore();
        }
    }
    // The originals stay set while any slot still points at a replacement,
    // which then keeps calling through.
    if (!readFileHook_.IsActive() && !overlappedResultHook_.IsActive() &&
        !hidAttributesHook_.IsActive()) {
        ClearScePadState();
    }
}

VtableHookStatus GamepadInputFilterController::Restore() noexcept {
    platform::MutexLock lock{lifecycleMutex_};
    platform::MutexLock activeLock{activeFilterLifecycleMutex};
    ClearForwardingState();
    RestoreScePadSlots();
    if (getCapabilitiesHook_.IsActive()) {
        (void)getCapabilitiesHook_.Restore();
    }
    if (setStateHook_.IsActive()) {
        (void)setStateHook_.Restore();
    }
    const auto status = getStateHook_.Restore();
    if (!getStateHook_.IsActive() &&
        activeFilterInstalled.load(std::memory_order_acquire)) {
        activeFilterInstalled.store(false, std::memory_order_release);
        activeSuppression.Reset();
    }
    return status;
}

bool GamepadInputFilterController::IsActive() const noexcept {
    return getStateHook_.IsActive();
}

bool GamepadInputFilterController::ForwardGamepads() noexcept {
    platform::MutexLock lock{lifecycleMutex_};
    if (!getStateHook_.IsActive() || !getCapabilitiesHook_.IsActive() ||
        forwardedGamepadQuery_ == nullptr) {
        return false;
    }
    activeForwardedGamepadQuery.store(
        forwardedGamepadQuery_, std::memory_order_release);
    return true;
}

bool GamepadInputFilterController::EnableScePadBluetooth(
    std::uintptr_t flagAddress) noexcept {
    platform::MutexLock lock{lifecycleMutex_};
    if (!getStateHook_.IsActive() ||
        !IsWritableDword(platform_.virtualQuery, flagAddress)) {
        return false;
    }
    activeScePadBluetoothFlag.store(
        reinterpret_cast<std::uint32_t*>(flagAddress),
        std::memory_order_release);
    return true;
}

bool GamepadInputFilterController::ReadEmptyIndicesFromXInput14() noexcept {
    platform::MutexLock lock{lifecycleMutex_};
    if (!getStateHook_.IsActive()) {
        return false;
    }
    const HMODULE xinput14 = ::GetModuleHandleW(L"xinput1_4.dll");
    if (xinput14 == nullptr) {
        return false;
    }
    const auto getState = reinterpret_cast<XInputGetStateFn>(
        ::GetProcAddress(xinput14, "XInputGetState"));
    if (getState == nullptr ||
        getState == activeXInputGetState.load(std::memory_order_acquire)) {
        return false;
    }
    xinput14GetCapabilities.store(
        reinterpret_cast<XInputGetCapabilitiesFn>(
            ::GetProcAddress(xinput14, "XInputGetCapabilities")),
        std::memory_order_release);
    xinput14SetState.store(
        reinterpret_cast<XInputSetStateFn>(
            ::GetProcAddress(xinput14, "XInputSetState")),
        std::memory_order_release);
    xinput14GetState.store(getState, std::memory_order_release);
    return true;
}

bool SuppressGamepadButtonsForGame(
    std::uint16_t buttons,
    std::uint32_t userIndex) noexcept {
    return activeFilterInstalled.load(std::memory_order_acquire) &&
        activeSuppression.Suppress(buttons, userIndex);
}

bool UnsuppressGamepadButtonsForGame(
    std::uint16_t buttons,
    std::uint32_t userIndex) noexcept {
    return activeFilterInstalled.load(std::memory_order_acquire) &&
        activeSuppression.Unsuppress(buttons, userIndex);
}

bool SuppressGamepadAnalogForGame(std::uint32_t userIndex) noexcept {
    return activeFilterInstalled.load(std::memory_order_acquire) &&
        activeSuppression.SuppressAnalog(userIndex);
}

bool UnsuppressGamepadAnalogForGame(std::uint32_t userIndex) noexcept {
    return activeFilterInstalled.load(std::memory_order_acquire) &&
        activeSuppression.UnsuppressAnalog(userIndex);
}

void HideGamepadsFromGame(bool hidden) noexcept {
    activeSuppression.SetAllHidden(hidden);
}

bool ClearGamepadSuppressionsForGame() noexcept {
    if (!activeFilterInstalled.load(std::memory_order_acquire)) {
        return false;
    }
    activeSuppression.Clear();
    return true;
}

DWORD WINAPI HookedXInputGetState(
    DWORD userIndex,
    XINPUT_STATE* state) noexcept {
    const auto original =
        activeXInputGetState.load(std::memory_order_acquire);
    if (original == nullptr) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    SetScePadBluetoothFlag();
    DWORD status = original(userIndex, state);
    const auto fromXInput14 =
        xinput14GetState.load(std::memory_order_acquire);
    // if (status != ERROR_SUCCESS && fromXInput14 != nullptr) {
    //     status = fromXInput14(userIndex, state);
    // }
    if (status != ERROR_SUCCESS && fromXInput14 != nullptr) {
        const ULONGLONG now = ::GetTickCount64();
        if (xinput14StateTimer.IsDue(userIndex, now)) {
            status = fromXInput14(userIndex, state);
            xinput14StateTimer.Record(userIndex, status == ERROR_SUCCESS, now);
        }
    }
    RecordGameXInputResult(userIndex, status);
    if (status != ERROR_SUCCESS && state != nullptr &&
        ReadForwardedGamepad(userIndex, state->Gamepad)) {
        state->dwPacketNumber =
            NextForwardedPacketNumber(userIndex, state->Gamepad);
        status = ERROR_SUCCESS;
    }
    if (status == ERROR_SUCCESS && state != nullptr) {
        activeSuppression.Filter(userIndex, *state);
    }
    return status;
}

DWORD WINAPI HookedXInputGetCapabilities(
    DWORD userIndex,
    DWORD flags,
    XINPUT_CAPABILITIES* capabilities) noexcept {
    const auto original =
        activeXInputGetCapabilities.load(std::memory_order_acquire);
    if (original == nullptr) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    SetScePadBluetoothFlag();
    // const DWORD status = original(userIndex, flags, capabilities);
    DWORD status = original(userIndex, flags, capabilities);
    const auto fromXInput14 =
        xinput14GetCapabilities.load(std::memory_order_acquire);
    // if (status != ERROR_SUCCESS && fromXInput14 != nullptr) {
    //     status = fromXInput14(userIndex, flags, capabilities);
    // }
    if (status != ERROR_SUCCESS && fromXInput14 != nullptr) {
        const ULONGLONG now = ::GetTickCount64();
        if (xinput14CapabilitiesTimer.IsDue(userIndex, now)) {
            status = fromXInput14(userIndex, flags, capabilities);
            xinput14CapabilitiesTimer.Record(userIndex, status == ERROR_SUCCESS, now);
        }
    }
    RecordGameXInputResult(userIndex, status);
    XINPUT_GAMEPAD gamepad{};
    if (status == ERROR_SUCCESS || capabilities == nullptr ||
        !ReadForwardedGamepad(userIndex, gamepad)) {
        return status;
    }
    // A gamepad with every button and full trigger and stick resolution,
    // and no vibration motors.
    *capabilities = {};
    capabilities->Type = XINPUT_DEVTYPE_GAMEPAD;
    capabilities->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
    capabilities->Gamepad.wButtons = XINPUT_GAMEPAD_DPAD_UP |
        XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_LEFT |
        XINPUT_GAMEPAD_DPAD_RIGHT | XINPUT_GAMEPAD_START |
        XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_LEFT_THUMB |
        XINPUT_GAMEPAD_RIGHT_THUMB | XINPUT_GAMEPAD_LEFT_SHOULDER |
        XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B |
        XINPUT_GAMEPAD_X | XINPUT_GAMEPAD_Y;
    capabilities->Gamepad.bLeftTrigger = 0xFF;
    capabilities->Gamepad.bRightTrigger = 0xFF;
    capabilities->Gamepad.sThumbLX = -1;
    capabilities->Gamepad.sThumbLY = -1;
    capabilities->Gamepad.sThumbRX = -1;
    capabilities->Gamepad.sThumbRY = -1;
    return ERROR_SUCCESS;
}

DWORD WINAPI HookedXInputSetState(
    DWORD userIndex,
    XINPUT_VIBRATION* vibration) noexcept {
    const auto original =
        activeXInputSetState.load(std::memory_order_acquire);
    if (original == nullptr) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    // const DWORD status = original(userIndex, vibration);
    DWORD status = original(userIndex, vibration);
    const auto fromXInput14 = xinput14SetState.load(std::memory_order_acquire);
    if (status != ERROR_SUCCESS && fromXInput14 != nullptr) {
        status = fromXInput14(userIndex, vibration);
    }
    XINPUT_GAMEPAD gamepad{};
    // Forwarded gamepads do not vibrate. The call reports success, as XInput
    // does for a connected controller.
    if (status != ERROR_SUCCESS && ReadForwardedGamepad(userIndex, gamepad)) {
        return ERROR_SUCCESS;
    }
    return status;
}

}
