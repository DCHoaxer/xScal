#include "scaleform/calling_swf.hpp"

#include "common/json.hpp"
#include "platform/native_access.hpp"
#include "scaleform/scaleform_layout.hpp"

#include <Windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace sf {
namespace {

// same on Steam and Game Pass 1.7.28.16
constexpr std::size_t kObjectTraits = 0x28;
constexpr std::size_t kTraitsVm = 0x98;
constexpr std::size_t kVmCallCount = 0x108;
constexpr std::size_t kVmCallPages = 0x120;
constexpr std::size_t kCallsPerPage = 64;
constexpr std::size_t kCallSize = 0xA0;
constexpr std::size_t kCallFile = 0x18;
constexpr std::size_t kFileScript = 0xA0;
constexpr std::size_t kScriptSource = 0x18;
constexpr std::size_t kStringText = 0x0C;
constexpr std::uint64_t kStringLengthMask = 0x7FFFFFFFFFFFFFFF;
constexpr std::size_t kMostCalls = 0x10000;

using Source = std::array<char, 512>;

template <typename T = const std::byte*>
[[nodiscard]] T Read(const std::byte* base, std::size_t offset) noexcept {
    T value;
    std::memcpy(&value, base + offset, sizeof(value));
    return value;
}

// "Interface/Mod.swf" or "Interface/Mod.swf[script]"
[[nodiscard]] std::size_t CopySource(const void* thisValue, Source& source) noexcept {
    __try {
        const auto* const value = static_cast<const std::byte*>(thisValue);
        const auto type = Read<std::uint32_t>(value, layout::kValueTypeOffset) & layout::kTypeMask;
        if (type != layout::kObjectType && type != layout::kDisplayObjectType)
            return 0;
        const std::byte* const object = Read(value, layout::kValueInternalTwoOffset);
        const std::byte* const vm = Read(Read(object, kObjectTraits), kTraitsVm);
        const auto calls = Read<std::uint64_t>(vm, kVmCallCount);
        if (calls == 0 || calls > kMostCalls)
            return 0;
        const std::uint64_t last = calls - 1;
        const std::byte* const page = Read(Read(vm, kVmCallPages), last / kCallsPerPage * sizeof(void*));
        const std::byte* const file = Read(page, last % kCallsPerPage * kCallSize + kCallFile);
        // low two bits are flags
        const auto text = Read<std::uintptr_t>(Read(file, kFileScript), kScriptSource) & ~std::uintptr_t{3};
        const auto* const string = reinterpret_cast<const std::byte*>(text);
        const std::size_t length = static_cast<std::size_t>(
            (std::min<std::uint64_t>)(Read<std::uint64_t>(string, 0) & kStringLengthMask, source.size()));
        std::memcpy(source.data(), string + kStringText, length);
        return length;
    } __except (platform::MemoryAccessExceptionFilter(GetExceptionCode())) {
        return 0;
    }
}

}  // namespace

std::string_view ReadCallingSwf(const void* thisValue, SwfName& name) noexcept {
    if (thisValue == nullptr)
        return {};
    Source source;
    const std::string_view text{source.data(), CopySource(thisValue, source)};
    constexpr std::string_view kExtension = ".swf";
    const auto extension = std::search(text.begin(), text.end(), kExtension.begin(), kExtension.end(),
        [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a - 'A' + 'a' : a) == b; });
    if (extension == text.end())
        return {};
    std::string_view file{text.begin(), extension};
    const std::size_t folder = file.find_last_of("/\\");
    if (folder != std::string_view::npos)
        file.remove_prefix(folder + 1);
    if (file.empty() || file.size() > name.size() || !json::IsValidUtf8(file) ||
        std::any_of(file.begin(), file.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; }))
        return {};
    std::copy(file.begin(), file.end(), name.begin());
    return {name.data(), file.size()};
}

}  // namespace sf
