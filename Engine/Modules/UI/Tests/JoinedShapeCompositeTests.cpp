// Joined shapes (`shape-join`, `shape-part`, `shape-group`) render the real UI shader: a part shows
// the group's fill once and one outline round the union, a cut shows what is behind it, a part's
// transform moves its piece of the shape, every route that moves a part repaints the group, and each
// authoring mistake logs one line with the fix.

#include "JoinedShapePaint.h"
#include "LogCapture.h"

#include "Logger/Logger.h"
#include "UI/StyleProperties.h"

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

// The speech bubble of a person in a game: a 200 x 100 card at (40, 40) with a tail at the middle
// of its bottom edge, pointing down. The tail box is 48 x 40 and starts on the bubble's outer edge.
constexpr char kBubbleXml[] = R"(<uielement id="root">
  <uielement id="bubble"><uielement id="tail"/></uielement>
</uielement>)";

std::string BubbleCss(const std::string& tailExtra)
{
    std::string css = kRootCss;
    css += std::string("#bubble { position: absolute; left: 40px; top: 40px; width: 200px; height: 100px; "
                       "border-radius: 14px; ") +
           kCardPaint + " }\n";
    css += "#tail { position: absolute; left: 74px; top: 98px; width: 48px; height: 40px; shape-join: add; "
           "shape-part: polygon(0 0, 100% 0, 50% 100%); " +
           tailExtra + " }\n";
    return css;
}

} // namespace

// Inside the tail and across the join a pixel shows the fill once, the bubble's border runs on
// beside the tail, and the tail's sides take the outline: one shape, at 100, 125 and 150 percent.
TEST(JoinedShapeComposite, ATailJoinedToATranslucentBubbleShowsTheFillOnceAndOneOutline)
{
    for (const float scale : kScales)
    {
        SCOPED_TRACE(Trace(scale));
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(scale, kBubbleXml, BubbleCss(""));
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        const std::vector<uint8_t> pixels = Render(fixture);
        ASSERT_FALSE(pixels.empty());

        ExpectColor(pixels, scale, 140.5f, 100.5f, FillOnce(), "inside the bubble");
        ExpectColor(pixels, scale, 140.5f, 150.5f, FillOnce(), "inside the tail");
        // The rows of the bubble's bottom border under the tail.
        for (float y = 140.0f - 0.5f / scale; y > 138.0f; y -= 1.0f / scale)
            ExpectColor(pixels, scale, 140.5f, y, FillOnce(), "on the join, where the border would be");
        ExpectColor(pixels, scale, 70.5f, 140.0f - 0.5f / scale, StrokeOnce(), "the bubble's border beside the tail");
        ExpectColor(pixels, scale, 140.5f, 185.5f, kBackdrop, "past the tip");

        // Across the tail's middle, from its center out: the fill, then the outline, then the backdrop.
        int strokePixels = 0;
        bool reachedBackdrop = false;
        for (uint32_t x = static_cast<uint32_t>(140.0f * scale); x < static_cast<uint32_t>(180.0f * scale); ++x)
        {
            const Rgb pixel = PixelAt(pixels, x, static_cast<uint32_t>(158.0f * scale));
            strokePixels += !reachedBackdrop && IsNear(pixel, StrokeOnce()) ? 1 : 0;
            reachedBackdrop = reachedBackdrop || IsNear(pixel, kBackdrop);
        }
        EXPECT_GE(strokePixels, 1) << "no outline on the tail's side";
        EXPECT_TRUE(reachedBackdrop);
    }
}

