#include "modules/core/perf_panel_paint.hpp"

#include "modules/core/game_font.hpp"
#include "platform/diagnostics.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace sf::modules {
namespace {

struct Rgb final {
    std::uint8_t r{};
    std::uint8_t g{};
    std::uint8_t b{};
};

namespace theme {
constexpr Rgb kBackground{17, 13, 28};
// The border uses the xScal logo's ring orange.
constexpr Rgb kBorder{255, 119, 0};
constexpr Rgb kDivider{42, 32, 61};
constexpr Rgb kGraphBackground{24, 18, 40};
constexpr Rgb kPink{255, 79, 163};
constexpr Rgb kCyan{92, 235, 255};
constexpr Rgb kMint{92, 255, 184};
constexpr Rgb kAmber{255, 184, 92};
constexpr Rgb kCoral{255, 110, 140};
constexpr Rgb kText{232, 226, 244};
constexpr Rgb kLabel{198, 190, 218};
constexpr Rgb kMuted{146, 136, 172};
constexpr Rgb kShadow{5, 3, 10};
}  // namespace theme

// The game's menu text colours (GlobalFunc.COLOR_TEXT_HEADER and
// COLOR_TEXT_BODY) and shades of them.
constexpr Rgb kGameHeader{0xF5, 0xCB, 0x5B};
constexpr Rgb kGameBody{0xFF, 0xFF, 0xCB};

struct Palette final {
    Rgb header;
    Rgb text;
    Rgb label;
    Rgb muted;
    Rgb divider;
    Rgb graphBackground;
    Rgb background;
    Rgb border;
};

[[nodiscard]] constexpr Rgb dimmed(Rgb color, unsigned int percent) noexcept {
    return Rgb{static_cast<std::uint8_t>(color.r * percent / 100),
        static_cast<std::uint8_t>(color.g * percent / 100),
        static_cast<std::uint8_t>(color.b * percent / 100)};
}

constexpr Palette kPalette{kGameHeader, kGameBody, dimmed(kGameBody, 78), dimmed(kGameBody, 55),
    dimmed(kGameHeader, 35), dimmed(kGameHeader, 12), Rgb{10, 10, 8}, theme::kBorder};


constexpr std::size_t kGraphCount = 4;
constexpr std::size_t kHistory = 240;
constexpr Rgb kGraphColors[kGraphCount] = {
    theme::kCyan, theme::kPink, theme::kAmber, theme::kMint};
constexpr const char* kGraphNames[kGraphCount] = {"FPS/60", "CPU", "RAM/PC", "VRAM"};

// Parts of the VRAM bar under this many bytes are joined into the "other" part.
constexpr std::uint64_t kVramPieceLeast = 100ull << 20;
// Parts of the frame bar under this many microseconds are joined likewise.
constexpr std::uint64_t kTimePieceLeast = 500;
constexpr Rgb kOverBackground{64, 22, 40};
constexpr Rgb kWaitColor{125, 118, 145};

constexpr std::uint32_t kPanelWidth = 264;
// Most rows the panel can hold: normal rows, small rows, dividers.
constexpr std::uint32_t kMostRows = 21;
// Option rows and their group headings in the frame section.
constexpr std::uint32_t kMostSettingRows = 40;
constexpr std::uint32_t kMostSmallRows = 7;
constexpr std::uint32_t kMostDividers = 7;
constexpr std::uint32_t kBarCount = 2;
constexpr std::uint32_t kSmallestText = 8;
constexpr std::uint32_t kLeastLayoutScale = 73;

constexpr std::uint32_t scaled(std::uint32_t base, std::uint32_t pct) noexcept {
    return (base * pct + 50) / 100;
}

constexpr std::uint32_t textPixels(std::uint32_t base, std::uint32_t pct) noexcept {
    const std::uint32_t px = scaled(base, pct);
    return px < kSmallestText ? kSmallestText : px;
}

// Text is not made smaller under this scale, so its room is not either.
constexpr std::uint32_t layoutScale(std::uint32_t pct) noexcept {
    return pct < kLeastLayoutScale ? kLeastLayoutScale : pct;
}

constexpr std::uint32_t borderWidth(std::uint32_t pct) noexcept {
    return pct < 200 ? 1 : pct / 100;
}

constexpr int shadowOffset(std::uint32_t pct) noexcept {
    return pct < 220 ? 1 : static_cast<int>(pct / 110);
}

[[nodiscard]] std::uint32_t uiScale(std::uint32_t outputHeight) noexcept {
    return std::clamp<std::uint32_t>(outputHeight * 117 / 1080, 95, 275);
}

struct Measures final {
    std::uint32_t width;
    std::uint32_t pad;
    std::uint32_t top;
    std::uint32_t bottom;
    std::uint32_t face;
    std::uint32_t step;
    std::uint32_t smallFace;
    std::uint32_t smallStep;
    std::uint32_t divider;
    std::uint32_t dividerAt;
    std::uint32_t graph;
    std::uint32_t graphGap;
};

[[nodiscard]] Measures measuresFor(std::uint32_t pct) noexcept {
    const std::uint32_t lp = layoutScale(pct);
    return Measures{
        scaled(kPanelWidth, lp),
        scaled(10, lp),
        scaled(7, lp),
        scaled(7, lp),
        textPixels(12, pct),
        scaled(15, lp),
        textPixels(10, pct),
        scaled(13, lp),
        scaled(7, lp),
        scaled(2, lp),
        scaled(14, lp),
        scaled(4, lp)};
}

// The panel's three groups (frame rate, CPU/GPU/memory, graphs and bars) are
// separated by a wider space with a line in it.
constexpr std::uint32_t kSectionCount = 3;

[[nodiscard]] std::uint32_t sectionGap(std::uint32_t pct) noexcept {
    return scaled(12, layoutScale(pct));
}

struct BoxSize final {
    std::uint32_t width;
    std::uint32_t height;
};

// The biggest picture the panel can need at this scale.
[[nodiscard]] BoxSize boxSizeFor(std::uint32_t pct) noexcept {
    const Measures m = measuresFor(pct);
    const std::uint32_t graphs =
        m.divider + kGraphCount * (m.graph + m.graphGap) - m.graphGap;
    const std::uint32_t bars = m.graphGap + kBarCount * (m.graph + m.graphGap);
    return BoxSize{
        m.width,
        m.top + m.bottom + (kSectionCount - 1) * sectionGap(pct) +
            (kMostRows + kMostSettingRows) * m.step + (kMostSmallRows + 1) * m.smallStep +
            kMostDividers * m.divider + bars + graphs};
}

enum class Unit : std::uint8_t { Bytes, Micros };

struct Piece final {
    const char* name{};
    const char* full{};
    std::uint64_t amount{};
    bool hasCount{};
    std::uint64_t count{};
    Rgb color{};
};

enum class RowKind : std::uint8_t { Metric, Divider, Bar };

struct Row final {
    RowKind kind{RowKind::Metric};
    // Metric
    std::string label;
    std::string value;
    Rgb color{};
    bool bold{};
    bool isSmall{};
    // Bar
    const char* barName{};
    Unit unit{Unit::Bytes};
    std::vector<Piece> pieces;
    std::uint64_t whole{};
    std::uint64_t mark{};
    bool over{};
    bool hasHover{};
    std::size_t hover{};
    // Index into the settings for an option row, -1 for every other row.
    std::ptrdiff_t setting{-1};
};

__attribute__((format(printf, 1, 2))) std::string format(const char* fmt, ...) noexcept {
    char buffer[96];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    return std::string(buffer);
}

[[nodiscard]] Row metric(std::string label, std::string value, Rgb color, bool bold = false) {
    Row row;
    row.label = std::move(label);
    row.value = std::move(value);
    row.color = color;
    row.bold = bold;
    return row;
}

[[nodiscard]] Row dividerRow() {
    Row row;
    row.kind = RowKind::Divider;
    return row;
}

[[nodiscard]] double toGb(std::uint64_t bytes) noexcept {
    return static_cast<double>(bytes) / static_cast<double>(1ull << 30);
}

constexpr const char* kOtherTag = "OTH";
constexpr const char* kOtherName = "SMALL AND UNNAMED";

// Largest first; parts under least, and the part tagged OTH, are joined into one
// OTH part at the end.
[[nodiscard]] std::vector<Piece> largestFirst(
    const std::vector<Piece>& all, std::uint64_t least, const char* otherName) {
    std::vector<Piece> out;
    std::uint64_t smallAmount = 0;
    std::uint64_t smallCount = 0;
    bool anyCount = false;
    for (const Piece& piece : all) {
        if (std::strcmp(piece.name, kOtherTag) != 0 && piece.amount >= least) {
            out.push_back(piece);
            continue;
        }
        smallAmount += piece.amount;
        if (piece.hasCount) {
            anyCount = true;
            smallCount += piece.count;
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const Piece& a, const Piece& b) {
        if (a.amount != b.amount)
            return a.amount > b.amount;
        return std::strcmp(a.name, b.name) < 0;
    });
    if (smallAmount > 0)
        out.push_back(Piece{
            kOtherTag, otherName, smallAmount, anyCount, smallCount, theme::kMuted});
    return out;
}

struct Span final {
    std::uint32_t begin;
    std::uint32_t end;
};

// Where each part lies across x0..x1: at least a pixel each, none past x1.
[[nodiscard]] std::vector<Span> spansFor(
    const std::vector<Piece>& pieces, std::uint64_t whole, std::uint32_t x0, std::uint32_t x1) {
    const std::uint64_t across = x1 > x0 ? x1 - x0 : 0;
    whole = std::max<std::uint64_t>(whole, 1);
    std::uint32_t at = x0;
    std::vector<Span> out;
    out.reserve(pieces.size());
    for (const Piece& piece : pieces) {
        const auto wide = static_cast<std::uint32_t>(
            std::max<std::uint64_t>((piece.amount * across + whole / 2) / whole, 1));
        const std::uint32_t end = std::min(at + wide, x1);
        if (at >= end)
            break;
        out.push_back(Span{at, end});
        at = end;
    }
    return out;
}

[[nodiscard]] Row detailRow(const Piece& piece, Unit unit) {
    std::string value;
    if (unit == Unit::Bytes) {
        value = piece.hasCount
            ? format("%.2f GB (%llu)", toGb(piece.amount),
                  static_cast<unsigned long long>(piece.count))
            : format("%.2f GB", toGb(piece.amount));
    } else {
        value = format("%.1f MS", static_cast<double>(piece.amount) / 1e3);
    }
    Row row = metric(piece.full, std::move(value), piece.color, true);
    row.isSmall = true;
    return row;
}

[[nodiscard]] std::uint32_t rowStep(const Measures& m, const Row& row) noexcept {
    switch (row.kind) {
    case RowKind::Metric:
        return row.isSmall ? m.smallStep : m.step;
    case RowKind::Divider:
        return m.divider;
    case RowKind::Bar:
        return m.graph + m.graphGap;
    }
    return m.step;
}

struct Section final {
    std::uint32_t top{};
    std::uint32_t bottom{};
};

struct Places final {
    std::vector<std::uint32_t> fpsRows;
    std::vector<std::uint32_t> statRows;
    std::vector<std::uint32_t> graphs;
    std::vector<std::uint32_t> below;
    std::uint32_t footer{};
    std::array<Section, kSectionCount> sections{};
    std::uint32_t height{};
};

struct Layout final {
    const std::vector<Row>& fpsRows;
    const std::vector<Row>& statRows;
    const std::vector<Row>& below;
    const Row* footer;
};

[[nodiscard]] Places placesFor(const Layout& layout, std::uint32_t pct) {
    const Measures m = measuresFor(pct);
    const std::uint32_t gap = sectionGap(pct);
    Places places;
    std::uint32_t y = 0;
    const auto rowsOf = [&](const std::vector<Row>& rows, std::vector<std::uint32_t>& at) {
        for (const Row& row : rows) {
            at.push_back(y);
            y += rowStep(m, row);
        }
    };

    y += m.top;
    places.sections[0].top = y;
    rowsOf(layout.fpsRows, places.fpsRows);
    places.sections[0].bottom = y;

    y += gap;
    places.sections[1].top = y;
    rowsOf(layout.statRows, places.statRows);
    places.sections[1].bottom = y;

    y += gap;
    places.sections[2].top = y;
    for (std::size_t i = 0; i < kGraphCount; ++i) {
        places.graphs.push_back(y);
        y += m.graph + m.graphGap;
    }
    y -= m.graphGap;
    if (!layout.below.empty())
        y += m.graphGap;
    rowsOf(layout.below, places.below);
    if (layout.footer != nullptr) {
        y += m.divider;
        places.footer = y;
        y += rowStep(m, *layout.footer);
    }
    places.sections[2].bottom = y;
    y += m.bottom;
    places.height = y;
    return places;
}

struct BarHit final {
    std::size_t bar;
    std::size_t part;
};

// The bar part under the cursor, counting bars only.
[[nodiscard]] bool findBarHit(
    const Places& places,
    const std::vector<Row>& below,
    std::uint32_t pct,
    PanelPoint cursor,
    BarHit& hit) {
    const Measures m = measuresFor(pct);
    std::size_t bar = 0;
    for (std::size_t i = 0; i < below.size(); ++i) {
        const Row& row = below[i];
        if (row.kind != RowKind::Bar)
            continue;
        const std::uint32_t top = places.below[i];
        if (cursor.y >= top && cursor.y < top + m.graph) {
            const auto spans = spansFor(row.pieces, row.whole, m.pad, m.width - m.pad);
            for (std::size_t part = 0; part < spans.size(); ++part) {
                if (cursor.x >= spans[part].begin && cursor.x < spans[part].end) {
                    hit = BarHit{bar, part};
                    return true;
                }
            }
            return false;
        }
        ++bar;
    }
    return false;
}

// below with the hovered part marked and its description row after its bar.
[[nodiscard]] std::vector<Row> withHover(const std::vector<Row>& below, const BarHit* hit) {
    std::vector<Row> out;
    out.reserve(below.size() + 1);
    std::size_t bars = 0;
    for (const Row& source : below) {
        out.push_back(source);
        if (source.kind != RowKind::Bar)
            continue;
        if (hit != nullptr && hit->bar == bars && hit->part < source.pieces.size()) {
            out.back().hasHover = true;
            out.back().hover = hit->part;
            out.push_back(detailRow(source.pieces[hit->part], source.unit));
        }
        ++bars;
    }
    return out;
}

struct Face final {
    std::uint32_t px;
    bool bold;
};

// The game's $MAIN_Font and $MAIN_Font_Bold, read from its font library on the
// first paint and kept for the process lifetime.
struct GameFonts final {
    GameFont regular;
    GameFont bold;
    bool loadTried{};

