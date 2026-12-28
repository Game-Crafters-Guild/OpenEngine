// Where joined parts meet, the fill shows once with no line across the joint, also where the joint
// lies at a fractional device pixel: two parts that share an edge, an arrow on each side of a bubble
// of fractional size, and a selected tab on its page, at 100, 125 and 150 percent.

#include "JoinedShapePaint.h"

#include "UI/UIElement.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::UITesting::IsolatedUIFixture;
using namespace GameEngine;
using namespace GameEngine::JoinedShapeTesting;

namespace
{

// Each pixel from `from` to `to` (logical points, one device pixel apart) shows the fill once.
void ExpectFillAlong(const std::vector<uint8_t>& pixels, float scale, float fromX, float fromY, float toX, float toY,
                     const std::string& what)
{
    const float length = std::max(std::abs(toX - fromX), std::abs(toY - fromY));
    const int steps = static_cast<int>(std::ceil(length * scale));
    for (int step = 0; step <= steps; ++step)
    {
        const float t = steps > 0 ? static_cast<float>(step) / static_cast<float>(steps) : 0.0f;
        ExpectColor(pixels, scale, fromX + (toX - fromX) * t, fromY + (toY - fromY) * t, FillOnce(), what);
    }
}

struct LayoutBox
{
    float X = 0.0f;
    float Y = 0.0f;
    float W = 0.0f;
    float H = 0.0f;
};

LayoutBox BoxOf(const IsolatedUIFixture& fixture, const char* id)
{
    const UIElement* element = fixture.Element(id);
    return element ? LayoutBox{element->GetLayoutX(), element->GetLayoutY(), element->GetLayoutWidth(),
                               element->GetLayoutHeight()}
                   : LayoutBox{};
}

} // namespace

// Two parts of a `parts` group that share an edge at a fractional position: across the joint every
// pixel shows the fill once, for a joint between left and right and one between top and bottom.
TEST(JoinedShapeJoint, TwoPartsThatShareAnEdgeShowOneFillAcrossItAtFractionalPositions)
{
    struct JointCase
    {
        const char* Name;
        const char* PartsCss;
        bool AcrossX;
    };
    const JointCase kJoints[] = {
        {"left and right",
         "#a { position: absolute; left: 0px; top: 0px; width: 82.5px; height: 150px; shape-join: add; }\n"
         "#b { position: absolute; left: 82.5px; top: 0px; width: 120px; height: 150px; shape-join: add; }\n",
         true},
        {"top and bottom",
         "#a { position: absolute; left: 0px; top: 0px; width: 200px; height: 50.4px; shape-join: add; }\n"
         "#b { position: absolute; left: 0px; top: 50.4px; width: 200px; height: 90px; shape-join: add; }\n",
         false},
    };
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="group"><uielement id="a"/><uielement id="b"/></uielement></uielement>)";
    for (const JointCase& joint : kJoints)
    {
        for (const float scale : kScales)
        {
            SCOPED_TRACE(std::string(joint.Name) + ", " + Trace(scale));
            std::string css = kRootCss;
            css += std::string("#group { position: absolute; left: 40px; top: 40px; width: 300px; height: 200px; "
                               "shape-group: parts; ") +
                   kCardPaint + " }\n";
            css += joint.PartsCss;
            IsolatedUIFixture fixture;
            const bool built = fixture.Build(scale, kXml, css);
            if (!fixture.DeviceAvailable())
                GTEST_SKIP() << "No Vulkan device available";
            ASSERT_TRUE(built) << fixture.Diagnostic();
            const std::vector<uint8_t> pixels = Render(fixture);
            ASSERT_FALSE(pixels.empty());
            const LayoutBox b = BoxOf(fixture, "b");
            if (joint.AcrossX)
                ExpectFillAlong(pixels, scale, b.X - 6.0f, b.Y + 60.5f, b.X + 6.0f, b.Y + 60.5f, "across the joint");
            else
                ExpectFillAlong(pixels, scale, b.X + 60.5f, b.Y - 6.0f, b.X + 60.5f, b.Y + 6.0f, "across the joint");
        }
    }
}

