#include "modules/console/console_paint.hpp"

#include "platform/diagnostics.hpp"

#include <algorithm>
#include <utility>

namespace sf::console {
namespace {

struct Color final {
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
};

constexpr Color kBackground{0x10, 0x10, 0x0E};
constexpr Color kBorder{0xFF, 0xFF, 0xCB};

[[nodiscard]] constexpr Color ColorOf(Tint tint) noexcept {
    switch (tint) {
        case Tint::Input: return {0xF5, 0xCB, 0x5B};
        case Tint::Note: return {0xBC, 0xBA, 0xB1};
        case Tint::Error: return {244, 104, 98};
        case Tint::Changed: return {92, 206, 176};
        default: return {0xFF, 0xFC, 0xF0};
    }
}

constexpr std::uint32_t kHeightPercent = 45;
constexpr std::uint32_t kSmallestText = 13;
constexpr std::string_view kKeys = "Tab completes   Up/Down history   PgUp/PgDn scroll   Esc closes";

}  // namespace

void Painter::DrawColumns(const Line& line, int y) {
    const Color color = ColorOf(line.tint);
    const int pad = static_cast<int>(fontSize_ / 2);
    const int column = static_cast<int>(fontSize_ * 4);
    int x = pad;
    std::string_view rest = line.text;
    for (;;) {
        const std::size_t tab = rest.find('\t');
        const std::string_view part = rest.substr(0, tab);
        font_.Draw(pixels_, width_, height_, std::size_t{width_} * 4, x, y, part, fontSize_, color.r, color.g, color.b);
        if (tab == std::string_view::npos)
            return;
        x = pad + ((x - pad + font_.TextWidth(part, fontSize_) + pad) / column + 1) * column;
        rest.remove_prefix(tab + 1);
    }
}

bool Painter::Paint(std::uint32_t outputWidth, std::uint32_t outputHeight, const View& view) {
    if (!fontTried_) {
        fontTried_ = true;
        const modules::GameFontLibrary library = modules::ReadGameFontLibrary();
        if (!font_.LoadFromSwf(library.swf, library.regularName))
            DiagnosticLogFormat("xScal console: game font not loaded (library %zu bytes)", library.swf.size());
    }
    if (!font_.IsLoaded() || outputWidth == 0 || outputHeight == 0)
        return false;

    width_ = outputWidth;
    height_ = (std::max)(outputHeight * kHeightPercent / 100, 1u);
    fontSize_ = (std::max)(outputHeight / 64, kSmallestText);
    const std::size_t stride = std::size_t{width_} * 4;
    const auto fill = [&](std::uint32_t left, std::uint32_t top, std::uint32_t right, std::uint32_t bottom, Color color) {
        for (std::uint32_t y = top; y < (std::min)(bottom, height_); ++y) {
            for (std::uint32_t x = left; x < (std::min)(right, width_); ++x) {
                std::uint8_t* const pixel = pixels_.data() + y * stride + std::size_t{x} * 4;
                pixel[0] = color.b;
                pixel[1] = color.g;
                pixel[2] = color.r;
                pixel[3] = 0xFF;
            }
        }
    };
    pixels_.resize(stride * height_);
    fill(0, 0, width_, height_, kBackground);

    const int pad = static_cast<int>(fontSize_ / 2);
    const int step = (std::max)(font_.Ascent(fontSize_) + font_.Descent(fontSize_), 1);
    const int inputY = static_cast<int>(height_) - step - pad;
    const int firstY = pad + step + pad;
    DrawColumns({std::string{view.title}, Tint::Input}, pad);
    const Color note = ColorOf(Tint::Note);
    font_.Draw(pixels_, width_, height_, stride,
        static_cast<int>(width_) - pad - font_.TextWidth(kKeys, fontSize_), pad, kKeys, fontSize_, note.r, note.g, note.b);

    rows_ = inputY > firstY ? static_cast<std::size_t>((inputY - pad - firstY) / step) : 0;
    if (view.lines != nullptr) {
        const std::size_t count = view.lines->size();
        const std::size_t end = count - (std::min)(view.scroll, count);
        const std::size_t begin = end - (std::min)(rows_, end);
        for (std::size_t index = begin; index < end; ++index)
            DrawColumns((*view.lines)[index], firstY + static_cast<int>(index - begin) * step);
    }

    const std::uint32_t border = (std::max)(outputHeight / 1080, 1u);
    fill(0, static_cast<std::uint32_t>((std::max)(inputY - pad / 2, 0)), width_,
        static_cast<std::uint32_t>((std::max)(inputY - pad / 2, 0)) + border, {0x52, 0x52, 0x41});
    caret_ = {};
    if (!view.inputNote.empty()) {
        DrawColumns({std::string{view.inputNote}, Tint::Note}, inputY);
    } else {
        constexpr std::string_view kPrompt = "> ";
        const std::string text = std::string{kPrompt} + std::string{view.input};
        const int caretX = font_.TextWidth(
            std::string_view{text}.substr(0, kPrompt.size() + (std::min)(view.caret, view.input.size())), fontSize_);
        const int room = static_cast<int>(width_) - 3 * pad;
        const int x = pad - (std::max)(caretX - room, 0);
        const Color color = ColorOf(Tint::Input);
        font_.Draw(pixels_, width_, height_, stride, x, inputY, text, fontSize_, color.r, color.g, color.b);
        const std::uint32_t caretLeft = static_cast<std::uint32_t>((std::max)(x + caretX, 0));
        caret_ = {(std::min)(caretLeft, width_), static_cast<std::uint32_t>((std::max)(inputY, 0)),
            (std::min)(caretLeft + 2 * border, width_),
            (std::min)(static_cast<std::uint32_t>((std::max)(inputY + step, 0)), height_ - (std::min)(border, height_))};
        caretPixels_.clear();
        if (caret_.left >= caret_.right || caret_.top >= caret_.bottom)
            caret_ = {};
        for (std::uint32_t left = (caret_.right - caret_.left) * (caret_.bottom - caret_.top); left != 0; --left)
            caretPixels_.insert(caretPixels_.end(), {color.r, color.g, color.b, 0xFF});
    }
    fill(0, height_ - (std::min)(border, height_), width_, height_, kBorder);

    // the font writes BGR
    for (std::size_t offset = 0; offset < pixels_.size(); offset += 4) {
        std::swap(pixels_[offset], pixels_[offset + 2]);
        pixels_[offset + 3] = 0xFF;
    }
    return true;
}

}  // namespace sf::console