    void loadIfMissing() noexcept {
        if (loadTried)
            return;
        loadTried = true;
        const std::vector<std::uint8_t> library = ReadGameFontLibrary();
        const bool regularLoaded = regular.LoadFromSwf(library, "Roboto Condensed");
        const bool boldLoaded = bold.LoadFromSwf(library, "Roboto Condensed Bold");
        if (!regularLoaded || !boldLoaded) {
            DiagnosticLogFormat(
                "xScal perf panel: game font not loaded (library %zu bytes, regular %d, bold %d)",
                library.size(), regularLoaded ? 1 : 0, boldLoaded ? 1 : 0);
        }
    }

    [[nodiscard]] const GameFont& of(Face face) const noexcept {
        return face.bold && bold.IsLoaded() ? bold : regular;
    }
};

// A top-down 32-bit BGRA bitmap kept between paints.
class Canvas final {
public:
    [[nodiscard]] bool resize(std::uint32_t width, std::uint32_t height) noexcept {
        if (width == width_ && height == height_ && !pixels_.empty())
            return true;
        if (width == 0 || height == 0)
            return false;
        pixels_.assign(static_cast<std::size_t>(width) * height * 4, 0);
        width_ = width;
        height_ = height;
        return true;
    }

    [[nodiscard]] std::uint32_t width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t height() const noexcept { return height_; }
    [[nodiscard]] const std::uint8_t* pixels() const noexcept { return pixels_.data(); }

