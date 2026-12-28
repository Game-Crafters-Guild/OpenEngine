// The outline of a joined shape: an arrow on a side in another color takes that side's color and
// width; a part under a non-uniform scale or a skew keeps the border's width on every side; a part at
// opacity 0 leaves the shape.

#include "JoinedShapePaint.h"

#include "Mathematics/Angle.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::UITesting::IsolatedUIFixture;
using GameEngine::UITesting::PixelAt;
using GameEngine::UITesting::Rgb;
using namespace GameEngine;
using namespace GameEngine::JoinedShapeTesting;

namespace
{

// An opaque card, so a ring pixel reads the border color itself.
constexpr ColorSRGB kOpaqueFill = {32.0f / 255.0f, 48.0f / 255.0f, 64.0f / 255.0f, 1.0f};
constexpr ColorSRGB kOpaqueRing = {224.0f / 255.0f, 224.0f / 255.0f, 224.0f / 255.0f, 1.0f};

// How much of a pixel `pixel` the ring covers, from 0 (the fill) to 1 (the ring), by its green channel.
float RingCoverage(const Rgb& pixel)
{
    return (pixel.G - kOpaqueFill.g * 255.0f) / ((kOpaqueRing.g - kOpaqueFill.g) * 255.0f);
}

// The ring's width that a scan of device pixels from (x0, y0) to (x1, y1) crosses: the sum of the ring's
// coverage of each pixel on the way, in device px along the scan.
float RingWidthAlong(const std::vector<uint8_t>& pixels, int x0, int y0, int x1, int y1)
{
    const int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    float width = 0.0f;
    for (int step = 0; step <= steps; ++step)
    {
        const int x = x0 + (x1 - x0) * step / std::max(steps, 1);
        const int y = y0 + (y1 - y0) * step / std::max(steps, 1);
        const float coverage = RingCoverage(PixelAt(pixels, static_cast<uint32_t>(x), static_cast<uint32_t>(y)));
        width += std::max(0.0f, coverage);
    }
    return width;
}

// Levels on each channel within which a pixel shows a color.
constexpr int kColorTolerance = 8;

// True when a pixel from (x0, y0) to (x1, y1) shows `color` within kColorTolerance on each channel.
bool ShowsAlong(const std::vector<uint8_t>& pixels, int x0, int y0, int x1, int y1, const Rgb& color)
{
    const int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    for (int step = 0; step <= steps; ++step)
    {
        const int x = x0 + (x1 - x0) * step / std::max(steps, 1);
        const int y = y0 + (y1 - y0) * step / std::max(steps, 1);
        const Rgb pixel = PixelAt(pixels, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
        if (std::abs(pixel.R - color.R) <= kColorTolerance && std::abs(pixel.G - color.G) <= kColorTolerance &&
            std::abs(pixel.B - color.B) <= kColorTolerance)
            return true;
    }
    return false;
}

} // namespace

// A card with a border in a different color on each side, 2 px on top and bottom and 4 px left and
// right, and an arrow on each side: each arrow's slanted sides show the color of the side it is on.
TEST(JoinedShapeRing, AnArrowOnASideInAnotherColorTakesThatSidesColor)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="card">)"
                            R"(<PopoverArrow id="up" side="up"/><PopoverArrow id="down" side="down"/>)"
                            R"(<PopoverArrow id="left" side="left"/><PopoverArrow id="right" side="right"/>)"
                            R"(</uielement></uielement>)";
    std::string css = kRootCss;
    css += "#card { position: absolute; left: 100px; top: 100px; width: 300px; height: 200px; "
           "background-color: #203040; border-style: solid; border-width: 2px 4px; "
           "border-color: #ff0000 #00ff00 #0000ff #ffff00; }\n"
           "#up { position: absolute; left: 100px; top: -42px; width: 40px; height: 40px; }\n"
           "#down { position: absolute; left: 100px; bottom: -42px; width: 40px; height: 40px; }\n"
           "#left { position: absolute; left: -44px; top: 60px; width: 40px; height: 40px; }\n"
           "#right { position: absolute; right: -44px; top: 60px; width: 40px; height: 40px; }\n";
    IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, css);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();
    const std::vector<uint8_t> pixels = Render(fixture);
    ASSERT_FALSE(pixels.empty());

    struct ArrowCase
    {
        const char* Id;
        Rgb Color;
    };
    const ArrowCase kArrows[] = {
        {"up", {255, 0, 0}}, {"down", {0, 0, 255}}, {"left", {255, 255, 0}},
        {"right", {0, 255, 0}}};
    for (const ArrowCase& arrow : kArrows)
    {
        SCOPED_TRACE(arrow.Id);
        const UIElement* element = fixture.Element(arrow.Id);
        ASSERT_NE(element, nullptr);
        const float midX = element->GetLayoutX() + element->GetLayoutWidth() * 0.5f;
        const float midY = element->GetLayoutY() + element->GetLayoutHeight() * 0.5f;
        // Across the arrow at its middle, from its axis out past one slanted side.
        const bool vertical = std::string(arrow.Id) == "up" || std::string(arrow.Id) == "down";
        const int x0 = static_cast<int>(midX);
        const int y0 = static_cast<int>(midY);
        const bool shows = vertical ? ShowsAlong(pixels, x0, y0, x0 + 20, y0, arrow.Color)
                                    : ShowsAlong(pixels, x0, y0, x0, y0 + 20, arrow.Color);
        EXPECT_TRUE(shows) << "the arrow's side does not take its side's color";
    }
}