// A circle subtracted at the middle of a card's top edge: the backdrop shows in the hole, and the
// outline goes round the hole.
TEST(JoinedShapeComposite, ASubtractedCircleShowsTheBackdropAndTheRingGoesRoundIt)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="ticket"><uielement id="punch"/></uielement></uielement>)";
    std::string css = kRootCss;
    css += std::string("#ticket { position: absolute; left: 40px; top: 40px; width: 200px; height: 120px; "
                       "border-radius: 12px; ") +
           kCardPaint + " }\n";
    css += "#punch { position: absolute; left: 78px; top: -22px; width: 40px; height: 40px; border-radius: 50%; "
           "shape-join: subtract; }\n";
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

        ExpectColor(pixels, scale, 140.5f, 48.5f, kBackdrop, "in the hole");
        ExpectColor(pixels, scale, 140.5f, 100.5f, FillOnce(), "in the card below the hole");
        // Down from the hole's middle: the backdrop, then the outline, then the fill.
        int strokePixels = 0;
        bool reachedFill = false;
        for (uint32_t y = static_cast<uint32_t>(50.0f * scale); y < static_cast<uint32_t>(80.0f * scale); ++y)
        {
            const Rgb pixel = PixelAt(pixels, static_cast<uint32_t>(140.5f * scale), y);
            strokePixels += !reachedFill && IsNear(pixel, StrokeOnce()) ? 1 : 0;
            reachedFill = reachedFill || IsNear(pixel, FillOnce());
        }
        EXPECT_GE(strokePixels, 1) << "no outline round the hole";
        EXPECT_TRUE(reachedFill);
    }
}

// A part's translate, scale and rotate move its piece of the shape to where the element is drawn.
TEST(JoinedShapeComposite, ATransformedPartPaintsWhereItsElementIsDrawn)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="card"><uielement id="badge"/></uielement></uielement>)";
    struct TransformCase
    {
        const char* Transform;
        float InsideX;  // a point the transformed badge covers and the untransformed one does not
        float InsideY;
        float OutsideX; // a point the untransformed badge covers and the transformed one does not
        float OutsideY;
    };
    // The badge is 40 x 40 at (160, 160)-(200, 200), its top half on the card's bottom edge (y 180).
    const TransformCase kTransforms[] = {
        {"translate(30px, 0px)", 225.0f, 195.0f, 165.0f, 195.0f},
        {"scale(1.5)", 180.0f, 205.0f, 0.0f, 0.0f},
        {"rotate(45deg)", 180.0f, 202.0f, 162.0f, 198.0f},
    };
    for (const TransformCase& tc : kTransforms)
    {
        SCOPED_TRACE(tc.Transform);
        std::string css = kRootCss;
        css += std::string("#card { position: absolute; left: 40px; top: 40px; width: 200px; height: 140px; ") +
               kCardPaint + " }\n";
        css += std::string("#badge { position: absolute; left: 118px; top: 118px; width: 40px; height: 40px; "
                           "shape-join: add; transform: ") +
               tc.Transform + "; }\n";
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(1.0f, kXml, css);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        const std::vector<uint8_t> pixels = Render(fixture);
        ASSERT_FALSE(pixels.empty());
        ExpectColor(pixels, 1.0f, tc.InsideX, tc.InsideY, FillOnce(), "inside the transformed badge");
        if (tc.OutsideX > 0.0f)
            ExpectColor(pixels, 1.0f, tc.OutsideX, tc.OutsideY, kBackdrop, "where the untransformed badge was");
    }
}

// Every route that moves only a part repaints its group on the next frame: a hover on the group, a
// class on the group, an inline style on the part, a transition and a layout move.
TEST(JoinedShapeComposite, EveryRouteThatMovesOnlyAPartRepaintsTheGroup)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="bubble"><uielement id="tail"/></uielement></uielement>)";
    enum class Route
    {
        HoverOnGroup,
        ClassOnGroup,
        InlineStyleOnPart,
        Transition,
        LayoutMove,
    };
    struct RouteCase
    {
        const char* Name;
        Route How;
        const char* Css;
    };
    const RouteCase kRoutes[] = {
        {"hover on the group", Route::HoverOnGroup, "#bubble:hover #tail { transform: translate(60px, 0px); }"},
        {"class on the group", Route::ClassOnGroup, ".moved #tail { transform: translate(60px, 0px); }"},
        {"inline style on the part", Route::InlineStyleOnPart, ""},
        {"transition", Route::Transition,
         "#tail { transition: transform 0.1s linear; } .moved #tail { transform: translate(60px, 0px); }"},
        {"layout move", Route::LayoutMove, ""},
    };
    for (const RouteCase& route : kRoutes)
    {
        SCOPED_TRACE(route.Name);
        std::string css = BubbleCss("");
        css += route.Css;
        css += "\n";
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(1.0f, kXml, css);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        UIElement* bubble = fixture.Element("bubble");
        UIElement* tail = fixture.Element("tail");
        switch (route.How)
        {
        case Route::HoverOnGroup:
            fixture.Manager().OnMouseMove(60.0f, 60.0f);
            break;
        case Route::ClassOnGroup:
        case Route::Transition:
            bubble->AddClass("moved");
            break;
        case Route::InlineStyleOnPart:
            tail->Style().Set(Style::Transform, TransformValue{}.Translate(StyleLength::Px(60.0f), StyleLength::Px(0.0f)));
            break;
        case Route::LayoutMove:
            tail->Style().Set(Style::PositionLeft, StyleLength::Px(134.0f));
            break;
        }
        for (int frame = 0; frame < 12; ++frame)
            fixture.StepFrame();
        const std::vector<uint8_t> pixels = Render(fixture);
        ASSERT_FALSE(pixels.empty());
        ExpectColor(pixels, 1.0f, 200.5f, 150.5f, FillOnce(), "inside the moved tail");
        ExpectColor(pixels, 1.0f, 140.5f, 160.5f, kBackdrop, "where the tail was");
    }
}