    void setFonts(GameFonts* fonts) noexcept { fonts_ = fonts; }
    [[nodiscard]] const Palette& palette() const noexcept { return palette_; }

    void clear(Rgb color) noexcept { fillRect(0, 0, width_, height_, color); }

    void fillRect(
        std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1, Rgb color) noexcept {
        x0 = std::min(x0, width_);
        x1 = std::min(x1, width_);
        y0 = std::min(y0, height_);
        y1 = std::min(y1, height_);
        if (x0 >= x1 || y0 >= y1)
            return;
        const std::uint8_t px[4] = {color.b, color.g, color.r, 0xFF};
        for (std::uint32_t y = y0; y < y1; ++y) {
            std::uint8_t* row = pixels_.data() + (static_cast<std::size_t>(y) * width_ + x0) * 4;
            for (std::uint32_t x = x0; x < x1; ++x, row += 4)
                std::memcpy(row, px, 4);
        }
    }

    // A frame of the given thickness around the rectangle [x0, x1) x [y0, y1).
    void strokeRect(std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1,
        std::uint32_t thickness, Rgb color) noexcept {
        const std::uint32_t t = std::max<std::uint32_t>(thickness, 1);
        if (x1 <= x0 || y1 <= y0)
            return;
        fillRect(x0, y0, x1, std::min(y0 + t, y1), color);
        fillRect(x0, y1 > t ? std::max(y1 - t, y0) : y0, x1, y1, color);
        fillRect(x0, y0, std::min(x0 + t, x1), y1, color);
        fillRect(x1 > t ? std::max(x1 - t, x0) : x0, y0, x1, y1, color);
    }

