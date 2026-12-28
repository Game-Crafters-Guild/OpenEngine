// A joined group that clips its children is culled by the bounds of its shape, its box and every
// part: scrolled away, it draws nothing, joins no part and writes no shape line; a group partly in
// view draws, and so does a group whose part alone reaches into the view.

#include <gtest/gtest.h>

#include "IsolatedUIFixture.h"
#include "LogCapture.h"
#include "UIManagerShapeAccess.h"

#include "Logger/Logger.h"
#include "UI/Controls/ScrollView.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using GameEngine::UITesting::IsolatedUIFixture;
using namespace GameEngine;

namespace
{

constexpr int kCards = 200;

// Each card is a group that clips its children, with a tail part above its top edge. The spacer
// below the cards lets the view scroll past all of them.
constexpr char kCss[] = "#root { display: flex; flex-direction: column; width: 800px; height: 600px; }\n"
                        "#scroll { width: 400px; height: 300px; }\n"
                        "#content { display: flex; flex-direction: column; width: 380px; }\n"
                        "#spacer { width: 10px; height: 2000px; flex-shrink: 0; }\n"
                        ".card { width: 300px; height: 30px; margin-top: 12px; flex-shrink: 0; overflow: hidden; "
                        "background-color: #203040; border-style: solid; border-width: 1px; border-color: #c08020; "
                        "shape-group: box; }\n"
                        ".tail { position: absolute; left: 20px; top: -10px; width: 16px; height: 10px; "
                        "shape-join: add; shape-part: polygon(50% 0, 100% 100%, 0 100%); }\n"
                        ".far-tail { top: -30px; }\n";

std::string CardsXml(int lonelyCard)
{
    std::string xml = R"(<uielement id="root"><scrollview id="scroll"/><uielement id="content">)";
    for (int i = 0; i < kCards; ++i)
    {
        const std::string tailClass = i == lonelyCard ? "tail far-tail" : "tail";
        xml += "<uielement id=\"card" + std::to_string(i) + "\" class=\"card\"><uielement id=\"tail" +
               std::to_string(i) + "\" class=\"" + tailClass + "\"/></uielement>";
    }
    xml += R"(<uielement id="spacer"/></uielement></uielement>)";
    return xml;
}

// Builds the cards inside the scroll view's content. Null when the build failed or no device runs.
ScrollView* BuildCards(IsolatedUIFixture& fixture, int lonelyCard)
{
    const bool built = fixture.Build(1.0f, CardsXml(lonelyCard), kCss);
    if (!fixture.DeviceAvailable())
        return nullptr;
    EXPECT_TRUE(built) << fixture.Diagnostic();
    auto* scroll = dynamic_cast<ScrollView*>(fixture.Element("scroll"));
    UIElement* content = fixture.Element("content");
    if (!built || !scroll || !content)
        return nullptr;
    // XML children of a ScrollView sit beside its scroll row; the scrolled content is what AddContent holds.
    scroll->AddContent(content->GetParent()->TakeChild(content));
    fixture.Settle();
    return scroll;
}

// The view's clip in window px: the scroll view's clip viewport.
struct Band
{
    float Top = 0.0f;
    float Bottom = 0.0f;
};

Band ViewBand(const ScrollView& scroll)
{
    const UIElement* clip = scroll.GetClipViewport();
    return {clip->GetLayoutY(), clip->GetLayoutY() + clip->GetLayoutHeight()};
}

void ScrollTo(IsolatedUIFixture& fixture, ScrollView& scroll, float scrollY)
{
    scroll.SetScrollY(scrollY);
    fixture.Settle();
}

// Scrolls so that the top of the element `id` lies at the window y `windowY`.
void ScrollElementTo(IsolatedUIFixture& fixture, ScrollView& scroll, const char* id, float windowY)
{
    ScrollTo(fixture, scroll, scroll.GetScrollY() + fixture.Element(id)->GetLayoutY() - windowY);
}

// The joined Rects drawn and the groups joined at one full regeneration.
struct RegenerationWork
{
    size_t Drawn = 0;
    uint64_t Joined = 0;
};

RegenerationWork RegenerateAll(IsolatedUIFixture& fixture)
{
    const uint64_t before = UIManagerShapeAccess::JoinedShapesWritten(fixture.Manager());
    fixture.Manager().MarkStyleDirtyAll();
    fixture.StepFrame();
    return {UIManagerShapeAccess::DrawnJoinedRects(fixture.Manager()),
            UIManagerShapeAccess::JoinedShapesWritten(fixture.Manager()) - before};
}

bool Drawn(IsolatedUIFixture& fixture, const char* id)
{
    return fixture.Manager().FindDrawOrderPosForTesting(*fixture.Element(id)) >= 0;
}

int ShapeLines(const std::vector<std::string>& lines)
{
    Logger::Log::Flush();
    return static_cast<int>(std::count_if(lines.begin(), lines.end(), [](const std::string& line) {
        return line.find("[UI] Shape part") != std::string::npos;
    }));
}

} // namespace

