// The hover tooltip stays inside the window, flips a side with no room, and sits against its
// anchor panel inside the panel's span. A pinned tooltip shows until the pin ends, and hides
// while its source is hidden or swapped out of its dock tab. A destroyed source ends the pin. The
// bubble's arrow is attached from its first shown frame, and the engine's own bubble writes no shape line.
// A new root gets a bubble of its own.

#include <gtest/gtest.h>

#include <algorithm>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "ElementOverwrittenWhenFreed.h"
#include "IsolatedUIFixture.h"
#include "LogCapture.h"

#include "Logger/Logger.h"
#include "Mathematics/Rect.h"

#include "UI/Controls/Label.h"
#include "UI/Controls/Mount.h"
#include "UI/Layout/ElementOverrideHelpers.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"

using namespace GameEngine;

namespace
{

// A 400 x 300 window with one tooltip source in its bottom-right corner.
constexpr char kXml[] = R"(<uielement id="root"><uielement id="source"/></uielement>)";
constexpr char kCss[] = R"(
#root { width: 400px; height: 300px; }
#source { position: absolute; left: 340px; top: 260px; width: 50px; height: 30px; }
)";

// Fits to the left of and above the source, not to its right or below it.
constexpr char kShortText[] = "Move";
// Wider than the room on either side of the source.
constexpr char kWideText[] = "A tooltip wider than the room between its source and the window edge";

struct Placed
{
    float SourceX = 0.0f;
    float SourceY = 0.0f;
    float X = 0.0f;
    float Y = 0.0f;
    float W = 0.0f;
    float H = 0.0f;
};

// Moves the pointer onto `source` with `text` as its tooltip and runs past the 0.5 s hover delay, then frames
// for the bubble to measure and place.
void HoverPastTheDelay(UITesting::IsolatedUIFixture& fixture, UIElement& source, const char* text)
{
    source.SetTooltip(text);
    fixture.Manager().OnMouseMove(source.GetLayoutX() + 5.0f, source.GetLayoutY() + 5.0f);
    for (int frame = 0; frame < 4; ++frame)
        fixture.PumpSeconds(0.3f);
}

// Hovers the source past the hover delay. False when the fixture cannot run
// (`skipped`, the caller skips) or no bubble was placed.
bool HoverSource(UIElement::TooltipPlacement placement, const char* text, Placed& placed, bool& skipped)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, kCss);
    skipped = !fixture.DeviceAvailable();
    if (skipped || !built)
        return false;

    UIElement* source = fixture.Element("source");
    source->SetTooltipPlacement(placement);
    HoverPastTheDelay(fixture, *source, text);
    const UIElement* bubble = fixture.Element("ui-tooltip-wrapper");
    if (!bubble || bubble->GetLayoutWidth() <= 0.0f)
        return false;
    placed = {source->GetLayoutX(), source->GetLayoutY(), bubble->GetLayoutX(), bubble->GetLayoutY(),
              bubble->GetLayoutWidth(), bubble->GetLayoutHeight()};
    return true;
}

// True when the tooltip bubble is placed in the window; a hidden bubble is parked off it.
bool BubbleShown(const UITesting::IsolatedUIFixture& fixture)
{
    const UIElement* bubble = fixture.Element("ui-tooltip-wrapper");
    return bubble && bubble->GetLayoutX() >= 0.0f && bubble->GetLayoutY() >= 0.0f;
}

// True when the tooltip bubble paints an arrow with its box: its Rect is a joined shape.
bool BubbleHasArrow(const UITesting::IsolatedUIFixture& fixture)
{
    for (const UI::UIPrimitive& box : fixture.Primitives("ui-tooltip", UI::PrimitiveMode::Rect))
    {
        if ((box.ModeAndFlags & UI::kPrimShapePartsBit) != 0u)
            return true;
    }
    return false;
}

// Frames for a pinned bubble to measure and place, shorter than the hover delay.
void PumpPinFrames(UITesting::IsolatedUIFixture& fixture)
{
    for (int frame = 0; frame < 3; ++frame)
        fixture.PumpSeconds(0.05f);
}

