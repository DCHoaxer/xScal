#pragma once

#include "modules/core/game_font.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sf::console {

enum class Tint : std::uint8_t { Body, Input, Note, Error, Changed };

struct Line final {
    std::string text;
    Tint tint{Tint::Body};
};

struct View final {
    std::string_view title;
    const std::deque<Line>* lines{};
    std::size_t scroll{};
    std::string_view input;
    std::size_t caret{};
    std::string_view inputNote;
};

struct CaretBox final {
    std::uint32_t left{};
    std::uint32_t top{};
    std::uint32_t right{};
    std::uint32_t bottom{};
};

class Painter final {
public:
    [[nodiscard]] bool Paint(std::uint32_t outputWidth, std::uint32_t outputHeight, const View& view);

    [[nodiscard]] std::uint32_t Width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t Height() const noexcept { return height_; }
    [[nodiscard]] std::size_t Rows() const noexcept { return rows_; }
    // Without the caret.
    [[nodiscard]] std::span<const std::uint8_t> Rgba() const noexcept { return pixels_; }
    // Empty when there is no caret.
    [[nodiscard]] const CaretBox& Caret() const noexcept { return caret_; }
    [[nodiscard]] std::span<const std::uint8_t> CaretRgba() const noexcept { return caretPixels_; }

private:
    void DrawColumns(const Line& line, int y);

    modules::GameFont font_;
    bool fontTried_{};
    std::uint32_t width_{};
    std::uint32_t height_{};
    std::uint32_t fontSize_{};
    std::size_t rows_{};
    std::vector<std::uint8_t> pixels_;
    CaretBox caret_;
    std::vector<std::uint8_t> caretPixels_;
};

}  // namespace sf::console
