#include "plugins/plugin_info.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace sf::plugins {
namespace {

constexpr std::size_t kMaximumNameLength = 60;
constexpr std::size_t kMaximumAuthorLength = 60;
// More text does not fit next to the picture.
constexpr std::size_t kMaximumDescriptionLength = 200;
constexpr std::size_t kMaximumPictureSize = 1024 * 1024;
constexpr std::size_t kMaximumMusicSize = 5 * 1024 * 1024;
constexpr std::uint32_t kMinimumPictureWidth = 320;
constexpr std::uint32_t kMinimumPictureHeight = 180;
constexpr std::uint32_t kMaximumPictureWidth = 1280;
constexpr std::uint32_t kMaximumPictureHeight = 720;

std::span<const std::uint8_t> FindResourceBytes(HMODULE module, const wchar_t* name) noexcept {
    // MAKEINTRESOURCEW(10) is RT_RCDATA, which is an ANSI pointer unless UNICODE is defined.
    const HRSRC resource = ::FindResourceW(module, name, MAKEINTRESOURCEW(10));
    if (!resource) return {};
    const HGLOBAL loaded = ::LoadResource(module, resource);
    const void* const bytes = loaded ? ::LockResource(loaded) : nullptr;
    if (!bytes) return {};
    return {static_cast<const std::uint8_t*>(bytes), ::SizeofResource(module, resource)};
}

// Length in characters, or 0 for empty and invalid UTF-8.
std::size_t Utf8Length(std::span<const std::uint8_t> text) noexcept {
    // Longest limit times four bytes per character.
    if (text.empty() || text.size() > kMaximumDescriptionLength * 4) return text.size();
    if (::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            reinterpret_cast<const char*>(text.data()), static_cast<int>(text.size()), nullptr, 0) <= 0)
        return 0;
    return static_cast<std::size_t>(std::count_if(text.begin(), text.end(),
        [](std::uint8_t byte) { return (byte & 0xC0) != 0x80; }));
}

bool IsTextValid(std::span<const std::uint8_t> text, std::size_t maximumLength) noexcept {
    const std::size_t length = Utf8Length(text);
    return length != 0 && length <= maximumLength;
}

std::uint32_t ReadBigEndian(const std::uint8_t* bytes) noexcept {
    return static_cast<std::uint32_t>(bytes[0]) << 24 | static_cast<std::uint32_t>(bytes[1]) << 16 |
        static_cast<std::uint32_t>(bytes[2]) << 8 | bytes[3];
}

