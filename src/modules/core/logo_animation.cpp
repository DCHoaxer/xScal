#include "modules/core/logo_animation.hpp"

#include "api/scaleform_movie_interface.hpp"
#include "xscal/movie.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <utility>

namespace sf::modules {
namespace {

// The animation is drawn with Graphics calls and moved by setting properties, so it adds no image data
// to dxgi.dll. Lengths are in units of a 300x300 canvas with its origin at the center.
constexpr double kCanvasSize = 300.0;
constexpr double kCenter = kCanvasSize / 2.0;

// 86.4 screen pixels at 1920x1080, where the parent of Menu_mc scales it by 1.5. Menu_mc is authored at
// 1280x720.
constexpr double kLogoSize = 86.4 * 2.0 / 3.0;
constexpr double kLogoInset = 16.0;
constexpr double kMenuHeight = 720.0;

// The game's header colour (GlobalFunc.COLOR_TEXT_HEADER), which the performance panel uses for FPS.
constexpr std::uint32_t kLineColor = 0xF5CB5B;
// The ring, and the gears and the F inside it.
constexpr double kRingLineThickness = 8.0;
constexpr double kInnerLineThickness = 6.0;

// The line's outer edge stays inside the canvas mask.
// constexpr double kRingRadius = 147.0;
constexpr double kRingRadius = 145.0;
constexpr double kGearBodyRadius = 97.0;
constexpr double kGearTipRadius = 121.0;
constexpr double kGearToothHalfWidth = 22.0;
constexpr int kGearTeeth = 8;

// The band on the right of the ring fades out, so the text can pass through the ring. The band is the
// part of the canvas right of kBandLeft and within kBandHalfHeight of the center; the ring arc and the
// gear outline left in the ring are split along its edges, as the filled ring and gear hole were.
constexpr double kBandLeft = 75.0;
constexpr double kBandHalfHeight = 84.0;
constexpr double kBandRight = kCanvasSize;
constexpr double kArcStepDegrees = 3.0;

// The F on the gear, traced from the logo, centered on the gear and inside its body radius. The bars
// reach the stem so the F is drawn as one outline.
constexpr std::int8_t kFOutline[][2] = {
    {17, -59}, {63, -59}, {58, -31}, {25, -30}, {17, -26}, {13, -17}, {54, -17}, {51, 0},  {9, 0},
    {8, 8},    {48, 8},   {45, 25},  {4, 25},   {2, 35},   {-3, 44},  {-11, 52}, {-20, 57}, {-27, 59},
    {-63, 59}, {-57, 28}, {-33, 28}, {-27, 23}, {-16, -31}, {-10, -42}, {2, -53}};

// The ring is cut away inside the gear's outline grown by this much, so it passes behind the gear with a
// gap. kGearHoleSize covers the ring at every position and rotation of the gear.
constexpr double kGearGap = kInnerLineThickness / 2.0 + 6.0;
constexpr double kGearHoleSize = 1200.0;
constexpr int kGearCorners = kGearTeeth * 4;

constexpr double kPi = 3.14159265358979323846;

// The timeline counts positions from 0 to kLastPosition: a pause, the gear leaving and the text
// arriving, a pause with the status dots, and the same motion in reverse.
constexpr double kStartDelayMs = 1500.0;
constexpr double kFirstPauseMs = 670.0;
constexpr double kPositionMs = 30.0;
constexpr double kLastPosition = 78.0;
constexpr double kMotionMs = (kLastPosition - 1.0) * kPositionMs;
constexpr double kHoldStartMs = kFirstPauseMs + kMotionMs;
constexpr double kHoldMs = 2400.0;
constexpr double kEndMs = kHoldStartMs + kHoldMs + kMotionMs;
// The logo fades in at the start of the first pause and fades out after the motion ends.
constexpr double kFadeInMs = 450.0;
constexpr double kFadeOutMs = 600.0;
constexpr double kDotsStepMs = 260.0;

// Canvas x at evenly spaced timeline positions.
constexpr std::int16_t kGearX[] = {150, 144, 130, 104, 68, 24, -20, -66, -100, -130};
constexpr double kGearXFirstPosition = 16.0;
constexpr double kGearXStep = 4.0;
constexpr std::int16_t kTextX[] = {328, 274, 226, 187, 154, 127, 106, 89, 78, 69, 64, 61, 60, 59};
constexpr double kTextXFirstPosition = 52.0;
constexpr double kTextXStep = 2.0;

// The gear rolls without slipping on a circle of this radius.
constexpr double kGearRollRadius = 121.5;
constexpr double kGearGrowFirstPosition = 4.0;
constexpr double kGearGrowLastPosition = 12.0;
constexpr double kGearGrownScale = 1.06;
constexpr double kBandFadeFirstPosition = 20.0;
constexpr double kBandFadeLength = 34.0;

constexpr double kTitleY = 82.0;
constexpr double kTitleSize = 80.0;
constexpr double kStatusY = 160.0;
constexpr double kStatusSize = 40.0;
constexpr double kTextGutter = 2.0;
// Final canvas x of the text's left edge: right of the gear outline left in the ring, so the text runs
// from there through the opening of the faded band and does not cover the outline.
constexpr double kTextLeft = -80.0;
constexpr const char* kStatusTexts[] = {"Booting...", "Booting", "Booting.", "Booting.."};

constexpr std::uint32_t kCreateAttempts = 600;

[[nodiscard]] double positionAt(double ms) noexcept {
    if (ms < kFirstPauseMs) {
        return 0.0;
    }
    if (ms < kHoldStartMs) {
        return 1.0 + (ms - kFirstPauseMs) / kPositionMs;
    }
    if (ms < kHoldStartMs + kHoldMs) {
        return kLastPosition;
    }
    return (std::max)(0.0, kLastPosition - (ms - kHoldStartMs - kHoldMs) / kPositionMs);
}

// Smoothstep: starts and ends with zero speed, so the fades have no visible start or stop.
[[nodiscard]] double easeInOut(double t) noexcept {
    return t * t * (3.0 - 2.0 * t);
}

template <std::size_t Count>
[[nodiscard]] double readTable(
    const std::int16_t (&table)[Count],
    double firstPosition,
    double step,
    double position) noexcept {
    const double index = (std::clamp)(
        (position - firstPosition) / step, 0.0, static_cast<double>(Count - 1));
    const auto low = (std::min)(static_cast<std::size_t>(index), Count - 2);
    const double blend = index - static_cast<double>(low);
    return table[low] + (table[low + 1] - table[low]) * blend;
}

[[nodiscard]] bool addSprite(const xscal::Value& parent, const xscal::Value& sprite) noexcept {
    return sprite.type() == XSCAL_MOVIE_TYPE_DISPLAY_OBJECT && parent.call("addChild", sprite).valid();
}

void lineTo(const xscal::Value& graphics, double x, double y) noexcept {
    graphics.call("lineTo", x, y);
}

// scaleMode "normal" thins the lines with the logo's scale, so they keep their width relative to the
// logo at every screen size.
void setLineStyle(const xscal::Value& graphics, double thickness) noexcept {
    graphics.call(
        "lineStyle",
        thickness,
        kLineColor,
        1.0,
        false,
        static_cast<const char*>("normal"),
        static_cast<const char*>("round"),
        static_cast<const char*>("round"));
}

void strokePolygon(
    const xscal::Value& graphics,
    const std::int8_t (*points)[2],
    std::size_t count) noexcept {
    graphics.call("moveTo", static_cast<double>(points[0][0]), static_cast<double>(points[0][1]));
    for (std::size_t index = 1; index < count; ++index) {
        lineTo(graphics, points[index][0], points[index][1]);
    }
    lineTo(graphics, points[0][0], points[0][1]);
}

void drawArc(const xscal::Value& graphics, double firstDegrees, double lastDegrees) noexcept {
    for (double degrees = firstDegrees;; degrees += kArcStepDegrees) {
        const double radians = (std::min)(degrees, lastDegrees) * kPi / 180.0;
        lineTo(graphics, kRingRadius * std::cos(radians), kRingRadius * std::sin(radians));
        if (degrees >= lastDegrees) {
            return;
        }
    }
}

struct Point {
    double x;
    double y;
};

// Corner of the gear outline grown by offset, in order of increasing angle, which is clockwise on screen.
[[nodiscard]] Point gearCorner(int corner, double offset) noexcept {
    const double body = kGearBodyRadius + offset;
    const double tip = kGearTipRadius + offset;
    const double halfWidth = kGearToothHalfWidth + offset;
    const double toothAngle = std::asin(halfWidth / body);
    const double angle = (corner / 4) * 2.0 * kPi / kGearTeeth;
    const double cosine = std::cos(angle);
    const double sine = std::sin(angle);
    switch (corner % 4) {
    case 0:
        return {body * std::cos(angle - toothAngle), body * std::sin(angle - toothAngle)};
    case 1:
        return {tip * cosine + halfWidth * sine, tip * sine - halfWidth * cosine};
    case 2:
        return {tip * cosine - halfWidth * sine, tip * sine + halfWidth * cosine};
    default:
        return {body * std::cos(angle + toothAngle), body * std::sin(angle + toothAngle)};
    }
}

void drawGear(const xscal::Value& graphics) noexcept {
    const Point start = gearCorner(0, 0.0);
    graphics.call("moveTo", start.x, start.y);
    for (int corner = 1; corner < kGearCorners; ++corner) {
        const Point point = gearCorner(corner, 0.0);
        lineTo(graphics, point.x, point.y);
    }
    lineTo(graphics, start.x, start.y);
}

// A filled square with the grown gear outline cut out of it. The outline runs counterclockwise against
// the clockwise square, so the cut-out stays empty under both the even-odd and the nonzero fill rule.
void drawGearHole(const xscal::Value& graphics) noexcept {
    graphics.call("beginFill", kLineColor, 1.0);
    graphics.call("drawRect", -kGearHoleSize / 2.0, -kGearHoleSize / 2.0, kGearHoleSize, kGearHoleSize);
    const Point start = gearCorner(0, kGearGap);
    graphics.call("moveTo", start.x, start.y);
    for (int corner = kGearCorners - 1; corner > 0; --corner) {
        const Point point = gearCorner(corner, kGearGap);
        lineTo(graphics, point.x, point.y);
    }
    lineTo(graphics, start.x, start.y);
    graphics.call("endFill");
}

// The band rectangle, or with cutOut the gear hole square with the band rectangle cut out of it. The
// cut-out runs counterclockwise against the clockwise square, as in drawGearHole.
void drawBandMask(const xscal::Value& graphics, bool cutOut) noexcept {
    graphics.call("beginFill", kLineColor, 1.0);
    if (!cutOut) {
        graphics.call(
            "drawRect", kBandLeft, -kBandHalfHeight, kBandRight - kBandLeft, 2.0 * kBandHalfHeight);
    } else {
        graphics.call(
            "drawRect", -kGearHoleSize / 2.0, -kGearHoleSize / 2.0, kGearHoleSize, kGearHoleSize);
        graphics.call("moveTo", kBandLeft, -kBandHalfHeight);
        lineTo(graphics, kBandLeft, kBandHalfHeight);
        lineTo(graphics, kBandRight, kBandHalfHeight);
        lineTo(graphics, kBandRight, -kBandHalfHeight);
        lineTo(graphics, kBandLeft, -kBandHalfHeight);
    }
    graphics.call("endFill");
}

// The game's fonts draw boxes unless setTextFormat follows every change of text. It gets a newly built
// format, as in CoreModule::AddVersionText; the value read back from field.defaultTextFormat is not used.
[[nodiscard]] bool setFieldText(
    const xscal::Movie& movie,
    const xscal::Value& field,
    const char* text,
    double size) noexcept {
    const xscal::Value format = movie.get("root1.Menu_mc.VersionText_tf").get("defaultTextFormat");
    return format.isObject() &&
        format.set("font", static_cast<const char*>("$MAIN_Font")) &&
        format.set("bold", false) &&
        format.set("size", size) &&
        format.set("align", static_cast<const char*>("left")) &&
        field.set("defaultTextFormat", format) &&
        field.set("text", text) &&
        field.set("embedFonts", false) &&
        field.setTextFormat(format) &&
        field.set("textColor", kLineColor);
}

[[nodiscard]] bool addText(
    const xscal::Movie& movie,
    const xscal::Value& parent,
    const xscal::Value& field,
    const char* text,
    double y,
    double size) noexcept {
    const xscal::Value styleText = movie.get("root1.Menu_mc.SplashScreenHolder_mc.SplashScreenText_tf");
    return styleText.isObject() &&
        field.type() == XSCAL_MOVIE_TYPE_DISPLAY_OBJECT &&
        field.set("y", y - kCenter) &&
        field.set("width", kCanvasSize) &&
        field.set("height", size * 1.5) &&
        field.set("selectable", false) &&
        field.set("mouseEnabled", false) &&
        setFieldText(movie, field, text, size) &&
        field.set("antiAliasType", styleText.get("antiAliasType")) &&
        parent.call("addChild", field).valid();
}

class LogoAnimationPatch final : public xscal::MoviePatch {
public:
    LogoAnimationPatch() : MoviePatch("mainmenu.swf", wantFrames) {}

