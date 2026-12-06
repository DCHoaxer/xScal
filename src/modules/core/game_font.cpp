#include "modules/core/game_font.hpp"

#include "modules/core/game_language.hpp"
#include "platform/win32_file.hpp"

#include <Windows.h>
#include <libdeflate.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <new>
#include <string>
#include <unordered_map>

namespace sf::modules {
namespace {

// DefineFont3 coordinates: an em is 1024 pixels of 1/20 unit each.
constexpr float kEmUnits = 20480.0f;

constexpr std::uint8_t kFlagWideCodes = 0x04;
constexpr std::uint8_t kFlagWideOffsets = 0x08;
constexpr std::uint8_t kFlagHasLayout = 0x80;

struct PathCommand {
    enum class Kind : std::uint8_t { Move, Line, Curve };
    Kind kind;
    std::int32_t x1;
    std::int32_t y1;
    std::int32_t x2;
    std::int32_t y2;
};

struct RenderedGlyph {
    int left = 0;  // pixels right of the pen
    int top = 0;   // pixels below the baseline (negative above)
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> coverage;
};

class BitReader {
public:
    explicit BitReader(std::span<const std::uint8_t> bytes) noexcept : bytes_(bytes) {}

    [[nodiscard]] bool Ok() const noexcept { return !overrun_; }

    [[nodiscard]] std::uint32_t Bits(unsigned count) noexcept {
        std::uint32_t value = 0;
        for (unsigned i = 0; i < count; ++i) {
            const std::size_t byte = position_ >> 3;
            if (byte >= bytes_.size()) {
                overrun_ = true;
                return 0;
            }
            value = (value << 1) | ((bytes_[byte] >> (7 - (position_ & 7))) & 1u);
            ++position_;
        }
        return value;
    }

    [[nodiscard]] std::int32_t SignedBits(unsigned count) noexcept {
        if (count == 0)
            return 0;
        const std::uint32_t value = Bits(count);
        if (count < 32 && (value & (1u << (count - 1))) != 0)
            return static_cast<std::int32_t>(value | (~0u << count));
        return static_cast<std::int32_t>(value);
    }

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t position_ = 0;
    bool overrun_ = false;
};

class ByteReader {
public:
    explicit ByteReader(std::span<const std::uint8_t> bytes) noexcept : bytes_(bytes) {}

    [[nodiscard]] bool Ok() const noexcept { return !overrun_; }
    [[nodiscard]] std::size_t Position() const noexcept { return position_; }
    [[nodiscard]] std::size_t Remaining() const noexcept { return bytes_.size() - position_; }

    void Seek(std::size_t position) noexcept {
        if (position > bytes_.size()) {
            overrun_ = true;
            return;
        }
        position_ = position;
    }

    [[nodiscard]] std::uint32_t Unsigned(unsigned size) noexcept {
        if (Remaining() < size) {
            overrun_ = true;
            position_ = bytes_.size();
            return 0;
        }
        std::uint32_t value = 0;
        for (unsigned i = 0; i < size; ++i)
            value |= static_cast<std::uint32_t>(bytes_[position_ + i]) << (8 * i);
        position_ += size;
        return value;
    }

    [[nodiscard]] std::uint8_t U8() noexcept { return static_cast<std::uint8_t>(Unsigned(1)); }
    [[nodiscard]] std::uint16_t U16() noexcept { return static_cast<std::uint16_t>(Unsigned(2)); }
    [[nodiscard]] std::uint32_t U32() noexcept { return Unsigned(4); }
    [[nodiscard]] std::int16_t S16() noexcept { return static_cast<std::int16_t>(U16()); }

    [[nodiscard]] std::span<const std::uint8_t> Slice(std::size_t position, std::size_t size) const noexcept {
        if (position > bytes_.size() || size > bytes_.size() - position)
            return {};
        return bytes_.subspan(position, size);
    }