// A card of fractional size with an arrow on each of its four sides: the paint snaps the card's right
// and bottom edges in, away from the arrow boxes there. From inside the card across each arrow's base
// into the arrow, every pixel shows the fill once.
TEST(JoinedShapeJoint, AnArrowOnEachSideOfACardOfFractionalSizeShowsOneFillAcrossItsBase)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="card">)"
                            R"(<PopoverArrow id="up" side="up"/><PopoverArrow id="down" side="down"/>)"
                            R"(<PopoverArrow id="left" side="left"/><PopoverArrow id="right" side="right"/>)"
                            R"(</uielement></uielement>)";
    std::string css = kRootCss;
    css += std::string("#card { position: absolute; left: 60px; top: 60px; width: 200.3px; height: 100.3px; "
                       "border-radius: 10px; ") +
           kCardPaint + " }\n";
    // Each arrow box's near edge lies on the card's outer edge: 2 px of border past the padding box.
    css += "#up { position: absolute; left: 60px; top: -14px; width: 20px; height: 12px; }\n"
           "#down { position: absolute; left: 110px; bottom: -14px; width: 20px; height: 12px; }\n"
           "#left { position: absolute; left: -14px; top: 30px; width: 12px; height: 20px; }\n"
           "#right { position: absolute; right: -14px; top: 50px; width: 12px; height: 20px; }\n";
    for (const float scale : kScales)
    {
        SCOPED_TRACE(Trace(scale));
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(scale, kXml, css);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        const std::vector<uint8_t> pixels = Render(fixture);
        ASSERT_FALSE(pixels.empty());
        const LayoutBox card = BoxOf(fixture, "card");
        const LayoutBox up = BoxOf(fixture, "up");
        const LayoutBox down = BoxOf(fixture, "down");
        const LayoutBox left = BoxOf(fixture, "left");
        const LayoutBox right = BoxOf(fixture, "right");
        // From 5 px inside the card to 4 px into the arrow, along the arrow's middle.
        const float upX = up.X + up.W * 0.5f;
        ExpectFillAlong(pixels, scale, upX, card.Y + 5.0f, upX, card.Y - 4.0f, "across the top arrow's base");
        const float downX = down.X + down.W * 0.5f;
        ExpectFillAlong(pixels, scale, downX, card.Y + card.H - 5.0f, downX, card.Y + card.H + 4.0f,
                        "across the bottom arrow's base");
        const float leftY = left.Y + left.H * 0.5f;
        ExpectFillAlong(pixels, scale, card.X + 5.0f, leftY, card.X - 4.0f, leftY, "across the left arrow's base");
        const float rightY = right.Y + right.H * 0.5f;
        ExpectFillAlong(pixels, scale, card.X + card.W - 5.0f, rightY, card.X + card.W + 4.0f, rightY,
                        "across the right arrow's base");
    }
}

// A selected tab 25 px tall joined to its page with a round, so the joint lies at a fractional device
// pixel at 125 and 150 percent: down the tab's middle and across the
// joint, every pixel shows the fill once.
TEST(JoinedShapeJoint, AShortSelectedTabShowsOneFillAcrossItsJointWithThePage)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="view"><uielement id="strip">)"
                            R"(<uielement id="tab"/><uielement id="selected"/></uielement>)"
                            R"(<uielement id="page"/></uielement></uielement>)";
    std::string css = kRootCss;
    css += std::string("#view { position: absolute; left: 40px; top: 40px; width: 280px; height: 220px; "
                       "flex-direction: column; shape-group: parts; ") +
           kCardPaint + " }\n";
    css += "#strip { flex-direction: row; }\n#tab { width: 60px; height: 25px; }\n";
    css += "#selected { width: 60px; height: 25px; border-radius: 8px 8px 0px 0px; shape-join: add round 12px; }\n";
    css += "#page { flex-grow: 1; border-radius: 8px; shape-join: add; }\n";
    for (const float scale : kScales)
    {
        SCOPED_TRACE(Trace(scale));
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(scale, kXml, css);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        const std::vector<uint8_t> pixels = Render(fixture);
        ASSERT_FALSE(pixels.empty());
        const LayoutBox selected = BoxOf(fixture, "selected");
        const float x = selected.X + selected.W * 0.5f;
        const float joinY = selected.Y + selected.H;
        ExpectFillAlong(pixels, scale, x, joinY - 8.0f, x, joinY + 8.0f, "down the tab and across the joint");
    }
}