// Frames for a hovered bubble to place again after a change, shorter than the hover delay.
void PumpPlaceFrames(UITesting::IsolatedUIFixture& fixture)
{
    for (int frame = 0; frame < 3; ++frame)
        fixture.StepFrame();
}

// A dock-style Mount in the window's top-left corner showing one of two 120 x 80 tab panels;
// the first holds a tooltip source. The test owns the panels, as a dockspace does.
struct MountedTabs
{
    Mount* Host = nullptr;
    std::unique_ptr<UIElement> First;
    std::unique_ptr<UIElement> Second;
    UIElement* Source = nullptr;
};

std::unique_ptr<UIElement> MakeTabPanel()
{
    auto panel = std::make_unique<UIElement>();
    panel->Style().Set(Style::Width, StyleLength::Px(120.0f)).Set(Style::Height, StyleLength::Px(80.0f));
    return panel;
}

MountedTabs MountTabs(UITesting::IsolatedUIFixture& fixture)
{
    MountedTabs tabs;
    auto host = std::make_unique<Mount>();
    UI::Layout::SetAbsolutePosition(*host, Mathematics::Rect{0.0f, 0.0f, 120.0f, 80.0f});
    tabs.Host = host.get();
    fixture.Manager().GetRootElement()->AddChild(std::move(host));
    tabs.First = MakeTabPanel();
    tabs.Second = MakeTabPanel();
    auto source = std::make_unique<UIElement>();
    source->Style().Set(Style::Width, StyleLength::Px(60.0f)).Set(Style::Height, StyleLength::Px(20.0f));
    source->SetTooltip(kShortText);
    tabs.Source = source.get();
    tabs.First->AddChild(std::move(source));
    tabs.Host->SetTarget(tabs.First.get());
    return tabs;
}

// Gives the tree a bubble whose memory a stale pointer cannot take for a live one. The overlay adopts a bubble
// that it finds in the tree.
void AddBubbleOverwrittenWhenFreed(UIElement& root)
{
    using Element = UITesting::OverwrittenWhenFreed<UIElement>;
    auto wrapper = std::make_unique<Element>();
    wrapper->SetId("ui-tooltip-wrapper");
    auto bubble = std::make_unique<Element>();
    bubble->SetId("ui-tooltip");
    auto text = std::make_unique<UITesting::OverwrittenWhenFreed<Label>>();
    text->SetId("ui-tooltip-text");
    bubble->AddChild(std::move(text));
    wrapper->AddChild(std::move(bubble));
    root.AddChild(std::move(wrapper));
}

void ExpectInsideTheWindow(const Placed& bubble)
{
    EXPECT_GE(bubble.X, 0.0f);
    EXPECT_GE(bubble.Y, 0.0f);
    EXPECT_LE(bubble.X + bubble.W, 400.0f) << "right edge";
    EXPECT_LE(bubble.Y + bubble.H, 300.0f) << "bottom edge";
}

} // namespace

TEST(TooltipPlacementTests, ARightTooltipAtTheWindowsRightEdgeFlipsLeft)
{
    Placed bubble;
    bool skipped = false;
    const bool shown = HoverSource(UIElement::TooltipPlacement::Right, kShortText, bubble, skipped);
    if (skipped)
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(shown) << "no tooltip shown";
    ExpectInsideTheWindow(bubble);
    EXPECT_LE(bubble.X + bubble.W, bubble.SourceX) << "the bubble sits left of its source";
}

TEST(TooltipPlacementTests, ABelowTooltipAtTheWindowsBottomEdgeFlipsAbove)
{
    Placed bubble;
    bool skipped = false;
    const bool shown = HoverSource(UIElement::TooltipPlacement::Below, kShortText, bubble, skipped);
    if (skipped)
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(shown) << "no tooltip shown";
    ExpectInsideTheWindow(bubble);
    EXPECT_LE(bubble.Y + bubble.H, bubble.SourceY) << "the bubble sits above its source";
}

// Neither side has room for the bubble: it is clamped inside the window instead.
TEST(TooltipPlacementTests, ARightTooltipThatFitsOnNeitherSideStaysInsideTheWindow)
{
    Placed bubble;
    bool skipped = false;
    const bool shown = HoverSource(UIElement::TooltipPlacement::Right, kWideText, bubble, skipped);
    if (skipped)
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(shown) << "no tooltip shown";
    EXPECT_GT(bubble.W, bubble.SourceX - 16.0f - 6.0f) << "the text must be too wide for the left side";
    ExpectInsideTheWindow(bubble);
}