    void Skip(std::size_t size) noexcept { Seek(position_ + size); }

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t position_ = 0;
    bool overrun_ = false;
};

bool ParseGlyphShape(std::span<const std::uint8_t> bytes, std::vector<PathCommand>& path) {
    BitReader bits(bytes);
    const unsigned fillBits = bits.Bits(4);
    const unsigned lineBits = bits.Bits(4);
    std::int32_t x = 0;
    std::int32_t y = 0;
    while (bits.Ok()) {
        if (bits.Bits(1) == 0) {
            const std::uint32_t flags = bits.Bits(5);
            if (flags == 0)
                return true;
            // A new-styles record cannot follow in a glyph shape; fonts do not use them.
            if ((flags & 0x10) != 0)
                return false;
            if ((flags & 0x01) != 0) {
                const unsigned moveBits = bits.Bits(5);
                x = bits.SignedBits(moveBits);
                y = bits.SignedBits(moveBits);
                path.push_back({PathCommand::Kind::Move, x, y, 0, 0});
            }
            if ((flags & 0x02) != 0)
                (void)bits.Bits(fillBits);
            if ((flags & 0x04) != 0)
                (void)bits.Bits(fillBits);
            if ((flags & 0x08) != 0)
                (void)bits.Bits(lineBits);
            continue;
        }
        const bool straight = bits.Bits(1) != 0;
        const unsigned count = bits.Bits(4) + 2;
        if (straight) {
            std::int32_t dx = 0;
            std::int32_t dy = 0;
            if (bits.Bits(1) != 0) {
                dx = bits.SignedBits(count);
                dy = bits.SignedBits(count);
            } else if (bits.Bits(1) != 0) {
                dy = bits.SignedBits(count);
            } else {
                dx = bits.SignedBits(count);
            }
            x += dx;
            y += dy;
            path.push_back({PathCommand::Kind::Line, x, y, 0, 0});
        } else {
            const std::int32_t cx = x + bits.SignedBits(count);
            const std::int32_t cy = y + bits.SignedBits(count);
            x = cx + bits.SignedBits(count);
            y = cy + bits.SignedBits(count);
            path.push_back({PathCommand::Kind::Curve, cx, cy, x, y});
        }
    }
    return false;
}

// Signed-area coverage accumulation: each edge adds its exact area share to
// the pixels it crosses; a running sum along each row gives the coverage.
class CoverageBuffer {
public:
    CoverageBuffer(int width, int height)
        : width_(width), stride_(width + 2), height_(height),
          cells_(static_cast<std::size_t>(width + 2) * static_cast<std::size_t>(height), 0.0f) {}

    void AddLine(float x0, float y0, float x1, float y1) {
        if (y0 == y1)
            return;
        float direction = 1.0f;
        if (y0 > y1) {
            direction = -1.0f;
            std::swap(x0, x1);
            std::swap(y0, y1);
        }
        const float slope = (x1 - x0) / (y1 - y0);
        float x = x0;
        if (y0 < 0.0f)
            x -= y0 * slope;
        const int firstRow = std::max(0, static_cast<int>(y0));
        const int lastRow = std::min(height_, static_cast<int>(std::ceil(y1)));
        for (int row = firstRow; row < lastRow; ++row) {
            float* const line = cells_.data() + static_cast<std::size_t>(row) * stride_;
            const float dy = std::min(static_cast<float>(row + 1), y1) - std::max(static_cast<float>(row), y0);
            const float xNext = x + slope * dy;
            const float d = dy * direction;
            const float low = std::clamp(std::min(x, xNext), 0.0f, static_cast<float>(width_));
            const float high = std::clamp(std::max(x, xNext), 0.0f, static_cast<float>(width_));
            x = xNext;
            const float lowFloor = std::floor(low);
            const int lowIndex = static_cast<int>(lowFloor);
            const int highIndex = static_cast<int>(std::ceil(high));
            if (highIndex <= lowIndex + 1) {
                const float mid = 0.5f * (low + high) - lowFloor;
                line[lowIndex] += d - d * mid;
                line[lowIndex + 1] += d * mid;
            } else {
                const float inverse = 1.0f / (high - low);
                const float lowFraction = low - lowFloor;
                const float firstArea = 0.5f * inverse * (1.0f - lowFraction) * (1.0f - lowFraction);
                const float highFraction = high - static_cast<float>(highIndex) + 1.0f;
                const float lastArea = 0.5f * inverse * highFraction * highFraction;
                line[lowIndex] += d * firstArea;
                if (highIndex == lowIndex + 2) {
                    line[lowIndex + 1] += d * (1.0f - firstArea - lastArea);
                } else {
                    const float secondArea = inverse * (1.5f - lowFraction);
                    line[lowIndex + 1] += d * (secondArea - firstArea);
                    for (int i = lowIndex + 2; i < highIndex - 1; ++i)
                        line[i] += d * inverse;
                    const float beforeLast = secondArea + static_cast<float>(highIndex - lowIndex - 3) * inverse;
                    line[highIndex - 1] += d * (1.0f - beforeLast - lastArea);
                }
                line[highIndex] += d * lastArea;
            }
        }
    }