// The paint snaps a card of fractional size to device pixels, and a tab beyond its bottom or right
// edge moves with that edge: the tab's far edge, a whole number of device pixels past the snapped
// edge, falls between two pixels. Its last pixel shows the fill once and the next one the backdrop.
TEST(JoinedShapeJoint, APartBeyondTheBottomOrRightEdgeMovesWithThatEdgeAsThePaintSnapsIt)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="card">)"
                            R"(<uielement id="below"/><uielement id="beside"/></uielement></uielement>)";
    std::string css = kRootCss;
    // The card's bottom and right edges lie at 140.4 and 240.4 px: 0.4 px past a device pixel at 100
    // percent, 0.5 at 125 and 0.6 at 150.
    css += "#card { position: absolute; left: 40px; top: 40px; width: 200.4px; height: 100.4px; "
           "background-color: rgba(13, 15, 19, 0.64); shape-group: box; }\n"
           "#below { position: absolute; left: 60px; top: 100.4px; width: 40px; height: 8px; shape-join: add; }\n"
           "#beside { position: absolute; left: 200.4px; top: 30px; width: 8px; height: 40px; shape-join: add; }\n";
    for (const float scale : kScales)
    {
        SCOPED_TRACE(Trace(scale));
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(scale, kXml, css);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        const std::vector<uint8_t> pixels = Render(fixture);
        ASSERT_FALSE(pixels.empty());
        // Device px: each tab's far edge moves by as much as the paint moves the card's edge it lies on.
        const LayoutBox card = BoxOf(fixture, "card");
        const LayoutBox below = BoxOf(fixture, "below");
        const LayoutBox beside = BoxOf(fixture, "beside");
        const float cardBottom = (card.Y + card.H) * scale;
        const float cardRight = (card.X + card.W) * scale;
        const float belowEdge = (below.Y + below.H) * scale + std::round(card.Y * scale + card.H * scale) - cardBottom;
        const float besideEdge = (beside.X + beside.W) * scale + std::round(card.X * scale + card.W * scale) - cardRight;
        ASSERT_NE(std::round(cardBottom), cardBottom) << "instrument: the card's bottom edge lies on a device pixel";
        ASSERT_NEAR(belowEdge, std::round(belowEdge), 0.01f) << "instrument: the tab's edge lies inside a pixel";
        ASSERT_NEAR(besideEdge, std::round(besideEdge), 0.01f) << "instrument: the tab's edge lies inside a pixel";
        const uint32_t belowEnd = static_cast<uint32_t>(std::round(belowEdge));
        const uint32_t besideEnd = static_cast<uint32_t>(std::round(besideEdge));
        const uint32_t belowMiddle = static_cast<uint32_t>((below.X + below.W * 0.5f) * scale);
        const uint32_t besideMiddle = static_cast<uint32_t>((beside.Y + beside.H * 0.5f) * scale);
        struct PixelRead
        {
            const char* What;
            UITesting::Rgb Pixel;
            ColorSRGB Wanted;
        };
        const PixelRead reads[] = {
            {"the last row of the tab below", UITesting::PixelAt(pixels, belowMiddle, belowEnd - 1u), FillOnce()},
            {"the row past the tab below", UITesting::PixelAt(pixels, belowMiddle, belowEnd), kBackdrop},
            {"the last column of the tab beside", UITesting::PixelAt(pixels, besideEnd - 1u, besideMiddle), FillOnce()},
            {"the column past the tab beside", UITesting::PixelAt(pixels, besideEnd, besideMiddle), kBackdrop},
        };
        for (const PixelRead& read : reads)
            EXPECT_TRUE(IsNear(read.Pixel, read.Wanted)) << read.What << ": got " << Describe(read.Pixel);
    }
}

