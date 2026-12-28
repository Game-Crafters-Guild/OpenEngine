// A bubble and its PopoverArrow paint as one shape: each pixel gets the fill once and the border once over it.
// The pins render the real UI shader in a game's translucent card colors, where a second coverage shows as another tone.

#include "IsolatedUIFixture.h"
#include "UIPixelReadback.h"

#include "Types/Color.h"
#include "UI/UITargetSpace.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::UITesting::IsolatedUIFixture;
using GameEngine::UITesting::PixelAt;
using GameEngine::UITesting::RenderUiToBytes;
using GameEngine::UITesting::Rgb;
using namespace GameEngine;

namespace
{

// The backdrop, the bubble's fill and its border, as the CSS below gives them. The alphas are 0.64
// and 0.13 as the style stores them, in bytes 163 and 33.
constexpr ColorSRGB kBackdrop = {64.0f / 255.0f, 128.0f / 255.0f, 192.0f / 255.0f, 1.0f};
constexpr ColorSRGB kFill = {13.0f / 255.0f, 15.0f / 255.0f, 19.0f / 255.0f, 163.0f / 255.0f};
constexpr ColorSRGB kStroke = {1.0f, 1.0f, 1.0f, 33.0f / 255.0f};

// The colors of one bubble, and the CSS that gives them over the CSS below.
struct BubbleColors
{
    const char* Name;
    ColorSRGB Fill;
    ColorSRGB Stroke;
    const char* Css;
};

constexpr BubbleColors kTranslucent = {"translucent", kFill, kStroke, ""};
constexpr BubbleColors kOpaque = {"opaque", {13.0f / 255.0f, 15.0f / 255.0f, 19.0f / 255.0f, 1.0f},
                                  {1.0f, 1.0f, 1.0f, 1.0f},
                                  "background-color: rgb(13, 15, 19); border-color: rgb(255, 255, 255); "};

// The arrow of every bubble: 20 px from the bubble's outer edge to the tip, 40 px wide on that
// edge, so its sides are at 45 degrees. Logical px.
constexpr float kArrowHeight = 20.0f;
constexpr float kArrowHalfBase = 20.0f;

// The content scales of 100, 125 and 150 percent. Every edge line and tip below is a multiple of
// 4 logical px, so each is on a pixel boundary at each scale.
constexpr float kScales[] = {1.0f, 1.25f, 1.5f};

enum class Side
{
    Up,
    Down,
    Left,
    Right,
};

// One bubble with its arrow. `EdgeLine` is the bubble's outer edge that the arrow sits on (a y for
// Up and Down, an x for Left and Right); `TipAlong` is the tip's x (Up, Down) or y (Left, Right).
// Logical px.
struct BubbleCase
{
    const char* Name;
    Side Direction;
    float EdgeLine;
    float TipAlong;
};

// Four 160 x 100 bubbles, one arrow each, inside the 533 x 400 logical px that the 800 x 600
// readback holds at 150 percent. The bubbles' corners are multiples of 4 too: the painter snaps a
// box to whole device pixels, and the tip moves with the box.
constexpr std::array<BubbleCase, 4> kCases = {{
    {"up", Side::Up, 40.0f, 120.0f},
    {"down", Side::Down, 140.0f, 340.0f},
    {"left", Side::Left, 60.0f, 248.0f},
    {"right", Side::Right, 420.0f, 248.0f},
}};

// The left and right arrows' tips, down from the bubble's top edge.
constexpr int kSideTipFromTop = 48;

constexpr char kXml[] = R"(<uielement id="root">
  <uielement id="bubble-up" class="bubble"><PopoverArrow id="arrow-up" side="up"/></uielement>
  <uielement id="bubble-down" class="bubble"><PopoverArrow id="arrow-down" side="down"/></uielement>
  <uielement id="bubble-left" class="bubble"><PopoverArrow id="arrow-left" side="left"/></uielement>
  <uielement id="bubble-right" class="bubble"><PopoverArrow id="arrow-right" side="right"/></uielement>
</uielement>)";

std::string BubbleCss(int border, int radius, const char* extraBubbleCss)
{
    std::string css = R"(
#root { width: 800px; height: 600px; background-color: #4080c0; }
.bubble { position: absolute; width: 160px; height: 100px; background-color: rgba(13, 15, 19, 0.64);
          border-color: rgba(255, 255, 255, 0.13); border-style: solid; )";
    css += "border-radius: " + std::to_string(radius) + "px; border-width: " + std::to_string(border) + "px; " +
           extraBubbleCss + " }\n";
    return css;
}

