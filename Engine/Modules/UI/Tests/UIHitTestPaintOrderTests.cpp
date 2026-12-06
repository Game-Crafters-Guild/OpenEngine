// The pointer reaches the element that the UI render paints on top at the
// pointer. Each case reads both answers at one point: the element whose color
// the readback shows, and the element that the hit test gives the pointer.

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "IsolatedUIFixture.h"
#include "UIPixelReadback.h"

#include "Mathematics/Vector2.h"
#include "UI/Controls/Mount.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UITargetSpace.h"

using GameEngine::UITesting::IsolatedUIFixture;
using GameEngine::UITesting::PixelAt;
using GameEngine::UITesting::RenderUiToBytes;
using GameEngine::UITesting::Rgb;
using namespace GameEngine;

namespace
{

// One element of a case: its id and its CSS declarations without a color. The
// test gives each element its own color from kPalette.
struct PaintedBox
{
    std::string Id;
    std::string Declarations;
};

struct OverlayAssignment
{
    std::string Id;
    OverlayLayer Layer = OverlayLayer::None;
};

struct PaintOrderCase
{
    std::string Name;
    std::string Xml;
    std::vector<PaintedBox> Boxes;
    std::vector<OverlayAssignment> Overlays;
    // The pointer goes to the center of this element.
    std::string ProbeId;
    // The element that the paint draws on top at the probe.
    std::string ExpectedId;
};

// Colors that the encoded sRGB readback returns unchanged. The root is black.
constexpr std::array<Rgb, 7> kPalette{{
    {255, 0, 0},
    {0, 255, 0},
    {0, 0, 255},
    {255, 255, 0},
    {255, 0, 255},
    {0, 255, 255},
    {255, 255, 255},
}};
constexpr Rgb kRootColor{0, 0, 0};

std::string CssHex(const Rgb& color)
{
    constexpr char kDigits[] = "0123456789ABCDEF";
    std::string text = "#";
    for (const int channel : {color.R, color.G, color.B})
    {
        text += kDigits[(channel >> 4) & 0xF];
        text += kDigits[channel & 0xF];
    }
    return text;
}

std::string CaseCss(const PaintOrderCase& paintCase)
{
    std::string css = "#root { position: relative; width: 800px; height: 600px; background-color: " +
                      CssHex(kRootColor) + "; }\n";
    for (size_t index = 0; index < paintCase.Boxes.size(); ++index)
    {
        const PaintedBox& box = paintCase.Boxes[index];
        css += "#" + box.Id + " { " + box.Declarations + " background-color: " + CssHex(kPalette[index]) + "; }\n";
    }
    return css;
}

bool ColorsMatch(const Rgb& pixel, const Rgb& color)
{
    constexpr int kChannelTolerance = 24;
    return std::abs(pixel.R - color.R) <= kChannelTolerance && std::abs(pixel.G - color.G) <= kChannelTolerance &&
           std::abs(pixel.B - color.B) <= kChannelTolerance;
}

// The id of the element whose color the readback shows, or a description of the
// color when no element of the case has it.
std::string PaintedIdFromColor(const PaintOrderCase& paintCase, const Rgb& pixel)
{
    if (ColorsMatch(pixel, kRootColor))
        return "root";
    for (size_t index = 0; index < paintCase.Boxes.size(); ++index)
    {
        if (ColorsMatch(pixel, kPalette[index]))
            return paintCase.Boxes[index].Id;
    }
    return "<color " + std::to_string(pixel.R) + "," + std::to_string(pixel.G) + "," + std::to_string(pixel.B) + ">";
}

// The center of the element's border box, in logical px. The fixture runs at
// content scale 1, so this is also the readback pixel. Empty when the tree has
// no element with that id.
std::optional<Mathematics::Vector2> CenterOf(const IsolatedUIFixture& fixture, const std::string& id)
{
    const UIElement* element = fixture.Element(id);
    if (!element)
        return std::nullopt;
    return Mathematics::Vector2(element->GetLayoutX() + element->GetLayoutWidth() * 0.5f,
                                element->GetLayoutY() + element->GetLayoutHeight() * 0.5f);
}

// The id of the element under the pointer after one move to `point`.
std::string HoveredIdAt(IsolatedUIFixture& fixture, Mathematics::Vector2 point)
{
    fixture.Manager().OnMouseMove(point.x, point.y);
    fixture.StepFrame();
    const UIElement* hovered = fixture.Manager().GetHoveredElement();
    return hovered ? hovered->GetId() : std::string("<none>");
}

std::string PaintedIdAt(const IsolatedUIFixture& fixture, const PaintOrderCase& paintCase, Mathematics::Vector2 point)
{
    const std::vector<uint8_t> pixels = RenderUiToBytes(fixture.Manager(), UI::UITargetSpace::EncodedSrgb());
    if (pixels.empty())
        return "<no readback>";
    return PaintedIdFromColor(paintCase,
                              PixelAt(pixels, static_cast<uint32_t>(point.x), static_cast<uint32_t>(point.y)));
}

// A box of 300 x 300 px at (100, 100) in the root.
const std::string kPlaced = "position: absolute; left: 100px; top: 100px; width: 300px; height: 300px;";
// A box that fills its parent of 300 x 300 px.
const std::string kFill = "position: absolute; left: 0px; top: 0px; width: 300px; height: 300px;";

std::string ZIndex(int value)
{
    return " z-index: " + std::to_string(value) + ";";
}

std::vector<PaintOrderCase> PaintOrderCases()
{
    const std::string list = kPlaced + ZIndex(1000);
    return {
        {"a later sibling paints over a raised child of an earlier sibling",
         R"(<uielement id="root"><uielement id="list"><uielement id="holder"><uielement id="raised"/></uielement><uielement id="cover"/></uielement></uielement>)",
         {{"list", list}, {"holder", kFill}, {"raised", kFill + ZIndex(5)}, {"cover", kFill}},
         {},
         "list",
         "cover"},
        {"a child of negative z-index paints over its parent",
         R"(<uielement id="root"><uielement id="list"><uielement id="holder"><uielement id="sunk"/></uielement></uielement></uielement>)",
         {{"list", list}, {"holder", kFill}, {"sunk", kFill + ZIndex(-1)}},
         {},
         "list",
         "sunk"},
        {"a child z-index orders the child among its siblings",
         R"(<uielement id="root"><uielement id="list"><uielement id="bar"/><uielement id="row"/></uielement></uielement>)",
         {{"list", list},
          {"bar", "position: absolute; left: 260px; top: 0px; width: 40px; height: 300px;" + ZIndex(50)},
          {"row", kFill}},
         {},
         "bar",
         "bar"},
        {"a popup that is not an overlay paints under a later sibling of its parent",
         R"(<uielement id="root"><uielement id="anchor"><uielement id="popup"/></uielement><uielement id="under"/></uielement>)",
         {{"anchor", kPlaced}, {"popup", kFill + ZIndex(1000)}, {"under", kPlaced}},
         {},
         "under",
         "under"},
        {"a popup on an overlay layer paints over the main tree",
         R"(<uielement id="root"><uielement id="anchor"><uielement id="popup"/></uielement><uielement id="under"/></uielement>)",
         {{"anchor", kPlaced}, {"popup", kFill}, {"under", kPlaced}},
         {{"popup", OverlayLayer::Dropdown}},
         "under",
         "popup"},
        {"a popup in an overlay paints after the overlays found before it",
         R"(<uielement id="root"><uielement id="host"><uielement id="popup"/></uielement><uielement id="later"/></uielement>)",
         {{"host", kPlaced}, {"popup", kFill}, {"later", kPlaced}},
         {{"host", OverlayLayer::Modal}, {"popup", OverlayLayer::Dropdown}, {"later", OverlayLayer::Modal}},
         "later",
         "popup"},
        {"a higher parent paints over every child of a lower parent",
         R"(<uielement id="root"><uielement id="high"><uielement id="highChild"/></uielement><uielement id="low"><uielement id="lowChild"/></uielement></uielement>)",
         {{"high", kPlaced + ZIndex(20)},
          {"highChild", kFill + ZIndex(1)},
          {"low", kPlaced + ZIndex(10)},
          {"lowChild", kFill + ZIndex(500)}},
         {},
         "high",
         "highChild"},
        {"a later sibling paints over a child of a negative sibling",
         R"(<uielement id="root"><uielement id="outer"><uielement id="middle"><uielement id="deep"/></uielement><uielement id="later"/></uielement></uielement>)",
         {{"outer", kPlaced + ZIndex(5)},
          {"middle", kFill + ZIndex(-2)},
          {"deep", kFill + ZIndex(9)},
          {"later", kFill}},
         {},
         "outer",
         "later"},
        {"an equal z-index of 0 goes to the later sibling",
         R"(<uielement id="root"><uielement id="list"><uielement id="first"/><uielement id="second"/></uielement></uielement>)",
         {{"list", list}, {"first", kFill}, {"second", kFill}},
         {},
         "list",
         "second"},
        {"an equal z-index of 5 goes to the later sibling",
         R"(<uielement id="root"><uielement id="list"><uielement id="first"/><uielement id="second"/></uielement></uielement>)",
         {{"list", list}, {"first", kFill + ZIndex(5)}, {"second", kFill + ZIndex(5)}},
         {},
         "list",
         "second"},
    };
}

// Loads the case, puts the overlays on their layers, then settles. False with
// `why` set when the fixture cannot build the case.
bool BuildCase(IsolatedUIFixture& fixture, const PaintOrderCase& paintCase, std::string& why)
{
    if (!fixture.Load(1.0f, paintCase.Xml, CaseCss(paintCase)))
    {
        why = fixture.DeviceAvailable() ? ("fixture load failed: " + fixture.Diagnostic()) : "no Vulkan device";
        return false;
    }
    for (const OverlayAssignment& overlay : paintCase.Overlays)
    {
        UIElement* element = fixture.Element(overlay.Id);
        if (!element)
        {
            why = "no element #" + overlay.Id + " for an overlay";
            return false;
        }
        element->SetOverlayLayer(overlay.Layer);
    }
    fixture.Settle();
    return true;
}

// A list of z-index 1000, as the editor's dropdown list has. The bar (z-index
// 50) lies over the right edge of the row and comes first in the tree.
constexpr char kListXml[] =
    R"(<uielement id="root"><uielement id="list"><uielement id="bar"/><uielement id="row"/></uielement></uielement>)";
constexpr char kListCss[] = R"(
#root { position: relative; width: 800px; height: 600px; background-color: #000000; }
#list { position: absolute; left: 100px; top: 100px; width: 300px; height: 300px; z-index: 1000; background-color: #000000; }
#row { position: absolute; left: 0px; top: 0px; width: 300px; height: 300px; background-color: #FF0000; }
#bar { position: absolute; left: 260px; top: 0px; width: 40px; height: 300px; z-index: 50; background-color: #0000FF; }
)";

} // namespace