    [[nodiscard]] int textWidth(const char* text, Face face) const noexcept {
        if (fonts_ == nullptr)
            return 0;
        return fonts_->of(face).TextWidth(text, std::max(face.px, kSmallestText));
    }

    // The longest prefix of text that is at most room pixels wide.
    [[nodiscard]] std::string fitted(const std::string& text, Face face, int room) const noexcept {
        if (text.empty() || room <= 0)
            return std::string();
        std::size_t fit = text.size();
        while (fit > 0 && textWidth(text.substr(0, fit).c_str(), face) > room)
            --fit;
        return text.substr(0, fit);
    }

    void text(int x, int y, const char* text, Face face, Rgb color, int shadow) noexcept {
        drawText(x, y, text, face, color, shadow);
    }

    void textRight(int right, int y, const char* text, Face face, Rgb color, int shadow) noexcept {
        drawText(right - textWidth(text, face), y, text, face, color, shadow);
    }

    // A white arrow with a dark outline, its tip at (x, y).
    void drawCursor(int x, int y, std::uint32_t size) noexcept {
        static constexpr float kShape[][2] = {
            {0, 0}, {0, 10}, {2.5f, 7.8f}, {4.5f, 12}, {6.3f, 11.2f}, {4.4f, 7}, {7.5f, 7}};
        const float scale = static_cast<float>(size) / 12.0f;
        const auto inside = [&](float px, float py) noexcept {
            bool in = false;
            for (std::size_t i = 0, j = std::size(kShape) - 1; i < std::size(kShape); j = i++) {
                const float xi = kShape[i][0] * scale;
                const float yi = kShape[i][1] * scale;
                const float xj = kShape[j][0] * scale;
                const float yj = kShape[j][1] * scale;
                if ((yi > py) != (yj > py) && px < (xj - xi) * (py - yi) / (yj - yi) + xi)
                    in = !in;
            }
            return in;
        };
        const int extent = static_cast<int>(std::ceil(12.0f * scale)) + 2;
        for (int dy = -1; dy <= extent; ++dy) {
            for (int dx = -1; dx <= extent; ++dx) {
                const float cx = static_cast<float>(dx) + 0.5f;
                const float cy = static_cast<float>(dy) + 0.5f;
                Rgb color{};
                if (inside(cx, cy)) {
                    color = Rgb{255, 255, 255};
                } else if (inside(cx - 1, cy) || inside(cx + 1, cy) || inside(cx, cy - 1) ||
                    inside(cx, cy + 1)) {
                    color = Rgb{10, 8, 16};
                } else {
                    continue;
                }
                const int px = x + dx;
                const int py = y + dy;
                if (px >= 0 && py >= 0)
                    fillRect(static_cast<std::uint32_t>(px), static_cast<std::uint32_t>(py),
                        static_cast<std::uint32_t>(px) + 1, static_cast<std::uint32_t>(py) + 1, color);
            }
        }
    }

private:
    void drawText(int x, int y, const char* text, Face face, Rgb color, int shadow) noexcept {
        if (fonts_ == nullptr || text == nullptr || text[0] == '\0')
            return;
        const GameFont& font = fonts_->of(face);
        const std::uint32_t px = std::max(face.px, kSmallestText);
        const std::size_t stride = static_cast<std::size_t>(width_) * 4;
        if (shadow > 0) {
            font.Draw(pixels_, width_, height_, stride, x + shadow, y + shadow, text, px,
                theme::kShadow.r, theme::kShadow.g, theme::kShadow.b);
        }
        font.Draw(pixels_, width_, height_, stride, x, y, text, px, color.r, color.g, color.b);
    }

