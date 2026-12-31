#include "input/input_state.hpp"

#include "input/hid_gamepad.hpp"
#include "input/xinput_hook.hpp"
#include "platform/diagnostics.hpp"
#include "platform/mutex_lock.hpp"

#include <Windows.h>
#include <CommCtrl.h>
#include <Xinput.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <new>

namespace sf {
namespace {

constexpr LPARAM kSubclassDispatchMarker = 1;

// A pending install stops waiting for the window thread after this time.
constexpr ULONGLONG kSubclassInstallTimeoutMs = 2'000;

// Posted to the window thread to install the subclass there. The request stays
// in pendingSubclassRequest until InputState takes its result. The
// caller never waits for the window thread, because that thread can be waiting
// on the thread that runs the Scaleform callback.
struct SubclassRequest final {
    InputState* input{};
    HWND window{};
    HHOOK hook{};
    ULONGLONG queuedAt{};
    std::atomic<bool> completed{};
    std::atomic<bool> succeeded{};
};

std::mutex subclassDispatchMutex;
std::atomic<SubclassRequest*> pendingSubclassRequest{};

LRESULT CALLBACK KeyboardWindowProcedure(
    HWND window,
    UINT message,
    WPARAM wParam,
    LPARAM lParam,
    UINT_PTR subclassId,
    DWORD_PTR referenceData) {
    if (message == WM_NULL && lParam == kSubclassDispatchMarker) {
        return DefSubclassProc(window, message, wParam, lParam);
    }
    auto* const input = reinterpret_cast<InputState*>(referenceData);
    if (input != nullptr && input->FilterKeyboardMessage(
            message,
            static_cast<std::uintptr_t>(wParam),
            static_cast<std::intptr_t>(lParam))) {
        if (message == WM_INPUT) {
            return DefWindowProcW(window, message, wParam, lParam);
        }
        return message == WM_UNICHAR && wParam == UNICODE_NOCHAR ? TRUE : 0;
    }
    if (message == WM_NCDESTROY) {
        // FilterKeyboardMessage has dropped the window, so the next install
        // subclasses the window that is in the foreground then.
        (void)::RemoveWindowSubclass(
            window, &KeyboardWindowProcedure, subclassId);
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

[[nodiscard]] bool SetKeyboardWindowSubclass(
    HWND window,
    InputState* input) noexcept {
    return ::SetWindowSubclass(
        window,
        &KeyboardWindowProcedure,
        reinterpret_cast<UINT_PTR>(input),
        reinterpret_cast<DWORD_PTR>(input)) != FALSE;
}

// Runs on the window thread when it retrieves the posted WM_NULL.
LRESULT CALLBACK SubclassInstallHook(
    int code, WPARAM wParam, LPARAM lParam) noexcept {
    if (code >= 0 && lParam != 0) {
        const auto* const message = reinterpret_cast<const MSG*>(lParam);
        platform::MutexLock dispatchLock{subclassDispatchMutex};
        SubclassRequest* const request =
            pendingSubclassRequest.load(std::memory_order_relaxed);
        if (request != nullptr && message->hwnd == request->window &&
            message->message == WM_NULL &&
            message->wParam == reinterpret_cast<WPARAM>(request) &&
            message->lParam == kSubclassDispatchMarker &&
            !request->completed.load(std::memory_order_acquire)) {
            request->succeeded.store(
                SetKeyboardWindowSubclass(request->window, request->input),
                std::memory_order_relaxed);
            request->completed.store(true, std::memory_order_release);
        }
    }
    return ::CallNextHookEx(nullptr, code, wParam, lParam);
}

// Queues the subclass install on ownerThread. Returns false when another
// install is pending or the request cannot be posted.
[[nodiscard]] bool QueueSubclassInstall(
    InputState& input,
    HWND window,
    DWORD ownerThread) noexcept {
    platform::MutexLock dispatchLock{subclassDispatchMutex};
    if (pendingSubclassRequest.load(std::memory_order_relaxed) !=
        nullptr) {
        return false;
    }
    auto* const request = new (std::nothrow) SubclassRequest{};
    if (request == nullptr) {
        return false;
    }
    request->input = &input;
    request->window = window;
    request->queuedAt = ::GetTickCount64();
    request->hook = ::SetWindowsHookExW(
        WH_GETMESSAGE,
        &SubclassInstallHook,
        nullptr,
        ownerThread);
    if (request->hook == nullptr) {
        delete request;
        return false;
    }
    pendingSubclassRequest.store(request, std::memory_order_relaxed);
    if (::PostMessageW(
            window,
            WM_NULL,
            reinterpret_cast<WPARAM>(request),
            kSubclassDispatchMarker) == FALSE) {
        pendingSubclassRequest.store(
            nullptr, std::memory_order_relaxed);
        (void)::UnhookWindowsHookEx(request->hook);
        delete request;
        return false;
    }
    return true;
}

[[nodiscard]] bool QueryAsyncKeyState(std::uint8_t key) noexcept {
    return (static_cast<unsigned short>(
                ::GetAsyncKeyState(static_cast<int>(key))) &
            0x8000U) != 0;
}

// Plugins check many keys and button combinations in one frame. The
// foreground and gamepad queries below reuse their result on the calling
// thread for this long, which is shorter than a frame, so each frame still
// reads new state.
constexpr LONGLONG kPollReuseMicroseconds = 1'000;

[[nodiscard]] LONGLONG ReadPerformanceCounter() noexcept {
    LARGE_INTEGER counter{};
    (void)::QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

[[nodiscard]] bool IsPollRecent(
    bool polled,
    LONGLONG polledAt,
    LONGLONG now) noexcept {
    static const LONGLONG reuseTicks = [] {
        LARGE_INTEGER frequency{};
        (void)::QueryPerformanceFrequency(&frequency);
        return frequency.QuadPart * kPollReuseMicroseconds / 1'000'000;
    }();
    return polled && now >= polledAt && now - polledAt < reuseTicks;
}

struct ForegroundPoll final {
    LONGLONG polledAt{};
    bool polled{};
    bool foreground{};
};

thread_local ForegroundPoll lastForegroundPoll{};

[[nodiscard]] bool IsCurrentProcessForeground() noexcept {
    const LONGLONG now = ReadPerformanceCounter();
    auto& poll = lastForegroundPoll;
    if (IsPollRecent(poll.polled, poll.polledAt, now)) {
        return poll.foreground;
    }

    bool foreground = false;
    const HWND foregroundWindow = ::GetForegroundWindow();
    if (foregroundWindow != nullptr) {
        DWORD processId{};
        (void)::GetWindowThreadProcessId(foregroundWindow, &processId);
        foreground = processId == ::GetCurrentProcessId();
    }
    poll = {now, true, foreground};
    return foreground;
}

[[nodiscard]] void* QueryTextInputWindow() noexcept {
    const HWND window = ::GetForegroundWindow();
    if (window == nullptr) {
        return nullptr;
    }

    DWORD processId{};
    return ::GetWindowThreadProcessId(window, &processId) != 0 &&
            processId == ::GetCurrentProcessId()
        ? window
        : nullptr;
}

[[nodiscard]] constexpr bool IsHighSurrogate(wchar_t value) noexcept {
    return value >= 0xD800 && value <= 0xDBFF;
}

[[nodiscard]] constexpr bool IsLowSurrogate(wchar_t value) noexcept {
    return value >= 0xDC00 && value <= 0xDFFF;
}

[[nodiscard]] std::size_t PreviousCharacter(
    const std::wstring& text,
    std::size_t cursor) noexcept {
    if (cursor >= 2 && IsLowSurrogate(text[cursor - 1]) &&
        IsHighSurrogate(text[cursor - 2])) {
        return cursor - 2;
    }
    return cursor - 1;
}

[[nodiscard]] std::size_t NextCharacter(
    const std::wstring& text,
    std::size_t cursor) noexcept {
    return cursor + (cursor + 1 < text.size() &&
            IsHighSurrogate(text[cursor]) &&
            IsLowSurrogate(text[cursor + 1])
        ? 2
        : 1);
}

struct XInputPoll final {
    LONGLONG polledAt{};
    bool polled{};
    bool connected{};
    XINPUT_STATE state{};
};

struct GamepadPoll final {
    LONGLONG polledAt{};
    bool polled{};
    bool found{};
    InputState::GamepadSnapshot snapshot{};
};

// The HID slot of a pad depends on every lower XInput index, and polls of
// disconnected indices are the slow ones, so each index is polled once per
// reuse interval.
thread_local std::array<XInputPoll, XUSER_MAX_COUNT> xinputPolls{};
thread_local std::array<GamepadPoll, XUSER_MAX_COUNT> gamepadPolls{};

[[nodiscard]] const XInputPoll& PollXInput(
    DWORD userIndex,
    LONGLONG now) noexcept {
    auto& poll = xinputPolls[userIndex];
    if (!IsPollRecent(poll.polled, poll.polledAt, now)) {
        // The hook replaces the game's import slot, so this call reads the
        // physical state.
        poll.state = {};
        poll.connected =
            ::XInputGetState(userIndex, &poll.state) == ERROR_SUCCESS;
        poll.polledAt = now;
        poll.polled = true;
    }
    return poll;
}

[[nodiscard]] bool ReadGamepadState(
    DWORD userIndex,
    LONGLONG now,
    InputState::GamepadSnapshot& snapshot) noexcept {
    snapshot = {};
    const XInputPoll& poll = PollXInput(userIndex, now);
    if (!poll.connected) {
        // HID gamepads take the indices XInput leaves empty, in the order
        // they were opened. Gamepad suppression filters only the game's
        // XInput calls, so it has no effect on these indices.
        const std::size_t hidGamepadCount = CountHidGamepads();
        if (hidGamepadCount == 0) {
            return false;
        }
        std::size_t padIndex{};
        for (DWORD lowerIndex = 0; lowerIndex < userIndex; ++lowerIndex) {
            if (!PollXInput(lowerIndex, now).connected) {
                ++padIndex;
            }
        }
        return padIndex < hidGamepadCount &&
            ReadHidGamepadState(padIndex, snapshot);
    }
    const XINPUT_GAMEPAD& gamepad = poll.state.Gamepad;
    snapshot.buttons = gamepad.wButtons;
    snapshot.leftTrigger = gamepad.bLeftTrigger;
    snapshot.rightTrigger = gamepad.bRightTrigger;
    snapshot.leftX = gamepad.sThumbLX;
    snapshot.leftY = gamepad.sThumbLY;
    snapshot.rightX = gamepad.sThumbRX;
    snapshot.rightY = gamepad.sThumbRY;
    snapshot.connected = true;
    return true;
}

[[nodiscard]] bool QueryGamepadState(
    std::uint32_t userIndex,
    InputState::GamepadSnapshot& snapshot) noexcept {
    snapshot = {};
    // InputState passes only indices below its gamepad count, which is
    // XUSER_MAX_COUNT.
    if (userIndex >= gamepadPolls.size()) {
        return false;
    }
    const LONGLONG now = ReadPerformanceCounter();
    auto& poll = gamepadPolls[userIndex];
    if (!IsPollRecent(poll.polled, poll.polledAt, now)) {
        poll.found = ReadGamepadState(userIndex, now, poll.snapshot);
        poll.polledAt = now;
        poll.polled = true;
    }
    snapshot = poll.snapshot;
    return poll.found;
}

}

InputState::InputState() noexcept
    : InputState(
          &QueryAsyncKeyState,
          &IsCurrentProcessForeground,
          &QueryGamepadState,
          &SuppressGamepadButtonsForGame,
          &UnsuppressGamepadButtonsForGame,
          &ClearGamepadSuppressionsForGame,
          &QueryTextInputWindow,
          &SuppressGamepadAnalogForGame,
          &UnsuppressGamepadAnalogForGame) {}

InputState::~InputState() {
    platform::MutexLock lock{mutex_};
    TakeSubclassInstallResult(true);
}

InputState::InputState(
    KeyStateQuery keyStateQuery,
    ForegroundProcessQuery foregroundProcessQuery,
    GamepadStateQuery gamepadStateQuery,
    GamepadButtonsCommand suppressGamepadButtons,
    GamepadButtonsCommand unsuppressGamepadButtons,
    ClearGamepadSuppressionsCommand clearGamepadSuppressions,
    TextInputWindowQuery textInputWindowQuery,
    GamepadAnalogCommand suppressGamepadAnalog,
    GamepadAnalogCommand unsuppressGamepadAnalog) noexcept
    : keyStateQuery_{keyStateQuery},
      foregroundProcessQuery_{foregroundProcessQuery},
      gamepadStateQuery_{gamepadStateQuery},
      suppressGamepadButtons_{suppressGamepadButtons},
      unsuppressGamepadButtons_{unsuppressGamepadButtons},
      clearGamepadSuppressions_{clearGamepadSuppressions},
      textInputWindowQuery_{textInputWindowQuery},
      suppressGamepadAnalog_{suppressGamepadAnalog},
      unsuppressGamepadAnalog_{unsuppressGamepadAnalog} {}

bool InputState::RegisterKey(std::uint8_t key) noexcept {
    platform::MutexLock lock{mutex_};
    registeredKeys_.set(key);
    return true;
}

bool InputState::UnregisterKey(std::uint8_t key) noexcept {
    platform::MutexLock lock{mutex_};
    if (!registeredKeys_.test(key)) {
        return false;
    }
    registeredKeys_.reset(key);
    return true;
}

void InputState::ClearKeys() noexcept {
    platform::MutexLock lock{mutex_};
    registeredKeys_.reset();
}

bool InputState::IsKeyPressed(std::uint8_t key) noexcept {
    return IsKeyPressed(key, key);
}

bool InputState::IsKeyPressed(std::uint8_t key, std::uint8_t userKey) noexcept {
    {
        platform::MutexLock lock{mutex_};
        if (!registeredKeys_.test(key)) {
            return false;
        }
    }

    return foregroundProcessQuery_ != nullptr && keyStateQuery_ != nullptr &&
        foregroundProcessQuery_() && keyStateQuery_(userKey);
}

std::bitset<256> InputState::HeldKeys() const noexcept {
    std::bitset<256> held;
    if (foregroundProcessQuery_ == nullptr || keyStateQuery_ == nullptr || !foregroundProcessQuery_())
        return held;
    for (std::size_t key = 1; key < held.size() - 1; ++key)
        held[key] = keyStateQuery_(static_cast<std::uint8_t>(key));
    return held;
}

std::bitset<256> InputState::HeldKeys(const std::bitset<256>& keys) const noexcept {
    std::bitset<256> held;
    if (keys.none() || keyStateQuery_ == nullptr || !IsGameInForeground())
        return held;
    for (std::size_t key = 1; key < held.size(); ++key)
        held[key] = keys[key] && keyStateQuery_(static_cast<std::uint8_t>(key));
    return held;
}

bool InputState::IsGameInForeground() const noexcept {
    return foregroundProcessQuery_ != nullptr && foregroundProcessQuery_();
}

std::uint32_t InputState::PressedKeyBits(
    std::span<const std::uint8_t> keys) const noexcept {
    if (keys.size() > 32 || foregroundProcessQuery_ == nullptr ||
        keyStateQuery_ == nullptr || !foregroundProcessQuery_()) {
        return 0;
    }
    std::uint32_t bits{};
    for (std::size_t index = 0; index < keys.size(); ++index) {
        if (keyStateQuery_(keys[index])) {
            bits |= 1U << index;
        }
    }
    return bits;
}

bool InputState::RegisterGamepadButtons(
    std::uint16_t buttons,
    std::uint32_t userIndex) noexcept {
    if (buttons == 0 || userIndex >= kGamepadCount) {
        return false;
    }
    platform::MutexLock lock{mutex_};
    registeredGamepadButtonMasks_[userIndex].set(buttons);
    return true;
}

bool InputState::UnregisterGamepadButtons(
    std::uint16_t buttons,
    std::uint32_t userIndex) noexcept {
    if (buttons == 0 || userIndex >= kGamepadCount) {
        return false;
    }
    platform::MutexLock lock{mutex_};
    auto& registeredMasks = registeredGamepadButtonMasks_[userIndex];
    if (!registeredMasks.test(buttons)) {
        return false;
    }
    registeredMasks.reset(buttons);
    return true;
}

void InputState::ClearGamepadButtons() noexcept {
    platform::MutexLock lock{mutex_};
    for (auto& registeredMasks : registeredGamepadButtonMasks_) {
        registeredMasks.reset();
    }
}

bool InputState::AreGamepadButtonsPressed(
    std::uint16_t buttons,
    std::uint32_t userIndex) noexcept {
    if (buttons == 0 || userIndex >= kGamepadCount) {
        return false;
    }
    {
        platform::MutexLock lock{mutex_};
        if (!registeredGamepadButtonMasks_[userIndex].test(buttons)) {
            return false;
        }
    }

    GamepadSnapshot snapshot;
    return foregroundProcessQuery_ != nullptr && gamepadStateQuery_ != nullptr &&
        foregroundProcessQuery_() &&
        gamepadStateQuery_(userIndex, snapshot) &&
        (snapshot.buttons & buttons) == buttons;
}

InputState::GamepadSnapshot InputState::PollGamepad(
    std::uint32_t userIndex) noexcept {
    GamepadSnapshot snapshot;
    if (userIndex >= kGamepadCount || foregroundProcessQuery_ == nullptr ||
        gamepadStateQuery_ == nullptr || !foregroundProcessQuery_() ||
        !gamepadStateQuery_(userIndex, snapshot)) {
        return {};
    }
    return snapshot;
}

bool InputState::SuppressGamepadAnalog(std::uint32_t userIndex) noexcept {
    return suppressGamepadAnalog_ != nullptr &&
        suppressGamepadAnalog_(userIndex);
}

bool InputState::UnsuppressGamepadAnalog(std::uint32_t userIndex) noexcept {
    return unsuppressGamepadAnalog_ != nullptr &&
        unsuppressGamepadAnalog_(userIndex);
}

bool InputState::SuppressGamepadButtons(
    std::uint16_t buttons,
    std::uint32_t userIndex) noexcept {
    return suppressGamepadButtons_ != nullptr &&
        suppressGamepadButtons_(buttons, userIndex);
}

bool InputState::UnsuppressGamepadButtons(
    std::uint16_t buttons,
    std::uint32_t userIndex) noexcept {
    return unsuppressGamepadButtons_ != nullptr &&
        unsuppressGamepadButtons_(buttons, userIndex);
}

bool InputState::ClearGamepadSuppressions() noexcept {
    return clearGamepadSuppressions_ != nullptr &&
        clearGamepadSuppressions_();
}

bool InputState::SuppressKey(std::uint8_t key) noexcept {
    platform::MutexLock lock{mutex_};
    if (key == 0) {
        return false;
    }
    // The key stays recorded when the install fails, so the next SuppressKey
    // call retries the install and the key takes effect once it succeeds.
    suppressedKeys_.set(key);
    return InstallSubclassIfMissing();
}

// Called with mutex_ held.
bool InputState::InstallSubclassIfMissing() noexcept {
    TakeSubclassInstallResult(false);
    if (subclassWindow_ != nullptr || subclassInstallPending_) {
        return true;
    }
    if (textInputWindowQuery_ == nullptr) {
        return false;
    }
    void* const window = textInputWindowQuery_();
    return window != nullptr && StartSubclassInstall(window);
}

bool InputState::HideInputFromGame(bool hidden) noexcept {
    platform::MutexLock lock{mutex_};
    if (hidden && !inputHidden_.load(std::memory_order_relaxed))
        NoteKeysHeldInGame();
    inputHidden_.store(hidden, std::memory_order_relaxed);
    return !hidden || InstallSubclassIfMissing();
}

// raw input isn't read while nothing is suppressed, so pick up keys the game already saw go down
void InputState::NoteKeysHeldInGame() noexcept {
    if (keyStateQuery_ == nullptr)
        return;
    for (std::size_t key = 1; key < 0xFF; ++key) {
        if (!consumedRawDownKeys_.test(key) && keyStateQuery_(static_cast<std::uint8_t>(key)))
            gameRawDownKeys_.set(key);
    }
}

bool InputState::BeginMouseCapture() noexcept {
    platform::MutexLock lock{mutex_};
    // Like SuppressKey, the capture stays set when the install fails, and the
    // next call retries the install.
    mouse_ = {};
    mouseCapturing_ = true;
    if (keyStateQuery_ != nullptr) {
        mouse_.left = keyStateQuery_(VK_LBUTTON);
        mouse_.right = keyStateQuery_(VK_RBUTTON);
    }
    return InstallSubclassIfMissing();
}

InputState::MouseSnapshot InputState::PollMouse() noexcept {
    platform::MutexLock lock{mutex_};
    if (!mouseCapturing_) {
        return {};
    }
    MouseSnapshot snapshot = mouse_;
    snapshot.capturing = true;
    mouse_.dx = 0;
    mouse_.dy = 0;
    mouse_.wheel = 0;
    mouse_.leftPressed = false;
    mouse_.rightPressed = false;
    return snapshot;
}

bool InputState::EndMouseCapture() noexcept {
    platform::MutexLock lock{mutex_};
    mouseCapturing_ = false;
    mouse_ = {};
    return true;
}

bool InputState::IsKeySuppressed(std::uint8_t key) noexcept {
    platform::MutexLock lock{mutex_};
    return suppressedKeys_.test(key);
}

bool InputState::UnsuppressKey(std::uint8_t key) noexcept {
    platform::MutexLock lock{mutex_};
    if (!suppressedKeys_.test(key)) {
        return false;
    }
    suppressedKeys_.reset(key);
    return true;
}

bool InputState::ClearKeySuppressions() noexcept {
    platform::MutexLock lock{mutex_};
    suppressedKeys_.reset();
    return true;
}

// Starts the subclass install for window. On the owner thread it runs now.
// From another thread it is queued, and the session starts before the window
// thread installs the subclass; keys typed before then are not captured.
bool InputState::StartSubclassInstall(void* window) noexcept {
    const auto handle = static_cast<HWND>(window);
    DWORD ownerProcess{};
    const DWORD ownerThread =
        ::GetWindowThreadProcessId(handle, &ownerProcess);
    if (ownerThread == 0 || ownerProcess != ::GetCurrentProcessId()) {
        return false;
    }
    if (ownerThread == ::GetCurrentThreadId()) {
        if (!SetKeyboardWindowSubclass(handle, this)) {
            return false;
        }
        subclassWindow_ = window;
        return true;
    }
    if (subclassInstallPending_) {
        return pendingSubclassWindow_ == window;
    }
    if (!QueueSubclassInstall(*this, handle, ownerThread)) {
        return false;
    }
    subclassInstallPending_ = true;
    pendingSubclassWindow_ = window;
    return true;
}

// Called with mutex_ held. Takes the result of a finished install. A failed
// install cancels the active session. A request the window thread has not run
// within kSubclassInstallTimeoutMs, or any request when abandon is true, is
// discarded.
void InputState::TakeSubclassInstallResult(bool abandon) noexcept {
    if (!subclassInstallPending_) {
        return;
    }
    platform::MutexLock dispatchLock{subclassDispatchMutex};
    SubclassRequest* const request =
        pendingSubclassRequest.load(std::memory_order_relaxed);
    if (request == nullptr || request->input != this) {
        subclassInstallPending_ = false;
        pendingSubclassWindow_ = nullptr;
        return;
    }
    const bool completed = request->completed.load(std::memory_order_acquire);
    const bool expired =
        ::GetTickCount64() - request->queuedAt >= kSubclassInstallTimeoutMs;
    if (!completed && !abandon && !expired) {
        return;
    }
    if (completed && request->succeeded.load(std::memory_order_relaxed)) {
        subclassWindow_ = request->window;
    } else if (textInputSession_ != 0) {
        textInputStatus_ = TextInputStatus::Cancelled;
        ++textInputRevision_;
    }
    pendingSubclassRequest.store(nullptr, std::memory_order_relaxed);
    (void)::UnhookWindowsHookEx(request->hook);
    delete request;
    subclassInstallPending_ = false;
    pendingSubclassWindow_ = nullptr;
}

// mods call BeginInput on every key press, so log each reason once
void InputState::LogTextInputRefusal(const char* reason) noexcept {
    if (loggedTextInputRefusal_ == reason) {
        return;
    }
    loggedTextInputRefusal_ = reason;
    DiagnosticLogFormat("xScal text input: not opened, %s", reason);
}

std::uint32_t InputState::BeginTextInput(void* movieRoot, std::string_view mod) noexcept {
    static constexpr char kSessionOpen[] = "another session is open";
    static constexpr char kNoWindow[] = "the game window is not in the foreground";
    static constexpr char kNoSubclass[] = "the game window can't be subclassed";
    static constexpr char kOtherWindow[] = "the foreground window is not the subclassed one";

    platform::MutexLock lock{mutex_};
    if (textInputSession_ != 0) {
        LogTextInputRefusal(kSessionOpen);
        return 0;
    }
    if (textInputWindowQuery_ == nullptr) {
        return 0;
    }

    const auto window = static_cast<HWND>(textInputWindowQuery_());
    if (window == nullptr) {
        LogTextInputRefusal(kNoWindow);
        return 0;
    }
    try {
        textInputText_.reserve(512);
        textInputMod_.assign(mod);
    } catch (...) {
        return 0;
    }
    TakeSubclassInstallResult(false);
    if (subclassWindow_ == nullptr) {
        if (!StartSubclassInstall(window)) {
            LogTextInputRefusal(kNoSubclass);
            return 0;
        }
    } else if (subclassWindow_ != window) {
        LogTextInputRefusal(kOtherWindow);
        return 0;
    }

    loggedTextInputRefusal_ = nullptr;
    NoteKeysHeldInGame();
    textInputMovieRoot_ = movieRoot;
    textInputSession_ = nextTextInputSession_++;
    if (textInputSession_ == 0) {
        textInputSession_ = nextTextInputSession_++;
    }
    swallowNextChar_ = false;
    textInputRevision_ = 0;
    textInputStatus_ = TextInputStatus::Active;
    textInputText_.clear();
    textInputCursor_ = 0;
    pendingHighSurrogate_ = 0;
    return textInputSession_;
}

bool InputState::PollTextInput(
    std::uint32_t sessionId, TextInputSnapshot& snapshot) noexcept {
    platform::MutexLock lock{mutex_};
    TakeSubclassInstallResult(false);
    return sessionId != 0 && sessionId == textInputSession_ && CopyTextInput(snapshot);
}

bool InputState::ReadTextInputChange(
    const void* movieRoot, std::string_view mod, TextInputSnapshot& snapshot) noexcept {
    platform::MutexLock lock{mutex_};
    TakeSubclassInstallResult(false);
    return textInputSession_ != 0 && textInputMovieRoot_ == movieRoot && textInputMod_ == mod &&
        textInputRevision_ != 0 &&
        (snapshot.sessionId != textInputSession_ || snapshot.revision != textInputRevision_) &&
        CopyTextInput(snapshot);
}

bool InputState::IsOtherModTyping(std::string_view mod) noexcept {
    platform::MutexLock lock{mutex_};
    return textInputSession_ != 0 && textInputMod_ != mod;
}

bool InputState::CopyTextInput(TextInputSnapshot& snapshot) const noexcept {
    const int size = WideCharToMultiByte(
        CP_UTF8,
        WC_ERR_INVALID_CHARS,
        textInputText_.data(),
        static_cast<int>(textInputText_.size()),
        nullptr,
        0,
        nullptr,
        nullptr);
    if (size == 0 && !textInputText_.empty()) {
        return false;
    }
    try {
        snapshot.text.resize(static_cast<std::size_t>(size));
    } catch (...) {
        return false;
    }
    if (size != 0) {
        (void)WideCharToMultiByte(
            CP_UTF8,
            WC_ERR_INVALID_CHARS,
            textInputText_.data(),
            static_cast<int>(textInputText_.size()),
            snapshot.text.data(),
            size,
            nullptr,
            nullptr);
    }
    snapshot.sessionId = textInputSession_;
    snapshot.revision = textInputRevision_;
    snapshot.caretIndex = static_cast<std::uint32_t>(textInputCursor_);
    snapshot.status = textInputStatus_;
    return true;
}

bool InputState::EndTextInput(std::uint32_t sessionId) noexcept {
    platform::MutexLock lock{mutex_};
    TakeSubclassInstallResult(false);
    if (sessionId == 0 || sessionId != textInputSession_) {
        return false;
    }
    CloseTextInput();
    return true;
}

bool InputState::SetTextInput(std::uint32_t sessionId, std::string_view text) noexcept {
    std::array<wchar_t, 512> wide{};
    const int length = text.empty() ? 0 : MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
        static_cast<int>(text.size()), wide.data(), static_cast<int>(wide.size()));
    if (length == 0 && !text.empty()) {
        return false;
    }
    platform::MutexLock lock{mutex_};
    if (sessionId == 0 || sessionId != textInputSession_ || textInputStatus_ != TextInputStatus::Active) {
        return false;
    }
    textInputText_.assign(wide.data(), static_cast<std::size_t>(length));
    textInputCursor_ = textInputText_.size();
    pendingHighSurrogate_ = 0;
    ++textInputRevision_;
    return true;
}

void InputState::EndMovieTextInput(void* movieRoot) noexcept {
    platform::MutexLock lock{mutex_};
    if (movieRoot == nullptr || textInputSession_ == 0 ||
        textInputMovieRoot_ != movieRoot) {
        return;
    }
    DiagnosticLogFormat(
        "xScal text input: closed session %u, its movie was destroyed",
        textInputSession_);
    CloseTextInput();
}

void InputState::CloseTextInput() noexcept {
    textInputReleaseKeys_ |= textInputKeysDown_;
    textInputKeysDown_.reset();
    textInputSession_ = 0;
    textInputMovieRoot_ = nullptr;
    textInputText_.clear();
    textInputCursor_ = 0;
    pendingHighSurrogate_ = 0;
}

bool InputState::FilterKeyboardMessage(
    unsigned int message,
    std::uintptr_t wParam,
    std::intptr_t lParam) noexcept {
    // Every message sent to the game window passes through here. The function
    // reads or changes state only for these, so others skip mutex_.
    switch (message) {
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_CHAR:
        case WM_DEADCHAR:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
        case WM_SYSCHAR:
        case WM_SYSDEADCHAR:
        case WM_UNICHAR:
        case WM_INPUT:
        case WM_KILLFOCUS:
        case WM_ACTIVATEAPP:
        case WM_NCDESTROY:
            break;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONDBLCLK:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            return inputHidden_.load(std::memory_order_relaxed);
        default:
            return false;
    }
    platform::MutexLock lock{mutex_};
    const auto key = static_cast<std::uint8_t>(wParam & 0xFFU);
    if (message == WM_KILLFOCUS || message == WM_NCDESTROY ||
        (message == WM_ACTIVATEAPP && wParam == FALSE)) {
        // Keys still held when the window loses focus get no key-up or break
        // code here. Their marks would consume the key-up or the make code of
        // the next press.
        textInputKeysDown_.reset();
        textInputReleaseKeys_.reset();
        consumedDownKeys_.reset();
        consumedRawDownKeys_.reset();
        gameRawDownKeys_.reset();
        swallowNextChar_ = false;
    }
    if (message == WM_NCDESTROY) {
        // Takes a finished install first, so its window is not stored after
        // being destroyed.
        TakeSubclassInstallResult(false);
        subclassWindow_ = nullptr;
        if (textInputSession_ != 0 &&
            textInputStatus_ == TextInputStatus::Active) {
            textInputStatus_ = TextInputStatus::Cancelled;
            ++textInputRevision_;
        }
        return false;
    }
    if (message == WM_KEYUP || message == WM_SYSKEYUP) {
        swallowNextChar_ = false;
        // Only a key-up whose key-down was consumed is consumed. A key held
        // since before the text session started gives its key-up to the game.
        const bool consumed = textInputKeysDown_.test(key) ||
            textInputReleaseKeys_.test(key) ||
            consumedDownKeys_.test(key);
        textInputKeysDown_.reset(key);
        textInputReleaseKeys_.reset(key);
        consumedDownKeys_.reset(key);
        return consumed;
    }
    const bool hidden = inputHidden_.load(std::memory_order_relaxed);
    if (message == WM_INPUT && (mouseCapturing_ || hidden) && FilterMouseRawInput(lParam)) {
        return true;
    }
    if (textInputSession_ == 0) {
        return FilterSuppressedKey(message, wParam, lParam);
    }
    if (message == WM_INPUT) {
        return FilterSuppressedRawInput(lParam);
    }
    if (message == WM_DEADCHAR || message == WM_SYSDEADCHAR) {
        // The dead key's key-down was consumed above, so the game does not
        // get its character message either.
        return true;
    }
    if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
        // Bit 30 is set for auto-repeat. The repeat of a key held since before
        // the session is consumed, but the game saw its key-down, so its
        // key-up is not marked for consumption.
        const bool isRepeat =
            ((static_cast<std::uintptr_t>(lParam) >> 30) & 1U) != 0;
        if (!isRepeat) {
            textInputKeysDown_.set(key);
        }
        if (textInputStatus_ != TextInputStatus::Active) {
            return true;
        }
        bool changed = false;
        if (key == VK_RETURN) {
            textInputStatus_ = TextInputStatus::Submitted;
            pendingHighSurrogate_ = 0;
            changed = true;
        } else if (key == VK_ESCAPE) {
            textInputStatus_ = TextInputStatus::Cancelled;
            pendingHighSurrogate_ = 0;
            changed = true;
        } else if (key == VK_BACK && textInputCursor_ != 0) {
            const auto start = PreviousCharacter(textInputText_, textInputCursor_);
            textInputText_.erase(start, textInputCursor_ - start);
            textInputCursor_ = start;
            changed = true;
        } else if (key == VK_DELETE && textInputCursor_ < textInputText_.size()) {
            const auto end = NextCharacter(textInputText_, textInputCursor_);
            textInputText_.erase(textInputCursor_, end - textInputCursor_);
            changed = true;
        } else if (key == VK_LEFT && textInputCursor_ != 0) {
            textInputCursor_ = PreviousCharacter(textInputText_, textInputCursor_);
            changed = true;
        } else if (key == VK_RIGHT && textInputCursor_ < textInputText_.size()) {
            textInputCursor_ = NextCharacter(textInputText_, textInputCursor_);
            changed = true;
        } else if (key == VK_HOME && textInputCursor_ != 0) {
            textInputCursor_ = 0;
            changed = true;
        } else if (key == VK_END && textInputCursor_ != textInputText_.size()) {
            textInputCursor_ = textInputText_.size();
            changed = true;
        }
        if (changed) {
            ++textInputRevision_;
        }
        return true;
    }
    if (message == WM_CHAR || message == WM_SYSCHAR) {
        if (textInputStatus_ != TextInputStatus::Active) {
            return true;
        }
        const wchar_t character = static_cast<wchar_t>(wParam);
        if (IsHighSurrogate(character)) {
            pendingHighSurrogate_ = character;
        } else if (IsLowSurrogate(character)) {
            if (pendingHighSurrogate_ != 0 && textInputText_.size() <= 510) {
                const wchar_t pair[]{pendingHighSurrogate_, character};
                textInputText_.insert(textInputCursor_, pair, 2);
                textInputCursor_ += 2;
                ++textInputRevision_;
            }
            pendingHighSurrogate_ = 0;
        } else {
            pendingHighSurrogate_ = 0;
            if (character >= L' ' && character != 0x7F &&
                textInputText_.size() < 512) {
                textInputText_.insert(textInputCursor_++, 1, character);
                ++textInputRevision_;
            }
        }
        return true;
    }
    if (message == WM_UNICHAR) {
        if (wParam == UNICODE_NOCHAR) {
            return true;
        }
        pendingHighSurrogate_ = 0;
        if (textInputStatus_ != TextInputStatus::Active ||
            wParam < L' ' || wParam == 0x7F || wParam > 0x10FFFF ||
            (wParam >= 0xD800 && wParam <= 0xDFFF)) {
            return true;
        }
        if (wParam <= 0xFFFF && textInputText_.size() < 512) {
            textInputText_.insert(
                textInputCursor_++, 1, static_cast<wchar_t>(wParam));
            ++textInputRevision_;
        } else if (wParam > 0xFFFF && textInputText_.size() <= 510) {
            const auto codePoint = static_cast<std::uint32_t>(wParam - 0x10000);
            const wchar_t pair[]{
                static_cast<wchar_t>(0xD800 + (codePoint >> 10)),
                static_cast<wchar_t>(0xDC00 + (codePoint & 0x3FF))};
            textInputText_.insert(textInputCursor_, pair, 2);
            textInputCursor_ += 2;
            ++textInputRevision_;
        }
        return true;
    }
    return false;
}

// Called with mutex_ held and no text session active.
bool InputState::FilterSuppressedKey(
    unsigned int message,
    std::uintptr_t wParam,
    std::intptr_t lParam) noexcept {
    const auto key = static_cast<std::uint8_t>(wParam & 0xFFU);
    if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
        swallowNextChar_ = false;
        // Bit 30 is set for auto-repeat. A repeat of a consumed key-down is
        // consumed even if the key was unsuppressed while it was held.
        const bool isRepeat =
            ((static_cast<std::uintptr_t>(lParam) >> 30) & 1U) != 0;
        const bool hidden = inputHidden_.load(std::memory_order_relaxed) &&
            !(message == WM_SYSKEYDOWN && key == VK_F4);
        if (!suppressedKeys_.test(key) &&
            !(isRepeat && consumedDownKeys_.test(key))) {
            if (!hidden)
                return false;
            if (isRepeat) {
                // The game saw this key go down, so it gets the key-up.
                swallowNextChar_ = true;
                return true;
            }
        }
        consumedDownKeys_.set(key);
        swallowNextChar_ = true;
        return true;
    }
    if (message == WM_CHAR || message == WM_SYSCHAR ||
        message == WM_DEADCHAR || message == WM_SYSDEADCHAR) {
        // TranslateMessage posts the character right after the key-down, so
        // the next character message belongs to the consumed key-down.
        const bool consumed = swallowNextChar_;
        swallowNextChar_ = false;
        return consumed;
    }
    if (message == WM_INPUT) {
        swallowNextChar_ = false;
        return FilterSuppressedRawInput(lParam);
    }
    return false;
}

// Called with mutex_ held. Reads the record only while keys are hidden from the game or
// a consumed make code is waiting for its break code.
bool InputState::FilterSuppressedRawInput(std::intptr_t lParam) noexcept {
    if (lParam == 0 || (!inputHidden_.load(std::memory_order_relaxed) && textInputSession_ == 0 &&
            suppressedKeys_.none() && consumedRawDownKeys_.none())) {
        return false;
    }
    RAWINPUT record{};
    UINT size = sizeof(record);
    if (::GetRawInputData(
            reinterpret_cast<HRAWINPUT>(lParam),
            RID_INPUT,
            &record,
            &size,
            sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1) ||
        record.header.dwType != RIM_TYPEKEYBOARD) {
        return false;
    }
    return FilterRawKey(record.data.keyboard.VKey, (record.data.keyboard.Flags & RI_KEY_BREAK) != 0);
}

bool InputState::FilterRawKey(std::uint16_t virtualKey, bool isReleased) noexcept {
    // VKey 0xFF marks fake keys such as the shift that Windows inserts around
    // some numpad keys, and VKey 0 carries no key.
    if (virtualKey == 0 || virtualKey >= 0xFF) {
        return textInputSession_ != 0;
    }
    const bool hidden = inputHidden_.load(std::memory_order_relaxed) || textInputSession_ != 0;
    const auto key = static_cast<std::uint8_t>(virtualKey);
    if (isReleased) {
        const bool consumed = consumedRawDownKeys_.test(key);
        consumedRawDownKeys_.reset(key);
        gameRawDownKeys_.reset(key);
        return consumed;
    }
    if (!suppressedKeys_.test(key) && !consumedRawDownKeys_.test(key)) {
        if (!hidden) {
            gameRawDownKeys_.set(key);
            return false;
        }
        // a repeat, the release still goes to the game
        if (gameRawDownKeys_.test(key))
            return true;
    }
    consumedRawDownKeys_.set(key);
    return true;
}

// Called with mutex_ held while the mouse is captured or hidden.
// In the background the records go through untouched, alt-tab has suffered enough.
bool InputState::FilterMouseRawInput(std::intptr_t lParam) noexcept {
    if (lParam == 0) {
        return false;
    }
    RAWINPUT record{};
    UINT size = sizeof(record);
    if (::GetRawInputData(
            reinterpret_cast<HRAWINPUT>(lParam),
            RID_INPUT,
            &record,
            &size,
            sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1) ||
        record.header.dwType != RIM_TYPEMOUSE) {
        return false;
    }
    if (foregroundProcessQuery_ == nullptr || !foregroundProcessQuery_()) {
        // Button releases during alt-tab would be missed, so drop the state.
        mouse_.left = false;
        mouse_.right = false;
        return false;
    }
    const RAWMOUSE& raw = record.data.mouse;
    if ((raw.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
        mouse_.dx += raw.lLastX;
        mouse_.dy += raw.lLastY;
    }
    const USHORT buttons = raw.usButtonFlags;
    if ((buttons & RI_MOUSE_LEFT_BUTTON_DOWN) != 0) {
        mouse_.left = true;
        mouse_.leftPressed = true;
    }
    if ((buttons & RI_MOUSE_LEFT_BUTTON_UP) != 0) {
        mouse_.left = false;
    }
    if ((buttons & RI_MOUSE_RIGHT_BUTTON_DOWN) != 0) {
        mouse_.right = true;
        mouse_.rightPressed = true;
    }
    if ((buttons & RI_MOUSE_RIGHT_BUTTON_UP) != 0) {
        mouse_.right = false;
    }
    if ((buttons & RI_MOUSE_WHEEL) != 0) {
        mouse_.wheel += static_cast<SHORT>(raw.usButtonData);
    }
    if (mouseCapturing_) {
        return true;
    }
    // the game may have seen the button go down before
    constexpr USHORT kReleases = RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_RIGHT_BUTTON_UP |
        RI_MOUSE_MIDDLE_BUTTON_UP | RI_MOUSE_BUTTON_4_UP | RI_MOUSE_BUTTON_5_UP;
    return (buttons & kReleases) == 0;
}

}