// The arrow boxes are placed from the bubble's padding box: each is the arrow's height deep, its
// near edge on the bubble's outer edge (the border out from the padding box), and the arrow's base wide.
std::string MakeCss(int border, const char* extraBubbleCss)
{
    const int height = static_cast<int>(kArrowHeight);
    // From the padding box's start to the arrow box's near edge on the bubble's outer edge.
    const int outward = height + border;
    const int farSide = (160 - 2 * border) + border;
    const int farBottom = (100 - 2 * border) + border;
    // From the padding box's start to the arrow box: the up and down tips at the middle of the
    // edge, the left and right tips kSideTipFromTop down.
    const int alongWidth = static_cast<int>(80.0f - kArrowHalfBase) - border;
    const int alongHeight = kSideTipFromTop - static_cast<int>(kArrowHalfBase) - border;
    std::string css = BubbleCss(border, 6, extraBubbleCss);
    css += "#bubble-up { left: 40px; top: 40px; }\n#bubble-down { left: 260px; top: 40px; }\n";
    css += "#bubble-left { left: 60px; top: 200px; }\n#bubble-right { left: 260px; top: 200px; }\n";
    const std::string across = std::to_string(static_cast<int>(2.0f * kArrowHalfBase));
    const std::string deep = std::to_string(height);
    css += "#arrow-up { position: absolute; left: " + std::to_string(alongWidth) + "px; top: -" +
           std::to_string(outward) + "px; width: " + across + "px; height: " + deep + "px; }\n";
    css += "#arrow-down { position: absolute; left: " + std::to_string(alongWidth) +
           "px; top: " + std::to_string(farBottom) + "px; width: " + across + "px; height: " + deep + "px; }\n";
    css += "#arrow-left { position: absolute; top: " + std::to_string(alongHeight) + "px; left: -" +
           std::to_string(outward) + "px; width: " + deep + "px; height: " + across + "px; }\n";
    css += "#arrow-right { position: absolute; top: " + std::to_string(alongHeight) +
           "px; left: " + std::to_string(farSide) + "px; width: " + deep + "px; height: " + across + "px; }\n";
    return css;
}

// The pixel at `along` physical px from the tip along the edge and `out` physical px past the
// outer edge. Both are half-integers here, so the point is a pixel center.
Rgb SampleAt(const std::vector<uint8_t>& pixels, const BubbleCase& bubble, float scale, float along, float out)
{
    const float edge = bubble.EdgeLine * scale;
    const float tip = bubble.TipAlong * scale;
    float x = 0.0f;
    float y = 0.0f;
    switch (bubble.Direction)
    {
    case Side::Up:
        x = tip + along;
        y = edge - out;
        break;
    case Side::Down:
        x = tip + along;
        y = edge + out;
        break;
    case Side::Left:
        x = edge - out;
        y = tip + along;
        break;
    case Side::Right:
        x = edge + out;
        y = tip + along;
        break;
    }
    return PixelAt(pixels, static_cast<uint32_t>(std::floor(x)), static_cast<uint32_t>(std::floor(y)));
}

// The painted border width in physical px: whole device pixels, at least one
// (SnapBorderWidth in UIManager_PrimitiveGen.cpp).
float PaintedBorder(float scale, float border)
{
    return std::max(1.0f, std::floor(border * scale));
}

// A pixel center, `out` physical px past the bubble's edge, whose pixel lies wholly in the outline
// on the arrow's side: between the side's outer line and that line moved in by the border. None
// when the border is too narrow for a whole pixel. Distance from the tip along the edge.
std::optional<float> OnTheArrowsSide(float scale, float border, float out)
{
    const float height = kArrowHeight * scale;
    const float halfBase = kArrowHalfBase * scale;
    const float sideLength = std::sqrt(height * height + halfBase * halfBase);
    // Along the edge, a perpendicular distance d is d * sideLength / height.
    const float perAlong = sideLength / height;
    const float outerLine = halfBase * (height - out) / height;
    const float innerLine = outerLine - PaintedBorder(scale, border) * perAlong;
    const float center = std::floor(outerLine - 0.5f * perAlong - 0.5f) + 0.5f;
    if (center < innerLine + 0.5f * perAlong)
        return std::nullopt;
    return center;
}