// A 190 x 130 panel 110 px from the window's right edge holding a grid of 20 x 30 tiles: one in
// the panel's bottom-right corner and one above it.
constexpr char kPanelXml[] =
    R"(<uielement id="root"><uielement id="panel"><uielement id="upper-tile"/><uielement id="tile"/></uielement></uielement>)";
constexpr char kPanelCss[] = R"(
#root { width: 400px; height: 300px; }
#panel { position: absolute; left: 100px; top: 160px; width: 190px; height: 130px; }
#upper-tile { position: absolute; left: 170px; top: 50px; width: 20px; height: 30px; }
#tile { position: absolute; left: 170px; top: 90px; width: 20px; height: 30px; }
)";

// The tile's tooltip, anchored to the panel, sits above the panel inside its span: it does not
// cover the tile above it or run past the panel's right edge.
TEST(TooltipPlacementTests, ATooltipAnchoredToItsPanelSitsAboveThePanelInsideItsSpan)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kPanelXml, kPanelCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    UIElement* panel = fixture.Element("panel");
    UIElement* tile = fixture.Element("tile");
    tile->SetTooltip(kShortText);
    tile->SetTooltipPlacement(UIElement::TooltipPlacement::Above);
    tile->SetTooltipAnchor(panel);
    fixture.Manager().OnMouseMove(tile->GetLayoutX() + 5.0f, tile->GetLayoutY() + 5.0f);
    // Past the 0.5 s hover delay, then frames for the bubble to measure and place.
    for (int frame = 0; frame < 4; ++frame)
        fixture.PumpSeconds(0.3f);

    const UIElement* bubble = fixture.Element("ui-tooltip-wrapper");
    ASSERT_NE(bubble, nullptr);
    ASSERT_GT(bubble->GetLayoutWidth(), 0.0f) << "no tooltip shown";
    EXPECT_LE(bubble->GetLayoutY() + bubble->GetLayoutHeight(), panel->GetLayoutY())
        << "the bubble covers the panel's tiles";
    EXPECT_GE(bubble->GetLayoutX(), panel->GetLayoutX()) << "the bubble runs past the panel's left edge";
    EXPECT_LE(bubble->GetLayoutX() + bubble->GetLayoutWidth(), panel->GetLayoutX() + panel->GetLayoutWidth())
        << "the bubble runs past the panel's right edge";
}

// The tile's bubble keeps its arrow when the tile takes the panel as its anchor.
TEST(TooltipPlacementTests, ATooltipAnchoredToItsPanelKeepsItsArrow)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kPanelXml, kPanelCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    UIElement* panel = fixture.Element("panel");
    UIElement* tile = fixture.Element("tile");
    tile->SetTooltip(kShortText);
    tile->SetTooltipPlacement(UIElement::TooltipPlacement::Above);
    const Mathematics::Rect tileRect = tile->GetWindowRect();
    fixture.Manager().OnMouseMove(tileRect.X + 5.0f, tileRect.Y + 5.0f);
    for (int frame = 0; frame < 4; ++frame)
        fixture.PumpSeconds(0.3f);
    ASSERT_TRUE(BubbleShown(fixture)) << "no tooltip shown";
    EXPECT_TRUE(BubbleHasArrow(fixture)) << "an unanchored tooltip has no arrow";

    tile->SetTooltipAnchor(panel);
    PumpPlaceFrames(fixture);
    const UIElement* bubble = fixture.Element("ui-tooltip-wrapper");
    ASSERT_TRUE(BubbleShown(fixture)) << "the anchor hid the tooltip";
    ASSERT_LE(bubble->GetLayoutY() + bubble->GetLayoutHeight(), panel->GetWindowRect().Y)
        << "the anchor did not move the bubble above the panel";
    EXPECT_TRUE(BubbleHasArrow(fixture)) << "the anchored tooltip lost its arrow";
}