namespace
{

// A straight outline edge that crosses a joint: the edge's position across (logical px), the joint's
// and a place 16 px along the edge from it, and the direction out of the shape.
struct CrossedEdge
{
    const char* Name;
    bool Horizontal; // the edge runs along x
    float Across;
    float Joint;
    float Beside;
    float Outward; // +1 or -1
};

// The device pixel `along` an edge that runs along x (`horizontal`) or along y, `across` it.
UITesting::Rgb PixelOnEdgeLine(const std::vector<uint8_t>& pixels, bool horizontal, int along, int across)
{
    const uint32_t x = static_cast<uint32_t>(horizontal ? along : across);
    const uint32_t y = static_cast<uint32_t>(horizontal ? across : along);
    return UITesting::PixelAt(pixels, x, y);
}

// The largest difference, in levels, between a pixel near the joint and the pixel beside it at the
// same distance from the edge, over the rows from 3 device px inside the edge to 12 logical px out of
// it: above the border and in the shadow.
int WorstAtTheJoint(const std::vector<uint8_t>& pixels, float scale, const CrossedEdge& edge, std::string& where)
{
    int worst = 0;
    const int edgePx = static_cast<int>(std::floor(edge.Across * scale));
    const int jointPx = static_cast<int>(std::floor(edge.Joint * scale));
    const int besidePx = static_cast<int>(std::floor(edge.Beside * scale));
    const int reach = static_cast<int>(std::ceil(12.0f * scale));
    for (int out = -3; out <= reach; ++out)
    {
        const int across = edgePx + (edge.Outward > 0.0f ? out : -1 - out);
        for (int along = jointPx - 2; along <= jointPx + 2; ++along)
        {
            const UITesting::Rgb atJoint = PixelOnEdgeLine(pixels, edge.Horizontal, along, across);
            const UITesting::Rgb beside = PixelOnEdgeLine(pixels, edge.Horizontal, besidePx, across);
            const int difference = std::max({std::abs(atJoint.R - beside.R), std::abs(atJoint.G - beside.G),
                                             std::abs(atJoint.B - beside.B)});
            if (difference > worst)
            {
                worst = difference;
                where = std::string(edge.Name) + ", " + std::to_string(out) + " px out, " +
                        std::to_string(along - jointPx) + " px from the joint: " + Describe(atJoint) + " for " +
                        Describe(beside);
            }
        }
    }
    return worst;
}

} // namespace

// Two boxes of a group with a strong shadow over a flat light ground, joined across a straight joint:
// where the joint meets the outline, the rows above the border and in the shadow read as they do 16 px
// away, within 2 levels, at 100, 125, 150 and 200 percent. The joint meets each of the four sides with
// the shadow cast to that side, for an opaque and a translucent group.
TEST(JoinedShapeJoint, AStraightJointLeavesNoBumpAboveTheBorderAndNoNotchInTheShadow)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="group"><uielement id="a"/><uielement id="b"/></uielement></uielement>)";
    struct Layout
    {
        const char* Name;
        const char* Parts;
        const char* Shadow;
        bool AcrossX; // the joint runs down, so it meets the top and bottom edges
    };
    const Layout kLayouts[] = {
        {"joint down, shadow down",
         "#a { position: absolute; left: 0px; top: 0px; width: 80.5px; height: 120px; shape-join: add; }\n"
         "#b { position: absolute; left: 80.5px; top: 0px; width: 120px; height: 120px; shape-join: add; }\n",
         "0px 6px 12px", true},
        {"joint down, shadow up",
         "#a { position: absolute; left: 0px; top: 0px; width: 80.5px; height: 120px; shape-join: add; }\n"
         "#b { position: absolute; left: 80.5px; top: 0px; width: 120px; height: 120px; shape-join: add; }\n",
         "0px -6px 12px", true},
        {"joint across, shadow right",
         "#a { position: absolute; left: 0px; top: 0px; width: 200px; height: 50.5px; shape-join: add; }\n"
         "#b { position: absolute; left: 0px; top: 50.5px; width: 200px; height: 70px; shape-join: add; }\n",
         "6px 0px 12px", false},
        {"joint across, shadow left",
         "#a { position: absolute; left: 0px; top: 0px; width: 200px; height: 50.5px; shape-join: add; }\n"
         "#b { position: absolute; left: 0px; top: 50.5px; width: 200px; height: 70px; shape-join: add; }\n",
         "-6px 0px 12px", false},
    };
    struct Paint
    {
        const char* Name;
        const char* Css;
    };
    const Paint kPaints[] = {
        {"opaque", "background-color: #26303c; border: 2px solid #c8c4b8;"},
        {"translucent", "background-color: rgba(13, 15, 19, 0.64); border: 2px solid rgba(255, 255, 255, 0.13);"},
    };
    for (const Layout& layout : kLayouts)
    {
        for (const Paint& paint : kPaints)
        {
            for (const float scale : {1.0f, 1.25f, 1.5f, 2.0f})
            {
                SCOPED_TRACE(std::string(layout.Name) + ", " + paint.Name + ", " + Trace(scale));
                std::string css = "#root { width: 800px; height: 600px; background-color: #e8e4d8; }\n";
                css += std::string("#group { position: absolute; left: 60px; top: 60px; width: 200px; height: 120px; "
                                   "shape-group: parts; ") +
                       paint.Css + " box-shadow: " + layout.Shadow + " rgba(0, 0, 0, 0.85); }\n";
                css += layout.Parts;
                IsolatedUIFixture fixture;
                const bool built = fixture.Build(scale, kXml, css);
                if (!fixture.DeviceAvailable())
                    GTEST_SKIP() << "No Vulkan device available";
                ASSERT_TRUE(built) << fixture.Diagnostic();
                const std::vector<uint8_t> pixels = Render(fixture);
                ASSERT_FALSE(pixels.empty());
                const LayoutBox a = BoxOf(fixture, "a");
                const LayoutBox b = BoxOf(fixture, "b");
                std::vector<CrossedEdge> edges;
                if (layout.AcrossX)
                {
                    edges.push_back({"top", true, a.Y, b.X, b.X + 16.0f, -1.0f});
                    edges.push_back({"bottom", true, a.Y + a.H, b.X, b.X + 16.0f, 1.0f});
                }
                else
                {
                    edges.push_back({"left", false, a.X, b.Y, b.Y + 16.0f, -1.0f});
                    edges.push_back({"right", false, a.X + a.W, b.Y, b.Y + 16.0f, 1.0f});
                }
                for (const CrossedEdge& edge : edges)
                {
                    std::string where;
                    EXPECT_LE(WorstAtTheJoint(pixels, scale, edge, where), 2) << where;
                }
            }
        }
    }
}

