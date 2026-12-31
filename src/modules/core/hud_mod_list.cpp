#include "modules/core/hud_mod_list.hpp"

#include "common/json.hpp"

#include <algorithm>

namespace sf::modules::hudmods {
namespace {

[[nodiscard]] char LowerAscii(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] std::string_view Trimmed(std::string_view text) noexcept {
    constexpr std::string_view kSpace = " \t\r\n";
    const std::size_t first = text.find_first_not_of(kSpace);
    if (first == std::string_view::npos)
        return {};
    return text.substr(first, text.find_last_not_of(kSpace) - first + 1);
}

}  // namespace

bool IsModName(std::string_view name) noexcept {
    return !name.empty() && std::all_of(name.begin(), name.end(), [](char letter) {
        return (letter >= 'a' && letter <= 'z') || (letter >= 'A' && letter <= 'Z') ||
            (letter >= '0' && letter <= '9') || letter == '_' || letter == '-' || letter == '.';
    });
}

std::optional<ModLine> ParseModLine(std::string_view line) noexcept {
    line = Trimmed(line);
    // HUD Mod Loader skips section names too
    if (line.empty() || line.front() == '[')
        return std::nullopt;
    const bool enabled = line.front() != ';';
    if (!enabled)
        line = Trimmed(line.substr(1));
    return ModLine{Trimmed(line.substr(0, line.find(','))), enabled};
}

bool SameModName(std::string_view a, std::string_view b) noexcept {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
        [](char x, char y) { return LowerAscii(x) == LowerAscii(y); });
}

std::optional<std::string_view> XScalModName(std::string_view path) noexcept {
    constexpr std::string_view kFolder = "interface";
    constexpr std::string_view kExtension = ".swfxl";
    if (path.size() <= kFolder.size() + 1 + kExtension.size() ||
        !SameModName(path.substr(0, kFolder.size()), kFolder) ||
        (path[kFolder.size()] != '\\' && path[kFolder.size()] != '/') ||
        !SameModName(path.substr(path.size() - kExtension.size()), kExtension))
        return std::nullopt;
    path.remove_prefix(kFolder.size() + 1);
    path.remove_suffix(kExtension.size());
    return IsModName(path) ? std::optional{path} : std::nullopt;
}

bool IsSupportedMenu(std::string_view menu) noexcept {
    return SameModName(menu, kHudMenu) || SameModName(menu, kMainMenu);
}

bool ReadModMenus(std::string_view text, std::vector<std::string>& menus) {
    menus.assign(1, std::string(kHudMenu));
    // Notepad may save a BOM, because Notepad
    if (text.starts_with("\xEF\xBB\xBF"))
        text.remove_prefix(3);
    json::ParseOptions options;
    options.maximumInputBytes = kMaximumModJsonBytes;
    options.maximumDepth = 16;
    json::Document document;
    if (!json::ParseDocument(text, options, document) || document.Root().GetType() != json::Type::Object)
        return false;
    const json::Value list = document.Root().FindMember("menus");
    if (!list)
        return true;
    if (list.GetType() != json::Type::Array)
        return false;
    std::vector<std::string> listed;
    json::ArrayIterator items = list.Items();
    for (json::Value item; items.Next(item);) {
        std::string_view menu;
        if (!item.ReadString(menu))
            return false;
        listed.emplace_back(menu);
    }
    menus = std::move(listed);
    return true;
}

std::vector<std::string> ModsToStart(const std::vector<std::string>& found,
    std::string_view hudModLoaderIni) {
    std::vector<std::string> mods;
    for (const std::string& name : found) {
        bool listedOn = false;
        bool listedOff = false;
        for (std::size_t start = 0; start < hudModLoaderIni.size();) {
            const std::size_t end = std::min(hudModLoaderIni.find('\n', start), hudModLoaderIni.size());
            const std::optional<ModLine> line = ParseModLine(hudModLoaderIni.substr(start, end - start));
            start = end + 1;
            if (line && SameModName(line->name, name))
                (line->enabled ? listedOn : listedOff) = true;
        }
        // listed both ways means on, same as HUD Mod Loader
        const bool start = listedOn || !listedOff;
        const bool added = std::any_of(mods.begin(), mods.end(),
            [&](const std::string& each) { return SameModName(each, name); });
        if (start && !added)
            mods.push_back(name);
    }
    return mods;
}

}  // namespace sf::modules::hudmods