    [[nodiscard]] std::vector<std::uint8_t> Resolve() const {
        std::vector<std::uint8_t> out(static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_));
        for (int row = 0; row < height_; ++row) {
            const float* const line = cells_.data() + static_cast<std::size_t>(row) * stride_;
            float sum = 0.0f;
            for (int column = 0; column < width_; ++column) {
                sum += line[column];
                out[static_cast<std::size_t>(row) * width_ + column] =
                    static_cast<std::uint8_t>(std::min(std::fabs(sum), 1.0f) * 255.0f + 0.5f);
            }
        }
        return out;
    }

private:
    int width_;
    int stride_;
    int height_;
    std::vector<float> cells_;
};

struct PointF {
    float x;
    float y;
};

// Flattens a glyph outline to pixel-space polygons (y down from the baseline).
std::vector<std::vector<PointF>> FlattenGlyph(const std::vector<PathCommand>& path, float scale) {
    std::vector<std::vector<PointF>> contours;
    PointF current{0.0f, 0.0f};
    for (const PathCommand& command : path) {
        if (command.kind == PathCommand::Kind::Move) {
            current = {static_cast<float>(command.x1) * scale, static_cast<float>(command.y1) * scale};
            contours.emplace_back();
            contours.back().push_back(current);
            continue;
        }
        if (contours.empty())
            contours.emplace_back(1, current);
        auto& contour = contours.back();
        if (command.kind == PathCommand::Kind::Line) {
            current = {static_cast<float>(command.x1) * scale, static_cast<float>(command.y1) * scale};
            contour.push_back(current);
            continue;
        }
        const PointF control{static_cast<float>(command.x1) * scale, static_cast<float>(command.y1) * scale};
        const PointF end{static_cast<float>(command.x2) * scale, static_cast<float>(command.y2) * scale};
        const float length = std::fabs(control.x - current.x) + std::fabs(control.y - current.y) +
                             std::fabs(end.x - control.x) + std::fabs(end.y - control.y);
        const int steps = std::clamp(static_cast<int>(std::ceil(std::sqrt(length))) + 1, 2, 24);
        for (int i = 1; i <= steps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(steps);
            const float u = 1.0f - t;
            contour.push_back({u * u * current.x + 2.0f * u * t * control.x + t * t * end.x,
                u * u * current.y + 2.0f * u * t * control.y + t * t * end.y});
        }
        current = end;
    }
    return contours;
}

RenderedGlyph RenderGlyph(const std::vector<PathCommand>& path, std::uint32_t px) {
    RenderedGlyph glyph;
    const auto contours = FlattenGlyph(path, static_cast<float>(px) / kEmUnits);
    float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
    for (const auto& contour : contours) {
        for (const PointF& point : contour) {
            minX = std::min(minX, point.x);
            minY = std::min(minY, point.y);
            maxX = std::max(maxX, point.x);
            maxY = std::max(maxY, point.y);
        }
    }
    if (minX > maxX)
        return glyph;
    glyph.left = static_cast<int>(std::floor(minX));
    glyph.top = static_cast<int>(std::floor(minY));
    glyph.width = static_cast<int>(std::ceil(maxX)) - glyph.left;
    glyph.height = static_cast<int>(std::ceil(maxY)) - glyph.top;
    if (glyph.width <= 0 || glyph.height <= 0 || glyph.width > 4096 || glyph.height > 4096) {
        glyph.width = glyph.height = 0;
        return glyph;
    }
    CoverageBuffer buffer(glyph.width, glyph.height);
    const auto toLocal = [&](const PointF& p) {
        return PointF{p.x - static_cast<float>(glyph.left), p.y - static_cast<float>(glyph.top)};
    };
    for (const auto& contour : contours) {
        if (contour.size() < 2)
            continue;
        // Fills close open subpaths implicitly.
        for (std::size_t i = 0; i < contour.size(); ++i) {
            const PointF a = toLocal(contour[i]);
            const PointF b = toLocal(contour[(i + 1) % contour.size()]);
            buffer.AddLine(a.x, a.y, b.x, b.y);
        }
    }
    glyph.coverage = buffer.Resolve();
    return glyph;
}

// Returns the next code point and advances; invalid bytes become 0xFFFD.
std::uint32_t NextCodePoint(std::string_view text, std::size_t& index) noexcept {
    const auto byte = [&](std::size_t i) { return static_cast<std::uint8_t>(text[i]); };
    const std::uint8_t lead = byte(index);
    unsigned extra = 0;
    std::uint32_t value = lead;
    if (lead >= 0xF8) {
        // 0xF8-0xFF never start a UTF-8 sequence.
        ++index;
        return 0xFFFD;
    } else if (lead >= 0xF0) {
        extra = 3;
        value = lead & 0x07u;
    } else if (lead >= 0xE0) {
        extra = 2;
        value = lead & 0x0Fu;
    } else if (lead >= 0xC0) {
        extra = 1;
        value = lead & 0x1Fu;
    } else if (lead >= 0x80) {
        ++index;
        return 0xFFFD;
    }
    ++index;
    if (index + extra > text.size()) {
        index = text.size();
        return 0xFFFD;
    }
    for (unsigned i = 0; i < extra; ++i) {
        const std::uint8_t next = byte(index);
        if ((next & 0xC0) != 0x80)
            return 0xFFFD;
        value = (value << 6) | (next & 0x3Fu);
        ++index;
    }
    return value;
}

bool DecompressSwf(std::span<const std::uint8_t> swf, std::vector<std::uint8_t>& body) {
    if (swf.size() < 8 || swf[1] != 'W' || swf[2] != 'S')
        return false;
    ByteReader header(swf);
    header.Seek(4);
    const std::uint32_t totalSize = header.U32();
    if (swf[0] == 'F') {
        body.assign(swf.begin() + 8, swf.end());
        return true;
    }
    if (swf[0] != 'C' || totalSize < 8 || totalSize > (256u << 20))
        return false;
    body.resize(totalSize - 8);
    libdeflate_decompressor* const decompressor = libdeflate_alloc_decompressor();
    if (decompressor == nullptr)
        return false;
    std::size_t produced = 0;
    const auto status = libdeflate_zlib_decompress(
        decompressor, swf.data() + 8, swf.size() - 8, body.data(), body.size(), &produced);
    libdeflate_free_decompressor(decompressor);
    if (status != LIBDEFLATE_SUCCESS)
        return false;
    body.resize(produced);
    return true;
}

}  // namespace