    void onLoad(xscal::Movie& movie) override {
        movieIdentity_ = movie.identity();
        step_ = Step::Create;
        createAttempts_ = 0;
    }

    void onUnload(xscal::Movie& movie) override {
        if (movie.identity() != movieIdentity_) {
            return;
        }
        dropRefs(movie);
        movieIdentity_ = 0;
    }

    void onFrame(xscal::Movie& movie) override {
        if (movieIdentity_ == 0 || movie.identity() != movieIdentity_) {
            return;
        }
        switch (step_) {
        case Step::Create:
            if (createLogo(movie)) {
                startTime_ = std::chrono::steady_clock::now();
                step_ = Step::Wait;
            } else if (++createAttempts_ == kCreateAttempts) {
                step_ = Step::ShowText;
            }
            break;
        case Step::Wait: {
            const std::chrono::duration<double, std::milli> elapsed =
                std::chrono::steady_clock::now() - startTime_;
            if (elapsed.count() >= kStartDelayMs) {
                (void)movie.load(logoRef_).set("visible", true);
                startTime_ = std::chrono::steady_clock::now();
                step_ = Step::Play;
            }
            break;
        }
        case Step::Play: {
            const std::chrono::duration<double, std::milli> elapsed =
                std::chrono::steady_clock::now() - startTime_;
            if (elapsed.count() >= kEndMs + kFadeOutMs) {
                (void)movie.get("root1.Menu_mc").call("removeChild", movie.load(logoRef_));
                dropRefs(movie);
                step_ = Step::ShowText;
            } else {
                moveLogo(movie, elapsed.count());
            }
            break;
        }
        case Step::ShowText:
            showVersionBlock(movie);
            break;
        case Step::Done:
            break;
        }
    }

private:
    enum class Step : std::uint8_t { Create, Wait, Play, ShowText, Done };

