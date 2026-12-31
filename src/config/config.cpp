#include "config/config.h"

#include "common/ascii_case.hpp"
#include "common/string_head.hpp"
#include "platform/diagnostics.hpp"
#include "platform/win32_file.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <string>
#include <utility>

namespace sf::config {
namespace {

constexpr std::size_t kMaximumIniSize = 64 * 1024;

enum class IniSection {
    None,
    AddressLibrary,
    ProtoSync,
    Scaleform,
    XScalPriority,
    PerfPanel,
    Files,
    Console,
};

struct IniSectionName final {
    IniSection section;
    std::string_view name;
};

constexpr std::array kIniSectionNames{
    IniSectionName{IniSection::AddressLibrary, "AddressLibrary"},
    IniSectionName{IniSection::ProtoSync, "ProtoSync"},
    IniSectionName{IniSection::Scaleform, "Scaleform"},
    IniSectionName{IniSection::XScalPriority, "xScalPriority"},
    IniSectionName{IniSection::PerfPanel, "PerfPanel"},
    IniSectionName{IniSection::Files, "Files"},
    IniSectionName{IniSection::Console, "Console"},
};

[[nodiscard]] constexpr bool IsSpace(char character) noexcept {
    return character == ' ' || character == '\t' || character == '\r';
}

[[nodiscard]] std::string_view Trim(std::string_view value) noexcept {
    while (!value.empty() && IsSpace(value.front())) {
        value.remove_prefix(1);
    }
    while (!value.empty() && IsSpace(value.back())) {
        value.remove_suffix(1);
    }
    return value;
}

[[nodiscard]] bool EqualsIgnoreCase(
    std::string_view left,
    std::string_view right) noexcept {
    return EqualsAsciiIgnoreCase(left, right);
}

[[nodiscard]] bool ReadBoolean(
    std::string_view value,
    bool& result) noexcept {
    if (EqualsIgnoreCase(value, "true")) {
        result = true;
        return true;
    }
    if (EqualsIgnoreCase(value, "false")) {
        result = false;
        return true;
    }
    return false;
}

[[nodiscard]] bool ApplyAddressLibrarySetting(
    std::string_view name,
    std::string_view value,
    AddressLibraryConfig& config) noexcept {
    return EqualsIgnoreCase(name, "autoUpdate") &&
        ReadBoolean(value, config.autoUpdate);
}

[[nodiscard]] bool ReadPriority(
    std::string_view value,
    ProcessPriorityClass& result) noexcept {
    if (value == "-1" || EqualsIgnoreCase(value, "NoChange")) {
        result = ProcessPriorityClass::NoChange;
        return true;
    }
    if (value == "3" || EqualsIgnoreCase(value, "AboveNormal")) {
        result = ProcessPriorityClass::AboveNormal;
        return true;
    }
    if (value == "4" || EqualsIgnoreCase(value, "High")) {
        result = ProcessPriorityClass::High;
        return true;
    }
    return false;
}

[[nodiscard]] bool ReadNumber(
    std::string_view value,
    std::uint32_t& result) noexcept {
    std::uint32_t parsed{};
    const auto [end, error] = std::from_chars(
        value.data(), value.data() + value.size(), parsed);
    if (error != std::errc{} || end != value.data() + value.size()) {
        return false;
    }
    result = parsed;
    return true;
}

void LogInvalidSetting(
    std::string_view section,
    std::string_view name) noexcept {
    DiagnosticLogFormat(
        "xScal config: invalid %.*s.%.*s",
        static_cast<int>(section.size()),
        section.data(),
        static_cast<int>(name.size()),
        name.data());
}

[[nodiscard]] bool ApplyXScalPrioritySetting(
    std::string_view name,
    std::string_view value,
    XScalPriorityConfig& config) noexcept {
    if (EqualsIgnoreCase(name, "enabled")) {
        return ReadBoolean(value, config.enabled);
    }
    if (EqualsIgnoreCase(name, "priority")) {
        return ReadPriority(value, config.priority);
    }
    if (EqualsIgnoreCase(name, "autoAffinity")) {
        return ReadBoolean(value, config.autoAffinity);
    }
    if (EqualsIgnoreCase(name, "performanceCoresOnly")) {
        return ReadBoolean(value, config.performanceCoresOnly);
    }
    if (EqualsIgnoreCase(name, "oneLogicalProcessorPerCore")) {
        return ReadBoolean(value, config.oneLogicalProcessorPerCore);
    }
    if (EqualsIgnoreCase(name, "minimumLogicalProcessors")) {
        return ReadNumber(
            value, config.minimumLogicalProcessors);
    }

    return false;
}

// Accepts "0xC0" or "192". Zero is refused because InputState ignores key 0.
[[nodiscard]] bool ReadVirtualKey(
    std::string_view value,
    std::uint8_t& result) noexcept {
    int base = 10;
    if (value.size() > 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X')) {
        value.remove_prefix(2);
        base = 16;
    }
    unsigned int parsed{};
    const auto [end, error] = std::from_chars(
        value.data(), value.data() + value.size(), parsed, base);
    if (error != std::errc{} || end != value.data() + value.size() ||
        parsed == 0 || parsed > 0xFF) {
        return false;
    }
    result = static_cast<std::uint8_t>(parsed);
    return true;
}

[[nodiscard]] bool ApplyPerfPanelSetting(
    std::string_view name,
    std::string_view value,
    PerfPanelConfig& config) noexcept {
    if (EqualsIgnoreCase(name, "enabled")) {
        return ReadBoolean(value, config.enabled);
    }
    if (EqualsIgnoreCase(name, "key")) {
        return ReadVirtualKey(value, config.key);
    }
    if (EqualsIgnoreCase(name, "visible")) {
        return ReadBoolean(value, config.visible);
    }
    if (EqualsIgnoreCase(name, "corner")) {
        return ReadPerfPanelCorner(value, config.corner);
    }
    if (EqualsIgnoreCase(name, "vramByKind")) {
        return ReadBoolean(value, config.vramByKind);
    }
    if (EqualsIgnoreCase(name, "overlay")) {
        return ReadBoolean(value, config.overlay);
    }
    if (EqualsIgnoreCase(name, "overlayTimings")) {
        return ReadBoolean(value, config.overlayTimings);
    }
    if (EqualsIgnoreCase(name, "overlayCorner")) {
        return ReadPerfPanelCorner(value, config.overlayCorner);
    }
    if (EqualsIgnoreCase(name, "overlayX")) {
        return ReadNumber(value, config.overlayX);
    }
    if (EqualsIgnoreCase(name, "overlayY")) {
        return ReadNumber(value, config.overlayY);
    }
    return false;
}

[[nodiscard]] bool IsScaleformComponentPath(
    std::string_view value) noexcept {
    constexpr std::array<std::string_view, 3> roots{
        "root1.",
        "root.",
        "_root.",
    };
    const auto root = std::find_if(
        roots.begin(),
        roots.end(),
        [value](std::string_view candidate) {
            return value.starts_with(candidate);
        });
    if (root == roots.end()) {
        return false;
    }

    std::string_view components = value;
    components.remove_prefix(root->size());
    while (!components.empty()) {
        const std::size_t separator = components.find('.');
        const std::string_view component = Head(components, separator);
        if (component.empty() || component == "__SFCodeObj") {
            return false;
        }
        if (separator == std::string_view::npos) {
            return true;
        }
        components.remove_prefix(separator + 1);
    }
    return false;
}

[[nodiscard]] bool ApplyScaleformSetting(
    std::string_view name,
    std::string_view value,
    ScaleformConfig& config) noexcept {
    if (!EqualsIgnoreCase(name, "componentPath") ||
        value.empty() || value.find('\0') != std::string_view::npos ||
        value.size() > kMaximumScaleformComponentPathLength ||
        !IsScaleformComponentPath(value)) {
        return false;
    }
    for (std::size_t index = 0;
         index < config.componentPathCount;
         ++index) {
        if (config.ComponentPath(index) == value) {
            return true;
        }
    }
    if (config.componentPathCount == config.componentPaths.size()) {
        return false;
    }

    auto& destination =
        config.componentPaths[config.componentPathCount++];
    std::copy(value.begin(), value.end(), destination.begin());
    destination[value.size()] = '\0';
    return true;
}

}

constexpr std::array<std::pair<std::string_view, PerfPanelCorner>, 4> kCornerNames{{
    {"topLeft", PerfPanelCorner::TopLeft},
    {"topRight", PerfPanelCorner::TopRight},
    {"bottomLeft", PerfPanelCorner::BottomLeft},
    {"bottomRight", PerfPanelCorner::BottomRight},
}};

std::string_view PerfPanelCornerName(PerfPanelCorner corner) noexcept {
    for (const auto& [name, candidate] : kCornerNames) {
        if (candidate == corner) {
            return name;
        }
    }
    return kCornerNames[0].first;
}

bool ReadPerfPanelCorner(
    std::string_view value,
    PerfPanelCorner& corner) noexcept {
    for (const auto& [name, candidate] : kCornerNames) {
        if (EqualsIgnoreCase(value, name)) {
            corner = candidate;
            return true;
        }
    }
    return false;
}

bool ApplyXScalIni(
    std::string_view contents,
    RuntimeConfig& config) noexcept {
    IniSection section{IniSection::None};
    bool valid{true};

    if (contents.starts_with("\xEF\xBB\xBF")) {
        contents.remove_prefix(3);
    }
    while (!contents.empty()) {
        const std::size_t lineEnd = contents.find('\n');
        std::string_view line = Head(contents, lineEnd);
        if (lineEnd == std::string_view::npos) {
            contents = {};
        } else {
            contents.remove_prefix(lineEnd + 1);
        }

        // ';' and '#' start a comment at the beginning of a line or after
        // whitespace, so values such as URLs can contain them.
        for (std::size_t index = 1; index < line.size(); ++index) {
            if ((line[index] == ';' || line[index] == '#') &&
                (line[index - 1] == ' ' || line[index - 1] == '\t')) {
                line = Head(line, index);
                break;
            }
        }
        line = Trim(line);
        if (line.empty() || line.front() == ';' || line.front() == '#') {
            continue;
        }
        if (line.front() == '[') {
            if (line.back() != ']') {
                DiagnosticLog("xScal config: invalid section line");
                section = IniSection::None;
                valid = false;
                continue;
            }
            // front() is '[' and back() is ']', so the line has two characters.
            std::string_view inner = line;
            inner.remove_prefix(1);
            inner.remove_suffix(1);
            const std::string_view name = Trim(inner);
            section = IniSection::None;
            for (const auto& candidate : kIniSectionNames) {
                if (EqualsIgnoreCase(name, candidate.name)) {
                    section = candidate.section;
                }
            }
            continue;
        }
        if (section == IniSection::None) {
            continue;
        }

        const std::size_t equals = line.find('=');
        if (equals == std::string_view::npos) {
            DiagnosticLog("xScal config: invalid setting line");
            valid = false;
            continue;
        }
        std::string_view rawValue = line;
        rawValue.remove_prefix(equals + 1);
        const std::string_view name = Trim(Head(line, equals));
        const std::string_view value = Trim(rawValue);
        bool applied{};
        if (!name.empty()) {
            if (section == IniSection::AddressLibrary) {
                applied = ApplyAddressLibrarySetting(
                    name, value, config.addressLibrary);
            } else if (section == IniSection::ProtoSync) {
                applied = EqualsIgnoreCase(name, "enabled") &&
                    ReadBoolean(value, config.protoSync.enabled);
            } else if (section == IniSection::Scaleform) {
                applied = ApplyScaleformSetting(
                    name, value, config.scaleform);
            } else if (section == IniSection::PerfPanel) {
                applied = ApplyPerfPanelSetting(
                    name, value, config.perfPanel);
            } else if (section == IniSection::Files) {
                applied = EqualsIgnoreCase(name, "overwriteInPlace") &&
                    ReadBoolean(value, config.files.overwriteInPlace);
            } else if (section == IniSection::Console) {
                applied = EqualsIgnoreCase(name, "enabled") &&
                    ReadBoolean(value, config.console.enabled);
            } else {
                applied = ApplyXScalPrioritySetting(
                    name, value, config.xscalPriority);
            }
        }
        if (!applied) {
            if (!name.empty()) {
                for (const auto& candidate : kIniSectionNames) {
                    if (candidate.section == section) {
                        LogInvalidSetting(candidate.name, name);
                    }
                }
            }
            valid = false;
        }
    }
    return valid;
}

RuntimeConfig LoadRuntimeConfig() noexcept {
    RuntimeConfig config{};
    platform::ExecutableRelativePath path;
    if (!platform::ResolveExecutableRelativePath(L"xscal.ini", path)) {
        DiagnosticLog("xScal config: could not resolve xscal.ini path");
        return config;
    }

    std::string contents;
    if (!platform::ReadBoundedFile(path, kMaximumIniSize, contents)) {
        // The presence query only runs after a failed read: a missing ini is
        // normal, an unreadable one is logged.
        const platform::FilePresence presence = platform::QueryFilePresence(path);
        if (presence == platform::FilePresence::Missing) {
            return config;
        }
        DiagnosticLog(
            presence == platform::FilePresence::Error
                ? "xScal config: could not query xscal.ini"
                : "xScal config: could not read xscal.ini");
        return config;
    }
    config.loadedFromIni = true;
    (void)ApplyXScalIni(contents, config);
    return config;
}

namespace {

// The line without its line end and the spaces and tabs at both ends.
[[nodiscard]] std::string_view TrimmedLine(std::string_view line) noexcept {
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
        line.remove_prefix(1);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' ||
        line.back() == '\r' || line.back() == '\n'))
        line.remove_suffix(1);
    return line;
}

}  // namespace

