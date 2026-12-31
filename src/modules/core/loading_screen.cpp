#include "modules/core/loading_screen.hpp"

#include "platform/diagnostics.hpp"
#include "platform/native_access.hpp"

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <thread>

namespace sf::modules {
namespace {

using ProgressCallback = void (*)(float progress);
using DrainTasks = bool (*)(void* manager);

constexpr DWORD kPollMs = 5;
constexpr DWORD kCheckMs = 100;
constexpr ULONGLONG kCheckTimeoutMs = 5 * 60 * 1000;
// Zero or less can stop the game's fade-finished event.
constexpr float kLoadFadeSeconds = 0.1f;
// WaitForTasks still has to run its own quit check and loader wake-up.
constexpr std::int64_t kDrainLoopMs = 50;
constexpr std::uint32_t kIdleMode = 6;
constexpr std::uint32_t kNoWaitMode = 7;
constexpr std::uint32_t kMaxFieldOffset = 0x2000;

// An instruction with one displacement: opcode bytes, displacement, tail.
struct Instruction final {
    std::array<std::uint8_t, 4> opcode;
    std::uint8_t opcodeSize;
    std::uint8_t displacementSize;
    // -1 when nothing follows the displacement.
    int tail;

    [[nodiscard]] constexpr std::size_t size() const noexcept
    {
        return std::size_t{opcodeSize} + displacementSize + (tail >= 0 ? 1 : 0);
    }
};

constexpr Instruction kSetLoadActive{{0xC6, 0x05}, 2, 4, 1};           // mov byte [rip], 1
constexpr Instruction kReadFadeIn{{0xF3, 0x0F, 0x10, 0x05}, 4, 4, -1}; // movss xmm0, [rip]
constexpr Instruction kReadFade{{0xF3, 0x0F, 0x10, 0x15}, 4, 4, -1};   // movss xmm2, [rip]
constexpr Instruction kReadManager{{0x48, 0x8B, 0x0D}, 3, 4, -1};      // mov rcx, [rip]
constexpr Instruction kCompareMode{{0x83, 0xBE}, 2, 4, 6};             // cmp dword [rsi+x], 6
constexpr Instruction kReadInFlight{{0x8B, 0x93}, 2, 4, -1};           // mov edx, [rbx+x]
constexpr Instruction kReadPending{{0x8B, 0x83}, 2, 4, -1};            // mov eax, [rbx+x]
constexpr Instruction kReadThread{{0x48, 0x8B, 0xBB}, 3, 4, -1};       // mov rdi, [rbx+x]
constexpr Instruction kCallImport{{0xFF, 0x15}, 2, 4, -1};             // call [rip]
constexpr Instruction kCompareThreadId{{0x3B, 0x47}, 2, 1, -1};        // cmp eax, [rdi+x]
constexpr Instruction kReadCallback{{0x48, 0x8B, 0x8B}, 3, 4, -1};     // mov rcx, [rbx+x]
constexpr Instruction kCallDrain{{0xE8}, 1, 4, -1};                    // call rel32
constexpr Instruction kLoadCallback{{0x48, 0x8D, 0x0D}, 3, 4, -1};     // lea rcx, [rip]
constexpr Instruction kStoreCallback{{0x48, 0x89, 0x88}, 3, 4, -1};    // mov [rax+x], rcx
constexpr std::array<std::uint8_t, 2> kCallRcx{0xFF, 0xD1};

// IOManager fields that WaitForTasks reads, and the functions it calls.
struct LoaderWait final {
    const volatile std::uintptr_t* manager{};
    std::uint32_t mode{};
    std::uint32_t inFlight{};
    std::uint32_t pending{};
    std::uint32_t threadObject{};
    std::uint32_t threadId{};
    std::uint32_t callback{};
    ProgressCallback gameCallback{};
    DrainTasks drain{};
};

// A fade setting. The game's value is read while no loading screen is up,
// because another plugin can change the same setting during a load.
struct FadeSetting final {
    volatile float* value{};
    float gameSeconds{};
};

config::LoadingScreenProfile addresses{};
const volatile std::uint8_t* loadActive{};
std::array<FadeSetting, 2> fades{};
LoaderWait loaderWait{};
bool loadRunning{};
std::atomic<std::uint32_t> finishedLoads{};

[[nodiscard]] bool readDisplacement(
    std::uintptr_t address, const Instruction& instruction, std::int32_t& displacement) noexcept
{
    std::array<std::uint8_t, 9> code{};
    if (!platform::TryCopyBytes(
            reinterpret_cast<const void*>(address), code.data(), instruction.size()) ||
        std::memcmp(code.data(), instruction.opcode.data(), instruction.opcodeSize) != 0 ||
        (instruction.tail >= 0 && code[instruction.size() - 1] != instruction.tail))
        return false;
    if (instruction.displacementSize == 1)
        displacement = static_cast<std::int8_t>(code[instruction.opcodeSize]);
    else
        std::memcpy(&displacement, code.data() + instruction.opcodeSize, sizeof(displacement));
    return true;
}

[[nodiscard]] bool readTarget(
    std::uintptr_t address, const Instruction& instruction, std::uintptr_t& target) noexcept
{
    std::int32_t displacement{};
    if (!readDisplacement(address, instruction, displacement))
        return false;
    target = address + instruction.size() + static_cast<std::intptr_t>(displacement);
    return true;
}

[[nodiscard]] bool pointsAt(
    std::uintptr_t address, const Instruction& instruction, std::uintptr_t expected) noexcept
{
    std::uintptr_t target{};
    return readTarget(address, instruction, target) && target == expected;
}

[[nodiscard]] bool readFieldOffset(std::uintptr_t address, const Instruction& instruction,
    std::uint32_t alignment, std::uint32_t& offset) noexcept
{
    std::int32_t displacement{};
    if (!readDisplacement(address, instruction, displacement) || displacement <= 0)
        return false;
    offset = static_cast<std::uint32_t>(displacement);
    return offset < kMaxFieldOffset && offset % alignment == 0;
}

[[nodiscard]] bool callsGetCurrentThreadId(std::uintptr_t address) noexcept
{
    std::uintptr_t slot{};
    const void* imported{};
    if (!readTarget(address, kCallImport, slot) ||
        !platform::TryCopyBytes(reinterpret_cast<const void*>(slot), &imported, sizeof(imported)) ||
        imported == nullptr)
        return false;
    for (const wchar_t* const name : {L"kernel32.dll", L"kernelbase.dll"}) {
        const HMODULE module = GetModuleHandleW(name);
        if (module != nullptr &&
            imported == reinterpret_cast<const void*>(GetProcAddress(module, "GetCurrentThreadId")))
            return true;
    }
    return false;
}

[[nodiscard]] bool findFades() noexcept
{
    if (!pointsAt(addresses.fadeInSecondsRead, kReadFadeIn, addresses.fadeInSeconds) ||
        !pointsAt(addresses.fadeSecondsRead, kReadFade, addresses.fadeSeconds))
        return false;
    fades[0].value = reinterpret_cast<volatile float*>(addresses.fadeInSeconds);
    fades[1].value = reinterpret_cast<volatile float*>(addresses.fadeSeconds);
    return true;
}

[[nodiscard]] bool findLoaderWait() noexcept
{
    LoaderWait found{};
    std::uint32_t storedCallback{};
    std::array<std::uint8_t, kCallRcx.size()> call{};
    // The callback call has to sit right before the read that picks the sleep.
    if (!pointsAt(addresses.managerRead, kReadManager, addresses.manager) ||
        !readFieldOffset(addresses.modeCheck, kCompareMode, 4, found.mode) ||
        !readFieldOffset(addresses.inFlightRead, kReadInFlight, 4, found.inFlight) ||
        !readFieldOffset(addresses.pendingRead, kReadPending, 4, found.pending) ||
        !readFieldOffset(addresses.threadRead, kReadThread, 8, found.threadObject) ||
        !callsGetCurrentThreadId(addresses.threadRead + kReadThread.size()) ||
        !readFieldOffset(addresses.threadIdCheck, kCompareThreadId, 4, found.threadId) ||
        !readFieldOffset(addresses.callbackRead, kReadCallback, 8, found.callback) ||
        !platform::TryCopyBytes(
            reinterpret_cast<const void*>(addresses.callbackCall), call.data(), call.size()) ||
        call != kCallRcx || addresses.callbackCall + call.size() != addresses.inFlightRead ||
        !pointsAt(addresses.drainCall, kCallDrain, addresses.drain) ||
        !pointsAt(addresses.gameCallbackLoad, kLoadCallback, addresses.gameCallback) ||
        !readFieldOffset(addresses.gameCallbackStore, kStoreCallback, 8, storedCallback) ||
        storedCallback != found.callback)
        return false;
    found.manager = reinterpret_cast<const volatile std::uintptr_t*>(addresses.manager);
    found.gameCallback = reinterpret_cast<ProgressCallback>(addresses.gameCallback);
    found.drain = reinterpret_cast<DrainTasks>(addresses.drain);
    loaderWait = found;
    return true;
}

// False until every check has passed.
[[nodiscard]] bool checkGameCode() noexcept
{
    if (loadActive == nullptr) {
        if (!pointsAt(addresses.loadActiveSet, kSetLoadActive, addresses.loadActive))
            return false;
        loadActive = reinterpret_cast<const volatile std::uint8_t*>(addresses.loadActive);
    }
    const bool fadesFound = fades[0].value != nullptr || findFades();
    const bool waitFound = loaderWait.manager != nullptr || findLoaderWait();
    return fadesFound && waitFound;
}

[[nodiscard]] std::uint32_t readField(std::uintptr_t object, std::uint32_t offset) noexcept
{
    return *reinterpret_cast<const volatile std::uint32_t*>(object + offset);
}

[[nodiscard]] std::int64_t milliseconds() noexcept
{
    LARGE_INTEGER counter{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return counter.QuadPart * 1000 / frequency.QuadPart;
}

// WaitForTasks calls this right before it picks Sleep(50) or Sleep(1). The task
// count only drops when the loader thread completes a task, so one drain here
// would still end in Sleep(50).
void finishTasksDuringWait(float progress) noexcept
{
    loaderWait.gameCallback(progress);

    const std::uintptr_t manager = *loaderWait.manager;
    if (manager == 0)
        return;
    const std::uint32_t mode = readField(manager, loaderWait.mode);
    if (mode == kIdleMode || mode == kNoWaitMode)
        return;
    // The count cannot drop while the loader thread itself waits here.
    const std::uintptr_t thread =
        *reinterpret_cast<const volatile std::uintptr_t*>(manager + loaderWait.threadObject);
    if (thread != 0 && readField(thread, loaderWait.threadId) == GetCurrentThreadId())
        return;

    const std::int64_t limit = milliseconds() + kDrainLoopMs;
    while (readField(manager, loaderWait.inFlight) > readField(manager, loaderWait.pending)) {
        (void)loaderWait.drain(reinterpret_cast<void*>(manager));
        if (milliseconds() >= limit)
            break;
        Sleep(1);
    }
}

// Only swaps when the field holds `from`, so a callback from a plugin stays.
void swapWaitCallback(ProgressCallback from, ProgressCallback to) noexcept
{
    const std::uintptr_t manager = loaderWait.manager != nullptr ? *loaderWait.manager : 0;
    if (manager == 0)
        return;
    (void)InterlockedCompareExchangePointer(
        reinterpret_cast<void* volatile*>(manager + loaderWait.callback),
        reinterpret_cast<void*>(to), reinterpret_cast<void*>(from));
}

void poll() noexcept
{
    if (!loadRunning) {
        for (FadeSetting& fade : fades) {
            if (fade.value == nullptr)
                continue;
            const float seconds = *fade.value;
            // Read the flag again: a load that just started may have changed it.
            if (*loadActive != 0)
                break;
            // A plugin that saved our value can write it back after the load.
            if (seconds != kLoadFadeSeconds)
                fade.gameSeconds = seconds;
            else if (fade.gameSeconds > 0.0f)
                *fade.value = fade.gameSeconds;
        }
    }

    const bool active = *loadActive != 0;
    if (active == loadRunning)
        return;
    loadRunning = active;
    if (!active)
        finishedLoads.fetch_add(1, std::memory_order_relaxed);
    for (const FadeSetting& fade : fades) {
        if (fade.value == nullptr || fade.gameSeconds <= kLoadFadeSeconds)
            continue;
        if (active)
            *fade.value = kLoadFadeSeconds;
        else if (*fade.value == kLoadFadeSeconds)
            *fade.value = fade.gameSeconds;
    }
    if (active)
        swapWaitCallback(loaderWait.gameCallback, &finishTasksDuringWait);
    else
        swapWaitCallback(&finishTasksDuringWait, loaderWait.gameCallback);
}

void run() noexcept
{
    // The game's code is still encrypted when xScal starts.
    const ULONGLONG deadline = GetTickCount64() + kCheckTimeoutMs;
    while (!checkGameCode()) {
        if (GetTickCount64() >= deadline)
            break;
        Sleep(kCheckMs);
    }
    DiagnosticLogFormat("xScal LoadingScreen: short fades %s, short loader waits %s",
        fades[0].value != nullptr ? "on" : "off",
        loaderWait.manager != nullptr ? "on" : "off");
    if (fades[0].value == nullptr && loaderWait.manager == nullptr)
        return;
    for (;;) {
        poll();
        Sleep(kPollMs);
    }
}

void setAddresses(
    const config::LoadingScreenProfile& profile, std::uintptr_t moduleBase) noexcept
{
    // The profile is all RVAs.
    std::array<std::uintptr_t, sizeof(profile) / sizeof(std::uintptr_t)> values{};
    static_assert(sizeof(values) == sizeof(profile));
    std::memcpy(values.data(), &profile, sizeof(profile));
    for (std::uintptr_t& value : values)
        value += moduleBase;
    std::memcpy(&addresses, values.data(), sizeof(addresses));
}

}

void StartLoadingScreenChanges(
    const config::LoadingScreenProfile& profile, std::uintptr_t moduleBase) noexcept
{
    if (profile.loadActive == 0) {
        DiagnosticLog("xScal LoadingScreen: no loading screen records for this build; loading screens are unchanged");
        return;
    }
    setAddresses(profile, moduleBase);
    try {
        std::thread(run).detach();
    } catch (...) {
        DiagnosticLog("xScal LoadingScreen: the thread could not be started; loading screens are unchanged");
    }
}

std::uint32_t FinishedLoadCount() noexcept
{
    return finishedLoads.load(std::memory_order_relaxed);
}

bool CheckLoadingScreenForTest(
    const config::LoadingScreenProfile& profile, std::uintptr_t moduleBase) noexcept
{
    setAddresses(profile, moduleBase);
    loadActive = nullptr;
    fades = {};
    loaderWait = {};
    loadRunning = false;
    return checkGameCode();
}

void PollLoadingScreenForTest() noexcept
{
    poll();
}

}  // namespace sf::modules