// A selected tab joined to its page with a round: down the middle of the tab and across the join,
// every pixel shows the fill once, with no line and no gap where the tab meets the page.
TEST(JoinedShapeComposite, ATabJoinedToItsPageShowsNoLineAcrossTheJoin)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="view"><uielement id="strip"><uielement id="tab"/><uielement id="selected"/></uielement><uielement id="page"/></uielement></uielement>)";
    std::string css = kRootCss;
    css += std::string("#view { position: absolute; left: 40px; top: 40px; width: 280px; height: 220px; "
                       "flex-direction: column; shape-group: parts; ") +
           kCardPaint + " }\n";
    css += "#strip { flex-direction: row; }\n#tab { width: 60px; height: 30px; }\n";
    css += "#selected { width: 60px; height: 30px; border-radius: 8px 8px 0px 0px; shape-join: add round 12px; }\n";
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
        const UIElement* selected = fixture.Element("selected");
        const float x = selected->GetLayoutX() + selected->GetLayoutWidth() * 0.5f;
        const float joinY = selected->GetLayoutY() + selected->GetLayoutHeight();
        for (float y = joinY - 10.0f; y < joinY + 10.0f; y += 1.0f / scale)
            ExpectColor(pixels, scale, x, y + 0.25f / scale, FillOnce(), "down the tab and across the join");
        ExpectColor(pixels, scale, x + 60.0f, joinY - 0.5f / scale, kBackdrop, "beside the tab, above the page");
    }
}