TEST(UIHitTestPaintOrderTests, ThePointerReachesTheElementPaintedOnTop)
{
    for (const PaintOrderCase& paintCase : PaintOrderCases())
    {
        SCOPED_TRACE(paintCase.Name);
        IsolatedUIFixture fixture;
        std::string why;
        if (!BuildCase(fixture, paintCase, why))
        {
            if (!fixture.DeviceAvailable())
                GTEST_SKIP() << why;
            ADD_FAILURE() << why;
            continue;
        }
        const std::optional<Mathematics::Vector2> probe = CenterOf(fixture, paintCase.ProbeId);
        if (!probe)
        {
            ADD_FAILURE() << "no element #" << paintCase.ProbeId << " to probe";
            continue;
        }

        const std::string painted = PaintedIdAt(fixture, paintCase, *probe);
        EXPECT_EQ(painted, paintCase.ExpectedId) << "the paint draws another element on top";
        EXPECT_EQ(HoveredIdAt(fixture, *probe), painted) << "the pointer reaches an element that the paint does not show";
    }
}

// A Mount paints its target in place, after its own children. The target lies
// over the child, so the readback and the pointer both give the target.
TEST(UIHitTestPaintOrderTests, AMountTargetPaintsAndTakesThePointerAfterTheMountChildren)
{
    const PaintOrderCase mountCase{"a Mount target paints after the children of the Mount",
                                   R"(<uielement id="root"/>)",
                                   {{"host", kPlaced}, {"child", kFill}, {"target", kFill}},
                                   {},
                                   "host",
                                   "target"};
    IsolatedUIFixture fixture;
    const bool loaded = fixture.Load(1.0f, mountCase.Xml, CaseCss(mountCase));
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "no Vulkan device";
    ASSERT_TRUE(loaded) << fixture.Diagnostic();

    // The target is not owned by the Mount. It is declared after the fixture, so
    // it is destroyed before the manager.
    auto target = std::make_unique<UIElement>();
    target->SetId("target");
    auto host = std::make_unique<Mount>();
    host->SetId("host");
    auto child = std::make_unique<UIElement>();
    child->SetId("child");
    host->AddChild(std::move(child));
    host->SetTarget(target.get());
    fixture.Element("root")->AddChild(std::move(host));
    fixture.Settle();

    const std::optional<Mathematics::Vector2> probe = CenterOf(fixture, mountCase.ProbeId);
    ASSERT_TRUE(probe.has_value()) << "no element #" << mountCase.ProbeId;
    const std::string painted = PaintedIdAt(fixture, mountCase, *probe);
    EXPECT_EQ(painted, mountCase.ExpectedId) << "the paint draws another element on top";
    EXPECT_EQ(HoveredIdAt(fixture, *probe), painted) << "the pointer reaches an element that the paint does not show";
}