// A bar whose top edge has a post on it at each end and in the middle: the edge leaves the posts
// between them, so it is not joined along its whole length. Between the posts it keeps the ring;
// under a post the joint shows the fill.
TEST(JoinedShapeJoint, AnEdgeThatLeavesThePartsBetweenItsEndsKeepsItsRingThere)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="group"><uielement id="bar"/>)"
                            R"(<uielement id="left"/><uielement id="middle"/><uielement id="right"/></uielement></uielement>)";
    std::string css = kRootCss;
    css += std::string("#group { position: absolute; left: 40px; top: 40px; width: 300px; height: 200px; "
                       "shape-group: parts; ") +
           kCardPaint + " }\n";
    css += "#bar { position: absolute; left: 0px; top: 50px; width: 200px; height: 50px; shape-join: add; }\n"
           "#left { position: absolute; left: 0px; top: 0px; width: 20px; height: 50px; shape-join: add; }\n"
           "#middle { position: absolute; left: 90px; top: 0px; width: 20px; height: 50px; shape-join: add; }\n"
           "#right { position: absolute; left: 180px; top: 0px; width: 20px; height: 50px; shape-join: add; }\n";
    IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, css);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();
    const std::vector<uint8_t> pixels = Render(fixture);
    ASSERT_FALSE(pixels.empty());
    const LayoutBox bar = BoxOf(fixture, "bar");
    // The second row of the 2 px ring along the bar's top edge, between the posts and under the middle one.
    ExpectColor(pixels, 1.0f, bar.X + 55.5f, bar.Y + 1.5f, StrokeOnce(), "the bar's top edge between the posts");
    ExpectColor(pixels, 1.0f, bar.X + 145.5f, bar.Y + 1.5f, StrokeOnce(), "the bar's top edge between the posts");
    ExpectColor(pixels, 1.0f, bar.X + 100.5f, bar.Y + 1.5f, FillOnce(), "the joint under the middle post");
}