struct GameFont::Data {
    bool loaded = false;
    int ascent = 0;
    int descent = 0;
    std::vector<std::vector<PathCommand>> glyphs;
    std::vector<std::int16_t> advances;
    std::unordered_map<std::uint32_t, std::uint32_t> glyphByCode;
    std::unordered_map<std::uint64_t, std::int16_t> kerning;
    mutable std::unordered_map<std::uint64_t, RenderedGlyph> cache;

    [[nodiscard]] int Scaled(int units, std::uint32_t px) const noexcept {
        return static_cast<int>(std::lround(static_cast<double>(units) * px / kEmUnits));
    }

    [[nodiscard]] const RenderedGlyph* Render(std::uint32_t glyph, std::uint32_t px) const noexcept {
        const std::uint64_t key = (static_cast<std::uint64_t>(glyph) << 32) | px;
        try {
            const auto found = cache.find(key);
            if (found != cache.end())
                return &found->second;
            return &cache.emplace(key, RenderGlyph(glyphs[glyph], px)).first->second;
        } catch (...) {
            return nullptr;
        }
    }

    [[nodiscard]] bool FindGlyph(std::uint32_t code, std::uint32_t& glyph) const noexcept {
        const auto found = glyphByCode.find(code);
        if (found == glyphByCode.end())
            return false;
        glyph = found->second;
        return true;
    }