// A badge joined across a card's bottom edge, under a transform that scales it unevenly or slants it:
// the ring is the border's 2 px on each of its sides, measured across each side.
TEST(JoinedShapeRing, APartUnderAnUnevenScaleOrASkewKeepsTheBordersWidthOnEverySide)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="card"><uielement id="badge"/></uielement></uielement>)";
    struct TransformCase
    {
        const char* Transform;
        // A scan across the badge's bottom side, and one across its left side; device px.
        int BottomX;
        int SideY;
        int SideFromX;
        int SideToX;
        // The ring's width that the side scan crosses: 2 px across the side, more along a slanted scan.
        float SideWidth;
    };
    // The badge's box is 40 x 20 at (122, 170): its top half lies on the card, whose bottom edge is at y 180.
    const TransformCase kTransforms[] = {
        {"scale(3, 1)", 142, 186, 76, 92, 2.0f},
        {"skewX(30deg)", 142, 186, 112, 132, 2.0f / std::cos(Mathematics::ToRadians(30.0f))},
    };
    for (const TransformCase& tc : kTransforms)
    {
        SCOPED_TRACE(tc.Transform);
        // The backdrop takes the card's fill, so every pixel that is not the fill holds some ring.
        std::string css = std::string(kRootCss) + "#root { background-color: #203040; }\n";
        css += "#card { position: absolute; left: 40px; top: 40px; width: 200px; height: 140px; "
               "background-color: #203040; border-style: solid; border-width: 2px; border-color: #e0e0e0; }\n";
        css += std::string("#badge { position: absolute; left: 80px; top: 128px; width: 40px; height: 20px; "
                           "shape-join: add; transform: ") +
               tc.Transform + "; }\n";
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(1.0f, kXml, css);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        const std::vector<uint8_t> pixels = Render(fixture);
        ASSERT_FALSE(pixels.empty());
        EXPECT_NEAR(RingWidthAlong(pixels, tc.BottomX, 182, tc.BottomX, 196), 2.0f, 0.25f) << "across the bottom side";
        EXPECT_NEAR(RingWidthAlong(pixels, tc.SideFromX, tc.SideY, tc.SideToX, tc.SideY), tc.SideWidth, 0.25f)
            << "across the left side";
    }
}

// A part at opacity 0 leaves the shape: where it lies, the backdrop shows.
TEST(JoinedShapeRing, APartAtOpacityZeroLeavesTheShape)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="bubble"><uielement id="tail"/></uielement></uielement>)";
    std::string css = kRootCss;
    css += std::string("#bubble { position: absolute; left: 40px; top: 40px; width: 200px; height: 100px; ") +
           kCardPaint + " }\n";
    css += "#tail { position: absolute; left: 74px; top: 98px; width: 48px; height: 40px; shape-join: add; "
           "shape-part: polygon(0 0, 100% 0, 50% 100%); opacity: 0; }\n";
    IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, css);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();
    const std::vector<uint8_t> pixels = Render(fixture);
    ASSERT_FALSE(pixels.empty());
    ExpectColor(pixels, 1.0f, 140.5f, 150.5f, kBackdrop, "where the faded tail lies");
    ExpectColor(pixels, 1.0f, 140.5f, 100.5f, FillOnce(), "inside the bubble");
}