// 200 groups scrolled away: a full regeneration draws no joined Rect and joins no group. In view,
// the same document draws and joins the groups that show.
TEST(JoinedShapeCull, GroupsScrolledAwayDrawNothingAndJoinNoPartAtAFullRegeneration)
{
    IsolatedUIFixture fixture;
    ScrollView* scroll = BuildCards(fixture, -1);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_NE(scroll, nullptr);

    const RegenerationWork inView = RegenerateAll(fixture);
    ASSERT_GT(inView.Drawn, 0u) << "instrument: no group draws while the first cards show";
    ASSERT_GT(inView.Joined, 0u) << "instrument: no group joins while the first cards show";

    ScrollTo(fixture, *scroll, 1e6f);
    const std::string lastCard = "card" + std::to_string(kCards - 1);
    ASSERT_LE(fixture.Element(lastCard.c_str())->GetLayoutY() + 30.0f, ViewBand(*scroll).Top)
        << "instrument: the last card still shows";

    const RegenerationWork away = RegenerateAll(fixture);
    EXPECT_EQ(away.Drawn, 0u) << "joined Rects drawn for groups that no one sees";
    EXPECT_EQ(away.Joined, 0u) << "groups joined at a full regeneration while no one sees them";
}

// A card whose box the view's top edge cuts draws its joined shape.
TEST(JoinedShapeCull, AGroupPartlyInViewDraws)
{
    IsolatedUIFixture fixture;
    ScrollView* scroll = BuildCards(fixture, -1);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_NE(scroll, nullptr);

    ScrollElementTo(fixture, *scroll, "card120", ViewBand(*scroll).Top - 15.0f);
    const Band view = ViewBand(*scroll);
    const UIElement* card = fixture.Element("card120");
    ASSERT_LT(card->GetLayoutY(), view.Top) << "instrument: the card's top shows";
    ASSERT_GT(card->GetLayoutY() + card->GetLayoutHeight(), view.Top) << "instrument: the card is out of view";
    EXPECT_TRUE(Drawn(fixture, "card120")) << "a card partly in view draws nothing";
}

// A card below the view whose tail alone reaches into it draws its joined shape, at a full
// regeneration and after a scroll that brings only the tail into view.
TEST(JoinedShapeCull, AGroupWhosePartAloneReachesIntoTheViewDraws)
{
    IsolatedUIFixture fixture;
    ScrollView* scroll = BuildCards(fixture, -1);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_NE(scroll, nullptr);

    // The card's top 4 px below the view's bottom edge: its tail, 9 px above the card, shows.
    ScrollElementTo(fixture, *scroll, "card100", ViewBand(*scroll).Bottom + 4.0f);
    const Band view = ViewBand(*scroll);
    ASSERT_GE(fixture.Element("card100")->GetLayoutY(), view.Bottom) << "instrument: the card's box shows";
    ASSERT_LT(fixture.Element("tail100")->GetLayoutY(), view.Bottom) << "instrument: the tail is out of view";
    EXPECT_TRUE(Drawn(fixture, "card100")) << "the scroll that shows the tail drew nothing of its card";

    RegenerateAll(fixture);
    EXPECT_TRUE(Drawn(fixture, "card100")) << "a full regeneration culled a card whose tail shows";
}

// A group out of view writes none of its shape lines: they come when it shows.
TEST(JoinedShapeCull, AGroupOutOfViewWritesNoShapeLineUntilItShows)
{
    constexpr int kLonely = 150;
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    IsolatedUIFixture fixture;
    ScrollView* scroll = BuildCards(fixture, kLonely);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_NE(scroll, nullptr);

    RegenerateAll(fixture);
    EXPECT_EQ(ShapeLines(lines), 0) << "a card out of view wrote a shape line";

    const std::string lonelyCard = "card" + std::to_string(kLonely);
    ScrollElementTo(fixture, *scroll, lonelyCard.c_str(), ViewBand(*scroll).Top + 40.0f);
    ASSERT_TRUE(Drawn(fixture, lonelyCard.c_str())) << "instrument: the card does not show";
    EXPECT_EQ(ShapeLines(lines), 1) << "the card's gap line did not come once when it showed";
}