    std::vector<std::uint8_t> pixels_;
    std::uint32_t width_{};
    std::uint32_t height_{};
    GameFonts* fonts_{};
    Palette palette_{kPalette};
};

void drawRow(Canvas& c, const Row& row, std::uint32_t y, std::uint32_t w, std::uint32_t pct) {
    const Measures m = measuresFor(pct);
    const std::uint32_t line = borderWidth(pct);
    const int shade = shadowOffset(pct);
    const int left = static_cast<int>(m.pad);
    const int right = static_cast<int>(w - m.pad);
    switch (row.kind) {
    case RowKind::Metric: {
        const Face face{row.isSmall ? m.smallFace : m.face, false};
        const Face valueFace{face.px, row.bold};
        const Rgb nameColor = row.isSmall ? c.palette().muted : c.palette().label;
        c.text(left, static_cast<int>(y), row.label.c_str(), face, nameColor, shade);
        // A value too long for its row is cut so it does not run over the name.
        const int room = right - left - c.textWidth(row.label.c_str(), face) - c.textWidth(" ", face);
        const std::string value = c.fitted(row.value, valueFace, room);
        c.textRight(right, static_cast<int>(y), value.c_str(), valueFace, row.color, shade);
        break;
    }
    case RowKind::Divider:
        c.fillRect(m.pad, y + m.dividerAt, w - m.pad, y + m.dividerAt + line, c.palette().divider);
        break;
    case RowKind::Bar: {
        const std::uint32_t x0 = m.pad;
        const std::uint32_t x1 = w - m.pad;
        const std::uint64_t whole = std::max<std::uint64_t>(row.whole, 1);
        const std::uint32_t atMark =
            x0 + static_cast<std::uint32_t>(std::min(row.mark, whole) * (x1 - x0) / whole);
        c.fillRect(x0, y, x1, y + m.graph, c.palette().graphBackground);
        if (row.over)
            c.fillRect(atMark, y, x1, y + m.graph, kOverBackground);
        const Face face{textPixels(9, pct), true};
        const auto spans = spansFor(row.pieces, whole, x0, x1);
        for (std::size_t i = 0; i < spans.size(); ++i) {
            const Piece& piece = row.pieces[i];
            const std::uint32_t at = spans[i].begin;
            const std::uint32_t end = spans[i].end;
            // A line of the background between two parts.
            const std::uint32_t partRight = end - at > 2 ? end - std::max<std::uint32_t>(line, 1) : end;
            c.fillRect(at, y, partRight, y + m.graph, piece.color);
            if (c.textWidth(piece.name, face) + 2 <= static_cast<int>(partRight - at))
                c.text(static_cast<int>(at) + 2, static_cast<int>(y), piece.name, face,
                    c.palette().background, 0);
            if (row.hasHover && row.hover == i)
                c.fillRect(at, y + m.graph - 2 * line, partRight, y + m.graph, c.palette().text);
        }
        if (row.mark > 0 && (row.over || row.mark < whole))
            c.fillRect(atMark, y, std::min(atMark + line, x1), y + m.graph, c.palette().text);
        // The bar's name sits in its right corner on a patch of the bar's
        // background, in the warning colour when the parts do not fit.
        std::uint64_t sum = 0;
        for (const Piece& piece : row.pieces)
            sum += piece.amount;
        const bool cut = sum > whole;
        const std::uint32_t patch =
            static_cast<std::uint32_t>(std::max(c.textWidth(row.barName, face), 0)) + 2 * line + 2;
        c.fillRect(std::max(x1 > patch ? x1 - patch : 0, x0), y, x1,
            y + std::min(face.px + 2 * line, m.graph), c.palette().graphBackground);
        c.textRight(static_cast<int>(x1) - 2, static_cast<int>(y), row.barName, face,
            cut ? theme::kCoral : c.palette().text, 0);
        break;
    }
    }
}

[[nodiscard]] std::uint32_t ten(std::uint8_t c) noexcept {
    return static_cast<std::uint32_t>(c) * 1023u / 255u;
}

[[nodiscard]] float linearLight(std::uint8_t value) noexcept {
    const float c = static_cast<float>(value) / 255.0f;
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

[[nodiscard]] std::uint16_t toHalf(float v) noexcept {
    v = std::clamp(v, 0.0f, 1.0f);
    if (v < 6.1e-5f)
        return static_cast<std::uint16_t>(std::lround(v / 5.96e-8f));
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(v);
    const std::int32_t exponent = static_cast<std::int32_t>((bits >> 23) & 0xFF) - 127 + 15;
    const std::uint32_t mantissa = (bits >> 13) & 0x3FF;
    return static_cast<std::uint16_t>((static_cast<std::uint32_t>(exponent) << 10) | mantissa);
}

[[nodiscard]] double graphRatio(std::uint64_t a, std::uint64_t b) noexcept {
    return b == 0 ? 0.0 : static_cast<double>(a) / static_cast<double>(b);
}

}  // namespace

struct PanelPainter::State {
    Canvas canvas;
    GameFonts fonts;
    std::array<std::vector<float>, kGraphCount> history;
    std::vector<Row> fpsRows;
    std::vector<Row> statRows;
    std::vector<Row> below;
    Row footer;
    PanelRect box{};
    std::vector<Row> shownBelow;
    std::vector<PanelSetting> settings;
    std::optional<std::size_t> selectedSetting;
    std::string gameVersion;
    std::string xscalVersion;
    bool made{};
    std::uint32_t pct{100};
    std::uint32_t drawnHeight{};
};

PanelPainter::PanelPainter() noexcept : state_(std::make_unique<State>()) {}

PanelPainter::~PanelPainter() = default;

void PanelPainter::SetVersions(std::string_view game, std::string_view xscal) noexcept {
    state_->gameVersion.assign(game);
    state_->xscalVersion.assign(xscal);
}

void PanelPainter::SetSettings(std::vector<PanelSetting> settings) noexcept {
    state_->settings = std::move(settings);
}

void PanelPainter::SetSelectedSetting(std::optional<std::size_t> index) noexcept {
    state_->selectedSetting = index;
}

void PanelPainter::AddSample(const PanelNumbers& n) noexcept {
    State& s = *state_;

    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    const std::uint64_t totalRam = GlobalMemoryStatusEx(&memory) ? memory.ullTotalPhys : 0;
    const float samples[kGraphCount] = {
        static_cast<float>((n.frameGenerationOn && n.outputFps >= 0.0 ? n.outputFps : n.fps) / 60.0),
        static_cast<float>(std::max(n.cpuPercent, 0.0) / 100.0),
        static_cast<float>(graphRatio(n.ramPrivateBytes, totalRam)),
        static_cast<float>(graphRatio(n.vramUsedBytes, n.vramBudgetBytes))};
    for (std::size_t i = 0; i < kGraphCount; ++i) {
        if (s.history[i].size() == kHistory)
            s.history[i].erase(s.history[i].begin());
        s.history[i].push_back(samples[i]);
    }

    std::vector<Row> groupFps;
    // With Frame Generation on, FPS shows what the game renders and, in
    // brackets, what reaches the screen.
    if (n.frameGenerationOn) {
        groupFps.push_back(n.outputFps >= 0.0
                ? metric("FPS", format("%.1f (%.1f)", n.fps, n.outputFps), s.canvas.palette().header, true)
                : metric("FPS", format("%.1f", n.fps), s.canvas.palette().header, true));
        groupFps.push_back(metric("FRAME GEN", "ON", s.canvas.palette().text, true));
    } else {
        groupFps.push_back(metric("FPS", format("%.1f", n.fps), s.canvas.palette().header, true));
    }
    groupFps.push_back(metric("FRAME", format("%.1f MS", n.frameAverageMs), s.canvas.palette().text));
    groupFps.push_back(metric("1% LOW", format("%.1f MS", n.frameLowMs), s.canvas.palette().muted));

    std::vector<Row> groupGpu;
    groupGpu.push_back(n.gpuSpanMs >= 0.0
            ? metric("GPU SPAN", format("%.1f MS", n.gpuSpanMs), s.canvas.palette().text)
            : metric("GPU SPAN", "N/A", s.canvas.palette().muted));

    std::vector<Row> groupMemory;
    groupMemory.push_back(
        metric("GAME RAM", format("%.1f GB", toGb(n.ramPrivateBytes)), s.canvas.palette().text));
    groupMemory.push_back(
        metric("WORKING SET", format("%.1f GB", toGb(n.ramWorkingSetBytes)), s.canvas.palette().muted));
    // Video memory near its budget shows in the warning colour.
    const bool vramHigh = n.vramBudgetBytes > 0 &&
        static_cast<double>(n.vramUsedBytes) > static_cast<double>(n.vramBudgetBytes) * 0.85;
    groupMemory.push_back(metric("VRAM",
        format("%.1f/%.1f GB", toGb(n.vramUsedBytes), toGb(n.vramBudgetBytes)),
        vramHigh ? theme::kCoral : s.canvas.palette().text));

    std::vector<Row> groupCpu;
    groupCpu.push_back(n.cpuPercent >= 0.0
            ? metric("CPU GAME", format("%.0f%%", n.cpuPercent), s.canvas.palette().text)
            : metric("CPU GAME", "N/A", s.canvas.palette().muted));
    groupCpu.push_back(n.systemCpuPercent >= 0.0
            ? metric("CPU PC", format("%.0f%%", n.systemCpuPercent), s.canvas.palette().text)
            : metric("CPU PC", "N/A", s.canvas.palette().muted));

    s.fpsRows = std::move(groupFps);
    s.statRows.clear();
    for (std::vector<Row>* group : {&groupGpu, &groupCpu, &groupMemory}) {
        if (!s.statRows.empty())
            s.statRows.push_back(dividerRow());
        for (Row& row : *group)
            s.statRows.push_back(std::move(row));
    }

    s.footer = metric(s.gameVersion, s.xscalVersion, s.canvas.palette().muted);
    s.footer.isSmall = true;

    s.below.clear();
    {
        const std::uint64_t cpuUs = static_cast<std::uint64_t>(std::llround(
            std::max(n.cpuWorkMs, 0.0) * 1e3));
        const std::uint64_t waitUs = static_cast<std::uint64_t>(std::llround(
            std::max(n.presentWaitMs, 0.0) * 1e3));
        if (cpuUs + waitUs > 0) {
            Row bar;
            bar.kind = RowKind::Bar;
            bar.barName = "FRAME";
            bar.unit = Unit::Micros;
            const std::vector<Piece> all = {
                Piece{"CPU", "CPU WORK", cpuUs, false, 0, theme::kCyan},
                Piece{"WAIT", "PRESENT WAIT", waitUs, false, 0, kWaitColor}};
            bar.pieces = largestFirst(all, kTimePieceLeast, "SMALL PARTS");
            if (n.refreshMs > 0.0) {
                const auto refreshUs = static_cast<std::uint64_t>(std::llround(n.refreshMs * 1e3));
                bar.mark = refreshUs;
                bar.whole = refreshUs * 3 / 2;
                bar.over = true;
            } else {
                bar.whole = cpuUs + waitUs;
            }
            s.below.push_back(std::move(bar));
        }
    }
    if (n.vramUsedBytes > 0 || n.vramBudgetBytes > 0) {
        Row bar;
        bar.kind = RowKind::Bar;
        bar.barName = "VRAM";
        bar.unit = Unit::Bytes;
        if (n.resourcesCounted) {
            const ResourceTotals& r = n.resources;
            const auto kind = [&](ResourceKind k) {
                return std::size_t{static_cast<std::uint8_t>(k)};
            };
            std::vector<Piece> all = {
                Piece{"TXC", "TEXTURES", r.bytes[kind(ResourceKind::Texture)], true,
                    r.count[kind(ResourceKind::Texture)], Rgb{70, 160, 255}},
                Piece{"RT", "RENDER TARGETS", r.bytes[kind(ResourceKind::RenderTarget)], true,
                    r.count[kind(ResourceKind::RenderTarget)], theme::kPink},
                Piece{"DS", "DEPTH TARGETS", r.bytes[kind(ResourceKind::Depth)], true,
                    r.count[kind(ResourceKind::Depth)], Rgb{200, 120, 255}},
                Piece{"BUF", "BUFFERS", r.bytes[kind(ResourceKind::Buffer)], true,
                    r.count[kind(ResourceKind::Buffer)], theme::kAmber},
                Piece{"SWP", "SWAP CHAIN", n.backBufferBytes, false, 0, Rgb{170, 155, 255}}};
            std::uint64_t sum = 0;
            for (const Piece& piece : all)
                sum += piece.amount;
            all.push_back(Piece{kOtherTag, kOtherName,
                n.vramUsedBytes > sum ? n.vramUsedBytes - sum : 0, false, 0, s.canvas.palette().muted});
            bar.pieces = largestFirst(all, kVramPieceLeast, kOtherName);
        } else {
            bar.pieces.push_back(
                Piece{"USED", "VRAM IN USE", n.vramUsedBytes, false, 0, theme::kCyan});
        }
        std::uint64_t sum = 0;
        for (const Piece& piece : bar.pieces)
            sum += piece.amount;
        bar.whole = std::max({sum, n.vramBudgetBytes, n.vramUsedBytes});
        bar.mark = n.vramBudgetBytes;
        s.below.push_back(std::move(bar));
    }
    s.shownBelow = s.below;
    s.made = true;
}

bool PanelPainter::Paint(
    std::uint32_t outputWidth, std::uint32_t outputHeight, std::optional<PanelPoint> cursor) noexcept {
    State& s = *state_;
    if (!s.made || outputWidth == 0 || outputHeight == 0)
        return false;
    s.fonts.loadIfMissing();
    s.canvas.setFonts(&s.fonts);

    const std::uint32_t pct = uiScale(outputHeight);
    const Measures m = measuresFor(pct);
    const BoxSize box = boxSizeFor(pct);
    if (!s.canvas.resize(box.width, box.height))
        return false;

    const Row* footer = s.gameVersion.empty() ? nullptr : &s.footer;
    // The option rows follow the frame numbers in the first section.
    std::vector<Row> frameRows = s.fpsRows;
    if (!s.settings.empty()) {
        frameRows.push_back(dividerRow());
        const std::string* group = nullptr;
        for (std::size_t i = 0; i < s.settings.size(); ++i) {
            const PanelSetting& setting = s.settings[i];
            if (group == nullptr || *group != setting.group) {
                group = &setting.group;
                Row heading = metric(setting.group, "", s.canvas.palette().muted);
                heading.isSmall = true;
                frameRows.push_back(std::move(heading));
            }
            Row row = metric(setting.label, setting.value, s.canvas.palette().text);
            row.setting = static_cast<std::ptrdiff_t>(i);
            frameRows.push_back(std::move(row));
        }
    }
    // The bars are hit-tested in the layout the cursor sees, which includes the
    // description row of the part already hovered.
    BarHit hit{};
    const bool hasHit = cursor &&
        findBarHit(placesFor(Layout{frameRows, s.statRows, s.shownBelow, footer}, pct),
            s.shownBelow, pct, *cursor, hit);
    s.shownBelow = withHover(s.below, hasHit ? &hit : nullptr);

    Canvas& c = s.canvas;
    const Places places = placesFor(Layout{frameRows, s.statRows, s.shownBelow, footer}, pct);
    const std::uint32_t height = std::min(places.height, box.height);
    const std::uint32_t line = borderWidth(pct);
    const std::uint32_t w = box.width;

    c.clear(c.palette().background);
    c.strokeRect(0, 0, w, height, line, c.palette().border);
    s.box = PanelRect{0, 0, w, height};
    // A line in the middle of the space between two groups.
    for (std::size_t i = 1; i < kSectionCount; ++i) {
        const std::uint32_t at = (places.sections[i - 1].bottom + places.sections[i].top) / 2;
        c.fillRect(m.pad, at, w - m.pad, at + line, c.palette().divider);
    }

    for (std::size_t i = 0; i < frameRows.size(); ++i) {
        const Row& row = frameRows[i];
        const std::uint32_t top = places.fpsRows[i];
        if (row.setting >= 0 && s.selectedSetting &&
            static_cast<std::size_t>(row.setting) == *s.selectedSetting)
            c.fillRect(line, top, w - line, top + m.step, c.palette().graphBackground);
        drawRow(c, row, top, w, pct);
    }
    for (std::size_t i = 0; i < s.statRows.size(); ++i)
        drawRow(c, s.statRows[i], places.statRows[i], w, pct);

    const std::uint32_t x0 = m.pad;
    const std::uint32_t x1 = w - m.pad;
    const std::uint32_t across = x1 - x0;
    const Face graphFace{textPixels(9, pct), true};
    for (std::size_t i = 0; i < kGraphCount; ++i) {
        const std::uint32_t top = places.graphs[i];
        c.fillRect(x0, top, x1, top + m.graph, c.palette().graphBackground);
        const std::vector<float>& samples = s.history[i];
        for (std::uint32_t dx = 0; dx < across; ++dx) {
            // The newest sample is on the right; the whole history spans the
            // graph whatever its width.
            const std::size_t back = static_cast<std::size_t>(across - 1 - dx) * kHistory / across;
            if (samples.size() < 1 + back)
                continue;
            const float value = samples[samples.size() - 1 - back];
            const auto high = static_cast<std::uint32_t>(
                std::lround(std::clamp(value, 0.0f, 1.0f) * static_cast<float>(m.graph)));
            c.fillRect(x0 + dx, top + m.graph - high, x0 + dx + 1, top + m.graph,
                kGraphColors[i]);
        }
        // The name sits in the corner on a patch of the graph's background
        // because the columns under it are bright.
        const std::uint32_t patch =
            static_cast<std::uint32_t>(std::max(c.textWidth(kGraphNames[i], graphFace), 0)) +
            2 * line + 2;
        c.fillRect(x0, top, std::min(x0 + patch, x1),
            top + std::min(graphFace.px + 2 * line, m.graph), c.palette().graphBackground);
        c.text(static_cast<int>(x0) + 2, static_cast<int>(top), kGraphNames[i], graphFace,
            c.palette().header, 0);
    }
    for (std::size_t i = 0; i < s.shownBelow.size(); ++i)
        drawRow(c, s.shownBelow[i], places.below[i], w, pct);
    if (footer != nullptr) {
        c.fillRect(m.pad, places.footer - m.divider + m.dividerAt, w - m.pad,
            places.footer - m.divider + m.dividerAt + line, c.palette().divider);
        drawRow(c, *footer, places.footer, w, pct);
    }

    if (cursor)
        c.drawCursor(static_cast<int>(cursor->x), static_cast<int>(cursor->y), scaled(12, pct));

    s.pct = pct;
    s.drawnHeight = height;
    return true;
}

PanelRect PanelPainter::Box() const noexcept {
    return state_->box;
}

std::uint32_t PanelPainter::Width() const noexcept {
    return state_->canvas.width();
}

std::uint32_t PanelPainter::Height() const noexcept {
    return state_->canvas.height();
}

std::uint32_t PanelPainter::DrawnHeight() const noexcept {
    return state_->drawnHeight;
}

bool PanelPainter::Pack(
    DXGI_FORMAT format, std::span<std::uint8_t> out, std::size_t pitch) const noexcept {
    State& s = *state_;
    const std::uint32_t each = PackedPixelBytes(format);
    const std::size_t w = s.canvas.width();
    const std::size_t h = s.drawnHeight;
    if (each == 0 || h == 0 || pitch < w * each || out.size() < pitch * (h - 1) + w * each)
        return false;

    std::array<std::uint16_t, 256> halves{};
    if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        for (std::size_t i = 0; i < halves.size(); ++i)
            halves[i] = toHalf(linearLight(static_cast<std::uint8_t>(i)));
    }
    const std::uint8_t* source = s.canvas.pixels();
    for (std::size_t y = 0; y < h; ++y) {
        const std::uint8_t* from = source + y * w * 4;
        std::uint8_t* to = out.data() + y * pitch;
        for (std::size_t x = 0; x < w; ++x, from += 4, to += each) {
            const std::uint8_t b = from[0];
            const std::uint8_t g = from[1];
            const std::uint8_t r = from[2];
            switch (format) {
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                to[0] = b;
                to[1] = g;
                to[2] = r;
                to[3] = 0xFF;
                break;
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                to[0] = r;
                to[1] = g;
                to[2] = b;
                to[3] = 0xFF;
                break;
            case DXGI_FORMAT_R10G10B10A2_UNORM: {
                const std::uint32_t word = ten(r) | ten(g) << 10 | ten(b) << 20 | 3u << 30;
                std::memcpy(to, &word, 4);
                break;
            }
            default: {
                const std::uint16_t values[4] = {halves[r], halves[g], halves[b], 0x3C00};
                std::memcpy(to, values, 8);
                break;
            }
            }
        }
    }
    return true;
}

PanelPoint PanelPainter::Place(
    std::uint32_t outputWidth, std::uint32_t outputHeight, bool right) const noexcept {
    const State& s = *state_;
    const std::uint32_t pct = uiScale(outputHeight);
    const std::uint32_t margin = scaled(10, layoutScale(pct));
    const std::uint32_t w = s.canvas.width() != 0 ? s.canvas.width() : boxSizeFor(pct).width;
    const std::uint32_t h = s.drawnHeight;
    const std::uint32_t room = outputWidth > w ? outputWidth - w : 0;
    const std::uint32_t x = right ? (room > margin ? room - margin : 0) : std::min(margin, room);
    const std::uint32_t y = std::min(margin, outputHeight > h ? outputHeight - h : 0);
    return PanelPoint{x, y};
}

std::uint32_t PackedPixelBytes(DXGI_FORMAT format) noexcept {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return 8;
    default:
        return 0;
    }
}

}  // namespace sf::modules