// A hidden anchor places the bubble where the tile places it without an anchor, with its arrow.
TEST(TooltipPlacementTests, ATooltipWithAHiddenAnchorSitsAgainstItsTile)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kPanelXml, kPanelCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    UIElement* upperTile = fixture.Element("upper-tile");
    UIElement* tile = fixture.Element("tile");
    tile->SetTooltip(kShortText);
    tile->SetTooltipPlacement(UIElement::TooltipPlacement::Above);
    const Mathematics::Rect tileRect = tile->GetWindowRect();
    fixture.Manager().OnMouseMove(tileRect.X + 5.0f, tileRect.Y + 5.0f);
    for (int frame = 0; frame < 4; ++frame)
        fixture.PumpSeconds(0.3f);
    const UIElement* bubble = fixture.Element("ui-tooltip-wrapper");
    ASSERT_TRUE(BubbleShown(fixture)) << "no tooltip shown";
    const float unanchoredX = bubble->GetLayoutX();
    const float unanchoredY = bubble->GetLayoutY();

    tile->SetTooltipAnchor(upperTile);
    PumpPlaceFrames(fixture);
    ASSERT_LT(bubble->GetLayoutY(), unanchoredY) << "the shown anchor did not move the bubble; the test is vacuous";

    UI::Layout::SetElementHidden(*upperTile, true);
    PumpPlaceFrames(fixture);
    ASSERT_TRUE(BubbleShown(fixture)) << "the hidden anchor hid the tooltip";
    EXPECT_EQ(bubble->GetLayoutX(), unanchoredX) << "the bubble did not return to the tile";
    EXPECT_EQ(bubble->GetLayoutY(), unanchoredY) << "the bubble did not return to the tile";
    EXPECT_TRUE(BubbleHasArrow(fixture)) << "the tile's bubble lost its arrow";
}

// The anchor stays through a change of the tooltip's text and ends when the anchor is destroyed.
TEST(TooltipPlacementTests, ATooltipAnchorOutlivesATextChangeAndEndsWithTheAnchor)
{
    UIElement source;
    auto anchor = std::make_unique<UIElement>();
    source.SetTooltipAnchor(anchor.get());
    source.SetTooltip(kShortText);
    source.SetTooltip(std::string());
    EXPECT_EQ(source.GetTooltipAnchor(), anchor.get()) << "clearing the text dropped the anchor";

    anchor.reset();
    EXPECT_EQ(source.GetTooltipAnchor(), nullptr);
}

// The pointer is away from the source the whole time: the pin alone shows the bubble, at once,
// with the source's text, and the unpin hides it.
TEST(TooltipPlacementTests, APinnedTooltipShowsWithoutAHoverUntilItIsUnpinned)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, kCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    UIElement* source = fixture.Element("source");
    source->SetTooltip(kShortText);
    fixture.Manager().OnMouseMove(5.0f, 5.0f);
    fixture.Manager().PinTooltip(*source);
    // Shorter than the hover delay: the frames the bubble needs to measure and place.
    for (int frame = 0; frame < 3; ++frame)
        fixture.PumpSeconds(0.05f);

    const UIElement* bubble = fixture.Element("ui-tooltip-wrapper");
    ASSERT_NE(bubble, nullptr) << "no tooltip shown";
    EXPECT_GE(bubble->GetLayoutX(), 0.0f) << "the bubble is parked off the window";
    EXPECT_GE(bubble->GetLayoutY(), 0.0f) << "the bubble is parked off the window";
    const UIElement* text = fixture.Element("ui-tooltip-text");
    ASSERT_NE(text, nullptr);
    EXPECT_EQ(text->GetTextContent(), kShortText);

    fixture.Manager().UnpinTooltip(*source);
    fixture.PumpSeconds(0.05f);
    EXPECT_LT(bubble->GetLayoutX(), 0.0f) << "the bubble outlived the pin";
}