// Each mistake of an author logs one line with the fix, once, and paints a working picture.
TEST(JoinedShapeComposite, EachMistakeLogsOneLineWithTheFixOnceAndPaintsAFallback)
{
    struct MistakeCase
    {
        const char* Name;
        const char* Xml;
        const char* Css;
        const char* Line;
        // A point of the fallback picture and its color.
        float X;
        float Y;
        ColorSRGB Color;
    };
    const MistakeCase kMistakes[] = {
        {"a part that does not touch", R"(<uielement id="root"><uielement id="bubble"><uielement id="tail"/></uielement></uielement>)",
         "#tail { position: absolute; left: 20px; top: 110px; width: 20px; height: 20px; shape-join: add; }",
         "Shape part #tail does not touch the shape of #bubble", 140.5f, 90.5f, FillOnce()},
        {"more than 8 parts",
         R"(<uielement id="root"><uielement id="bubble"><uielement class="dot"/><uielement class="dot"/><uielement class="dot"/><uielement class="dot"/><uielement class="dot"/><uielement class="dot"/><uielement class="dot"/><uielement class="dot"/><uielement class="dot"/></uielement></uielement>)",
         ".dot { width: 10px; height: 10px; shape-join: add; }", "Shape group #bubble has 9 parts; a group joins at most 7", 140.5f, 90.5f, FillOnce()},
        {"a polygon of 9 points", R"(<uielement id="root"><uielement id="bubble"><uielement id="tail"/></uielement></uielement>)",
         "#tail { width: 20px; height: 20px; shape-join: add; shape-part: polygon(0 0, 2px 0, 4px 0, 6px 0, 8px 2px, 8px 4px, 6px 6px, 2px 6px, 0 4px); }",
         "The shape-part polygon of #tail has 9 points; a part takes at most 8", 140.5f, 90.5f, FillOnce()},
        {"a clip between", R"(<uielement id="root"><uielement id="bubble"><uielement id="strip"><uielement id="tab"/></uielement></uielement></uielement>)",
         "#bubble { shape-group: box; } #strip { overflow: hidden; width: 50px; height: 50px; } "
         "#tab { width: 20px; height: 20px; shape-join: add; background-color: #ff0000; }",
         "Shape part #tab cannot join #bubble through #strip, which clips its children", 50.5f, 50.5f, {1.0f, 0.0f, 0.0f, 1.0f}},
        {"a part with its own border color", R"(<uielement id="root"><uielement id="bubble"><uielement id="badge"/></uielement></uielement>)",
         "#badge { width: 20px; height: 20px; shape-join: add; border-style: solid; border-width: 2px; border-color: #ff0000; }",
         "Shape part #badge sets border-color; a joined shape has one border color, from #bubble", 140.5f, 90.5f, FillOnce()},
        {"a parts group with no adding part", R"(<uielement id="root"><uielement id="bubble"><uielement id="hole"/></uielement></uielement>)",
         "#bubble { shape-group: parts; } #hole { width: 20px; height: 20px; shape-join: subtract; }",
         "Shape group #bubble has no part that adds area", 140.5f, 90.5f, kBackdrop},
        {"a dashed parts group", R"(<uielement id="root"><uielement id="bubble"><uielement id="page"/></uielement></uielement>)",
         "#bubble { shape-group: parts; border-style: dashed; } #page { width: 60px; height: 60px; shape-join: add; }",
         "#bubble has a dashed border, but its shape has no box of its own", 140.5f, 90.5f, kBackdrop},
        {"shape-join on a group", R"(<uielement id="root"><uielement id="bubble"><uielement id="part"/></uielement></uielement>)",
         "#bubble { shape-group: box; shape-join: add; } #part { width: 20px; height: 20px; shape-join: add; }",
         "#bubble has both shape-group and shape-join; a group is never a part", 140.5f, 90.5f, FillOnce()},
        {"a part 2 px from the shape", R"(<uielement id="root"><uielement id="bubble"><uielement id="tail"/></uielement></uielement>)",
         "#tail { position: absolute; left: 20px; top: 100px; width: 20px; height: 20px; shape-join: add; }",
         "(a gap of 2 px), so it paints as a separate piece. Move it to overlap the edge, or bridge the gap with "
         "'shape-join: add round 6px'.", 140.5f, 90.5f, FillOnce()},
        {"a part 12 px from the shape", R"(<uielement id="root"><uielement id="bubble"><uielement id="tail"/></uielement></uielement>)",
         "#tail { position: absolute; left: 20px; top: 110px; width: 20px; height: 20px; shape-join: add; }",
         "(a gap of 12 px), so it paints as a separate piece. Move it to overlap the edge.", 140.5f, 90.5f, FillOnce()},
        {"a part with its own border color on one side", R"(<uielement id="root"><uielement id="bubble"><uielement id="badge"/></uielement></uielement>)",
         "#badge { width: 20px; height: 20px; shape-join: add; border-style: solid; border-width: 2px; "
         "border-color: rgba(255, 255, 255, 0.13) #ff0000 rgba(255, 255, 255, 0.13) rgba(255, 255, 255, 0.13); }",
         "Shape part #badge sets border-color", 140.5f, 90.5f, FillOnce()},
        {"a part beyond two sides of different colors", R"(<uielement id="root"><uielement id="bubble"><uielement id="tail"/></uielement></uielement>)",
         "#bubble { border-color: #ff0000 #ff0000 #0000ff #00ff00; } "
         "#tail { position: absolute; left: -22px; top: 90px; width: 24px; height: 24px; shape-join: add; }",
         "Shape part #tail lies beyond the bottom and left sides of #bubble", 140.5f, 90.5f, FillOnce()},
        {"a dashed group with parts on sides of different colors",
         R"(<uielement id="root"><uielement id="bubble"><uielement id="up"/><uielement id="down"/></uielement></uielement>)",
         "#bubble { border-style: dashed; border-color: #ff0000 #ff0000 #0000ff #ff0000; } "
         "#up { position: absolute; left: 20px; top: -22px; width: 20px; height: 20px; shape-join: add; } "
         "#down { position: absolute; left: 20px; bottom: -22px; width: 20px; height: 20px; shape-join: add; }",
         "Shape part #down is on the bottom side of #bubble, whose dotted or dashed border has another color than the "
         "top side", 140.5f, 90.5f, FillOnce()},
        {"a group that paints nothing", R"(<uielement id="root"><uielement id="bubble"><uielement id="tail"/></uielement></uielement>)",
         "#bubble { background-color: transparent; border-style: none; } "
         "#tail { position: absolute; left: 20px; top: 20px; width: 30px; height: 30px; shape-join: add; "
         "background-color: #ff0000; }",
         "Shape group #bubble paints nothing of its own", 75.5f, 75.5f, kBackdrop},
        {"a part with an opacity", R"(<uielement id="root"><uielement id="bubble"><uielement id="tail"/></uielement></uielement>)",
         "#tail { position: absolute; left: 74px; top: 98px; width: 48px; height: 40px; shape-join: add; opacity: 0.5; }",
         "Shape part #tail sets opacity", 140.5f, 150.5f, FillOnce()},
    };
    for (const MistakeCase& mistake : kMistakes)
    {
        SCOPED_TRACE(mistake.Name);
        std::string css = kRootCss;
        css += std::string("#bubble { position: absolute; left: 40px; top: 40px; width: 200px; height: 100px; ") +
               kCardPaint + " }\n";
        css += mistake.Css;
        std::vector<std::string> lines;
        TestLog::ScopedLogCapture capture{&lines, Logger::LogLevel::Warning};
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(1.0f, mistake.Xml, css);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        fixture.Element("bubble")->MarkDirty(UIElement::LayoutDirty);
        for (int frame = 0; frame < 3; ++frame)
            fixture.StepFrame();
        const std::vector<uint8_t> pixels = Render(fixture);
        ASSERT_FALSE(pixels.empty());
        Logger::Log::Flush();
        size_t count = 0;
        for (const std::string& line : lines)
            count += line.find(mistake.Line) != std::string::npos ? 1u : 0u;
        EXPECT_EQ(count, 1u) << "the line is logged once";
        ExpectColor(pixels, 1.0f, mistake.X, mistake.Y, mistake.Color, "the fallback picture");
    }
}