// The reported case: the bar is first in the tree, so only its z-index among the
// list's children puts it over the row. The press reaches the bar.
TEST(UIHitTestPaintOrderTests, APressReachesTheBarThatPaintsOverTheRow)
{
    IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kListXml, kListCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "no Vulkan device";
    ASSERT_TRUE(built) << fixture.Diagnostic();
    const std::optional<Mathematics::Vector2> onBar = CenterOf(fixture, "bar");
    ASSERT_TRUE(onBar.has_value()) << "no element #bar";

    int barPresses = 0;
    int rowPresses = 0;
    fixture.Element("bar")->RegisterEventHandler(kEventMouseDown, [&barPresses](UIEvent&) { ++barPresses; });
    fixture.Element("row")->RegisterEventHandler(kEventMouseDown, [&rowPresses](UIEvent&) { ++rowPresses; });
    fixture.Manager().OnMouseMove(onBar->x, onBar->y);
    fixture.StepFrame();
    fixture.Manager().OnMouseButton(0, true);
    fixture.StepFrame();
    fixture.Manager().OnMouseButton(0, false);
    fixture.StepFrame();
    EXPECT_EQ(barPresses, 1);
    EXPECT_EQ(rowPresses, 0);
}

// A bar that takes no pointer events, and a bar that is hidden, are passed over:
// the row under them takes the pointer.
TEST(UIHitTestPaintOrderTests, ABarWithoutPointerEventsOrHiddenLeavesThePointerToTheRow)
{
    for (const char* barRule : {"#bar { pointer-events: none; }", "#bar { visibility: hidden; }"})
    {
        SCOPED_TRACE(barRule);
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(1.0f, kListXml, std::string(kListCss) + barRule);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "no Vulkan device";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        const std::optional<Mathematics::Vector2> onBar = CenterOf(fixture, "bar");
        ASSERT_TRUE(onBar.has_value()) << "no element #bar";

        EXPECT_EQ(HoveredIdAt(fixture, *onBar), "row");
    }
}