// A hidden source shows no bubble, and the bubble comes back when the source shows again.
TEST(TooltipPlacementTests, APinnedTooltipIsHiddenWhileItsSourceIsHidden)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, kCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    UIElement* source = fixture.Element("source");
    source->SetTooltip(kShortText);
    fixture.Manager().OnMouseMove(5.0f, 5.0f);
    fixture.Manager().PinTooltip(*source);
    PumpPinFrames(fixture);
    ASSERT_TRUE(BubbleShown(fixture)) << "the pin shows no bubble; the test is vacuous";

    UI::Layout::SetElementHidden(*source, true);
    PumpPinFrames(fixture);
    EXPECT_FALSE(BubbleShown(fixture)) << "the bubble stays on screen for a hidden source";

    UI::Layout::SetElementHidden(*source, false);
    PumpPinFrames(fixture);
    EXPECT_TRUE(BubbleShown(fixture)) << "the bubble did not come back when the source showed again";
}

// A dock tab swapped out of its Mount leaves the tree without a structure change: the bubble
// hides with it and comes back when the tab is active again.
TEST(TooltipPlacementTests, APinnedTooltipIsHiddenWhileItsDockTabIsSwappedOut)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, kCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    MountedTabs tabs = MountTabs(fixture);
    fixture.Manager().OnMouseMove(390.0f, 5.0f);
    fixture.Manager().PinTooltip(*tabs.Source);
    PumpPinFrames(fixture);
    ASSERT_TRUE(BubbleShown(fixture)) << "the pin shows no bubble; the test is vacuous";

    tabs.Host->SwapTargetForActivation(tabs.Second.get());
    PumpPinFrames(fixture);
    EXPECT_FALSE(BubbleShown(fixture)) << "the bubble stays on screen over the tab that replaced its source's";

    tabs.Host->SwapTargetForActivation(tabs.First.get());
    PumpPinFrames(fixture);
    EXPECT_TRUE(BubbleShown(fixture)) << "the bubble did not come back with its tab";
}

// The source is destroyed while its tab is swapped out, so no structure change reports it:
// the pin ends without reading the freed element, and hover tooltips work again.
TEST(TooltipPlacementTests, APinnedTooltipEndsWhenItsSourceIsDestroyed)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, kCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    MountedTabs tabs = MountTabs(fixture);
    fixture.Manager().OnMouseMove(390.0f, 5.0f);
    fixture.Manager().PinTooltip(*tabs.Source);
    PumpPinFrames(fixture);
    ASSERT_TRUE(BubbleShown(fixture)) << "the pin shows no bubble; the test is vacuous";

    tabs.Host->SwapTargetForActivation(tabs.Second.get());
    tabs.First.reset();
    PumpPinFrames(fixture);
    EXPECT_FALSE(BubbleShown(fixture)) << "the bubble outlived its source";

    HoverPastTheDelay(fixture, *fixture.Element("source"), kWideText);
    EXPECT_TRUE(BubbleShown(fixture)) << "the ended pin still holds the tooltip: a hover shows no bubble";
    const UIElement* text = fixture.Element("ui-tooltip-text");
    ASSERT_NE(text, nullptr);
    EXPECT_EQ(text->GetTextContent(), kWideText);
}

// A new root destroys the old tree with the bubble in it. The next tooltip shows in a bubble of the new tree,
// so the overlay holds no element of the old one.
TEST(TooltipPlacementTests, ATooltipShowsInTheNewTreeAfterTheRootIsReplacedWhileOneShows)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, kCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    AddBubbleOverwrittenWhenFreed(*fixture.Manager().GetRootElement());
    HoverPastTheDelay(fixture, *fixture.Element("source"), kShortText);
    ASSERT_TRUE(BubbleShown(fixture)) << "no bubble shows before the change; the test is vacuous";
    ASSERT_EQ(fixture.Element("ui-tooltip-text")->GetTextContent(), kShortText)
        << "the overlay did not adopt the test's bubble; the test is vacuous";
    const UIElement::WeakRef<> oldBubble = UIElement::MakeWeakRef(fixture.Element("ui-tooltip-wrapper"));

    std::unique_ptr<UIElement> next;
    ASSERT_TRUE(UIParsing::XMLParser::ParseLayoutFromString(kXml, next, "next-tree"));
    fixture.Manager().SetRoot(std::move(next));
    ASSERT_EQ(oldBubble.Get(), nullptr) << "the old bubble outlived its tree; the test is vacuous";
    fixture.Settle();

    HoverPastTheDelay(fixture, *fixture.Element("source"), kWideText);
    EXPECT_TRUE(BubbleShown(fixture)) << "a hover shows no bubble in the new tree";
    const UIElement* text = fixture.Element("ui-tooltip-text");
    ASSERT_NE(text, nullptr) << "the new tree has no bubble";
    EXPECT_EQ(text->GetTextContent(), kWideText);
}

