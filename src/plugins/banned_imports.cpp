#include "plugins/banned_imports.hpp"

#include "plugins/pe_file.hpp"
#include "plugins/plugin_imports.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>

namespace sf::plugins {
namespace {

// Sorted, because the text search below looks names up by binary search.
constexpr const char* kBannedFunctions[] = {
    "CreateProcessA",
    "CreateProcessAsUserA",
    "CreateProcessAsUserW",
    "CreateProcessW",
    "CreateProcessWithLogonW",
    "CreateProcessWithTokenW",
    "CreateRemoteThread",
    "CreateRemoteThreadEx",
    "CreateServiceA",
    "CreateServiceW",
    "OpenProcess",
    "OpenSCManagerA",
    "OpenSCManagerW",
    "SendInput",
    "SetWindowsHookA",
    "SetWindowsHookExA",
    "SetWindowsHookExW",
    "SetWindowsHookW",
    "ShellExecuteA",
    "ShellExecuteExA",
    "ShellExecuteExW",
    "ShellExecuteW",
    "TerminateThread",
    "VirtualAllocEx",
    "VirtualAllocExNuma",
    "WinExec",
    "keybd_event",
    "mouse_event",
};

// The ntdll functions behind the ones above.
constexpr const char* kBannedNtdllFunctions[] = {
    "NtCreateProcess",
    "NtCreateProcessEx",
    "NtCreateThread",
    "NtCreateThreadEx",
    "NtCreateUserProcess",
    "NtOpenProcess",
    "NtQueueApcThread",
    "NtQueueApcThreadEx",
    "NtTerminateThread",
    "NtWriteVirtualMemory",
    "RtlCreateUserProcess",
    "RtlCreateUserThread",
    "ZwCreateProcess",
    "ZwCreateProcessEx",
    "ZwCreateThread",
    "ZwCreateThreadEx",
    "ZwCreateUserProcess",
    "ZwOpenProcess",
    "ZwQueueApcThread",
    "ZwQueueApcThreadEx",
    "ZwTerminateThread",
    "ZwWriteVirtualMemory",
};

// Start programs like CreateProcess. Only checked as imports: as text, names
// such as "system" are ordinary words.
constexpr std::string_view kBannedRuntimeFunctions[] = {
    "_execl", "_execle", "_execlp", "_execlpe", "_execv", "_execve", "_execvp", "_execvpe",
    "_popen",
    "_spawnl", "_spawnle", "_spawnlp", "_spawnlpe", "_spawnv", "_spawnve", "_spawnvp", "_spawnvpe",
    "_wexecl", "_wexecle", "_wexeclp", "_wexeclpe", "_wexecv", "_wexecve", "_wexecvp", "_wexecvpe",
    "_wpopen",
    "_wspawnl", "_wspawnle", "_wspawnlp", "_wspawnlpe", "_wspawnv", "_wspawnve", "_wspawnvp", "_wspawnvpe",
    "_wsystem", "system",
};

constexpr std::string_view kAllowedNtdllFunctions[] = {
    // Rust's standard library and socket code.
    "NtCancelIoFileEx", "NtCreateFile", "NtDeviceIoControlFile", "NtQueryVolumeInformationFile",
    "NtReadFile", "NtWriteFile", "RtlNtStatusToDosError",
    // Exception and version functions that kernel32.dll also offers.
    "RtlCaptureContext", "RtlCaptureStackBackTrace", "RtlGetVersion", "RtlLookupFunctionEntry",
    "RtlPcToFileHeader", "RtlUnwind", "RtlUnwindEx", "RtlVirtualUnwind", "__C_specific_handler", "__chkstk",
};

// DLLs with a banned function in them. An import by number from one of these
// does not say which function it is.
constexpr std::string_view kDllsWithBannedFunctions[] = {
    "advapi32", "kernel32", "kernelbase", "msvcrt", "ntdll", "sechost", "shell32", "ucrtbase", "user32",
    "win32u",
};

[[nodiscard]] constexpr char Lowercase(char letter) noexcept {
    return letter >= 'A' && letter <= 'Z' ? static_cast<char>(letter - 'A' + 'a') : letter;
}

// Lower case, without ".dll", which Windows adds when it is missing.
[[nodiscard]] std::string DllBaseName(std::string_view dll) {
    std::string name{dll};
    std::transform(name.begin(), name.end(), name.begin(), Lowercase);
    while (name.ends_with('.')) name.pop_back();
    if (name.ends_with(".dll")) name.resize(name.size() - 4);
    return name;
}

template <class Names>
[[nodiscard]] bool Contains(const Names& names, std::string_view name) noexcept {
    return std::find(std::begin(names), std::end(names), name) != std::end(names);
}

[[nodiscard]] bool IsBannedImport(const std::string& dll, const PluginImport& import) noexcept {
    if (import.name.empty())
        return Contains(kDllsWithBannedFunctions, dll) || dll.starts_with("api-ms-") || dll.starts_with("ext-ms-");
    if (dll == "ntdll") return !Contains(kAllowedNtdllFunctions, import.name);
    return Contains(kBannedFunctions, import.name) || Contains(kBannedRuntimeFunctions, import.name);
}

constexpr auto kNameCharacters = [] {
    std::array<bool, 256> table{};
    for (int c = '0'; c <= '9'; ++c) table[static_cast<std::size_t>(c)] = true;
    for (int c = 'A'; c <= 'Z'; ++c) table[static_cast<std::size_t>(c)] = true;
    for (int c = 'a'; c <= 'z'; ++c) table[static_cast<std::size_t>(c)] = true;
    table['_'] = true;
    return table;
}();

template <std::size_t Count>
[[nodiscard]] constexpr bool IsSorted(const char* const (&names)[Count]) noexcept {
    for (std::size_t index = 1; index < Count; ++index)
        if (!(std::string_view{names[index - 1]} < std::string_view{names[index]})) return false;
    return true;
}
static_assert(IsSorted(kBannedFunctions) && IsSorted(kBannedNtdllFunctions));

template <std::size_t Count>
[[nodiscard]] constexpr std::size_t LongestName(const char* const (&names)[Count]) noexcept {
    std::size_t longest = 0;
    for (const char* name : names) longest = (std::max)(longest, std::string_view{name}.size());
    return longest;
}

constexpr std::size_t kLongestName =
    (std::max)(LongestName(kBannedFunctions), LongestName(kBannedNtdllFunctions));
constexpr std::size_t kShortestName = std::string_view{"WinExec"}.size();

[[nodiscard]] bool IsBannedName(std::string_view name) noexcept {
    const auto isIn = [&](std::span<const char* const> names) {
        return std::binary_search(names.begin(), names.end(), name,
            [](std::string_view left, std::string_view right) { return left < right; });
    };
    return isIn(kBannedFunctions) || isIn(kBannedNtdllFunctions);
}

// Calls found for every banned name that is a string of its own: the text
// GetProcAddress needs.
template <class Found>
void FindBannedNames(std::span<const std::uint8_t> bytes, Found&& found) {
    // Every name covers at least one byte in kShortestName, so the bytes between
    // are only read when that one belongs to a word.
    const std::size_t size = bytes.size();
    for (std::size_t index = kShortestName - 1; index < size; index += kShortestName) {
        if (!kNameCharacters[bytes[index]]) continue;
        std::size_t start = index;
        while (start > 0 && index - start <= kLongestName && kNameCharacters[bytes[start - 1]]) --start;
        std::size_t end = index + 1;
        while (end < size && end - start <= kLongestName && kNameCharacters[bytes[end]]) ++end;
        const std::size_t length = end - start;
        if (length >= kShortestName && length <= kLongestName && end < size && bytes[end] == 0) {
            const std::string_view name{reinterpret_cast<const char*>(bytes.data() + start), length};
            // A space or other punctuation in front makes it the end of a message.
            const bool startsText = start == 0 || bytes[start - 1] < 0x20 || bytes[start - 1] > 0x7E;
            if (startsText && IsBannedName(name)) found(name);
        }
        index = end;
    }
}

}  // namespace

std::span<const char* const> BannedFunctions() noexcept {
    return kBannedFunctions;
}

std::span<const char* const> BannedNtdllFunctions() noexcept {
    return kBannedNtdllFunctions;
}

bool IsAllowedForDeveloper(std::string_view function, std::uint32_t developerId) noexcept {
    // NVIDIA's NGX library in the Frame Generation module looks this up.
    return developerId == kProjectDeveloperId && function == "OpenSCManagerW";
}

std::vector<BannedUse> FindBannedUses(
    std::span<const std::uint8_t> file, std::uint32_t developerId) {
    std::vector<BannedUse> uses;
    PeFile image;
    std::vector<PluginImport> imports;
    if (!image.Parse(file) || !ReadPluginImports(image, imports)) {
        uses.push_back({{}, "has a damaged import table"});
        return uses;
    }
    const auto isListed = [&](std::string_view function) {
        return std::any_of(uses.begin(), uses.end(),
            [&](const BannedUse& use) { return use.function == function; });
    };
    std::string_view lastDll;
    std::string dll;
    for (const PluginImport& import : imports) {
        if (import.dll.data() != lastDll.data()) {
            lastDll = import.dll;
            dll = DllBaseName(import.dll);
        }
        if (!IsBannedImport(dll, import)) continue;
        std::string function = import.name.empty()
            ? "number " + std::to_string(import.ordinal) + " of " + dll + ".dll" : std::string{import.name};
        if (isListed(function)) continue;
        std::string text = "imports " + function;
        if (dll == "ntdll" && !import.name.empty()) text += " from ntdll.dll";
        uses.push_back({std::move(function), std::move(text)});
    }
    FindBannedNames(image.Bytes(), [&](std::string_view name) {
        if (isListed(name) || IsAllowedForDeveloper(name, developerId)) return;
        uses.push_back({std::string{name}, "contains the function name " + std::string{name}});
    });
    for (WORD index = 0; index < image.SectionCount(); ++index) {
        const IMAGE_SECTION_HEADER section = image.Section(index);
        if ((section.Characteristics & IMAGE_SCN_MEM_WRITE) == 0 ||
            (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
        std::string name;
        for (const BYTE letter : section.Name) {
            if (letter < 0x21 || letter > 0x7E) break;
            name += static_cast<char>(letter);
        }
        uses.push_back({{}, "has a section that is both writable and executable (" + name + ")"});
    }
    return uses;
}

}  // namespace sf::plugins
