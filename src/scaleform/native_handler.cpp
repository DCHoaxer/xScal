#include "scaleform/native_handler.hpp"

#include "api/scaleform_callbacks.hpp"
#include "platform/diagnostics.hpp"
#include "scaleform/memory_access.hpp"
#include "scaleform/scaleform_layout.hpp"
#include "scaleform/value.hpp"
#include "xscal/plugin_api.h"

#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <limits>
#include <string>
#include <thread>

namespace sf {
namespace {

// Invoke raises callbackDispatchInFlight before it loads the router, and
// ClearNativeCallbackRouter clears the router before it reads the count. With
// sequentially consistent operations on both sides, a call that loaded the
// old router is counted by the time the clear reads the count.
std::atomic<ScaleformCallbackRouter*> activeCallbackRouter{};
std::atomic<unsigned> callbackDispatchInFlight{};
thread_local std::string returnStringBuffer;

// Encodes a scalar or string payload as the GFx value written to a native call's result.
template <typename T>
[[nodiscard]] bool WriteResultValue(
    void* rawResult,
    std::uint64_t type,
    T payload) noexcept {
    if (rawResult == nullptr) {
        return false;
    }
    ScaleformValue value{};
    InitializeScaleformValue(value, type, payload);
    // std::memcpy(rawResult, &value, sizeof(value));
    std::memcpy(rawResult, &value, layout::kResultValueSize);
    return true;
}

// The returned pointer refers to returnStringBuffer, which stays valid until the
// next string result on this thread.
[[nodiscard]] bool WriteStringResult(
    void* rawResult,
    const char* text,
    std::size_t textLength) noexcept {
    if (text == nullptr || textLength > layout::kMaxReturnStringLength) {
        return false;
    }

    try {
        returnStringBuffer.assign(text, textLength);
    }
    catch (...) {
        return false;
    }
    return WriteResultValue(rawResult, layout::kStringType, returnStringBuffer.c_str());
}


[[nodiscard]] bool IsScaleformStringByteAllowed(unsigned char value) noexcept {
    return value >= 0x20 || value == '\t' || value == '\n' || value == '\r';
}

[[nodiscard]] bool TryReadStringPointer(
    const void* address,
    const char*& text) noexcept {
    text = nullptr;
    __try {
        std::memcpy(&text, address, sizeof(text));
    } __except (MemoryAccessExceptionFilter(GetExceptionCode())) {
        text = nullptr;
        return false;
    }
    return text != nullptr;
}

[[nodiscard]] bool IsUtf8Continuation(unsigned char value) noexcept {
    return value >= 0x80 && value <= 0xBF;
}

[[nodiscard]] bool TryValidateScaleformString(
    const char* text,
    std::size_t maximumBytesToInspect,
    std::size_t& length) noexcept {
    length = 0;
    if (text == nullptr || maximumBytesToInspect == 0) {
        return false;
    }

    __try {
        std::size_t index{};
        while (index < maximumBytesToInspect) {
            const auto first = static_cast<unsigned char>(text[index]);
            if (first == 0) {
                length = index;
                return true;
            }
            if (!IsScaleformStringByteAllowed(first)) {
                return false;
            }
            if (first <= 0x7F) {
                ++index;
                continue;
            }

            std::size_t sequenceLength{};
            if (first >= 0xC2 && first <= 0xDF) {
                sequenceLength = 2;
            } else if (first >= 0xE0 && first <= 0xEF) {
                sequenceLength = 3;
            } else if (first >= 0xF0 && first <= 0xF4) {
                sequenceLength = 4;
            } else {
                return false;
            }
            if (sequenceLength > maximumBytesToInspect - index) {
                return false;
            }

            const auto second =
                static_cast<unsigned char>(text[index + 1]);
            if (!IsUtf8Continuation(second) ||
                (first == 0xE0 && second < 0xA0) ||
                (first == 0xED && second > 0x9F) ||
                (first == 0xF0 && second < 0x90) ||
                (first == 0xF4 && second > 0x8F)) {
                return false;
            }
            for (std::size_t continuation = 2;
                 continuation < sequenceLength;
                 ++continuation) {
                if (!IsUtf8Continuation(
                        static_cast<unsigned char>(
                            text[index + continuation]))) {
                    return false;
                }
            }
            index += sequenceLength;
        }
    } __except (MemoryAccessExceptionFilter(GetExceptionCode())) {
        length = 0;
        return false;
    }
    return false;
}

[[nodiscard]] bool DecodeStringCandidate(
    std::uint64_t encodedType,
    const void* encodedPointer,
    std::string_view& decodedString,
    std::size_t maximumBytesToInspect) noexcept {
    if ((static_cast<unsigned char>(encodedType) & layout::kTypeMask) != layout::kStringType ||
        encodedPointer == nullptr) {
        return false;
    }

    const char* text = static_cast<const char*>(encodedPointer);
    if ((static_cast<unsigned char>(encodedType) & layout::kOwnedValueFlag) != 0) {
        const auto pointerBits = reinterpret_cast<std::uintptr_t>(encodedPointer);
        if ((pointerBits & 7) != 0 ||
            !TryReadStringPointer(encodedPointer, text)) {
            return false;
        }
    }

    if (text == nullptr) {
        return false;
    }

    std::size_t length{};
    if (!TryValidateScaleformString(
            text, maximumBytesToInspect, length)) {
        return false;
    }
    decodedString = std::string_view{text, length};
    return true;
}

}  // namespace

NativeFunctionHandler::NativeFunctionHandler(Kind kind) noexcept
    : vtable_{nullptr},
      referenceCount_{1},
      referenceCountPadding_{0} {
    static_assert(offsetof(NativeFunctionHandler, vtable_) == 0x00);
    static_assert(offsetof(NativeFunctionHandler, referenceCount_) == 0x08);
    static_assert(offsetof(NativeFunctionHandler, referenceCountPadding_) == 0x0C);
    static_assert(sizeof(NativeFunctionHandler) == 0x10);
    static const HandlerVtableEntry kVtable[] = {
        reinterpret_cast<HandlerVtableEntry>(&NativeFunctionHandler::Identity),
        // reinterpret_cast<HandlerVtableEntry>(&NativeFunctionHandler::Invoke),
        reinterpret_cast<HandlerVtableEntry>(&NativeFunctionHandler::Invoke<Kind::Call>),
    };
    static const HandlerVtableEntry kAsObjectVtable[] = {
        reinterpret_cast<HandlerVtableEntry>(&NativeFunctionHandler::Identity),
        reinterpret_cast<HandlerVtableEntry>(&NativeFunctionHandler::Invoke<Kind::CallAsObject>),
    };
    // vtable_ = kVtable;
    vtable_ = kind == Kind::Call ? kVtable : kAsObjectVtable;
}

NativeFunctionHandler& CallAsObjectHandler() noexcept {
    static NativeFunctionHandler handler{NativeFunctionHandler::Kind::CallAsObject};
    return handler;
}

bool PublishNativeCallbackRouter(
    ScaleformCallbackRouter& callbackRouter) noexcept {
    ScaleformCallbackRouter* expected{};
    return activeCallbackRouter.compare_exchange_strong(
               expected, &callbackRouter) ||
        expected == &callbackRouter;
}

void ClearNativeCallbackRouter(
    ScaleformCallbackRouter& callbackRouter) noexcept {
    ScaleformCallbackRouter* expected = &callbackRouter;
    (void)activeCallbackRouter.compare_exchange_strong(expected, nullptr);
    // Must not be called from inside a dispatch on this same thread.
    // This runs only when the MovieRoot hook is removed, so it polls instead
    // of making every native call wake a waiter.
    for (unsigned int polls = 0; callbackDispatchInFlight.load() != 0; ++polls) {
        if (polls < 64) {
            std::this_thread::yield();
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }
}

bool CommitScaleformResult(
    const FunctionParams& params,
    ScaleformResult& result) noexcept {
    switch (result.kind) {
        case ScaleformResultKind::Boolean:
            return WriteResultValue(
                params.result,
                layout::kBooleanType,
                std::uint64_t{result.booleanValue ? 1U : 0U});
        case ScaleformResultKind::Int32:
            return WriteResultValue(
                params.result,
                layout::kIntType,
                result.int32Value);
        case ScaleformResultKind::UInt32:
            return WriteResultValue(
                params.result,
                layout::kUIntType,
                result.uint32Value);
        case ScaleformResultKind::Number:
            return WriteResultValue(
                params.result,
                layout::kNumberType,
                result.numberValue);
        case ScaleformResultKind::String:
            return WriteStringResult(
                params.result,
                result.stringValue.data(),
                result.stringValue.size());
        case ScaleformResultKind::OwnedValue:
            if (params.result == nullptr) {
                return false;
            }
            // std::memcpy(params.result, &result.ownedValue, sizeof(result.ownedValue));
            std::memcpy(params.result, &result.ownedValue, layout::kResultValueSize);
            RelinkMovedScaleformValue(*static_cast<ScaleformValue*>(params.result));
            result.ForgetOwnedValue();
            return true;
        default:
            return false;
    }
}

bool WriteScaleformStringResult(
    void* rawResult,
    std::string_view text) noexcept {
    return WriteStringResult(rawResult, text.data(), text.size());
}

void* __fastcall NativeFunctionHandler::Identity(void* handler) noexcept {
    return handler;
}

template <NativeFunctionHandler::Kind kKind>
void __fastcall NativeFunctionHandler::Invoke(
    void* handler,
    const FunctionParams* params) noexcept {
    if (handler == nullptr || params == nullptr ||
        params->arguments == nullptr || params->argumentCount == 0) {
        return;
    }

    std::string_view callbackName;
    if (!TryDecodeScaleformString(
            params->arguments,
            callbackName,
            ScaleformCallbackRouter::kMaximumNameLength + 1)) {
        DiagnosticLogFormat(
            "Scaleform call: callback name is not a decodable string (arguments=%zu)",
            params->argumentCount);
        return;
    }
    ScaleformResult callbackResult;
    const ScaleformCall call{
        params->arguments,
        params->argumentCount,
        &callbackResult,
        params->movie,
        params->thisObject,
        params->argumentFrame,
        nullptr,
        params->userData,
    };
    callbackDispatchInFlight.fetch_add(1);
    ScaleformCallbackRouter* const router = activeCallbackRouter.load();
    if (router == nullptr) {
        callbackDispatchInFlight.fetch_sub(1);
        DiagnosticLogFormat(
            "Scaleform call: no active router (name=%.*s, arguments=%zu)",
            static_cast<int>(callbackName.size()),
            callbackName.data(),
            params->argumentCount);
        return;
    }

    // const bool dispatched = router->Dispatch(callbackName, call);
    const bool dispatched = kKind == Kind::CallAsObject
        ? router->DispatchAsObject(callbackName, call)
        : router->Dispatch(callbackName, call);
    callbackDispatchInFlight.fetch_sub(1);

    if (!dispatched) {
        DiagnosticLogFormat(
            "Scaleform call: dispatch failed (name=%.*s, arguments=%zu)",
            static_cast<int>(callbackName.size()),
            callbackName.data(),
            params->argumentCount);
        return;
    }
    (void)CommitScaleformResult(*params, callbackResult);
}

ArgumentCandidates ReadArgumentCandidates(
    const std::byte* argumentRecord) noexcept {
    ArgumentCandidates candidates{};
    std::memcpy(
        &candidates.primary.type,
        argumentRecord + layout::kPrimaryArgumentTypeOffset,
        sizeof(candidates.primary.type));
    std::memcpy(
        &candidates.primary.payload,
        argumentRecord + layout::kPrimaryArgumentPointerOffset,
        sizeof(candidates.primary.payload));
    std::memcpy(
        &candidates.fallback.type,
        argumentRecord + layout::kFallbackArgumentTypeOffset,
        sizeof(candidates.fallback.type));
    std::memcpy(
        &candidates.fallback.payload,
        argumentRecord + layout::kFallbackArgumentPointerOffset,
        sizeof(candidates.fallback.payload));
    return candidates;
}

bool TryDecodeScaleformString(
    const std::byte* argumentRecord,
    std::string_view& decodedString,
    std::size_t maximumBytesToInspect) noexcept {
    decodedString = {};
    if (argumentRecord == nullptr || maximumBytesToInspect == 0) {
        return false;
    }

    // +0x18/+0x20 is the preferred pair; the game retries +0x08/+0x10 when
    // the preferred pair is not a string.
    const auto candidates = ReadArgumentCandidates(argumentRecord);
    if (DecodeStringCandidate(
            candidates.primary.type,
            std::bit_cast<const void*>(candidates.primary.payload),
            decodedString,
            maximumBytesToInspect)) {
        return true;
    }

    return DecodeStringCandidate(
        candidates.fallback.type,
        std::bit_cast<const void*>(candidates.fallback.payload),
        decodedString,
        maximumBytesToInspect);
}

bool TryDecodeScaleformValueString(
    const ScaleformValue& value,
    std::string_view& decodedString,
    std::size_t maximumBytesToInspect) noexcept {
    decodedString = {};
    const auto info = InspectScaleformValue(value);
    return DecodeStringCandidate(
        info.rawType,
        info.data,
        decodedString,
        maximumBytesToInspect);
}

bool TryGetScaleformStringArgument(
    const ScaleformCall& call,
    std::size_t argumentIndex,
    std::string_view& decodedString,
    std::size_t maximumBytesToInspect) noexcept {
    decodedString = {};
    if (call.values != nullptr) {
        if (argumentIndex >= call.argumentCount)
            return false;
        const XScalScaleformValue& value = call.values[argumentIndex];
        if (value.type != XSCAL_SCALEFORM_VALUE_STRING ||
            (value.stringLength != 0 && value.value.stringValue == nullptr) ||
            value.stringLength > maximumBytesToInspect)
            return false;
        decodedString = {value.value.stringValue, value.stringLength};
        return true;
    }
    if (call.arguments == nullptr || argumentIndex >= call.argumentCount ||
        argumentIndex > (std::numeric_limits<std::size_t>::max)() / layout::kFunctionArgumentSize) {
        return false;
    }
    const auto* arguments = static_cast<const std::byte*>(call.arguments);
    return TryDecodeScaleformString(
        arguments + argumentIndex * layout::kFunctionArgumentSize,
        decodedString,
        maximumBytesToInspect);
}

}  // namespace sf