namespace
{

// True when the hover bubble's arrow box touches the bubble's box on one edge, within 1 px.
bool ArrowTouchesBubble(const UITesting::IsolatedUIFixture& fixture)
{
    const UIElement* bubble = fixture.Element("ui-tooltip");
    const UIElement* arrow = fixture.Element("ui-tooltip-arrow");
    if (!bubble || !arrow)
        return false;
    constexpr float kTouchPx = 1.0f;
    const Mathematics::Rect b{bubble->GetLayoutX(), bubble->GetLayoutY(), bubble->GetLayoutWidth(),
                              bubble->GetLayoutHeight()};
    const Mathematics::Rect a{arrow->GetLayoutX(), arrow->GetLayoutY(), arrow->GetLayoutWidth(),
                              arrow->GetLayoutHeight()};
    const float dx = std::max({0.0f, a.X - b.Right(), b.X - a.Right()});
    const float dy = std::max({0.0f, a.Y - b.Bottom(), b.Y - a.Bottom()});
    return dx <= kTouchPx && dy <= kTouchPx;
}

// The lines in `lines` that a joined shape writes about its parts.
int ShapeWarnings(const std::vector<std::string>& lines)
{
    Logger::Log::Flush();
    return static_cast<int>(std::count_if(lines.begin(), lines.end(), [](const std::string& line) {
        return line.find("[UI] Shape part") != std::string::npos || line.find("[UI] Shape group") != std::string::npos;
    }));
}

} // namespace

// The hover bubble's arrow is attached on the first three frames it shows, on a first show, on a move to
// a source with a shorter text and on a show that the window's edge clamps; the engine writes no shape line.
TEST(TooltipPlacementTests, AHoverBubblesArrowIsAttachedFromItsFirstFrameAndWritesNoShapeLine)
{
    constexpr char kTwoSourcesXml[] =
        R"(<uielement id="root"><uielement id="wide"/><uielement id="source"/></uielement>)";
    const std::string css = std::string(kCss) + "#wide { position: absolute; left: 20px; top: 20px; width: 50px; "
                                                "height: 30px; }\n";
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kTwoSourcesXml, css);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    fixture.Element("wide")->SetTooltip(kWideText);
    fixture.Element("wide")->SetTooltipPlacement(UIElement::TooltipPlacement::Below);
    fixture.Element("source")->SetTooltip(kShortText);
    fixture.Element("source")->SetTooltipPlacement(UIElement::TooltipPlacement::Right);

    const char* const kHovers[] = {"wide", "source", "wide"};
    for (size_t hover = 0; hover < std::size(kHovers); ++hover)
    {
        const char* id = kHovers[hover];
        SCOPED_TRACE(std::string(id) + ", hover " + std::to_string(hover + 1));
        const UIElement* hovered = fixture.Element(id);
        fixture.Manager().OnMouseMove(hovered->GetLayoutX() + 5.0f, hovered->GetLayoutY() + 5.0f);
        int shownFrames = 0;
        for (int frame = 0; frame < 40 && shownFrames < 3; ++frame)
        {
            fixture.PumpSeconds(0.05f);
            // A bubble before its first content has no size and paints nothing.
            if (!BubbleShown(fixture) || fixture.Element("ui-tooltip")->GetLayoutWidth() <= 0.0f)
                continue;
            ++shownFrames;
            EXPECT_TRUE(BubbleHasArrow(fixture)) << "shown frame " << shownFrames << " has no arrow";
            EXPECT_TRUE(ArrowTouchesBubble(fixture)) << "shown frame " << shownFrames << " has a detached arrow";
        }
        EXPECT_EQ(shownFrames, 3) << "the bubble did not show";
    }
    EXPECT_EQ(ShapeWarnings(lines), 0) << "the engine's own bubble wrote a shape line";
}