// `source` over the opaque `below`, sRGB-encoded as the UI blends it.
ColorSRGB Over(const ColorSRGB& source, const ColorSRGB& below)
{
    const float a = source.a;
    return {source.r * a + below.r * (1.0f - a), source.g * a + below.g * (1.0f - a),
            source.b * a + below.b * (1.0f - a), 1.0f};
}

// The fill once over the backdrop, and the border once over that.
ColorSRGB FillOnce()
{
    return Over(kFill, kBackdrop);
}

ColorSRGB StrokeOnce()
{
    return Over(kStroke, FillOnce());
}

// A color channel as the byte the readback holds.
float Byte(float channel)
{
    return channel * 255.0f;
}

void ExpectNear(const Rgb& pixel, const ColorSRGB& expected, const std::string& what)
{
    constexpr float kQuantization = 1.0f;
    EXPECT_NEAR(pixel.R, Byte(expected.r), kQuantization) << what;
    EXPECT_NEAR(pixel.G, Byte(expected.g), kQuantization) << what;
    EXPECT_NEAR(pixel.B, Byte(expected.b), kQuantization) << what;
}

// True when the pixel shows `expected` within the readback's quantization.
bool IsNear(const Rgb& pixel, const ColorSRGB& expected)
{
    constexpr float kQuantization = 1.0f;
    return std::abs(pixel.R - Byte(expected.r)) <= kQuantization &&
           std::abs(pixel.G - Byte(expected.g)) <= kQuantization &&
           std::abs(pixel.B - Byte(expected.b)) <= kQuantization;
}

std::string Trace(float scale, int border)
{
    return "scale " + std::to_string(static_cast<int>(scale * 100.0f)) + "%, border " + std::to_string(border) +
           " px";
}

// Renders the layout. False when there is no device (the caller skips) or the render failed.
bool Render(IsolatedUIFixture& fixture, float scale, const char* xml, const std::string& css,
            std::vector<uint8_t>& pixels)
{
    const bool built = fixture.Build(scale, xml, css);
    if (!fixture.DeviceAvailable())
        return false;
    EXPECT_TRUE(built) << fixture.Diagnostic();
    pixels = RenderUiToBytes(fixture.Manager(), UI::UITargetSpace::EncodedSrgb());
    EXPECT_FALSE(pixels.empty()) << "the render produced no pixels";
    return built && !pixels.empty();
}

} // namespace

// Inside the bubble, inside the arrow and on every row of the arrow's base, where the bubble's border
// would be, a pixel shows the fill once over the backdrop: no border line across the base and no second
// fill where the two meet. On each side, at each scale, for no border and borders of 1, 2 and 4 px.
TEST(BubbleOutlineComposite, TheBubbleAndItsArrowShowTheFillOnceAndNoLineAcrossTheBase)
{
    for (const float scale : kScales)
    {
        for (const int border : {0, 1, 2, 4})
        {
            SCOPED_TRACE(Trace(scale, border));
            IsolatedUIFixture fixture;
            std::vector<uint8_t> pixels;
            if (!Render(fixture, scale, kXml, MakeCss(border, ""), pixels))
            {
                if (!fixture.DeviceAvailable())
                    GTEST_SKIP() << "No Vulkan device available";
                return;
            }
            ASSERT_EQ(PixelAt(pixels, 8, 8).R, 64) << "the backdrop holds its byte";

            for (const BubbleCase& bubble : kCases)
            {
                SCOPED_TRACE(bubble.Name);
                ExpectNear(SampleAt(pixels, bubble, scale, 0.5f, -40.5f), FillOnce(), "inside the bubble");
                ExpectNear(SampleAt(pixels, bubble, scale, 0.5f, 8.5f), FillOnce(), "inside the arrow");
                const int rows = static_cast<int>(PaintedBorder(scale, static_cast<float>(border)));
                for (int row = 0; row < rows; ++row)
                    ExpectNear(SampleAt(pixels, bubble, scale, 0.5f, -0.5f - row), FillOnce(),
                               "on the arrow's base, row " + std::to_string(row));
                ExpectNear(SampleAt(pixels, bubble, scale, -4.5f, 0.5f), FillOnce(), "inside the arrow, by its base");
            }
        }
    }
}