    // CoreModule may add the block after the animation ended, so this repeats until the block exists.
    void showVersionBlock(const xscal::Movie& movie) {
        const xscal::Value block =
            movie.get("root1.Menu_mc").call("getChildByName", kVersionBlockName);
        if (block.isObject() && block.set("visible", true)) {
            step_ = Step::Done;
        }
    }

    // The logo joins the menu after all of its parts exist, so a retry does not leave a partial logo.
    [[nodiscard]] bool createLogo(const xscal::Movie& movie) {
        const xscal::Value menu = movie.get("root1.Menu_mc");
        xscal::Value logo = movie.create("flash.display.Sprite");
        if (!menu.isObject() || logo.type() != XSCAL_MOVIE_TYPE_DISPLAY_OBJECT) {
            return false;
        }
        xscal::Value content = movie.create("flash.display.Sprite");
        const xscal::Value canvasMask = movie.create("flash.display.Sprite");
        xscal::Value rings = movie.create("flash.display.Sprite");
        xscal::Value ring = movie.create("flash.display.Sprite");
        xscal::Value band = movie.create("flash.display.Sprite");
        const xscal::Value ringMask = movie.create("flash.display.Sprite");
        const xscal::Value bandMask = movie.create("flash.display.Sprite");
        xscal::Value gearHole = movie.create("flash.display.Sprite");
        xscal::Value gear = movie.create("flash.display.Sprite");
        if (!addSprite(logo, content) || !addSprite(logo, canvasMask) || !addSprite(content, rings) ||
            !addSprite(rings, ring) || !addSprite(rings, band) || !addSprite(rings, ringMask) ||
            !addSprite(rings, bandMask) || !addSprite(content, gearHole) ||
            !addSprite(content, gear)) {
            return false;
        }
        drawGearHole(gearHole.get("graphics"));
        drawBandMask(ringMask.get("graphics"), true);
        drawBandMask(bandMask.get("graphics"), false);

        // The gear and the text move past the edges of the canvas.
        const xscal::Value maskGraphics = canvasMask.get("graphics");
        maskGraphics.call("beginFill", kLineColor, 1.0);
        maskGraphics.call("drawRect", -kCenter, -kCenter, kCanvasSize, kCanvasSize);
        maskGraphics.call("endFill");

        const double bandDegrees =
            std::asin(kBandHalfHeight / kRingRadius) * 180.0 / kPi;
        const double bandRadians = bandDegrees * kPi / 180.0;
        const xscal::Value ringGraphics = ring.get("graphics");
        setLineStyle(ringGraphics, kRingLineThickness);
        ringGraphics.call(
            "moveTo", kRingRadius * std::cos(bandRadians), kRingRadius * std::sin(bandRadians));
        drawArc(ringGraphics, bandDegrees, 360.0 - bandDegrees);
        setLineStyle(ringGraphics, kInnerLineThickness);
        drawGear(ringGraphics);

        const xscal::Value bandGraphics = band.get("graphics");
        setLineStyle(bandGraphics, kRingLineThickness);
        bandGraphics.call(
            "moveTo", kRingRadius * std::cos(-bandRadians), kRingRadius * std::sin(-bandRadians));
        drawArc(bandGraphics, -bandDegrees, bandDegrees);
        setLineStyle(bandGraphics, kInnerLineThickness);
        drawGear(bandGraphics);

        const xscal::Value gearGraphics = gear.get("graphics");
        setLineStyle(gearGraphics, kInnerLineThickness);
        drawGear(gearGraphics);
        strokePolygon(gearGraphics, kFOutline, std::size(kFOutline));

        xscal::Value title = movie.create("flash.text.TextField");
        xscal::Value status = movie.create("flash.text.TextField");
        if (!addText(movie, content, title, "xScal", kTitleY, kTitleSize) ||
            !addText(movie, content, status, kStatusTexts[0], kStatusY, kStatusSize)) {
            return false;
        }

        // kTextX ends at the left edge of the GIF's text, moved here to kTextLeft. The widths depend on the
        // game's font, so the status is centered under the title from the measured widths.
        double titleWidth{};
        double statusWidth{};
        if (!title.get("textWidth").read(titleWidth) || !status.get("textWidth").read(statusWidth)) {
            return false;
        }
        textShift_ = kTextLeft + kCenter - kTextX[std::size(kTextX) - 1];
        statusOffset_ = (titleWidth - statusWidth) / 2.0;

        const double logoScale = kLogoSize / kCanvasSize;
        const bool placed = logo.set("x", kLogoInset + kLogoSize / 2.0) &&
            logo.set("y", kMenuHeight - kLogoInset - kLogoSize / 2.0) &&
            logo.set("scaleX", logoScale) &&
            logo.set("scaleY", logoScale) &&
            logo.set("mouseEnabled", false) &&
            logo.set("mouseChildren", false) &&
            logo.set("visible", false);
        if (!placed) {
            return false;
        }

        // masks last, a failed create shouldn't leave masked sprites around
        if (!content.set("mask", canvasMask) || !rings.set("mask", gearHole) ||
            !ring.set("mask", ringMask) || !band.set("mask", bandMask)) {
            (void)content.remove("mask");
            (void)rings.remove("mask");
            (void)ring.remove("mask");
            (void)band.remove("mask");
            return false;
        }

        logoRef_ = movie.retain(std::move(logo));
        contentRef_ = movie.retain(std::move(content));
        ringsRef_ = movie.retain(std::move(rings));
        ringRef_ = movie.retain(std::move(ring));
        bandRef_ = movie.retain(std::move(band));
        gearRef_ = movie.retain(std::move(gear));
        gearHoleRef_ = movie.retain(std::move(gearHole));
        titleRef_ = movie.retain(std::move(title));
        statusRef_ = movie.retain(std::move(status));
        statusIndex_ = 0;
        if (!logoRef_ || !contentRef_ || !ringsRef_ || !ringRef_ || !bandRef_ || !gearRef_ ||
            !gearHoleRef_ || !titleRef_ || !statusRef_) {
            dropRefs(movie);
            return false;
        }
        moveLogo(movie, 0.0);
        if (!menu.call("addChild", movie.load(logoRef_)).valid()) {
            dropRefs(movie);
            return false;
        }
        return true;
    }