std::string WithPerfPanelSetting(std::string_view text, std::string_view name, std::string_view value) {
    const std::string setting = std::string(name) + "=" + std::string(value);
    const std::string_view newline = text.find("\r\n") != std::string_view::npos ? "\r\n" : "\n";
    std::string out;
    out.reserve(text.size() + setting.size() + 16);
    bool inSection = false;
    bool written = false;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        end = end == std::string_view::npos ? text.size() : end + 1;
        const std::string_view line = text.substr(start, end - start);
        const std::string_view trimmed = TrimmedLine(line);
        start = end;
        if (!trimmed.empty() && trimmed.front() == '[') {
            inSection = EqualsIgnoreCase(trimmed, "[PerfPanel]");
            out += line;
            if (inSection && !written) {
                if (out.back() != '\n')
                    out += newline;
                // The new line goes right under the heading; an old line
                // further down in the section is dropped below.
                out += setting;
                out += newline;
                written = true;
            }
            continue;
        }
        if (inSection) {
            const std::size_t equals = trimmed.find('=');
            if (equals != std::string_view::npos &&
                EqualsIgnoreCase(TrimmedLine(trimmed.substr(0, equals)), name)) {
                continue;
            }
        }
        out += line;
    }
    if (!written) {
        if (!out.empty() && out.back() != '\n')
            out += newline;
        out += "[PerfPanel]";
        out += newline;
        out += setting;
        out += newline;
    }
    return out;
}

bool SavePerfPanelSetting(std::string_view name, std::string_view value) noexcept {
    platform::ExecutableRelativePath path;
    if (!platform::ResolveExecutableRelativePath(L"xscal.ini", path)) {
        return false;
    }
    try {
        std::string contents;
        // A missing ini is made with only the new section.
        if (!platform::ReadBoundedFile(path, kMaximumIniSize, contents) &&
            platform::QueryFilePresence(path) != platform::FilePresence::Missing) {
            DiagnosticLog("xScal config: could not read xscal.ini to save a panel setting");
            return false;
        }
        if (!platform::WriteFileAtomically(path, WithPerfPanelSetting(contents, name, value))) {
            DiagnosticLog("xScal config: could not save a panel setting to xscal.ini");
            return false;
        }
    } catch (...) {
        return false;
    }
    return true;
}

const RuntimeConfig& GetRuntimeConfig() noexcept {
    static const RuntimeConfig config = LoadRuntimeConfig();
    return config;
}

}  // namespace sf::config