    [[nodiscard]] float Kern(std::uint32_t leftCode, std::uint32_t rightCode) const noexcept {
        const auto found = kerning.find((static_cast<std::uint64_t>(leftCode) << 32) | rightCode);
        return found == kerning.end() ? 0.0f : static_cast<float>(found->second);
    }
};

GameFont::GameFont() noexcept = default;
GameFont::~GameFont() = default;

bool GameFont::IsLoaded() const noexcept {
    return data_ != nullptr && data_->loaded;
}

bool GameFont::LoadFromSwf(std::span<const std::uint8_t> swf, std::string_view fontName) noexcept {
    data_.reset();
    try {
        std::vector<std::uint8_t> body;
        if (!DecompressSwf(swf, body))
            return false;
        ByteReader reader(body);
        // FrameSize RECT: 5-bit field width, then four fields.
        const unsigned rectBits = body.empty() ? 0 : body[0] >> 3;
        reader.Seek((5 + 4 * rectBits + 7) / 8);
        reader.Skip(4);  // frame rate, frame count

        while (reader.Ok() && reader.Remaining() >= 2) {
            const std::uint16_t header = reader.U16();
            std::size_t length = header & 0x3F;
            if (length == 0x3F)
                length = reader.U32();
            const std::size_t start = reader.Position();
            if (!reader.Ok() || length > reader.Remaining())
                return false;
            const std::uint16_t code = header >> 6;
            if (code == 0)
                return false;
            if (code != 75) {
                reader.Skip(length);
                continue;
            }

            ByteReader tag(reader.Slice(start, length));
            (void)tag.U16();  // font id
            const std::uint8_t flags = tag.U8();
            (void)tag.U8();  // language code
            const std::uint8_t nameLength = tag.U8();
            const auto nameBytes = tag.Slice(tag.Position(), nameLength);
            tag.Skip(nameLength);
            std::string_view name(reinterpret_cast<const char*>(nameBytes.data()), nameBytes.size());
            if (const auto terminator = name.find('\0'); terminator != std::string_view::npos)
                name = name.substr(0, terminator);
            if (name != fontName || (flags & kFlagHasLayout) == 0) {
                reader.Skip(length);
                continue;
            }

            const unsigned offsetSize = (flags & kFlagWideOffsets) != 0 ? 4 : 2;
            const std::uint16_t glyphCount = tag.U16();
            const std::size_t tableStart = tag.Position();
            std::vector<std::uint32_t> offsets(glyphCount);
            for (auto& offset : offsets)
                offset = tag.Unsigned(offsetSize);
            const std::uint32_t codeTableOffset = tag.Unsigned(offsetSize);
            if (!tag.Ok())
                return false;

            auto data = std::make_unique<Data>();
            data->glyphs.resize(glyphCount);
            for (std::size_t i = 0; i < glyphCount; ++i) {
                const std::size_t end = i + 1 < glyphCount ? offsets[i + 1] : codeTableOffset;
                if (end < offsets[i])
                    return false;
                const auto shape = tag.Slice(tableStart + offsets[i], end - offsets[i]);
                if (shape.empty() || !ParseGlyphShape(shape, data->glyphs[i]))
                    data->glyphs[i].clear();
            }

            tag.Seek(tableStart + codeTableOffset);
            const unsigned codeSize = (flags & kFlagWideCodes) != 0 ? 2 : 1;
            std::vector<std::uint32_t> codes(glyphCount);
            for (std::size_t i = 0; i < glyphCount; ++i) {
                codes[i] = tag.Unsigned(codeSize == 2 ? 2 : 1);
                data->glyphByCode.emplace(codes[i], static_cast<std::uint32_t>(i));
            }

            data->ascent = tag.S16();
            data->descent = tag.S16();
            (void)tag.S16();  // leading
            data->advances.resize(glyphCount);
            for (auto& advance : data->advances)
                advance = tag.S16();
            for (std::size_t i = 0; i < glyphCount && tag.Ok(); ++i) {
                BitReader bits(tag.Slice(tag.Position(), tag.Remaining()));
                const unsigned count = bits.Bits(5);
                tag.Skip((5 + 4 * count + 7) / 8);
            }
            const std::uint16_t kerningCount = tag.U16();
            for (std::uint16_t i = 0; i < kerningCount && tag.Ok(); ++i) {
                const std::uint32_t left = tag.Unsigned(codeSize);
                const std::uint32_t right = tag.Unsigned(codeSize);
                const std::int16_t adjustment = tag.S16();
                data->kerning[(static_cast<std::uint64_t>(left) << 32) | right] = adjustment;
            }
            if (!tag.Ok())
                return false;
            data->loaded = true;
            data_ = std::move(data);
            return true;
        }
    } catch (...) {
        data_.reset();
    }
    return false;
}