    void moveLogo(const xscal::Movie& movie, double ms) {
        const double position = positionAt(ms);

        const double fadeIn = (std::min)(ms / kFadeInMs, 1.0);
        const double fadeOut = 1.0 - (std::clamp)((ms - kEndMs) / kFadeOutMs, 0.0, 1.0);
        (void)movie.load(logoRef_).set("alpha", easeInOut(fadeIn) * easeInOut(fadeOut));

        const double gearX = readTable(kGearX, kGearXFirstPosition, kGearXStep, position);
        const double growth = (std::clamp)(
            (position - kGearGrowFirstPosition) / (kGearGrowLastPosition - kGearGrowFirstPosition),
            0.0,
            1.0);
        const double gearScale = 1.0 + (kGearGrownScale - 1.0) * growth;
        const double gearRotation = (gearX - kCenter) / kGearRollRadius * 180.0 / kPi;
        for (const xscal::Ref* ref : {&gearRef_, &gearHoleRef_}) {
            const xscal::Value sprite = movie.load(*ref);
            (void)sprite.set("x", gearX - kCenter);
            (void)sprite.set("rotation", gearRotation);
            (void)sprite.set("scaleX", gearScale);
            (void)sprite.set("scaleY", gearScale);
        }

        const double bandAlpha =
            1.0 - easeInOut((std::clamp)((position - kBandFadeFirstPosition) / kBandFadeLength, 0.0, 1.0));
        (void)movie.load(bandRef_).set("alpha", bandAlpha);

        const double textX =
            readTable(kTextX, kTextXFirstPosition, kTextXStep, position) + textShift_ - kCenter;
        (void)movie.load(titleRef_).set("x", textX - kTextGutter);
        const xscal::Value status = movie.load(statusRef_);
        (void)status.set("x", textX + statusOffset_ - kTextGutter);

        // The dots restart from an empty row, one step after the hold begins.
        std::size_t statusIndex = 0;
        if (ms >= kHoldStartMs && ms < kHoldStartMs + kHoldMs) {
            const auto steps = static_cast<std::size_t>((ms - kHoldStartMs) / kDotsStepMs);
            statusIndex = steps % std::size(kStatusTexts);
        }
        if (statusIndex != statusIndex_ &&
            setFieldText(movie, status, kStatusTexts[statusIndex], kStatusSize)) {
            statusIndex_ = statusIndex;
        }
    }