// The outline runs round the bubble and its arrow once: at the two joins of the arrow's sides with
// the bubble's edge, and on the arrow's sides, a pixel shows the border once over the fill once.
TEST(BubbleOutlineComposite, TheOutlineShowsTheBorderOnceAtTheJoinsAndOnTheArrowsSides)
{
    for (const float scale : kScales)
    {
        for (const int border : {1, 2, 4})
        {
            SCOPED_TRACE(Trace(scale, border));
            IsolatedUIFixture fixture;
            std::vector<uint8_t> pixels;
            if (!Render(fixture, scale, kXml, MakeCss(border, ""), pixels))
            {
                if (!fixture.DeviceAvailable())
                    GTEST_SKIP() << "No Vulkan device available";
                return;
            }

            // The joins: the first pixel inside the bubble's outer edge, just past each end of the base.
            const float join = kArrowHalfBase * scale + 0.5f;
            const std::optional<float> onSide = OnTheArrowsSide(scale, static_cast<float>(border), 9.5f);
            if (border >= 2)
                ASSERT_TRUE(onSide) << "a border of 2 px or more has a whole pixel on the arrow's side";
            for (const BubbleCase& bubble : kCases)
            {
                SCOPED_TRACE(bubble.Name);
                ExpectNear(SampleAt(pixels, bubble, scale, -join, -0.5f), StrokeOnce(), "the first join");
                ExpectNear(SampleAt(pixels, bubble, scale, join, -0.5f), StrokeOnce(), "the second join");
                ExpectNear(SampleAt(pixels, bubble, scale, 40.0f * scale + 0.5f, -0.5f), StrokeOnce(),
                           "the bubble's border");
                if (!onSide)
                    continue;
                ExpectNear(SampleAt(pixels, bubble, scale, -*onSide, 9.5f), StrokeOnce(), "the arrow's first side");
                ExpectNear(SampleAt(pixels, bubble, scale, *onSide, 9.5f), StrokeOnce(), "the arrow's second side");
            }
        }
    }
}

// An arrow whose base starts where the bubble's rounded corner ends: the corner stays round, and
// the outline and the fill are each painted once by the corner.
TEST(BubbleOutlineComposite, AnArrowByARoundedCornerKeepsTheCornerAndOneOutline)
{
    // A 160 x 100 bubble at (40, 40) with an 8 px corner radius; the arrow points up, its base from
    // x = 48 (the corner's end) to 88, so its tip is at x = 68.
    constexpr char kCornerXml[] = R"(<uielement id="root">
  <uielement id="bubble" class="bubble"><PopoverArrow id="arrow" side="up"/></uielement>
</uielement>)";
    constexpr BubbleCase kCorner = {"corner", Side::Up, 40.0f, 68.0f};
    constexpr int kRadius = 8;

    for (const float scale : kScales)
    {
        for (const int border : {1, 2})
        {
            SCOPED_TRACE(Trace(scale, border));
            const int height = static_cast<int>(kArrowHeight);
            std::string css = BubbleCss(border, kRadius, "");
            css += "#bubble { left: 40px; top: 40px; }\n";
            css += "#arrow { position: absolute; left: " + std::to_string(kRadius - border) + "px; top: -" +
                   std::to_string(height + border) + "px; width: 40px; height: " + std::to_string(height) +
                   "px; }\n";
            IsolatedUIFixture fixture;
            std::vector<uint8_t> pixels;
            if (!Render(fixture, scale, kCornerXml, css, pixels))
            {
                if (!fixture.DeviceAvailable())
                    GTEST_SKIP() << "No Vulkan device available";
                return;
            }

            const uint32_t corner = static_cast<uint32_t>(40.0f * scale);
            const Rgb cornerPixel = PixelAt(pixels, corner, corner);
            EXPECT_NEAR(cornerPixel.R, Byte(kBackdrop.r), 1.0f) << "the rounded corner is filled";
            EXPECT_NEAR(cornerPixel.B, Byte(kBackdrop.b), 1.0f) << "the rounded corner is filled";
            const uint32_t leftBorderY = static_cast<uint32_t>(90.0f * scale);
            ExpectNear(PixelAt(pixels, corner, leftBorderY), StrokeOnce(), "the bubble's left border");
            ExpectNear(SampleAt(pixels, kCorner, scale, 0.5f, 8.5f), FillOnce(), "inside the arrow");
            const float halfwayToTheCorner = std::floor(kArrowHalfBase * scale * 0.5f) + 0.5f;
            ExpectNear(SampleAt(pixels, kCorner, scale, -halfwayToTheCorner, -0.5f), FillOnce(),
                       "on the arrow's base line, by the corner");
            if (const std::optional<float> onSide = OnTheArrowsSide(scale, static_cast<float>(border), 9.5f))
                ExpectNear(SampleAt(pixels, kCorner, scale, -*onSide, 9.5f), StrokeOnce(), "the side by the corner");
        }
    }
}

