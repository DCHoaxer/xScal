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
#include <string_view>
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
// Readings near their limit.
constexpr Rgb kCoral{240, 112, 112};
constexpr Rgb kMuted{164, 158, 138};
constexpr Rgb kShadow{4, 4, 3};
}  // namespace theme

// The game's menu text colours (GlobalFunc.COLOR_TEXT_HEADER and
// COLOR_TEXT_BODY) and shades of them.
constexpr Rgb kGameHeader{0xF5, 0xCB, 0x5B};
constexpr Rgb kGameBody{0xFF, 0xFF, 0xCB};
// Panel text: a warm white, less yellow than the game's body colour, which reads as yellow-green
// on the near-black panel; labels and dimmed text are shades of it.
constexpr Rgb kPanelText{0xF4, 0xF0, 0xDE};

struct Palette final {
    Rgb header;
    Rgb text;
    Rgb label;
    Rgb muted;
    Rgb divider;
    Rgb graphBackground;
    Rgb background;
    Rgb border;
    // Fill of the marked row and of the open tab.
    Rgb selection;
    // The half-height line across each graph.
    Rgb grid;
};

[[nodiscard]] constexpr Rgb dimmed(Rgb color, unsigned int percent) noexcept {
    return Rgb{static_cast<std::uint8_t>(color.r * percent / 100),
        static_cast<std::uint8_t>(color.g * percent / 100),
        static_cast<std::uint8_t>(color.b * percent / 100)};
}

// Rows that cannot be used, such as a mod whose file is not in Data.
constexpr Rgb kGreyedOut = dimmed(kPanelText, 38);

constexpr Palette kPalette{kGameHeader, kPanelText, dimmed(kPanelText, 84), dimmed(kPanelText, 64),
    dimmed(kGameHeader, 22), Rgb{0x1B, 0x1A, 0x16}, Rgb{0x10, 0x10, 0x0E},
    // The border uses the game's menu body text colour.
    kGameBody, dimmed(kGameHeader, 20), Rgb{0x26, 0x24, 0x1E}};


constexpr std::size_t kGraphCount = 4;
// The graphs sit in a grid of this many columns.
constexpr std::size_t kGraphColumns = 2;
constexpr std::size_t kHistory = 240;
// Muted tones that sit next to the game's gold and cream: FPS in the header
// gold, then teal, rose and blue.
constexpr Rgb kGraphTeal{120, 196, 170};
constexpr Rgb kGraphRose{214, 126, 150};
constexpr Rgb kGraphBlue{110, 168, 214};
constexpr Rgb kGraphColors[kGraphCount] = {kGameHeader, kGraphTeal, kGraphRose, kGraphBlue};
// constexpr const char* kGraphNames[kGraphCount] = {"FPS/60", "CPU", "RAM/PC", "VRAM"};
constexpr const char* kGraphNames[kGraphCount] = {"FPS", "CPU", "RAM", "VRAM"};
// The FPS graph's top is the largest sample rounded up to this step, at least
// kFpsGraphLeast.
constexpr float kFpsGraphStep = 30.0f;
constexpr float kFpsGraphLeast = 60.0f;
// Legend entries of a bar per line.
constexpr std::size_t kLegendColumns = 3;
// Tab names, in the order of PanelPage.
constexpr std::array<const char*, kPanelPageCount> kPageNames{"XSCAL", "PLUGINS", "HUD MODS", "BA2 MODS"};

// Parts of the VRAM bar under this many bytes are joined into the "other" part.
constexpr std::uint64_t kVramPieceLeast = 100ull << 20;

constexpr std::uint32_t kPanelWidth = 264;
// Most rows the panel can hold: normal rows, small rows, dividers.
constexpr std::uint32_t kMostRows = 21;
// Option rows and their group headings in the frame section.
constexpr std::uint32_t kMostSettingRows = 40;
constexpr std::uint32_t kMostSmallRows = 7;
constexpr std::uint32_t kMostDividers = 7;
// Rows of a Plugins, HUD Mods or BA2 Mods list shown at once; longer lists scroll.
constexpr std::uint32_t kMostListRows = 20;
// constexpr std::uint32_t kBarCount = 2;
constexpr std::uint32_t kBarCount = 1;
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
    // The FPS row with the large number.
    std::uint32_t hero;
    // A graph: its name line, then its area.
    std::uint32_t graphHead;
    std::uint32_t graphArea;
    // A bar: its strip and the space under it before the legend.
    std::uint32_t barThick;
    std::uint32_t barGap;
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
        scaled(4, lp),
        scaled(34, lp),
        scaled(13, lp),
        scaled(26, lp),
        scaled(7, lp),
        scaled(5, lp)};
}

// Rows of a bar's legend.
[[nodiscard]] std::uint32_t legendLines(std::size_t pieces) noexcept {
    return static_cast<std::uint32_t>((pieces + kLegendColumns - 1) / kLegendColumns);
}

// A bar row: name line, strip, legend and the gap to the next row.
[[nodiscard]] std::uint32_t barStep(const Measures& m, std::size_t pieces) noexcept {
    return m.smallStep + m.barThick + m.barGap + legendLines(pieces) * m.smallStep + m.graphGap;
}

// The graph grid: rows of name line and area.
[[nodiscard]] std::uint32_t graphsHeight(const Measures& m) noexcept {
    const std::uint32_t rows = static_cast<std::uint32_t>((kGraphCount + kGraphColumns - 1) / kGraphColumns);
    return rows * (m.graphHead + m.graphArea + m.graphGap) - m.graphGap;
}