    // collecting these with masks still set wrecked the Scaleform heap (crash at HUD load)
    void clearMasks(const xscal::Movie& movie) {
        for (const xscal::Ref* ref : {&contentRef_, &ringsRef_, &ringRef_, &bandRef_}) {
            if (*ref) {
                (void)movie.load(*ref).remove("mask");
            }
        }
    }

    void dropRefs(const xscal::Movie& movie) {
        clearMasks(movie);
        movie.drop(logoRef_);
        movie.drop(contentRef_);
        movie.drop(ringsRef_);
        movie.drop(ringRef_);
        movie.drop(bandRef_);
        movie.drop(gearRef_);
        movie.drop(gearHoleRef_);
        movie.drop(titleRef_);
        movie.drop(statusRef_);
        logoRef_ = {};
        contentRef_ = {};
        ringsRef_ = {};
        ringRef_ = {};
        bandRef_ = {};
        gearRef_ = {};
        gearHoleRef_ = {};
        titleRef_ = {};
        statusRef_ = {};
    }

    // movie.identity() of the open menu movie, 0 when none.
    std::uintptr_t movieIdentity_{};
    Step step_{Step::Create};
    std::uint32_t createAttempts_{};
    std::chrono::steady_clock::time_point startTime_{};
    std::size_t statusIndex_{};
    double textShift_{};
    double statusOffset_{};
    xscal::Ref logoRef_;
    xscal::Ref contentRef_;
    xscal::Ref ringsRef_;
    xscal::Ref ringRef_;
    xscal::Ref bandRef_;
    xscal::Ref gearRef_;
    xscal::Ref gearHoleRef_;
    xscal::Ref titleRef_;
    xscal::Ref statusRef_;
};

LogoAnimationPatch logoAnimationPatch;

}  // namespace

void InstallLogoAnimation() noexcept {
    (void)logoAnimationPatch.install(movieapi::Interface());
}

}  // namespace sf::modules