// A dotted or dashed bubble paints its pattern on its own edge and leaves out the arrow's base: no dot
// or dash crosses it. The arrow's two sides take a solid line in the border's color and width.
TEST(BubbleOutlineComposite, ADottedOrDashedBubblesArrowHasSolidSidesAndNoPatternAcrossItsBase)
{
    for (const char* borderStyle : {"dotted", "dashed"})
    {
        for (const BubbleColors& colors : {kTranslucent, kOpaque})
        {
            for (const float scale : kScales)
            {
                for (const int border : {1, 2, 4})
                {
                    SCOPED_TRACE(std::string(borderStyle) + ", " + colors.Name + ", " + Trace(scale, border));
                    const std::string css = std::string("border-style: ") + borderStyle + "; " + colors.Css;
                    IsolatedUIFixture fixture;
                    std::vector<uint8_t> pixels;
                    if (!Render(fixture, scale, kXml, MakeCss(border, css.c_str()), pixels))
                    {
                        if (!fixture.DeviceAvailable())
                            GTEST_SKIP() << "No Vulkan device available";
                        return;
                    }

                    const ColorSRGB fill = Over(colors.Fill, kBackdrop);
                    const ColorSRGB stroke = Over(colors.Stroke, fill);
                    const float halfBase = kArrowHalfBase * scale;
                    const int rows = static_cast<int>(PaintedBorder(scale, static_cast<float>(border)));
                    const std::optional<float> onSide = OnTheArrowsSide(scale, static_cast<float>(border), 9.5f);
                    for (const BubbleCase& bubble : kCases)
                    {
                        SCOPED_TRACE(bubble.Name);
                        // Every pixel of the border band under the base, short of the two joins.
                        int crossings = 0;
                        for (int row = 0; row < rows; ++row)
                        {
                            for (float along = std::floor(1.0f - halfBase) + 0.5f; along < halfBase - 1.0f; along += 1.0f)
                                crossings += IsNear(SampleAt(pixels, bubble, scale, along, -0.5f - row), fill) ? 0 : 1;
                        }
                        EXPECT_EQ(crossings, 0) << "pixels of a dot or dash on the arrow's base";
                        if (onSide)
                        {
                            ExpectNear(SampleAt(pixels, bubble, scale, -*onSide, 9.5f), stroke, "the arrow's first side");
                            ExpectNear(SampleAt(pixels, bubble, scale, *onSide, 9.5f), stroke, "the arrow's second side");
                        }
                        // The pattern still runs along the rest of the edge, on both sides of the base.
                        int patternPixels = 0;
                        for (float along = halfBase + 2.5f; along < 40.0f * scale; along += 1.0f)
                        {
                            patternPixels += IsNear(SampleAt(pixels, bubble, scale, along, -0.5f), fill) ? 0 : 1;
                            patternPixels += IsNear(SampleAt(pixels, bubble, scale, -along, -0.5f), fill) ? 0 : 1;
                        }
                        EXPECT_GT(patternPixels, 0) << "no dot or dash beside the arrow";
                    }
                }
            }
        }
    }
}

// The bubble's shadow goes round its arrow too: past the tip the backdrop is darker.
TEST(BubbleOutlineComposite, TheBubblesShadowGoesRoundItsArrow)
{
    for (const float scale : kScales)
    {
        SCOPED_TRACE(Trace(scale, 1));
        IsolatedUIFixture fixture;
        std::vector<uint8_t> pixels;
        if (!Render(fixture, scale, kXml, MakeCss(1, "box-shadow: 0px 0px 8px rgba(0, 0, 0, 0.8);"), pixels))
        {
            if (!fixture.DeviceAvailable())
                GTEST_SKIP() << "No Vulkan device available";
            return;
        }

        constexpr int kVisibleShadow = 8;
        for (const BubbleCase& bubble : kCases)
        {
            SCOPED_TRACE(bubble.Name);
            const Rgb pastTip = SampleAt(pixels, bubble, scale, 0.5f, kArrowHeight * scale + 2.5f);
            EXPECT_LT(pastTip.B, std::lround(Byte(kBackdrop.b)) - kVisibleShadow) << "no shadow past the arrow's tip";
        }
    }
}
