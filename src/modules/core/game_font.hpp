#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <string>
#include <vector>

namespace sf::modules {

// A font read from the game's own font library SWF (DefineFont3 glyph
// outlines), drawn into a plain 32-bit BGRA bitmap. Used from one thread.
class GameFont final {
public:
    GameFont() noexcept;
    ~GameFont();
    GameFont(const GameFont&) = delete;
    GameFont& operator=(const GameFont&) = delete;

    // Loads the DefineFont3 whose name is fontName from a whole SWF file
    // (FWS or CWS). Returns false when the SWF cannot be read or has no such
    // font with layout data.
    [[nodiscard]] bool LoadFromSwf(
        std::span<const std::uint8_t> swf, std::string_view fontName) noexcept;
    [[nodiscard]] bool IsLoaded() const noexcept;

    // Line metrics at a pixel size (the em height), rounded to pixels.
    [[nodiscard]] int Ascent(std::uint32_t px) const noexcept;
    [[nodiscard]] int Descent(std::uint32_t px) const noexcept;
    // Advance width of UTF-8 text, kerning included. Characters the font has
    // no glyph for take no space.
    [[nodiscard]] int TextWidth(std::string_view utf8, std::uint32_t px) const noexcept;

    // Blends anti-aliased text into a top-down BGRA bitmap (byte order B, G,
    // R, unused), clipped to it. y is the top of the line box; the baseline is
    // at y + Ascent(px).
    void Draw(
        std::span<std::uint8_t> bgra,
        std::uint32_t width,
        std::uint32_t height,
        std::size_t stride,
        int x,
        int y,
        std::string_view utf8,
        std::uint32_t px,
        std::uint8_t red,
        std::uint8_t green,
        std::uint8_t blue) const noexcept;

private:
    struct Data;
    std::unique_ptr<Data> data_;
};

// The game's font library and the names its fontconfig gives $MAIN_Font and
// $MAIN_Font_Bold.
struct GameFontLibrary final {
    std::vector<std::uint8_t> swf;
    std::string regularName{"Roboto Condensed"};
    std::string boldName{"Roboto Condensed Bold"};
};

// The game's font library for its sLanguage: fonts_<language>.swf and
// fontconfig_<language>.txt read from Data\SeventySix - Interface_<language>.ba2
// (or Interface.ba2) next to the game executable, falling back to English.
// The swf is empty when none can be read.
[[nodiscard]] GameFontLibrary ReadGameFontLibrary() noexcept;

}  // namespace sf::modules