const char* FindPictureProblem(std::span<const std::uint8_t> picture) noexcept {
    // PNG signature, then the length and type of the IHDR chunk, then width and height.
    constexpr std::uint8_t kPngStart[16] = {
        0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
    if (picture.empty()) return "the plugin info has no picture";
    if (picture.size() < sizeof(kPngStart) + 8 ||
        std::memcmp(picture.data(), kPngStart, sizeof(kPngStart)) != 0)
        return "the plugin picture is not a PNG file";
    if (picture.size() > kMaximumPictureSize) return "the plugin picture is larger than 1 MiB";
    const std::uint32_t width = ReadBigEndian(picture.data() + 16);
    const std::uint32_t height = ReadBigEndian(picture.data() + 20);
    if (width < kMinimumPictureWidth || height < kMinimumPictureHeight ||
        width > kMaximumPictureWidth || height > kMaximumPictureHeight)
        return "the plugin picture must be between 320x180 and 1280x720 pixels";
    return nullptr;
}

struct GameTrack {
    std::string_view name;
    // Below Data\Music.
    std::string_view path;
};

// The game's main menu themes. The season themes are numbered files and need no table.
constexpr GameTrack kGameTracks[] = {
    {"main_theme", "Special\\MUS_MainTheme.xwm"},
    {"main_menu", "76\\Special\\MUS_76_Special_MainMenu_MainTheme.xwm"},
    {"special_main_theme", "Special\\MUS_Special_MainTheme.xwm"},
    {"wastelanders", "Special\\MUS_Special_Wastelanders_MainTheme.xwm"},
    {"steel_dawn", "Special\\MUS_Special_SteelDawn_MainTheme.xwm"},
    {"bos", "Special\\MUS_Special_BOS_MainTheme.xwm"},
    {"51", "Special\\MUS_Special_51_MainTheme.xwm"},
    {"nuka", "Special\\MUS_76_Special_MainTheme_Nuka.xwm"},
    {"blue_moon", "Special\\MUS_76_Special_MainTheme_BlueMoon.xwm"},
    {"the_pitt", "Special\\MUS_76_Special_MainMenu_ThePitt.xwm"},
    {"atlantic_city", "Special\\MUS_76_Special_MainMenu_Atlantic_City.xwm"},
    {"storm", "Special\\MUS_76_Special_MainMenu_Storm.xwm"},
    {"invaders", "Special\\MUS_76_Special_MainMenu_Invaders.xwm"},
    {"zetan", "Special\\MUS_76_Special_MainMenu_Zetan.xwm"},
    {"gleaming", "Special\\MUS_76_Special_MainMenu_Gleaming.xwm"},
    {"burning_springs", "Special\\MUS_Special_BurningSprings_MainMenu.xwm"},
    {"player_ghoul", "Special\\MUS_Special_MainMenu_Player_Ghoul.xwm"},
    {"takeovers", "Special\\MUS_Special_MainMenu_Takeovers.xwm"},
};
constexpr int kLastSeason = 27;

std::string_view ToView(std::span<const std::uint8_t> text) noexcept {
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

const char* FindMusicProblem(std::span<const std::uint8_t> music) {
    if (!FindGameTrack(ToView(music)).empty()) return nullptr;
    // RIFF size XWMA, then the fmt chunk, which starts with its size and the format tag. Every menu
    // theme of the game is WMA v2, tag 0x161.
    if (music.size() < 22 || std::memcmp(music.data(), "RIFF", 4) != 0 ||
        std::memcmp(music.data() + 8, "XWMAfmt ", 8) != 0 || music[20] != 0x61 || music[21] != 0x01)
        return "the plugin music is neither an .xwm file (xWMA, WMA v2) nor a game track such as season_06";
    if (music.size() > kMaximumMusicSize) return "the plugin music is larger than 5 MiB";
    return nullptr;
}

std::string ToString(std::span<const std::uint8_t> text) {
    return std::string{ToView(text)};
}

}  // namespace

std::string FindGameTrack(std::string_view name) {
    constexpr std::string_view kSeason = "season_";
    if (name.size() == kSeason.size() + 2 && name.starts_with(kSeason)) {
        const char tens = name[kSeason.size()];
        const char ones = name[kSeason.size() + 1];
        const int season = (tens - '0') * 10 + ones - '0';
        if (tens < '0' || tens > '9' || ones < '0' || ones > '9' || season < 1 || season > kLastSeason) return {};
        return "Data\\Music\\76\\Special\\ChallengePass\\MUS_76_Special_ChallengePass_Season_" +
            std::string{name.substr(kSeason.size())} + ".xwm";
    }
    for (const GameTrack& track : kGameTracks) {
        if (track.name == name) return "Data\\Music\\" + std::string{track.path};
    }
    return {};
}

const char* ReadPluginInfo(
    HMODULE module, PluginInfo& info, std::span<const std::uint8_t>& picture,
    std::span<const std::uint8_t>& music) {
    info = {};
    picture = {};
    music = {};
    const auto name = FindResourceBytes(module, L"XSCAL_NAME");
    const auto author = FindResourceBytes(module, L"XSCAL_AUTHOR");
    const auto description = FindResourceBytes(module, L"XSCAL_DESCRIPTION");
    const auto pictureBytes = FindResourceBytes(module, L"XSCAL_PICTURE");
    if (name.empty() && author.empty() && description.empty() && pictureBytes.empty())
        return "the DLL has no plugin info";
    if (!IsTextValid(name, kMaximumNameLength))
        return "the plugin name must be 1 to 60 characters of UTF-8";
    if (!IsTextValid(author, kMaximumAuthorLength))
        return "the plugin author must be 1 to 60 characters of UTF-8";
    if (!IsTextValid(description, kMaximumDescriptionLength))
        return "the plugin description must be 1 to 200 characters of UTF-8";
    if (const char* problem = FindPictureProblem(pictureBytes)) return problem;
    const auto musicBytes = FindResourceBytes(module, L"XSCAL_MUSIC");
    if (!musicBytes.empty()) {
        if (const char* problem = FindMusicProblem(musicBytes)) return problem;
    }
    info = {ToString(name), ToString(author), ToString(description)};
    picture = pictureBytes;
    music = musicBytes;
    return nullptr;
}

}  // namespace sf::plugins