// The panel's two groups (frame rate with CPU/GPU/memory, graphs and bars) are
// separated by a wider space with a line in it.
constexpr std::uint32_t kSectionCount = 2;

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
    const std::uint32_t graphs = m.divider + graphsHeight(m);
    // Six parts at most: five named and the OTH part.
    const std::uint32_t bars = m.graphGap + kBarCount * barStep(m, 6);
    return BoxSize{
        m.width,
        m.top + m.bottom + (kSectionCount - 1) * sectionGap(pct) + m.hero +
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

enum class RowKind : std::uint8_t { Metric, Divider, Bar, Tabs, Keys };

struct Row final {
    Row();
    Row(const Row&);
    Row(Row&&) noexcept;
    Row& operator=(const Row&);
    Row& operator=(Row&&) noexcept;
    ~Row();

    RowKind kind{RowKind::Metric};
    // Metric
    std::string label;
    std::string value;
    Rgb color{};
    // A second reading drawn right of value in its own colour, such as the
    // PC's part of "GAME%/PC%"; empty for one reading.
    std::string secondValue;
    Rgb secondColor{};
    bool bold{};
    bool isSmall{};
    // Colour of the label in place of the default (label, or muted for small rows), such as
    // the error colour.
    std::optional<Rgb> labelColor;
    // The FPS row: value large on the left, label and secondValue small after
    // it, note on the right.
    bool hero{};
    std::string note;
    // Plugin rows: a box left of the name, filled when checked.
    bool hasCheck{};
    bool checked{};
    // Tabs: the tab row has the keyboard focus.
    bool marked{};
    // Tabs: index of the open page in kPageNames.
    std::size_t tab{};
    // Keys: up to two (key, action) pairs, one per half of the row; a null key ends the list.
    // Only string literals belong here.
    std::array<std::pair<const char*, const char*>, 2> keys{};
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

// Not inlined: Paint and AddSample make, move and drop dozens of rows, and an inlined copy of
// these at each place was most of their size.
[[gnu::noinline]] Row::Row() = default;
[[gnu::noinline]] Row::Row(const Row&) = default;
[[gnu::noinline]] Row::Row(Row&&) noexcept = default;
[[gnu::noinline]] Row& Row::operator=(const Row&) = default;
[[gnu::noinline]] Row& Row::operator=(Row&&) noexcept = default;
[[gnu::noinline]] Row::~Row() = default;

__attribute__((format(printf, 1, 2))) std::string format(const char* fmt, ...) noexcept {
    char buffer[96];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    return std::string(buffer);
}

[[nodiscard, gnu::noinline]] Row metric(std::string_view label, std::string_view value, Rgb color,
    bool bold = false) {
    Row row;
    row.label = label;
    row.value = value;
    row.color = color;
    row.bold = bold;
    return row;
}

// A row with two readings: first in color, then second in secondColor.
[[nodiscard]] Row pairMetric(std::string_view label, std::string_view first, Rgb color,
    std::string_view second, Rgb secondColor, bool bold = false) {
    Row row = metric(label, first, color, bold);
    row.secondValue = second;
    row.secondColor = secondColor;
    return row;
}

// A line of the controls list: the key in bold in the header colour, its action muted after it,
// in small text; a second pair starts at the middle of the row.
[[nodiscard, gnu::noinline]] Row keysRow(
    const char* key, const char* action, const char* secondKey = nullptr, const char* secondAction = nullptr) {
    Row row;
    row.kind = RowKind::Keys;
    row.keys[0] = {key, action};
    if (secondKey != nullptr)
        row.keys[1] = {secondKey, secondAction};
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
    const auto before = [](const Piece& a, const Piece& b) {
        if (a.amount != b.amount)
            return a.amount > b.amount;
        return std::strcmp(a.name, b.name) < 0;
    };
    for (const Piece& piece : all) {
        if (std::strcmp(piece.name, kOtherTag) != 0 && piece.amount >= least) {
            // After every equal part, which keeps the order a stable sort would give.
            out.insert(std::upper_bound(out.begin(), out.end(), piece, before), piece);
            continue;
        }
        smallAmount += piece.amount;
        if (piece.hasCount) {
            anyCount = true;
            smallCount += piece.count;
        }
    }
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
    Row row = metric(piece.full, value, piece.color, true);
    row.isSmall = true;
    return row;
}

[[nodiscard]] std::uint32_t rowStep(const Measures& m, const Row& row) noexcept {
    switch (row.kind) {
    case RowKind::Metric:
        return row.hero ? m.hero : (row.isSmall ? m.smallStep : m.step);
    case RowKind::Tabs:
        return m.step;
    case RowKind::Keys:
        return m.smallStep;
    case RowKind::Divider:
        return m.divider;
    case RowKind::Bar:
        // return m.graph + m.graphGap;
        return barStep(m, row.pieces.size());
    }
    return m.step;
}

struct Section final {
    std::uint32_t top{};
    std::uint32_t bottom{};
};

struct Places final {
    std::vector<std::uint32_t> fpsRows;
    std::vector<std::uint32_t> graphs;
    std::vector<std::uint32_t> below;
    std::uint32_t footer{};
    std::array<Section, kSectionCount> sections{};
    std::uint32_t height{};
};

struct Layout final {
    const std::vector<Row>& fpsRows;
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
    // Graphs of one grid row share a top.
    for (std::size_t i = 0; i < kGraphCount; ++i)
        places.graphs.push_back(
            y + static_cast<std::uint32_t>(i / kGraphColumns) * (m.graphHead + m.graphArea + m.graphGap));
    y += graphsHeight(m);
    if (!layout.below.empty())
        y += m.graphGap + m.graphGap;
    rowsOf(layout.below, places.below);
    if (layout.footer != nullptr) {
        y += m.divider;
        places.footer = y;
        y += rowStep(m, *layout.footer);
    }
    places.sections[1].bottom = y;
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
        const std::uint32_t top = places.below[i] + m.smallStep;
        if (cursor.y >= top && cursor.y < top + m.barThick) {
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
        const GameFontLibrary library = ReadGameFontLibrary();
        const bool regularLoaded = regular.LoadFromSwf(library.swf, library.regularName.c_str());
        const bool boldLoaded = bold.LoadFromSwf(library.swf, library.boldName.c_str());
        if (!regularLoaded || !boldLoaded) {
            DiagnosticLogFormat(
                "xScal perf panel: game font not loaded (library %zu bytes, regular \"%s\" %d, bold \"%s\" %d)",
                library.swf.size(), library.regularName.c_str(), regularLoaded ? 1 : 0,
                library.boldName.c_str(), boldLoaded ? 1 : 0);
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

    // Mixes color into the rectangle; alpha 0 leaves it, 255 covers it.
    void blendRect(std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1, Rgb color,
        std::uint32_t alpha) noexcept {
        x0 = std::min(x0, width_);
        x1 = std::min(x1, width_);
        y0 = std::min(y0, height_);
        y1 = std::min(y1, height_);
        alpha = std::min<std::uint32_t>(alpha, 255);
        if (x0 >= x1 || y0 >= y1 || alpha == 0)
            return;
        const auto mix = [alpha](std::uint8_t under, std::uint8_t over) noexcept {
            return static_cast<std::uint8_t>((under * (255 - alpha) + over * alpha + 127) / 255);
        };
        for (std::uint32_t y = y0; y < y1; ++y) {
            std::uint8_t* row = pixels_.data() + (static_cast<std::size_t>(y) * width_ + x0) * 4;
            for (std::uint32_t x = x0; x < x1; ++x, row += 4) {
                row[0] = mix(row[0], color.b);
                row[1] = mix(row[1], color.g);
                row[2] = mix(row[2], color.r);
            }
        }
    }

    // Top of the line box to the baseline, in pixels.
    [[nodiscard]] int ascent(Face face) const noexcept {
        if (fonts_ == nullptr)
            return static_cast<int>(face.px);
        return fonts_->of(face).Ascent(std::max(face.px, kSmallestText));
    }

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
    // No shadow on the panel's own dark background: it only darkens the soft edges of the
    // letters. The FPS overlay strip keeps its shadow.
    const int shade = 0;
    const int left = static_cast<int>(m.pad);
    const int right = static_cast<int>(w - m.pad);
    switch (row.kind) {
    case RowKind::Metric: {
        if (row.hero) {
            // The large number, then its label and second reading small on
            // the same baseline; the note on the right.
            const Face big{textPixels(26, pct), true};
            const Face tiny{m.smallFace, false};
            const Face note{m.face, true};
            const int baseline = static_cast<int>(y) + c.ascent(big);
            int x = left;
            c.text(x, static_cast<int>(y), row.value.c_str(), big, row.color, shade);
            x += c.textWidth(row.value.c_str(), big) + c.textWidth(" ", tiny);
            c.text(x, baseline - c.ascent(tiny), row.label.c_str(), tiny, c.palette().muted, shade);
            x += c.textWidth(row.label.c_str(), tiny) + c.textWidth("  ", tiny);
            if (!row.secondValue.empty())
                c.text(x, baseline - c.ascent(note), row.secondValue.c_str(), note, row.secondColor,
                    shade);
            if (!row.note.empty()) {
                c.textRight(right, baseline - c.ascent(note), row.note.c_str(), note,
                    c.palette().text, shade);
                c.textRight(right - c.textWidth(row.note.c_str(), note) - c.textWidth(" ", tiny),
                    baseline - c.ascent(tiny), "FRAME", tiny, c.palette().muted, shade);
            }
            break;
        }
        const Face face{row.isSmall ? m.smallFace : m.face, false};
        const Face valueFace{face.px, row.bold};
        const Rgb nameColor = row.labelColor ? *row.labelColor : row.isSmall ? c.palette().muted : c.palette().label;
        int nameLeft = left;
        if (row.hasCheck) {
            // A square about the height of a capital letter, filled when checked.
            const std::uint32_t side = std::max<std::uint32_t>(face.px * 3 / 5, 4);
            const std::uint32_t boxTop = y + (face.px > side ? (face.px - side) / 2 : 0) + line;
            const std::uint32_t boxLeft = m.pad;
            c.strokeRect(boxLeft, boxTop, boxLeft + side, boxTop + side, line,
                row.checked ? c.palette().header : c.palette().muted);
            if (row.checked && side > 4 * line)
                c.fillRect(boxLeft + 2 * line, boxTop + 2 * line, boxLeft + side - 2 * line,
                    boxTop + side - 2 * line, c.palette().header);
            nameLeft = left + static_cast<int>(side) + c.textWidth(" ", face) * 2;
        }
        c.text(nameLeft, static_cast<int>(y), row.label.c_str(), face,
            row.hasCheck && row.checked ? c.palette().text : nameColor, shade);
        // A value too long for its row is cut so it does not run over the name.
        const int secondWidth = c.textWidth(row.secondValue.c_str(), valueFace);
        const int room = right - nameLeft - c.textWidth(row.label.c_str(), face) -
            c.textWidth(" ", face) - secondWidth;
        const std::string value = c.fitted(row.value, valueFace, room);
        if (!row.secondValue.empty())
            c.textRight(right, static_cast<int>(y), row.secondValue.c_str(), valueFace,
                row.secondColor, shade);
        c.textRight(right - secondWidth, static_cast<int>(y), value.c_str(), valueFace, row.color,
            shade);
        break;
    }
    case RowKind::Keys: {
        const Face keyFace{m.smallFace, true};
        const Face actionFace{m.smallFace, false};
        const int half = (right - left) / 2;
        const int gap = c.textWidth("  ", actionFace);
        for (std::size_t i = 0; i < row.keys.size() && row.keys[i].first != nullptr; ++i) {
            const int x = left + static_cast<int>(i) * half;
            const auto& [key, action] = row.keys[i];
            c.text(x, static_cast<int>(y), key, keyFace, c.palette().header, shade);
            c.text(x + c.textWidth(key, keyFace) + gap, static_cast<int>(y), action, actionFace,
                c.palette().muted, shade);
        }
        break;
    }
    case RowKind::Tabs: {
        // Equal cells. The open tab has its name in the header colour and a
        // line under it; with the keyboard on the tab row the open cell is
        // filled too.
        const Face face{m.face, true};
        const std::uint32_t across = static_cast<std::uint32_t>(right - left);
        const std::uint32_t cellTop = y > m.top / 2 ? y - m.top / 2 : y;
        const std::uint32_t cellBottom = y + m.step;
        for (std::size_t i = 0; i < kPageNames.size(); ++i) {
            const bool open = i == row.tab;
            const std::uint32_t x0 =
                m.pad + static_cast<std::uint32_t>(i * across / kPageNames.size());
            const std::uint32_t x1 =
                m.pad + static_cast<std::uint32_t>((i + 1) * across / kPageNames.size());
            if (open && row.marked)
                c.fillRect(x0, cellTop, x1, cellBottom, c.palette().selection);
            if (open)
                c.fillRect(x0, cellBottom - 2 * line, x1, cellBottom, c.palette().header);
            const char* name = kPageNames[i];
            const Rgb color = !open ? c.palette().muted
                              : row.marked ? c.palette().text
                                           : c.palette().header;
            const int x = static_cast<int>(x0 + x1) / 2 - c.textWidth(name, face) / 2;
            c.text(x, static_cast<int>(y), name, face, color, shade);
        }
        break;
    }
    case RowKind::Divider:
        c.fillRect(m.pad, y + m.dividerAt, w - m.pad, y + m.dividerAt + line, c.palette().divider);
        break;
    case RowKind::Bar: {
        // Name and total on a small line, the parts as a thin strip with the
        // budget marked across it, and a legend of the parts under it.
        const std::uint32_t x0 = m.pad;
        const std::uint32_t x1 = w - m.pad;
        const Face tiny{m.smallFace, false};
        const Face tinyBold{m.smallFace, true};
        const std::uint64_t whole = std::max<std::uint64_t>(row.whole, 1);
        std::uint64_t sum = 0;
        for (const Piece& piece : row.pieces)
            sum += piece.amount;
        const bool cut = row.mark > 0 && sum > row.mark;
        c.text(left, static_cast<int>(y), row.barName, tiny, c.palette().muted, shade);
        const std::string total = row.unit == Unit::Bytes
            ? (row.mark > 0 ? format("%.1f / %.1f GB", toGb(sum), toGb(row.mark))
                            : format("%.1f GB", toGb(sum)))
            : format("%.1f MS", static_cast<double>(sum) / 1e3);
        c.textRight(right, static_cast<int>(y), total.c_str(), tinyBold,
            cut ? theme::kCoral : c.palette().text, shade);

        const std::uint32_t top = y + m.smallStep;
        const std::uint32_t bottom = top + m.barThick;
        c.fillRect(x0, top, x1, bottom, c.palette().grid);
        const auto spans = spansFor(row.pieces, whole, x0, x1);
        for (std::size_t i = 0; i < spans.size(); ++i) {
            // A gap of the panel's background between two parts.
            const std::uint32_t at = spans[i].begin;
            const std::uint32_t end = spans[i].end;
            const std::uint32_t partRight = end - at > 2 ? end - line : end;
            c.fillRect(at, top, partRight, bottom, row.pieces[i].color);
            if (row.hasHover && row.hover == i)
                c.fillRect(at, bottom + line, partRight, bottom + 3 * line, c.palette().text);
        }
        if (row.mark > 0 && row.mark < whole) {
            const std::uint32_t atMark =
                x0 + static_cast<std::uint32_t>(row.mark * (x1 - x0) / whole);
            c.fillRect(atMark, top > 2 * line ? top - 2 * line : top, std::min(atMark + line, x1),
                bottom + 2 * line, c.palette().text);
        }

        // The legend: a swatch, the part's tag and its size, in columns.
        const std::uint32_t cell = (x1 - x0) / static_cast<std::uint32_t>(kLegendColumns);
        const std::uint32_t swatch = std::max<std::uint32_t>(m.smallFace * 3 / 5, 3);
        const std::uint32_t legendTop = bottom + m.barGap;
        for (std::size_t i = 0; i < row.pieces.size(); ++i) {
            const Piece& piece = row.pieces[i];
            const std::uint32_t cx = x0 + static_cast<std::uint32_t>(i % kLegendColumns) * cell;
            const std::uint32_t cy =
                legendTop + static_cast<std::uint32_t>(i / kLegendColumns) * m.smallStep;
            const std::uint32_t swatchTop = cy + (m.smallFace > swatch ? (m.smallFace - swatch) / 2 : 0) + line;
            c.fillRect(cx, swatchTop, cx + swatch, swatchTop + swatch, piece.color);
            const int tagX = static_cast<int>(cx + swatch) + c.textWidth(" ", tiny);
            c.text(tagX, static_cast<int>(cy), piece.name, tiny, c.palette().label, shade);
            const std::string amount = row.unit == Unit::Bytes
                ? format("%.1f", toGb(piece.amount))
                : format("%.1f", static_cast<double>(piece.amount) / 1e3);
            c.text(tagX + c.textWidth(piece.name, tiny) + c.textWidth(" ", tiny),
                static_cast<int>(cy), amount.c_str(), tinyBold, c.palette().text, shade);
        }
        break;
    }
    }
}

// The marked row: a fill across the panel and a bar in the header colour at
// its left edge.
void drawMark(Canvas& c, std::uint32_t top, std::uint32_t w, std::uint32_t pct) noexcept {
    const Measures m = measuresFor(pct);
    const std::uint32_t line = borderWidth(pct);
    c.fillRect(line, top, w - line, top + m.step, c.palette().selection);
    c.fillRect(line, top, line + 3 * line, top + m.step, c.palette().header);
}

// The rows at their tops, with the mark behind the row whose setting is selected. Both pages and
// the rows under the graphs draw through here.
[[gnu::noinline]] void drawRows(Canvas& c, const std::vector<Row>& rows, const std::vector<std::uint32_t>& tops,
    std::optional<std::size_t> selected, std::uint32_t w, std::uint32_t pct) {
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Row& row = rows[i];
        if (row.setting >= 0 && selected && static_cast<std::size_t>(row.setting) == *selected)
            drawMark(c, tops[i], w, pct);
        drawRow(c, row, tops[i], w, pct);
    }
}

// The line above the footer, then the footer.
[[gnu::noinline]] void drawFooter(
    Canvas& c, const Row& footer, std::uint32_t top, std::uint32_t w, std::uint32_t pct, std::uint32_t line) {
    const Measures m = measuresFor(pct);
    const std::uint32_t at = top - m.divider + m.dividerAt;
    c.fillRect(m.pad, at, w - m.pad, at + line, c.palette().divider);
    drawRow(c, footer, top, w, pct);
}

// The background and the border of a panel height pixels high.
[[gnu::noinline]] void drawFrame(Canvas& c, std::uint32_t w, std::uint32_t height, std::uint32_t line) {
    c.clear(c.palette().background);
    c.strokeRect(0, 0, w, height, line, c.palette().border);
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

// The page names across the first row: the first at the left edge, the last at
// the right edge and the middle one centred. The open page is drawn in the
// header colour and the others muted.
[[nodiscard]] Row tabsRow(PanelPage page) {
    Row row;
    row.kind = RowKind::Tabs;
    row.tab = static_cast<std::size_t>(page);
    return row;
}

// One reading of the overlay strip. widest is the longest text value can
// take, so the strip keeps its width and the readings do not move.
struct StripItem final {
    const char* label{""};
    std::string value;
    const char* widest{""};
    Rgb color{};
};

[[nodiscard]] Row pluginRow(const PanelPlugin& plugin, const Palette& palette) {
    if (plugin.missing) {
        Row row = metric(plugin.name, "NOT IN DATA", kGreyedOut);
        row.labelColor = kGreyedOut;
        row.hasCheck = true;
        row.checked = false;
        return row;
    }
    Row row = plugin.enabled ? metric(plugin.name, "ON", palette.header, true)
                             : metric(plugin.name, "OFF", palette.muted);
    row.hasCheck = true;
    row.checked = plugin.enabled;
    return row;
}

struct PanelPainter::State {
    Canvas canvas;
    GameFonts fonts;
    // FPS as frames per second, the others as a share of their whole.
    std::array<std::vector<float>, kGraphCount> history;
    // The newest reading of each graph, shown in its corner.
    std::array<std::string, kGraphCount> graphValues;
    bool compact{};
    std::array<StripItem, 6> strip;
    std::vector<Row> fpsRows;
    std::vector<Row> below;
    Row footer;
    PanelRect box{};
    std::vector<Row> shownBelow;
    std::vector<PanelSetting> settings;
    std::optional<std::size_t> selectedSetting;
    PanelPage page{PanelPage::Performance};
    std::vector<PanelPlugin> plugins;
    std::vector<PanelPlugin> hudMods;
    std::vector<PanelPlugin> ba2Mods;
    std::string ba2Status;
    bool ba2StatusFailed{};
    std::optional<std::string> listInput;
    std::string hudStatus;
    bool hudStatusFailed{};
    // First list row shown on each page when its list is taller than the panel.
    std::array<std::size_t, kPanelPageCount> listScroll{};
    std::optional<std::size_t> selectedPlugin;
    bool tabsSelected{};
    std::string gameVersion;
    std::string xscalVersion;
    bool made{};
    std::uint32_t pct{100};
    std::uint32_t drawnHeight{};
    // Width of the border line of the last Paint.
    std::uint32_t borderLine{};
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

void PanelPainter::SetPage(PanelPage page) noexcept {
    state_->page = page;
}

void PanelPainter::SetPlugins(std::vector<PanelPlugin> plugins) noexcept {
    state_->plugins = std::move(plugins);
}

void PanelPainter::SetHudMods(std::vector<PanelPlugin> mods, std::string status, bool failed) noexcept {
    state_->hudMods = std::move(mods);
    state_->hudStatus = std::move(status);
    state_->hudStatusFailed = failed;
}

void PanelPainter::SetListInput(std::optional<std::string> text) noexcept {
    try {
        state_->listInput = std::move(text);
    } catch (...) {
        state_->listInput.reset();
    }
}

void PanelPainter::SetBa2Mods(std::vector<PanelPlugin> mods, std::string status, bool failed) noexcept {
    state_->ba2StatusFailed = failed;
    state_->ba2Mods = std::move(mods);
    state_->ba2Status = std::move(status);
}

void PanelPainter::SetSelectedPlugin(std::optional<std::size_t> index) noexcept {
    state_->selectedPlugin = index;
}

void PanelPainter::SetTabsSelected(bool selected) noexcept {
    state_->tabsSelected = selected;
}

void PanelPainter::SetCompact(bool compact) noexcept {
    state_->compact = compact;
}

void PanelPainter::AddSample(const PanelNumbers& n) noexcept {
    State& s = *state_;

    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    const std::uint64_t totalRam = GlobalMemoryStatusEx(&memory) ? memory.ullTotalPhys : 0;
    const double shownFps = n.frameGenerationOn && n.outputFps >= 0.0 ? n.outputFps : n.fps;
    const float samples[kGraphCount] = {
        // static_cast<float>((n.frameGenerationOn && n.outputFps >= 0.0 ? n.outputFps : n.fps) / 60.0),
        static_cast<float>(shownFps),
        static_cast<float>(std::max(n.cpuPercent, 0.0) / 100.0),
        static_cast<float>(graphRatio(n.ramPrivateBytes, totalRam)),
        static_cast<float>(graphRatio(n.vramUsedBytes, n.vramBudgetBytes))};
    for (std::size_t i = 0; i < kGraphCount; ++i) {
        if (s.history[i].size() == kHistory)
            s.history[i].erase(s.history[i].begin());
        s.history[i].push_back(samples[i]);
    }

    // Texts shown in more than one place: the strip, the graphs and the rows.
    const std::string cpuText = n.cpuPercent >= 0.0 ? format("%.0f%%", n.cpuPercent) : std::string("N/A");
    const std::string gpuText = n.gpuSpanMs >= 0.0 ? format("%.1f MS", n.gpuSpanMs) : std::string("N/A");
    const std::string ramText = format("%.1f GB", toGb(n.ramPrivateBytes));
    const std::string frameText = format("%.1f MS", n.frameAverageMs);
    const bool output = n.frameGenerationOn && n.outputFps >= 0.0;
    // Video memory near its budget shows in the warning colour.
    const bool vramHigh = n.vramBudgetBytes > 0 &&
        static_cast<double>(n.vramUsedBytes) > static_cast<double>(n.vramBudgetBytes) * 0.85;
    const Palette& p = s.canvas.palette();

    s.graphValues = {format("%.0f", shownFps), cpuText, ramText,
        n.vramBudgetBytes > 0
            ? format("%.0f%%", graphRatio(n.vramUsedBytes, n.vramBudgetBytes) * 100.0)
            : std::string("N/A")};

    s.strip = {
        StripItem{"FPS", output ? format("%.0f / %.0f", n.fps, n.outputFps) : format("%.0f", n.fps),
            output ? "888 / 888" : "888", p.header},
        StripItem{"", frameText, "88.8 MS", p.text},
        StripItem{"CPU", cpuText, "100%", p.text},
        StripItem{"GPU", gpuText, "88.8 MS", p.text},
        StripItem{"VRAM", format("%.1f GB", toGb(n.vramUsedBytes)), "88.8 GB", vramHigh ? theme::kCoral : p.text},
        StripItem{"RAM", ramText, "88.8 GB", p.text}};

    // FPS large with the frame time on the right. With Frame Generation on,
    // FPS shows what the game renders and, after it, what reaches the screen.
    s.fpsRows.clear();
    Row fps = metric("FPS", format("%.1f", n.fps), p.header, true);
    fps.hero = true;
    fps.note = frameText;
    if (output) {
        fps.secondValue = format("%.1f OUT", n.outputFps);
        fps.secondColor = p.text;
    }
    s.fpsRows.push_back(std::move(fps));
    if (n.frameGenerationOn)
        s.fpsRows.push_back(metric("FRAME GEN", "ON", p.text, true));

    // GPU, CPU and memory follow the frame numbers in the same section, each after a divider.
    s.fpsRows.push_back(dividerRow());
    s.fpsRows.push_back(metric("GPU SPAN", gpuText, n.gpuSpanMs >= 0.0 ? p.text : p.muted));

    s.fpsRows.push_back(dividerRow());
    // Game and whole-PC CPU load share one row: "GAME%/PC%".
    const std::string cpuPc = n.systemCpuPercent >= 0.0 ? format("%.0f%%", n.systemCpuPercent) : "N/A";
    if (n.cpuPercent >= 0.0 || n.systemCpuPercent >= 0.0)
        s.fpsRows.push_back(pairMetric("CPU GAME/PC", cpuText + "/", p.text, cpuPc, p.header));
    else
        s.fpsRows.push_back(metric("CPU GAME/PC", cpuText + "/" + cpuPc, p.muted));

    s.fpsRows.push_back(dividerRow());
    s.fpsRows.push_back(metric("GAME RAM", ramText, p.text));
    s.fpsRows.push_back(pairMetric("VRAM", format("%.1f/", toGb(n.vramUsedBytes)), vramHigh ? theme::kCoral : p.text,
        format("%.1f GB", toGb(n.vramBudgetBytes)), p.header));

    s.footer = metric(s.gameVersion, s.xscalVersion, s.canvas.palette().muted);
    s.footer.isSmall = true;

    s.below.clear();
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
                Piece{"TEX", "TEXTURES", r.bytes[kind(ResourceKind::Texture)], true,
                    r.count[kind(ResourceKind::Texture)], kGraphBlue},
                Piece{"RT", "RENDER TARGETS", r.bytes[kind(ResourceKind::RenderTarget)], true,
                    r.count[kind(ResourceKind::RenderTarget)], kGraphRose},
                Piece{"DS", "DEPTH TARGETS", r.bytes[kind(ResourceKind::Depth)], true,
                    r.count[kind(ResourceKind::Depth)], Rgb{160, 138, 210}},
                Piece{"BUF", "BUFFERS", r.bytes[kind(ResourceKind::Buffer)], true,
                    r.count[kind(ResourceKind::Buffer)], Rgb{222, 170, 98}},
                Piece{"SWP", "SWAP CHAIN", n.backBufferBytes, false, 0, kGraphTeal}};
            std::uint64_t sum = 0;
            for (const Piece& piece : all)
                sum += piece.amount;
            all.push_back(Piece{kOtherTag, kOtherName,
                n.vramUsedBytes > sum ? n.vramUsedBytes - sum : 0, false, 0, s.canvas.palette().muted});
            bar.pieces = largestFirst(all, kVramPieceLeast, kOtherName);
        } else {
            bar.pieces.push_back(
                Piece{"USED", "VRAM IN USE", n.vramUsedBytes, false, 0, kGraphBlue});
        }
        std::uint64_t sum = 0;
        for (const Piece& piece : bar.pieces)
            sum += piece.amount;
        bar.whole = std::max({sum, n.vramBudgetBytes, n.vramUsedBytes});
        bar.mark = n.vramBudgetBytes;
        s.below.push_back(std::move(bar));
    }
    // The layout Paint starts from: the below rows with no hover details.
    s.shownBelow = withHover(s.below, nullptr);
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

    if (s.compact) {
        // One line: each label in the muted colour, then its value right-
        // aligned in room for its widest text, with no border.
        const std::uint32_t lp = layoutScale(pct);
        const Face label{m.face, false};
        const Face value{m.face, true};
        const std::uint32_t pad = scaled(7, lp);
        const std::uint32_t gap = scaled(12, lp);
        const int space = s.canvas.textWidth(" ", label);
        std::uint32_t across = pad;
        std::vector<std::uint32_t> rooms;
        for (const StripItem& item : s.strip) {
            const int labelWidth = item.label[0] == '\0' ? 0 : s.canvas.textWidth(item.label, label) + space;
            const int room = std::max(s.canvas.textWidth(item.widest, value),
                s.canvas.textWidth(item.value.c_str(), value));
            rooms.push_back(static_cast<std::uint32_t>(std::max(room, 0)));
            across += static_cast<std::uint32_t>(std::max(labelWidth, 0)) + rooms.back() + gap;
        }
        across = across - gap + pad;
        const std::uint32_t high = scaled(20, lp);
        if (!s.canvas.resize(across, high))
            return false;
        Canvas& c = s.canvas;
        c.clear(c.palette().background);
        // A thin line in the header colour under the strip.
        c.fillRect(0, high - 1, across, high, c.palette().divider);
        const int top = static_cast<int>((high - m.face) / 2) - 1;
        const int shade = shadowOffset(pct);
        int x = static_cast<int>(pad);
        for (std::size_t i = 0; i < s.strip.size(); ++i) {
            const StripItem& item = s.strip[i];
            if (item.label[0] != '\0') {
                c.text(x, top, item.label, label, c.palette().muted, shade);
                x += c.textWidth(item.label, label) + space;
            }
            x += static_cast<int>(rooms[i]);
            c.textRight(x, top, item.value.c_str(), value, item.color, shade);
            x += static_cast<int>(gap);
        }
        s.box = PanelRect{0, 0, across, high};
        s.pct = pct;
        s.drawnHeight = high;
        s.borderLine = 0;
        return true;
    }
    if (!s.canvas.resize(box.width, box.height))
        return false;

    const Row* footer = s.gameVersion.empty() ? nullptr : &s.footer;
    const std::uint32_t line = borderWidth(pct);
    const std::uint32_t w = box.width;
    const auto finish = [&](std::uint32_t height) {
        s.box = PanelRect{0, 0, w, height};
        if (cursor)
            s.canvas.drawCursor(static_cast<int>(cursor->x), static_cast<int>(cursor->y), scaled(12, pct));
        s.pct = pct;
        s.drawnHeight = height;
        s.borderLine = line;
        return true;
    };
    if (s.page != PanelPage::Performance) {
        Canvas& c = s.canvas;
        const bool plugins = s.page == PanelPage::Plugins;
        const bool ba2 = s.page == PanelPage::Ba2Mods;
        const std::vector<PanelPlugin>& list = plugins ? s.plugins : ba2 ? s.ba2Mods : s.hudMods;
        std::vector<Row> head{tabsRow(s.page), dividerRow()};
        // The rows that scroll: one per entry, then the ADD ARCHIVE row on the BA2 Mods page.
        std::vector<Row> items;
        for (std::size_t i = 0; i < list.size(); ++i) {
            Row row = pluginRow(list[i], c.palette());
            row.setting = static_cast<std::ptrdiff_t>(i);
            items.push_back(std::move(row));
        }
        if (list.empty()) {
            Row none = metric(plugins ? "NO PLUGINS IN DATA\\XSCAL\\PLUGINS"
                                : ba2 ? "NO BA2 MODS IN DATA"
                                      : "NO MODS IN DATA\\HUDMODLOADER.INI",
                "", c.palette().muted);
            none.labelColor = theme::kCoral;
            items.push_back(std::move(none));
        }
        const bool hud = s.page == PanelPage::HudMods;
        if (ba2 || hud) {
            Row add = s.listInput ? metric("NAME " + *s.listInput, "", c.palette().header, true)
                                  : metric(ba2 ? "+ ADD ARCHIVE" : "+ ADD MOD", "", c.palette().muted);
            add.setting = static_cast<std::ptrdiff_t>(list.size());
            items.push_back(std::move(add));
        }
        std::vector<Row> tail{dividerRow()};
        // The controls of the page, two per line: key, then what it does.
        if ((ba2 || hud) && s.listInput) {
            tail.push_back(keysRow("ENTER", "add", "ESC", "cancel"));
        } else {
            const bool onAdd = (ba2 || hud) && s.selectedPlugin && *s.selectedPlugin == list.size();
            tail.push_back(keysRow("UP/DOWN", "select", "LEFT/RIGHT",
                !onAdd ? "on/off" : ba2 ? "add archive" : "add mod"));
            if (ba2)
                tail.push_back(keysRow("SHIFT+UP/DOWN", "move", "DEL", "remove"));
            else if (hud)
                tail.push_back(keysRow("DEL", "remove"));
        }
        // HUD mods are loaded and unloaded in the running HUD (hud_mod_reload.cpp),
        // archives in the game's file indexes (ba2_mod_switch.cpp).
        const std::string applies = plugins ? "CHANGES APPLY AT THE NEXT START"
            : ba2 && !s.ba2Status.empty()   ? s.ba2Status
            : hud && !s.hudStatus.empty()   ? s.hudStatus
                                            : "CHANGES APPLY NOW";
        tail.push_back(dividerRow());
        // Errors in the error colour, other lines muted.
        const bool failed = (ba2 && !s.ba2Status.empty() && s.ba2StatusFailed) ||
            (hud && !s.hudStatus.empty() && s.hudStatusFailed);
        Row restart = metric(applies, "", c.palette().muted);
        if (failed)
            restart.labelColor = theme::kCoral;
        restart.isSmall = true;
        tail.push_back(std::move(restart));

        // A list taller than the panel shows the rows that fit, with the selected one among
        // them, between two lines that count the rows above and below.
        std::uint32_t fixed = m.top + m.bottom;
        for (const Row& row : head)
            fixed += rowStep(m, row);
        for (const Row& row : tail)
            fixed += rowStep(m, row);
        if (footer != nullptr)
            fixed += m.divider + rowStep(m, *footer);
        // At most kMostListRows rows, so a long list does not make the panel taller than the
        // screen before it scrolls.
        const std::uint32_t room =
            std::min(box.height > fixed ? box.height - fixed : 0, kMostListRows * m.step + 2 * m.smallStep);
        std::size_t first = 0;
        std::size_t shown = items.size();
        std::uint32_t itemsHeight = 0;
        for (const Row& row : items)
            itemsHeight += rowStep(m, row);
        const bool scrolls = itemsHeight > room;
        if (scrolls) {
            const std::uint32_t reserved = 2 * m.smallStep;
            shown = std::max<std::size_t>(1, room > reserved ? (room - reserved) / m.step : 1);
            shown = std::min(shown, items.size());
            std::size_t& scroll = s.listScroll[static_cast<std::size_t>(s.page)];
            if (s.selectedPlugin && *s.selectedPlugin < items.size()) {
                const std::size_t selected = *s.selectedPlugin;
                if (selected < scroll)
                    scroll = selected;
                else if (selected >= scroll + shown)
                    scroll = selected - shown + 1;
            }
            scroll = std::min(scroll, items.size() - shown);
            first = scroll;
        }
        std::vector<Row> rows = std::move(head);
        const auto more = [&](std::size_t count, const char* where) {
            Row row = metric(count == 0 ? std::string() : std::to_string(count) + " MORE " + where, "",
                c.palette().muted);
            row.isSmall = true;
            rows.push_back(std::move(row));
        };
        if (scrolls)
            more(first, "ABOVE");
        for (std::size_t i = first; i < first + shown; ++i)
            rows.push_back(std::move(items[i]));
        if (scrolls)
            more(items.size() - first - shown, "BELOW");
        for (Row& row : tail)
            rows.push_back(std::move(row));

        std::vector<std::uint32_t> tops;
        std::uint32_t y = m.top;
        for (const Row& row : rows) {
            tops.push_back(y);
            y += rowStep(m, row);
        }
        std::uint32_t footerTop = 0;
        if (footer != nullptr) {
            y += m.divider;
            footerTop = y;
            y += rowStep(m, *footer);
        }
        y += m.bottom;

        const std::uint32_t height = std::min(y, box.height);
        drawFrame(c, w, height, line);
        // The tab row is always the first row.
        rows[0].marked = s.tabsSelected;
        drawRows(c, rows, tops, s.selectedPlugin, w, pct);
        if (footer != nullptr)
            drawFooter(c, *footer, footerTop, w, pct, line);
        return finish(height);
    }
    // The option rows follow the frame numbers in the first section.
    std::vector<Row> frameRows{tabsRow(PanelPage::Performance), dividerRow()};
    frameRows.insert(frameRows.end(), s.fpsRows.begin(), s.fpsRows.end());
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
        findBarHit(placesFor(Layout{frameRows, s.shownBelow, footer}, pct),
            s.shownBelow, pct, *cursor, hit);
    s.shownBelow = withHover(s.below, hasHit ? &hit : nullptr);

    Canvas& c = s.canvas;
    const Places places = placesFor(Layout{frameRows, s.shownBelow, footer}, pct);
    const std::uint32_t height = std::min(places.height, box.height);
    drawFrame(c, w, height, line);
    // A line in the middle of the space between two groups.
    for (std::size_t i = 1; i < kSectionCount; ++i) {
        const std::uint32_t at = (places.sections[i - 1].bottom + places.sections[i].top) / 2;
        c.fillRect(m.pad, at, w - m.pad, at + line, c.palette().divider);
    }

    frameRows[0].marked = s.tabsSelected;
    drawRows(c, frameRows, places.fpsRows, s.selectedSetting, w, pct);

    // The graphs: a name and the newest reading over each, the history as a
    // line with a fill that fades towards the bottom.
    const Face graphName{m.smallFace, false};
    const Face graphValue{m.smallFace, true};
    const std::uint32_t columnGap = m.pad;
    const std::uint32_t cellWide =
        (w - 2 * m.pad - (kGraphColumns - 1) * columnGap) / static_cast<std::uint32_t>(kGraphColumns);
    const int shade = 0;
    for (std::size_t i = 0; i < kGraphCount; ++i) {
        const std::uint32_t x0 =
            m.pad + static_cast<std::uint32_t>(i % kGraphColumns) * (cellWide + columnGap);
        const std::uint32_t x1 = x0 + cellWide;
        const std::uint32_t across = x1 - x0;
        const std::uint32_t head = places.graphs[i];
        c.text(static_cast<int>(x0), static_cast<int>(head), kGraphNames[i], graphName,
            c.palette().muted, shade);
        c.textRight(static_cast<int>(x1), static_cast<int>(head), s.graphValues[i].c_str(),
            graphValue, kGraphColors[i], shade);

        const std::uint32_t top = head + m.graphHead;
        const std::uint32_t bottom = top + m.graphArea;
        c.fillRect(x0, top, x1, bottom, c.palette().graphBackground);
        c.fillRect(x0, top + m.graphArea / 2, x1, top + m.graphArea / 2 + 1, c.palette().grid);
        const std::vector<float>& samples = s.history[i];
        float most = 1.0f;
        if (i == 0) {
            // FPS has no fixed whole: the top follows the largest sample.
            float peak = kFpsGraphLeast;
            for (float value : samples)
                peak = std::max(peak, value);
            most = std::ceil(peak / kFpsGraphStep) * kFpsGraphStep;
        }
        const std::uint32_t edge = std::max<std::uint32_t>(line, 1);
        std::uint32_t lastTop = 0;
        bool hasLast = false;
        for (std::uint32_t dx = 0; dx < across; ++dx) {
            // The newest sample is on the right; the whole history spans the
            // graph whatever its width.
            const std::size_t back = static_cast<std::size_t>(across - 1 - dx) * kHistory / across;
            if (samples.size() < 1 + back)
                continue;
            const float value = samples[samples.size() - 1 - back] / most;
            const auto high = static_cast<std::uint32_t>(
                std::lround(std::clamp(value, 0.0f, 1.0f) * static_cast<float>(m.graphArea - edge)));
            const std::uint32_t lineTop = bottom - edge - high;
            // The fill: strong under the line, faint at the bottom.
            for (std::uint32_t py = lineTop + edge; py < bottom; ++py) {
                const std::uint32_t depth = (py - lineTop) * 255 / std::max<std::uint32_t>(bottom - lineTop, 1);
                c.blendRect(x0 + dx, py, x0 + dx + 1, py + 1, kGraphColors[i], 80 - depth * 66 / 255);
            }
            // The line, joined to the previous column's height.
            const std::uint32_t from = hasLast ? std::min(lastTop, lineTop) : lineTop;
            const std::uint32_t to = hasLast ? std::max(lastTop, lineTop) + edge : lineTop + edge;
            c.fillRect(x0 + dx, from, x0 + dx + 1, to, kGraphColors[i]);
            lastTop = lineTop;
            hasLast = true;
        }
    }
    drawRows(c, s.shownBelow, places.below, std::nullopt, w, pct);
    if (footer != nullptr)
        drawFooter(c, *footer, places.footer, w, pct, line);
    return finish(height);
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
    // Border pixels get alpha 0 so PanelBlend can draw them see-through. The
    // border has the text's colour, so it is found by place, not by colour.
    const std::size_t line = s.borderLine;
    const std::uint8_t* source = s.canvas.pixels();
    for (std::size_t y = 0; y < h; ++y) {
        const std::uint8_t* from = source + y * w * 4;
        std::uint8_t* to = out.data() + y * pitch;
        for (std::size_t x = 0; x < w; ++x, from += 4, to += each) {
            const std::uint8_t b = from[0];
            const std::uint8_t g = from[1];
            const std::uint8_t r = from[2];
            const bool isBorder = x < line || x + line >= w || y < line || y + line >= h;
            const std::uint8_t alpha = isBorder ? 0 : 0xFF;
            switch (format) {
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                to[0] = b;
                to[1] = g;
                to[2] = r;
                to[3] = alpha;
                break;
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                to[0] = r;
                to[1] = g;
                to[2] = b;
                to[3] = alpha;
                break;
            case DXGI_FORMAT_R10G10B10A2_UNORM: {
                const std::uint32_t word = ten(r) | ten(g) << 10 | ten(b) << 20 | (isBorder ? 0u : 3u) << 30;
                std::memcpy(to, &word, 4);
                break;
            }
            default: {
                const std::uint16_t values[4] = {halves[r], halves[g], halves[b],
                    static_cast<std::uint16_t>(isBorder ? 0 : 0x3C00)};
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