int GameFont::Ascent(std::uint32_t px) const noexcept {
    return IsLoaded() ? data_->Scaled(data_->ascent, px) : 0;
}

int GameFont::Descent(std::uint32_t px) const noexcept {
    return IsLoaded() ? data_->Scaled(data_->descent, px) : 0;
}

int GameFont::TextWidth(std::string_view utf8, std::uint32_t px) const noexcept {
    if (!IsLoaded())
        return 0;
    float units = 0.0f;
    std::uint32_t previousCode = 0;
    bool hasPrevious = false;
    for (std::size_t index = 0; index < utf8.size();) {
        const std::uint32_t code = NextCodePoint(utf8, index);
        std::uint32_t glyph = 0;
        if (!data_->FindGlyph(code, glyph))
            continue;
        if (hasPrevious)
            units += data_->Kern(previousCode, code);
        units += data_->advances[glyph];
        previousCode = code;
        hasPrevious = true;
    }
    return data_->Scaled(static_cast<int>(std::lround(units)), px);
}

namespace {

// Edge coverage raised to the power 1/1.4. The blend below mixes in sRGB without gamma, which
// draws the soft edge pixels of light text on a dark background too dark, so strokes look thin
// and fuzzy; the curve gives those pixels the weight they would get from a blend in linear light.
[[nodiscard]] const std::array<std::uint8_t, 256>& EdgeCoverage() noexcept {
    static const std::array<std::uint8_t, 256> table = [] {
        std::array<std::uint8_t, 256> values{};
        for (int i = 0; i < 256; ++i)
            values[static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>(std::lround(std::pow(i / 255.0, 1.0 / 1.4) * 255.0));
        return values;
    }();
    return table;
}

}  // namespace

void GameFont::Draw(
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
    std::uint8_t blue) const noexcept {
    if (!IsLoaded() || width == 0 || height == 0 || stride < static_cast<std::size_t>(width) * 4 ||
        bgra.size() < stride * (height - 1) + static_cast<std::size_t>(width) * 4)
        return;
    const int baseline = y + Ascent(px);
    const std::array<std::uint8_t, 256>& edges = EdgeCoverage();
    const float unitScale = static_cast<float>(px) / kEmUnits;
    float pen = static_cast<float>(x);
    std::uint32_t previousCode = 0;
    bool hasPrevious = false;
    for (std::size_t index = 0; index < utf8.size();) {
        const std::uint32_t code = NextCodePoint(utf8, index);
        std::uint32_t glyph = 0;
        if (!data_->FindGlyph(code, glyph))
            continue;
        if (hasPrevious)
            pen += data_->Kern(previousCode, code) * unitScale;
        previousCode = code;
        hasPrevious = true;
        const RenderedGlyph* const rendered = data_->Render(glyph, px);
        if (rendered != nullptr && rendered->width > 0) {
            const int originX = static_cast<int>(std::lround(pen)) + rendered->left;
            const int originY = baseline + rendered->top;
            for (int row = 0; row < rendered->height; ++row) {
                const int dstY = originY + row;
                if (dstY < 0 || dstY >= static_cast<int>(height))
                    continue;
                for (int column = 0; column < rendered->width; ++column) {
                    const int dstX = originX + column;
                    if (dstX < 0 || dstX >= static_cast<int>(width))
                        continue;
                    const int coverage =
                        edges[rendered->coverage[static_cast<std::size_t>(row) * rendered->width + column]];
                    if (coverage == 0)
                        continue;
                    std::uint8_t* const pixel = bgra.data() + static_cast<std::size_t>(dstY) * stride + static_cast<std::size_t>(dstX) * 4;
                    const int target[3] = {blue, green, red};
                    for (int channel = 0; channel < 3; ++channel)
                        pixel[channel] = static_cast<std::uint8_t>(
                            pixel[channel] + ((target[channel] - pixel[channel]) * coverage + (target[channel] >= pixel[channel] ? 127 : -127)) / 255);
                }
            }
        }
        pen += data_->advances[glyph] * unitScale;
    }
}

namespace {

class OpenFile {
public:
    explicit OpenFile(const wchar_t* path) noexcept
        : handle_(CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
    ~OpenFile() {
        if (handle_ != INVALID_HANDLE_VALUE)
            CloseHandle(handle_);
    }
    OpenFile(const OpenFile&) = delete;
    OpenFile& operator=(const OpenFile&) = delete;

    [[nodiscard]] bool IsOpen() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }

    [[nodiscard]] bool ReadAt(std::uint64_t offset, void* buffer, std::size_t size) const noexcept {
        LARGE_INTEGER position;
        position.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(handle_, position, nullptr, FILE_BEGIN))
            return false;
        auto* out = static_cast<std::uint8_t*>(buffer);
        while (size > 0) {
            DWORD got = 0;
            const DWORD want = static_cast<DWORD>(std::min<std::size_t>(size, 1u << 24));
            if (!ReadFile(handle_, out, want, &got, nullptr) || got == 0)
                return false;
            out += got;
            size -= got;
        }
        return true;
    }

    [[nodiscard]] std::uint64_t Size() const noexcept {
        LARGE_INTEGER size;
        return GetFileSizeEx(handle_, &size) ? static_cast<std::uint64_t>(size.QuadPart) : 0;
    }

private:
    HANDLE handle_;
};

std::uint32_t ReadLe32(const std::uint8_t* p) noexcept {
    std::uint32_t value;
    std::memcpy(&value, p, 4);
    return value;
}

std::uint64_t ReadLe64(const std::uint8_t* p) noexcept {
    std::uint64_t value;
    std::memcpy(&value, p, 8);
    return value;
}

std::string NormalizeArchiveName(std::string_view name) {
    std::string out(name);
    for (char& c : out) {
        if (c == '\\')
            c = '/';
        else if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// Extracts one file of a GNRL BA2 by reading only the header, file records,
// name table and that file's data.
bool ReadArchiveFile(const wchar_t* path, std::string_view wantedName, std::vector<std::uint8_t>& out) {
    const OpenFile file(path);
    if (!file.IsOpen())
        return false;
    std::uint8_t header[24];
    if (!file.ReadAt(0, header, sizeof(header)) || std::memcmp(header, "BTDX", 4) != 0 ||
        std::memcmp(header + 8, "GNRL", 4) != 0)
        return false;
    const std::uint32_t fileCount = ReadLe32(header + 12);
    const std::uint64_t nameTableOffset = ReadLe64(header + 16);
    const std::uint64_t fileSize = file.Size();
    constexpr std::size_t kRecordSize = 36;
    if (nameTableOffset >= fileSize || fileCount == 0 ||
        static_cast<std::uint64_t>(fileCount) * kRecordSize + sizeof(header) > nameTableOffset)
        return false;

    std::vector<std::uint8_t> records(static_cast<std::size_t>(fileCount) * kRecordSize);
    if (!file.ReadAt(sizeof(header), records.data(), records.size()))
        return false;
    std::vector<std::uint8_t> names(static_cast<std::size_t>(fileSize - nameTableOffset));
    if (!file.ReadAt(nameTableOffset, names.data(), names.size()))
        return false;

    const std::string wanted = NormalizeArchiveName(wantedName);
    std::size_t position = 0;
    for (std::uint32_t i = 0; i < fileCount; ++i) {
        if (position + 2 > names.size())
            return false;
        const std::size_t length = names[position] | (static_cast<std::size_t>(names[position + 1]) << 8);
        position += 2;
        if (position + length > names.size())
            return false;
        const std::string_view name(reinterpret_cast<const char*>(names.data()) + position, length);
        position += length;
        if (NormalizeArchiveName(name) != wanted)
            continue;

        const std::uint8_t* const record = records.data() + static_cast<std::size_t>(i) * kRecordSize;
        const std::uint64_t offset = ReadLe64(record + 16);
        const std::uint32_t packedSize = ReadLe32(record + 24);
        const std::uint32_t unpackedSize = ReadLe32(record + 28);
        if (unpackedSize > (256u << 20))
            return false;
        out.resize(unpackedSize);
        if (packedSize == 0)
            return file.ReadAt(offset, out.data(), unpackedSize);
        std::vector<std::uint8_t> packed(packedSize);
        if (!file.ReadAt(offset, packed.data(), packed.size()))
            return false;
        libdeflate_decompressor* const decompressor = libdeflate_alloc_decompressor();
        if (decompressor == nullptr)
            return false;
        std::size_t produced = 0;
        const auto status = libdeflate_zlib_decompress(
            decompressor, packed.data(), packed.size(), out.data(), out.size(), &produced);
        libdeflate_free_decompressor(decompressor);
        return status == LIBDEFLATE_SUCCESS && produced == unpackedSize;
    }
    return false;
}

// Reads interface/<fileName> from Data\SeventySix - Interface_<language>.ba2,
// then Data\SeventySix - Interface.ba2.
bool ReadInterfaceFile(const std::string& language, const std::string& fileName, std::vector<std::uint8_t>& out) {
    const std::wstring wideLanguage(language.begin(), language.end());
    const std::wstring archives[] = {
        L"Data\\SeventySix - Interface_" + wideLanguage + L".ba2",
        L"Data\\SeventySix - Interface.ba2",
    };
    const std::string archiveName = "interface/" + fileName;
    for (const std::wstring& archive : archives) {
        platform::ExecutableRelativePath path;
        if (!platform::ResolveExecutableRelativePath(archive.c_str(), path))
            continue;
        if (ReadArchiveFile(path.c_str(), archiveName, out))
            return true;
    }
    return false;
}

// The font a line of fontconfig_<language>.txt maps an alias to, such as
// "FO76_Main_Font Regular" from: map "$MAIN_Font" = "FO76_Main_Font Regular" Normal
[[nodiscard]] std::string MappedFont(std::string_view config, std::string_view alias) {
    const std::string quotedAlias = "\"" + std::string(alias) + "\"";
    std::size_t lineStart = 0;
    while (lineStart < config.size()) {
        std::size_t lineEnd = config.find('\n', lineStart);
        if (lineEnd == std::string_view::npos)
            lineEnd = config.size();
        const std::string_view line = config.substr(lineStart, lineEnd - lineStart);
        lineStart = lineEnd + 1;
        const std::size_t aliasAt = line.find(quotedAlias);
        if (line.rfind("map", 0) != 0 || aliasAt == std::string_view::npos)
            continue;
        const std::size_t equals = line.find('=', aliasAt + quotedAlias.size());
        const std::size_t open = equals == std::string_view::npos ? equals : line.find('"', equals);
        const std::size_t close = open == std::string_view::npos ? open : line.find('"', open + 1);
        if (close == std::string_view::npos)
            return {};
        return std::string(line.substr(open + 1, close - open - 1));
    }
    return {};
}

// Reads the library and the names of $MAIN_Font and $MAIN_Font_Bold for one
// language. Other languages name them differently: Japanese maps them to
// "FO76_Main_Font Regular" and "FO76_Main_Bold Regular", and its library has
// no Roboto Condensed.
bool ReadFontLibraryFor(const std::string& language, GameFontLibrary& out) {
    if (!ReadInterfaceFile(language, "fonts_" + language + ".swf", out.swf))
        return false;
    std::vector<std::uint8_t> config;
    if (ReadInterfaceFile(language, "fontconfig_" + language + ".txt", config)) {
        const std::string_view text(reinterpret_cast<const char*>(config.data()), config.size());
        std::string regular = MappedFont(text, "$MAIN_Font");
        std::string bold = MappedFont(text, "$MAIN_Font_Bold");
        if (!regular.empty())
            out.regularName = std::move(regular);
        if (!bold.empty())
            out.boldName = std::move(bold);
    }
    return true;
}

}  // namespace

GameFontLibrary ReadGameFontLibrary() noexcept {
    try {
        std::string language = readGameLanguage();
        if (language.empty())
            language = "en";
        GameFontLibrary library;
        if (ReadFontLibraryFor(language, library))
            return library;
        library = {};
        if (language != "en" && ReadFontLibraryFor("en", library))
            return library;
    } catch (...) {
    }
    return {};
}

}  // namespace sf::modules