// The round that the gap line suggests joins the part: with it, the middle of the gap lies inside the
// shape (its fill, or the outline round the neck), and no line is written.
TEST(JoinedShapeComposite, TheRoundThatTheGapLineSuggestsJoinsThePart)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="bubble"><uielement id="tail"/></uielement></uielement>)";
    std::string css = kRootCss;
    css += std::string("#bubble { position: absolute; left: 40px; top: 40px; width: 200px; height: 100px; ") +
           kCardPaint + " }\n";
    // The tail's box is 20 x 20 at (62, 142): 2 px below the bubble's bottom edge at y 140.
    css += "#tail { position: absolute; left: 20px; top: 100px; width: 20px; height: 20px; "
           "shape-join: add round 6px; }\n";
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture{&lines, Logger::LogLevel::Warning};
    IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, css);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();
    const std::vector<uint8_t> pixels = Render(fixture);
    ASSERT_FALSE(pixels.empty());
    const Rgb neck = At(pixels, 1.0f, 72.5f, 141.5f);
    EXPECT_TRUE(IsNear(neck, FillOnce()) || IsNear(neck, StrokeOnce()))
        << "the middle of the gap shows the backdrop: " << Describe(neck);
    Logger::Log::Flush();
    for (const std::string& line : lines)
        EXPECT_EQ(line.find("does not touch"), std::string::npos) << line;
}