// Two parts that touch along only part of an edge keep no ring there only when the group has no
// border; the one device pixel of blend that every join keeps makes the dip at the touching line at
// most a quarter of the fill's coverage.
TEST(JoinedShapeJoint, PartsThatTouchAlongPartOfAnEdgeDipAtMostAQuarterThere)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="group"><uielement id="a"/><uielement id="b"/></uielement></uielement>)";
    std::string css = kRootCss;
    css += "#group { position: absolute; left: 40px; top: 40px; width: 300px; height: 200px; shape-group: parts; "
           "background-color: rgba(13, 15, 19, 0.64); }\n";
    // The touching line lies at y = 90.5, through the middle of pixel row 90.
    css += "#a { position: absolute; left: 0px; top: 0px; width: 160px; height: 50.5px; shape-join: add; }\n"
           "#b { position: absolute; left: 80px; top: 50.5px; width: 180px; height: 60px; shape-join: add; }\n";
    IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, css);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();
    const std::vector<uint8_t> pixels = Render(fixture);
    ASSERT_FALSE(pixels.empty());
    const UITesting::Rgb seam = At(pixels, 1.0f, 160.5f, 90.5f);
    // The fill's coverage of the seam pixel, from the blue channel between the backdrop and the fill.
    const float coverage = (kBackdrop.b * 255.0f - seam.B) / ((kBackdrop.b - FillOnce().b) * 255.0f);
    EXPECT_GE(coverage, 0.7f) << "the seam reads " << Describe(seam);
    ExpectColor(pixels, 1.0f, 160.5f, 85.5f, FillOnce(), "above the seam");
    ExpectColor(pixels, 1.0f, 160.5f, 95.5f, FillOnce(), "below the seam");
}

// A bar 6 px thin joined along the whole bottom edge of a card, under a shadow: the card's joined edge
// runs into the bar only as deep as the bar holds it, so the fill stays inside the shape. 8 px below
// the bar the shadow reads as it does 8 px left of the card.
TEST(JoinedShapeJoint, TheFillOfAThinJoinedPartDoesNotLeakIntoTheShadowBelowIt)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="group"><uielement id="card"/><uielement id="bar"/></uielement></uielement>)";
    std::string css = kRootCss;
    // The card's left edge lies at 40 px and the bar's bottom edge at 144 px: on a device pixel at 100,
    // 125 and 150 percent.
    css += "#group { position: absolute; left: 40px; top: 38px; width: 300px; height: 200px; shape-group: parts; "
           "background-color: rgba(13, 15, 19, 0.64); box-shadow: 0px 0px 12px rgba(0, 0, 0, 0.6); }\n"
           "#card { position: absolute; left: 0px; top: 0px; width: 200px; height: 100px; shape-join: add; }\n"
           "#bar { position: absolute; left: 0px; top: 100px; width: 200px; height: 6px; shape-join: add; }\n";
    for (const float scale : kScales)
    {
        SCOPED_TRACE(Trace(scale));
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(scale, kXml, css);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        const std::vector<uint8_t> pixels = Render(fixture);
        ASSERT_FALSE(pixels.empty());
        // Device px: each pixel's center lies 8 logical px and half a device pixel out of the shape's edge.
        const LayoutBox card = BoxOf(fixture, "card");
        const LayoutBox bar = BoxOf(fixture, "bar");
        const float barBottom = (bar.Y + bar.H) * scale;
        const float cardLeft = card.X * scale;
        ASSERT_NEAR(barBottom, std::round(barBottom), 0.01f) << "instrument: the bar's edge lies inside a pixel";
        ASSERT_NEAR(cardLeft, std::round(cardLeft), 0.01f) << "instrument: the card's edge lies inside a pixel";
        const uint32_t gap = static_cast<uint32_t>(8.0f * scale);
        const uint32_t middleX = static_cast<uint32_t>((card.X + card.W * 0.5f) * scale);
        const uint32_t middleY = static_cast<uint32_t>((card.Y + card.H * 0.5f) * scale);
        const UITesting::Rgb below = UITesting::PixelAt(pixels, middleX, static_cast<uint32_t>(std::round(barBottom)) + gap);
        const UITesting::Rgb left = UITesting::PixelAt(pixels, static_cast<uint32_t>(std::round(cardLeft)) - 1u - gap, middleY);
        const int difference = std::max({std::abs(below.R - left.R), std::abs(below.G - left.G), std::abs(below.B - left.B)});
        EXPECT_LE(difference, 2) << "8 px below the bar reads " << Describe(below) << " for " << Describe(left)
                                 << " 8 px left of the card";
    }
}
