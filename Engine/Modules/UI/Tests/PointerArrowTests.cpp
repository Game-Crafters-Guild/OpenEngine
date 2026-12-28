// The pointer arrow of the hover tooltip and of PopoverArrow: it points at its source's center on each side, stays on
// the bubble's straight edge when clamped, takes the bubble's fill and border, and lines up with an anchored tooltip's hovered tile.
// A PopoverArrow's transform moves, sizes and turns its piece of the bubble's shape.

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "IsolatedUIFixture.h"
#include "LogCapture.h"
#include "UIManagerShapeAccess.h"

#include "Logger/Logger.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Vector2.h"
#include "UI/Controls/PopoverArrow.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"

using namespace GameEngine;
using Mathematics::Vector2;

namespace
{

// A 400 x 300 window with one tooltip source in its middle. The bubble has a fill, a
// border and rounded corners of its own, all from the stylesheet.
constexpr char kCenteredXml[] = R"(<uielement id="root"><uielement id="source"/></uielement>)";
constexpr char kCenteredCss[] = R"(
#root { width: 400px; height: 300px; }
#source { position: absolute; left: 175px; top: 135px; width: 50px; height: 30px; }
.tooltip { background-color: #203040; border-width: 2px; border-color: #c08020; border-radius: 6px; padding: 4px 8px; }
)";

// The same window with the source at its left edge: a bubble below it is clamped to the window.
constexpr char kEdgeCss[] = R"(
#root { width: 400px; height: 300px; }
#source { position: absolute; left: 0px; top: 135px; width: 12px; height: 30px; }
.tooltip { background-color: #203040; border-width: 2px; border-color: #c08020; border-radius: 6px; padding: 4px 8px; }
)";

constexpr char kText[] = "Build Barracks";
constexpr float kBubbleRadius = 6.0f;
constexpr float kBubbleBorder = 2.0f;

// Hovers the source past the hover delay, then pumps frames for the bubble to measure and place.
void HoverSource(UITesting::IsolatedUIFixture& fixture, UIElement::TooltipPlacement placement)
{
    UIElement* source = fixture.Element("source");
    source->SetTooltip(kText);
    source->SetTooltipPlacement(placement);
    fixture.Manager().OnMouseMove(source->GetLayoutX() + 5.0f, source->GetLayoutY() + 5.0f);
    for (int frame = 0; frame < 4; ++frame)
        fixture.PumpSeconds(0.3f);
}

// The arrow a bubble paints with its box, physical px: the polygon part of the bubble's joined
// Rect (ShapeJoin/ShapeParts.h), read back from the records the shader reads.
struct DrawnArrow
{
    UI::ArrowDirection Direction = UI::ArrowDirection::Up;
    Vector2 Tip;
    // From the bubble's outer edge to the tip, and the base on that edge.
    float Height = 0.0f;
    float BaseWidth = 0.0f;
    // The bubble's border on the edge the arrow sits on.
    float Border = 0.0f;
    // The two ends of the base, on the bubble's outer edge, where the arrow is widest.
    Vector2 BaseStart;
    Vector2 BaseEnd;
    // The left and right edges of the bubble as it paints, snapped to device pixels.
    float PaintedLeft = 0.0f;
    float PaintedRight = 0.0f;
};

// The group-space point of the part-space point `q` of `record`.
Vector2 ToGroupSpace(const UI::ShapePartRecord& record, Vector2 q)
{
    const float x = q.x - record.ToPartOffset[0];
    const float y = q.y - record.ToPartOffset[1];
    const float det = record.ToPart[0] * record.ToPart[3] - record.ToPart[2] * record.ToPart[1];
    return Vector2((record.ToPart[3] * x - record.ToPart[2] * y) / det, (-record.ToPart[1] * x + record.ToPart[0] * y) / det);
}

// Physical px that the painter runs the base of an arrow on its bubble into the bubble.
constexpr float kJoinedBaseRunPx = 1.0f;

// The end of an arrow's base as laid out: a base on or inside the bubble's edge at `edge` (a y when
// `alongX`, else an x) runs kJoinedBaseRunPx into the bubble along the arrow's side from `tip`.
Vector2 LaidOutBaseEnd(Vector2 tip, Vector2 end, float edge, bool alongX)
{
    const float tipAcross = alongX ? tip.y : tip.x;
    const float endAcross = alongX ? end.y : end.x;
    const float height = std::abs(endAcross - tipAcross);
    if (height <= std::abs(edge - tipAcross) || height <= kJoinedBaseRunPx)
        return end;
    const float t = (height - kJoinedBaseRunPx) / height;
    return Vector2(tip.x + (end.x - tip.x) * t, tip.y + (end.y - tip.y) * t);
}

// The arrow of `bubbleId`'s joined Rect: none when the bubble paints no arrow.
std::optional<DrawnArrow> BubbleArrow(const UITesting::IsolatedUIFixture& fixture, const char* bubbleId)
{
    for (const UI::UIPrimitive& box : fixture.Primitives(bubbleId, UI::PrimitiveMode::Rect))
    {
        if ((box.ModeAndFlags & UI::kPrimShapePartsBit) == 0u)
            continue;
        // A joined Rect keeps its element rect inside the padding ExpandForEffects stores.
        const float left = box.X + box.UvRect[0];
        const float top = box.Y + box.UvRect[1];
        const float right = box.X + box.W - box.UvRect[2];
        const float bottom = box.Y + box.H - box.UvRect[3];
        const uint32_t first = box.TextureIndex & UI::kShapeFirstSlotMask;
        const uint32_t count = (box.TextureIndex >> UI::kShapePartCountShift) + 1u;
        for (uint32_t slot = first; slot < first + count; ++slot)
        {
            const UI::ShapePartRecord* record = UIManagerShapeAccess::ShapePart(fixture.Manager(), slot);
            if (!record || (record->Bits & UI::kShapePartKindMask) != static_cast<uint32_t>(UI::ShapePartKind::Polygon))
                continue;
            const UI::ShapePartRecord* pointSlot = UIManagerShapeAccess::ShapePart(fixture.Manager(), record->PointSlot);
            if (!pointSlot)
                continue;
            const auto points = std::bit_cast<UI::ShapePartPoints>(*pointSlot);
            const uint32_t pointCount = (record->Bits & UI::kShapePartPointCountMask) >> UI::kShapePartPointCountShift;
            if (pointCount != 3u)
                continue;
            // The tip is the point farthest out of the bubble; the other two are the base.
            Vector2 corners[3];
            float farthest = -1.0f;
            size_t tipIndex = 0;
            for (size_t i = 0; i < 3; ++i)
            {
                corners[i] = ToGroupSpace(*record, Vector2(points.Points[i * 2], points.Points[i * 2 + 1]));
                const float out = std::max({left - corners[i].x, top - corners[i].y, corners[i].x - right,
                                            corners[i].y - bottom});
                if (out > farthest)
                {
                    farthest = out;
                    tipIndex = i;
                }
            }
            DrawnArrow arrow;
            arrow.Tip = corners[tipIndex];
            Vector2 baseA = corners[(tipIndex + 1) % 3];
            Vector2 baseB = corners[(tipIndex + 2) % 3];
            if (arrow.Tip.y < top)
                arrow.Direction = UI::ArrowDirection::Up;
            else if (arrow.Tip.y > bottom)
                arrow.Direction = UI::ArrowDirection::Down;
            else if (arrow.Tip.x < left)
                arrow.Direction = UI::ArrowDirection::Left;
            else
                arrow.Direction = UI::ArrowDirection::Right;
            const bool alongX = arrow.Direction == UI::ArrowDirection::Up || arrow.Direction == UI::ArrowDirection::Down;
            // The base as laid out, before the painter ran it into the bubble.
            const float edge = arrow.Direction == UI::ArrowDirection::Up     ? top
                               : arrow.Direction == UI::ArrowDirection::Down ? bottom
                               : arrow.Direction == UI::ArrowDirection::Left ? left
                                                                             : right;
            baseA = LaidOutBaseEnd(arrow.Tip, baseA, edge, alongX);
            baseB = LaidOutBaseEnd(arrow.Tip, baseB, edge, alongX);
            if ((alongX ? baseA.x : baseA.y) > (alongX ? baseB.x : baseB.y))
                std::swap(baseA, baseB);
            arrow.BaseStart = baseA;
            arrow.BaseEnd = baseB;
            arrow.BaseWidth = alongX ? baseB.x - baseA.x : baseB.y - baseA.y;
            arrow.Height = farthest;
            arrow.PaintedLeft = left;
            arrow.PaintedRight = right;
            switch (arrow.Direction)
            {
            case UI::ArrowDirection::Down:
                arrow.Border = box.BorderWidths[3];
                break;
            case UI::ArrowDirection::Left:
                arrow.Border = box.BorderWidths[0];
                break;
            case UI::ArrowDirection::Right:
                arrow.Border = box.BorderWidths[2];
                break;
            case UI::ArrowDirection::Up:
            default:
                arrow.Border = box.BorderWidths[1];
                break;
            }
            return arrow;
        }
    }
    return std::nullopt;
}

struct Box
{
    float X = 0.0f;
    float Y = 0.0f;
    float W = 0.0f;
    float H = 0.0f;
};

Box LayoutBox(const UIElement& element, float scale)
{
    return {element.GetLayoutX() * scale, element.GetLayoutY() * scale, element.GetLayoutWidth() * scale,
            element.GetLayoutHeight() * scale};
}

// A 200 x 120 panel holding 20 x 30 tiles in three rows. The top row has a tile at each end of
// the panel and two between them; the column at x 90 has a tile in each row.
constexpr char kGridXml[] = R"(<uielement id="root"><uielement id="panel">
<uielement id="row0-col0"/><uielement id="row0-col1"/><uielement id="row0-col2"/><uielement id="row0-col3"/>
<uielement id="row1-col1"/><uielement id="row2-col1"/></uielement></uielement>)";
constexpr char kGridCss[] = R"(
#root { width: 400px; height: 300px; }
#panel { position: absolute; left: 100px; top: 150px; width: 200px; height: 120px; }
#row0-col0 { position: absolute; left: 0px; top: 0px; width: 20px; height: 30px; }
#row0-col1 { position: absolute; left: 90px; top: 0px; width: 20px; height: 30px; }
#row0-col2 { position: absolute; left: 140px; top: 0px; width: 20px; height: 30px; }
#row0-col3 { position: absolute; left: 180px; top: 0px; width: 20px; height: 30px; }
#row1-col1 { position: absolute; left: 90px; top: 45px; width: 20px; height: 30px; }
#row2-col1 { position: absolute; left: 90px; top: 90px; width: 20px; height: 30px; }
.tooltip { background-color: #203040; border-width: 2px; border-color: #c08020; border-radius: 6px; padding: 4px 8px; }
)";
constexpr const char* kGridTiles[] = {"row0-col0", "row0-col1", "row0-col2", "row0-col3", "row1-col1", "row2-col1"};

// A 60 x 240 panel holding 20 x 30 tiles in two columns: one in each column at y 100, and one
// in the right column at y 160.
constexpr char kColumnXml[] = R"(<uielement id="root"><uielement id="panel">
<uielement id="left-row1"/><uielement id="right-row1"/><uielement id="right-row2"/></uielement></uielement>)";
constexpr char kColumnCss[] = R"(
#root { width: 400px; height: 300px; }
#panel { position: absolute; left: 170px; top: 30px; width: 60px; height: 240px; }
#left-row1 { position: absolute; left: 0px; top: 100px; width: 20px; height: 30px; }
#right-row1 { position: absolute; left: 40px; top: 100px; width: 20px; height: 30px; }
#right-row2 { position: absolute; left: 40px; top: 160px; width: 20px; height: 30px; }
.tooltip { background-color: #203040; border-width: 2px; border-color: #c08020; border-radius: 6px; padding: 4px 8px; }
)";
constexpr const char* kColumnTiles[] = {"left-row1", "right-row1", "right-row2"};

// Gives each tile the same tooltip, on `placement`, anchored to the panel.
void AnchorTilesToThePanel(UITesting::IsolatedUIFixture& fixture, std::span<const char* const> tiles,
                           UIElement::TooltipPlacement placement)
{
    UIElement* panel = fixture.Element("panel");
    for (const char* id : tiles)
    {
        UIElement* tile = fixture.Element(id);
        tile->SetTooltip(kText);
        tile->SetTooltipPlacement(placement);
        tile->SetTooltipAnchor(panel);
    }
}

struct HoveredArrow
{
    Box Bubble;
    Box Tile;
    Vector2 Tip;
    DrawnArrow Arrow;
};

// Moves the pointer onto the tile and pumps past the hover delay. False when no arrow is drawn.
bool HoverTile(UITesting::IsolatedUIFixture& fixture, const char* tileId, HoveredArrow& out)
{
    const UIElement* tile = fixture.Element(tileId);
    fixture.Manager().OnMouseMove(tile->GetLayoutX() + 5.0f, tile->GetLayoutY() + 5.0f);
    for (int frame = 0; frame < 4; ++frame)
        fixture.PumpSeconds(0.3f);
    const std::optional<DrawnArrow> arrow = BubbleArrow(fixture, "ui-tooltip");
    if (!arrow)
        return false;
    out.Arrow = *arrow;
    out.Tip = arrow->Tip;
    out.Bubble = LayoutBox(*fixture.Element("ui-tooltip"), 1.0f);
    out.Tile = LayoutBox(*tile, 1.0f);
    return true;
}

// The arrow's base keeps to the straight part of the painted bubble's edge, between its rounded corners.
void ExpectOnTheStraightEdge(const DrawnArrow& arrow, float radius)
{
    for (const Vector2 end : {arrow.BaseStart, arrow.BaseEnd})
    {
        EXPECT_GE(end.x, arrow.PaintedLeft + radius - 0.01f) << "the arrow is on the rounded corner";
        EXPECT_LE(end.x, arrow.PaintedRight - radius + 0.01f) << "the arrow is on the rounded corner";
    }
}

float CenterX(const Box& box)
{
    return box.X + box.W * 0.5f;
}

float CenterY(const Box& box)
{
    return box.Y + box.H * 0.5f;
}

// A 200 x 120 popup with a 2 px border and rounded corners. The box of its PopoverArrow comes from each test.
constexpr char kPopupCss[] = R"(
#root { width: 400px; height: 300px; }
#panel { position: absolute; left: 100px; top: 40px; width: 200px; height: 120px; background-color: #203040; border-width: 2px; border-color: #c08020; border-radius: 6px; }
)";

// The popup with its arrow on `side`, the arrow styled by `arrowCss`.
bool BuildPopup(UITesting::IsolatedUIFixture& fixture, float scale, const char* side, const std::string& arrowCss)
{
    const std::string xml = std::string(R"(<uielement id="root"><uielement id="panel"><PopoverArrow id="arrow" side=")") +
                            side + R"("/></uielement></uielement>)";
    return fixture.Build(scale, xml, kPopupCss + arrowCss);
}

void ExpectSamePointer(const DrawnArrow& actual, const DrawnArrow& expected)
{
    constexpr float kTolerancePx = 0.01f;
    EXPECT_EQ(actual.Direction, expected.Direction);
    EXPECT_NEAR(actual.Tip.x, expected.Tip.x, kTolerancePx) << "the tip is at another place";
    EXPECT_NEAR(actual.Tip.y, expected.Tip.y, kTolerancePx) << "the tip is at another place";
    EXPECT_NEAR(actual.Height, expected.Height, kTolerancePx) << "the tip is at another distance from the edge";
    EXPECT_NEAR(actual.BaseWidth, expected.BaseWidth, kTolerancePx) << "the base has another width";
}

// An arrow box with a transform, and the box with no transform that the transformed box paints as.
struct TransformedArrow
{
    const char* Side;
    std::string Css;
    std::string SameBoxCss;
};

// Builds the popup once with `arrow.Css` and once with `arrow.SameBoxCss`: the two arrows paint the same pointer.
void ExpectPaintedAsTheSameBox(const TransformedArrow& arrow, float scale)
{
    SCOPED_TRACE(arrow.Css);
    UITesting::IsolatedUIFixture transformed;
    const bool built = BuildPopup(transformed, scale, arrow.Side, arrow.Css);
    if (!transformed.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    UITesting::IsolatedUIFixture laidOut;
    ASSERT_TRUE(BuildPopup(laidOut, scale, arrow.Side, arrow.SameBoxCss));

    const std::optional<DrawnArrow> actual = BubbleArrow(transformed, "panel");
    const std::optional<DrawnArrow> expected = BubbleArrow(laidOut, "panel");
    ASSERT_TRUE(actual) << "the panel paints no arrow";
    ASSERT_TRUE(expected) << "the panel paints no arrow";
    ExpectSamePointer(*actual, *expected);
}

// Where along its edge #panel paints its arrow's tip, physical px; -1 when it paints no arrow.
float PanelPointerAlong(const UITesting::IsolatedUIFixture& fixture)
{
    const std::optional<DrawnArrow> arrow = BubbleArrow(fixture, "panel");
    if (!arrow)
        return -1.0f;
    const bool alongX = arrow->Direction == UI::ArrowDirection::Up || arrow->Direction == UI::ArrowDirection::Down;
    return alongX ? arrow->Tip.x : arrow->Tip.y;
}

// True when a corner of #panel's polygon part lies within 0.01 px of `point`, physical px.
bool PanelArrowHasCorner(const UITesting::IsolatedUIFixture& fixture, Vector2 point)
{
    for (const UI::UIPrimitive& box : fixture.Primitives("panel", UI::PrimitiveMode::Rect))
    {
        if ((box.ModeAndFlags & UI::kPrimShapePartsBit) == 0u)
            continue;
        const uint32_t first = box.TextureIndex & UI::kShapeFirstSlotMask;
        const uint32_t count = (box.TextureIndex >> UI::kShapePartCountShift) + 1u;
        for (uint32_t slot = first; slot < first + count; ++slot)
        {
            const UI::ShapePartRecord* record = UIManagerShapeAccess::ShapePart(fixture.Manager(), slot);
            if (!record || (record->Bits & UI::kShapePartKindMask) != static_cast<uint32_t>(UI::ShapePartKind::Polygon))
                continue;
            const auto points = std::bit_cast<UI::ShapePartPoints>(
                *UIManagerShapeAccess::ShapePart(fixture.Manager(), record->PointSlot));
            const uint32_t pointCount = (record->Bits & UI::kShapePartPointCountMask) >> UI::kShapePartPointCountShift;
            for (uint32_t i = 0; i < pointCount; ++i)
            {
                const Vector2 corner = ToGroupSpace(*record, Vector2(points.Points[i * 2], points.Points[i * 2 + 1]));
                if (std::abs(corner.x - point.x) < 0.01f && std::abs(corner.y - point.y) < 0.01f)
                    return true;
            }
        }
    }
    return false;
}

} // namespace

// Each side: the tip sits just off the source, level with its center, and the base sits on
// the bubble's facing edge.
TEST(PointerArrowTests, TheTooltipArrowPointsAtTheSourceCenterOnEachSide)
{
    using Placement = UIElement::TooltipPlacement;
    for (const Placement placement : {Placement::Right, Placement::Left, Placement::Above, Placement::Below})
    {
        SCOPED_TRACE(static_cast<int>(placement));
        UITesting::IsolatedUIFixture fixture;
        const bool built = fixture.Build(1.0f, kCenteredXml, kCenteredCss);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built);
        HoverSource(fixture, placement);

        const std::optional<DrawnArrow> arrow = BubbleArrow(fixture, "ui-tooltip");
        ASSERT_TRUE(arrow) << "no arrow drawn";
        const Box source = LayoutBox(*fixture.Element("source"), 1.0f);
        const Box bubble = LayoutBox(*fixture.Element("ui-tooltip"), 1.0f);
        const Vector2 center(source.X + source.W * 0.5f, source.Y + source.H * 0.5f);
        const Vector2 tip = arrow->Tip;

        const bool horizontal = placement == Placement::Right || placement == Placement::Left;
        if (horizontal)
        {
            EXPECT_NEAR(tip.y, center.y, 0.5f) << "the tip is level with the source's center";
            const float sourceEdge = placement == Placement::Right ? source.X + source.W : source.X;
            const float bubbleEdge = placement == Placement::Right ? bubble.X : bubble.X + bubble.W;
            EXPECT_GT(std::abs(tip.x - center.x), source.W * 0.5f) << "the tip is outside the source";
            EXPECT_LE(std::abs(tip.x - sourceEdge), 10.0f) << "the tip is near the source's edge";
            EXPECT_LT(std::abs(tip.x - sourceEdge), std::abs(bubbleEdge - sourceEdge)) << "the tip is off the bubble";
        }
        else
        {
            EXPECT_NEAR(tip.x, center.x, 0.5f) << "the tip is level with the source's center";
            const float sourceEdge = placement == Placement::Below ? source.Y + source.H : source.Y;
            const float bubbleEdge = placement == Placement::Below ? bubble.Y : bubble.Y + bubble.H;
            EXPECT_GT(std::abs(tip.y - center.y), source.H * 0.5f) << "the tip is outside the source";
            EXPECT_LE(std::abs(tip.y - sourceEdge), 10.0f) << "the tip is near the source's edge";
            EXPECT_LT(std::abs(tip.y - sourceEdge), std::abs(bubbleEdge - sourceEdge)) << "the tip is off the bubble";
        }
    }
}

// The source is at the window's left edge, so the bubble below it is pushed right of the
// source's center. The arrow follows the source as far as it can and stops where the
// bubble's rounded corner starts: its base ends there, on the straight part of the top edge.
TEST(PointerArrowTests, TheTooltipArrowStaysOnTheBubblesEdgeWhenTheBubbleIsClamped)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kCenteredXml, kEdgeCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    HoverSource(fixture, UIElement::TooltipPlacement::Below);

    const std::optional<DrawnArrow> arrow = BubbleArrow(fixture, "ui-tooltip");
    ASSERT_TRUE(arrow) << "no arrow drawn";
    const Box source = LayoutBox(*fixture.Element("source"), 1.0f);
    const Box bubble = LayoutBox(*fixture.Element("ui-tooltip"), 1.0f);
    ASSERT_GT(bubble.X, source.X + source.W * 0.5f - kBubbleRadius) << "the bubble must be clamped past the source";
    ASSERT_NEAR(arrow->Border, kBubbleBorder, 0.01f);
    ExpectOnTheStraightEdge(*arrow, kBubbleRadius);
    EXPECT_NEAR(arrow->BaseStart.x, bubble.X + kBubbleRadius, 0.05f) << "the arrow stops short of the corner";
}

// The arrow is part of the bubble's own paint: the bubble's Rect, with its fill and border, carries
// it, and nothing else draws it. Physical px at a content scale of 1.5.
TEST(PointerArrowTests, TheTooltipArrowIsPartOfTheBubblesPaint)
{
    constexpr float kScale = 1.5f;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(kScale, kCenteredXml, kCenteredCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    HoverSource(fixture, UIElement::TooltipPlacement::Below);

    const std::optional<DrawnArrow> arrow = BubbleArrow(fixture, "ui-tooltip");
    ASSERT_TRUE(arrow) << "the bubble paints no arrow";
    EXPECT_EQ(arrow->Direction, UI::ArrowDirection::Up);
    EXPECT_NEAR(arrow->Border, kBubbleBorder * kScale, 0.01f) << "the arrow's outline is the bubble's border";
    EXPECT_TRUE(fixture.Primitives("ui-tooltip", UI::PrimitiveMode::Triangle).empty()) << "a triangle draws the arrow";

    const Box source = LayoutBox(*fixture.Element("source"), kScale);
    const Vector2 center(source.X + source.W * 0.5f, source.Y + source.H * 0.5f);
    EXPECT_NEAR(arrow->Tip.x, center.x, 0.5f) << "the tip is in physical px";
}

// The bubble's 2 px border goes around the arrow's fill and does not make it smaller: the fill reaches as far
// past the bubble's edge, and is as wide on that edge, as the fill of an arrow with no border.
TEST(PointerArrowTests, TheTooltipArrowsFillKeepsItsSizeWhenTheBorderIsWide)
{
    constexpr float kFillHeight = 8.0f;
    constexpr float kFillBase = 9.0f;
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kCenteredXml, kCenteredCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    HoverSource(fixture, UIElement::TooltipPlacement::Below);

    const std::optional<DrawnArrow> arrow = BubbleArrow(fixture, "ui-tooltip");
    ASSERT_TRUE(arrow) << "no arrow drawn";
    ASSERT_NEAR(arrow->Border, kBubbleBorder, 0.01f);
    // The fill is the arrow with its two sides moved in by the border.
    const float height = arrow->Height;
    const float halfBase = arrow->BaseWidth * 0.5f;
    const float sideLength = std::sqrt(height * height + halfBase * halfBase);
    const float fillHeight = height - arrow->Border * sideLength / halfBase;
    const float fillBase = 2.0f * (halfBase - arrow->Border * sideLength / height);
    EXPECT_NEAR(fillHeight, kFillHeight, 0.25f) << "the fill's apex is as far past the bubble's edge";
    EXPECT_NEAR(fillBase, kFillBase, 0.3f) << "the fill is as wide on the bubble's edge";
}

// PopoverArrow points the way its `side` attribute names. Its bubble paints it with the bubble's
// fill and border; the arrow element paints nothing of its own.
TEST(PointerArrowTests, APopoverArrowPointsBySideInItsBubblesPaint)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="panel"><PopoverArrow id="arrow" side="down"/></uielement></uielement>)";
    constexpr char kCss[] = R"(
#root { width: 400px; height: 300px; }
#panel { position: absolute; left: 100px; top: 40px; width: 200px; height: 120px; background-color: #203040; border-width: 2px; border-color: #c08020; border-radius: 6px; }
#arrow { position: absolute; left: 90px; bottom: -14px; width: 20px; height: 12px; }
)";
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, kCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    const std::optional<DrawnArrow> arrow = BubbleArrow(fixture, "panel");
    ASSERT_TRUE(arrow) << "the panel paints no arrow";
    EXPECT_EQ(arrow->Direction, UI::ArrowDirection::Down);
    EXPECT_NEAR(arrow->Border, 2.0f, 0.01f) << "the arrow's outline is the panel's bottom border";
    EXPECT_TRUE(fixture.Primitives("arrow").empty()) << "the arrow element paints";

    const Box panel = LayoutBox(*fixture.Element("panel"), 1.0f);
    const Box box = LayoutBox(*fixture.Element("arrow"), 1.0f);
    const Vector2 tip = arrow->Tip;
    EXPECT_NEAR(arrow->BaseWidth, box.W, 0.01f) << "the base is as wide as the arrow's box";
    EXPECT_NEAR(tip.x, box.X + box.W * 0.5f, 0.5f) << "the tip is at the middle of the arrow's box";
    EXPECT_NEAR(tip.y, box.Y + box.H, 0.5f) << "the tip points down, at the far edge of the arrow's box";
    EXPECT_GT(tip.y, panel.Y + panel.H) << "the tip is below the panel";
}

// The pointer over a PopoverArrow is over the arrow, inside the popup: a press there is a press in
// the popup, not on what lies under the arrow.
TEST(PointerArrowTests, ThePointerOverAPopoverArrowIsInsideThePopup)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="under"/><uielement id="panel"><PopoverArrow id="arrow" side="down"/></uielement></uielement>)";
    constexpr char kCss[] = R"(
#root { width: 400px; height: 300px; }
#under { position: absolute; left: 0px; top: 0px; width: 400px; height: 300px; }
#panel { position: absolute; left: 100px; top: 40px; width: 200px; height: 120px; background-color: #203040; border-width: 2px; border-color: #c08020; }
#arrow { position: absolute; left: 90px; bottom: -14px; width: 20px; height: 12px; }
)";
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, kCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    const Box box = LayoutBox(*fixture.Element("arrow"), 1.0f);
    fixture.Manager().OnMouseMove(box.X + box.W * 0.5f, box.Y + 3.0f);
    fixture.StepFrame();
    const UIElement* hovered = fixture.Manager().GetHoveredElement();
    ASSERT_NE(hovered, nullptr);
    EXPECT_EQ(hovered, fixture.Element("arrow")) << "the pointer passes through the arrow";
    EXPECT_EQ(hovered->GetParent(), fixture.Element("panel")) << "the arrow is not in the popup";
}

// A dotted or dashed popup paints its pattern on its own edge, and its arrow's sides take a solid line
// in the color and width of the side the arrow sits on. A side of no width gives the arrow no line.
TEST(PointerArrowTests, ADottedPopupsArrowTakesTheColorAndWidthOfItsSide)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="panel"><PopoverArrow id="arrow" side="down"/></uielement></uielement>)";
    constexpr char kCss[] = R"(
#root { width: 400px; height: 300px; }
#panel { position: absolute; left: 100px; top: 40px; width: 200px; height: 120px; background-color: #203040; border-style: dotted; border-width: 2px; border-color: #c08020; border-bottom-color: #20c080; border-bottom-width: 3px; }
#arrow { position: absolute; left: 90px; bottom: -15px; width: 20px; height: 12px; }
)";
    for (const bool bottomBorder : {true, false})
    {
        SCOPED_TRACE(bottomBorder ? "a 3 px bottom border" : "no bottom border");
        UITesting::IsolatedUIFixture fixture;
        // The arrow box's near edge stays on the panel's outer edge.
        const std::string css =
            std::string(kCss) + (bottomBorder ? "" : "#panel { border-bottom-width: 0px; } #arrow { bottom: -12px; }\n");
        const bool built = fixture.Build(1.0f, kXml, css);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built);

        const std::optional<DrawnArrow> arrow = BubbleArrow(fixture, "panel");
        ASSERT_TRUE(arrow) << "the panel paints no arrow";
        EXPECT_NEAR(arrow->Border, bottomBorder ? 3.0f : 0.0f, 0.01f) << "the arrow's line is not the bottom border";
        for (const UI::UIPrimitive& box : fixture.Primitives("panel", UI::PrimitiveMode::Rect))
        {
            if ((box.ModeAndFlags & UI::kPrimShapePartsBit) == 0u)
                continue;
            EXPECT_EQ(box.BorderWidths[0] + box.BorderWidths[1] + box.BorderWidths[2], 0.0f)
                << "a solid line runs along a dotted side";
            if (bottomBorder)
                EXPECT_EQ(box.BorderColor, UI::PackFromARGB(0xFF20C080u)) << "the arrow's line is not the bottom color";
        }
    }
}

// A translate() on the arrow moves its tip with it, along the edge and away from it, on each side: the popup paints
// the pointer of the arrow's box at the translated place. Physical px at a content scale of 1.5.
TEST(PointerArrowTests, ATranslatedPopoverArrowsPointerMovesWithItOnEachSide)
{
    const TransformedArrow arrows[] = {
        {"up", "#arrow { position: absolute; left: 60px; top: -12px; width: 20px; height: 12px; transform: translate(30px, -3px); }",
         "#arrow { position: absolute; left: 90px; top: -15px; width: 20px; height: 12px; }"},
        {"down", "#arrow { position: absolute; left: 60px; bottom: -12px; width: 20px; height: 12px; transform: translate(30px, 3px); }",
         "#arrow { position: absolute; left: 90px; bottom: -15px; width: 20px; height: 12px; }"},
        {"left", "#arrow { position: absolute; left: -12px; top: 40px; width: 12px; height: 20px; transform: translate(-3px, 30px); }",
         "#arrow { position: absolute; left: -15px; top: 70px; width: 12px; height: 20px; }"},
        {"right", "#arrow { position: absolute; right: -12px; top: 40px; width: 12px; height: 20px; transform: translate(3px, 30px); }",
         "#arrow { position: absolute; right: -15px; top: 70px; width: 12px; height: 20px; }"},
    };
    for (const TransformedArrow& arrow : arrows)
        ExpectPaintedAsTheSameBox(arrow, 1.5f);
}

// A scale() on the arrow sizes its pointer about the transform origin: scale(2) about the box's middle paints as the
// box twice as large about the same middle.
TEST(PointerArrowTests, AScaledPopoverArrowsPointerGrowsAboutItsOrigin)
{
    ExpectPaintedAsTheSameBox(
        {"up", "#arrow { position: absolute; left: 60px; top: -12px; width: 20px; height: 12px; transform: scale(2); }",
         "#arrow { position: absolute; left: 50px; top: -18px; width: 40px; height: 24px; }"},
        1.0f);
}

// A translate() that takes the arrow past the end of the edge, or into a rounded corner, is not held back: the popup
// paints it where it paints an arrow laid out at that place, as for any arrow box.
TEST(PointerArrowTests, APopoverArrowTranslatedPastItsEdgeIsPaintedAsALaidOutArrowThere)
{
    ExpectPaintedAsTheSameBox(
        {"up", "#arrow { position: absolute; left: 60px; top: -12px; width: 20px; height: 12px; transform: translate(130px, 0px); }",
         "#arrow { position: absolute; left: 190px; top: -12px; width: 20px; height: 12px; }"},
        1.0f);
}

// With no transform the pointer is the arrow's laid-out box, to the bit.
TEST(PointerArrowTests, AnUntransformedPopoverArrowsPointerIsItsLaidOutBox)
{
    constexpr float kScale = 1.5f;
    UITesting::IsolatedUIFixture fixture;
    const bool built = BuildPopup(fixture, kScale, "up",
                                  "#arrow { position: absolute; left: 60px; top: -12px; width: 20px; height: 12px; }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    const std::optional<DrawnArrow> arrow = BubbleArrow(fixture, "panel");
    ASSERT_TRUE(arrow) << "the panel paints no arrow";
    // The arrow's box is 62 px right of the panel's left edge and 10 px above its top edge.
    constexpr float kTolerancePx = 0.01f;
    EXPECT_EQ(arrow->Direction, UI::ArrowDirection::Up);
    EXPECT_NEAR(arrow->Tip.x, (100.0f + 62.0f + 10.0f) * kScale, kTolerancePx);
    EXPECT_NEAR(arrow->Height, 10.0f * kScale, kTolerancePx);
    EXPECT_NEAR(arrow->BaseWidth, 20.0f * kScale, kTolerancePx);
}

// A transition of the arrow's transform moves the pointer on each frame while it runs, from the start place to the
// end place.
TEST(PointerArrowTests, APopoverArrowsPointerFollowsATransitionOfItsTransform)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = BuildPopup(fixture, 1.0f, "up",
                                  "#arrow { position: absolute; left: 60px; top: -12px; width: 20px; height: 12px; "
                                  "transition: transform 1s linear; }\n"
                                  "#arrow.moved { transform: translate(40px, 0px); }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    std::vector<float> along{PanelPointerAlong(fixture)};
    fixture.Element("arrow")->AddClass("moved");
    for (int frame = 0; frame < 3; ++frame)
    {
        fixture.PumpSeconds(0.25f);
        along.push_back(PanelPointerAlong(fixture));
    }
    fixture.PumpSeconds(1.0f);
    fixture.StepFrame();
    along.push_back(PanelPointerAlong(fixture));

    ASSERT_EQ(along.size(), 5u);
    EXPECT_NEAR(along.front(), 172.0f, 0.01f) << "the start place";
    EXPECT_NEAR(along.back(), 212.0f, 0.01f) << "the end place";
    for (size_t frame = 2; frame < along.size(); ++frame)
        EXPECT_GT(along[frame], along[frame - 1]) << "the pointer did not move on frame " << frame;
}

// A rotate() turns the arrow's piece of the shape about its transform origin: a quarter turn puts the tip at the
// middle of the box's right edge. A skew() slants it, and a mirroring scale() paints the same arrow. Nothing is
// reported.
TEST(PointerArrowTests, APopoverArrowTurnedByItsTransformTurnsItsPieceOfTheShape)
{
    constexpr char kBox[] = "#arrow { position: absolute; left: 60px; top: -12px; width: 20px; height: 12px; }";
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    UITesting::IsolatedUIFixture turned;
    const bool built = BuildPopup(turned, 1.0f, "up", std::string(kBox) + "#arrow { transform: rotate(90deg); }");
    if (!turned.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    // The box spans x 162 to 182 and y 30 to 42. About its middle (172, 36), the tip (172, 30) turns to (178, 36).
    ASSERT_TRUE(PanelArrowHasCorner(turned, Vector2(178.0f, 36.0f))) << "the tip did not turn with the arrow";

    // skew(10deg, 0) moves the tip, 6 px above the middle, by 6 * tan(10deg) to the left.
    UITesting::IsolatedUIFixture slanted;
    ASSERT_TRUE(BuildPopup(slanted, 1.0f, "up", std::string(kBox) + "#arrow { transform: skew(10deg, 0deg); }"));
    const float slantedTipX = 172.0f - 6.0f * std::tan(Mathematics::ToRadians(10.0f));
    ASSERT_TRUE(PanelArrowHasCorner(slanted, Vector2(slantedTipX, 30.0f))) << "the tip did not slant with the arrow";

    UITesting::IsolatedUIFixture mirrored;
    ASSERT_TRUE(BuildPopup(mirrored, 1.0f, "up", std::string(kBox) + "#arrow { transform: scale(-1, 1); }"));
    UITesting::IsolatedUIFixture laidOut;
    ASSERT_TRUE(BuildPopup(laidOut, 1.0f, "up", kBox));
    const std::optional<DrawnArrow> actual = BubbleArrow(mirrored, "panel");
    const std::optional<DrawnArrow> expected = BubbleArrow(laidOut, "panel");
    ASSERT_TRUE(actual && expected) << "the panel paints no arrow";
    ExpectSamePointer(*actual, *expected);
    Logger::Log::Flush();
    EXPECT_TRUE(lines.empty()) << "a transform of a part is reported: " << (lines.empty() ? "" : lines.front());
}

// A hover rule on the popup that moves only its arrow moves the pointer, and the pointer goes back when the hover
// ends. The hover repaints only the arrow, which paints nothing of its own, so the popup must paint again too.
TEST(PointerArrowTests, APopoverArrowsPointerFollowsAHoverRuleOnItsPopup)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = BuildPopup(fixture, 1.0f, "up",
                                  "#arrow { position: absolute; left: 60px; top: -12px; width: 20px; height: 12px; }\n"
                                  "#panel:hover #arrow { transform: translate(40px, 0px); }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    fixture.Manager().OnMouseMove(200.0f, 100.0f);
    for (int frame = 0; frame < 6; ++frame)
        fixture.StepFrame();
    ASSERT_FALSE(fixture.Style("arrow")->Visual.Transform.IsNone()) << "the hover rule did not reach the arrow";
    EXPECT_NEAR(PanelPointerAlong(fixture), 212.0f, 0.01f) << "the pointer did not follow the hover";

    fixture.Manager().OnMouseMove(500.0f, 400.0f);
    for (int frame = 0; frame < 6; ++frame)
        fixture.StepFrame();
    ASSERT_TRUE(fixture.Style("arrow")->Visual.Transform.IsNone()) << "the hover did not end";
    EXPECT_NEAR(PanelPointerAlong(fixture), 172.0f, 0.01f) << "the pointer did not go back";
}

// A custom state on the popup that moves only its arrow moves the pointer, and the pointer goes back when the state
// goes.
TEST(PointerArrowTests, APopoverArrowsPointerFollowsACustomStateOnItsPopup)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = BuildPopup(fixture, 1.0f, "up",
                                  "#arrow { position: absolute; left: 60px; top: -12px; width: 20px; height: 12px; }\n"
                                  "#panel:open #arrow { transform: translate(40px, 0px); }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);

    fixture.Element("panel")->AddCustomState("open");
    for (int frame = 0; frame < 3; ++frame)
        fixture.StepFrame();
    EXPECT_NEAR(PanelPointerAlong(fixture), 212.0f, 0.01f) << "the pointer did not follow the state";

    fixture.Element("panel")->RemoveCustomState("open");
    for (int frame = 0; frame < 3; ++frame)
        fixture.StepFrame();
    EXPECT_NEAR(PanelPointerAlong(fixture), 172.0f, 0.01f) << "the pointer did not go back";
}

// A hover rule that scales the arrow to nothing takes the pointer away: the popup paints again, with no pointer.
TEST(PointerArrowTests, APopoverArrowScaledToNothingOnHoverTakesItsPointerAway)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = BuildPopup(fixture, 1.0f, "up",
                                  "#arrow { position: absolute; left: 60px; top: -12px; width: 20px; height: 12px; }\n"
                                  "#panel:hover #arrow { transform: scale(0); }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    ASSERT_TRUE(BubbleArrow(fixture, "panel")) << "the panel paints no arrow before the hover";

    fixture.Manager().OnMouseMove(200.0f, 100.0f);
    for (int frame = 0; frame < 6; ++frame)
        fixture.StepFrame();
    ASSERT_FALSE(fixture.Style("arrow")->Visual.Transform.IsNone()) << "the hover rule did not reach the arrow";
    EXPECT_FALSE(BubbleArrow(fixture, "panel")) << "the panel still paints the arrow";
}

// A hover rule on the popup that hides only its arrow takes the pointer away, and the pointer comes back when the
// hover ends. Visibility rides the repaint drain; display goes through a full regeneration.
TEST(PointerArrowTests, APopoverArrowHiddenByAHoverRuleTakesItsPointerAwayAndBack)
{
    for (const char* hide : {"visibility: hidden;", "display: none;"})
    {
        SCOPED_TRACE(hide);
        UITesting::IsolatedUIFixture fixture;
        const bool built = BuildPopup(fixture, 1.0f, "up",
                                      std::string("#arrow { position: absolute; left: 60px; top: -12px; width: 20px; height: 12px; }\n"
                                                  "#panel:hover #arrow { ") + hide + " }");
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built);

        fixture.Manager().OnMouseMove(200.0f, 100.0f);
        for (int frame = 0; frame < 6; ++frame)
            fixture.StepFrame();
        EXPECT_FALSE(BubbleArrow(fixture, "panel")) << "the panel paints the hidden arrow";

        fixture.Manager().OnMouseMove(500.0f, 400.0f);
        for (int frame = 0; frame < 6; ++frame)
            fixture.StepFrame();
        EXPECT_NEAR(PanelPointerAlong(fixture), 172.0f, 0.01f) << "the arrow did not come back";
    }
}

// A popup's arrow scaled to nothing joins nothing, and the next arrow still paints.
TEST(PointerArrowTests, APopupWhoseFirstArrowShowsNothingTakesItsPointerFromTheNext)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="panel">)"
                            R"(<PopoverArrow id="first" side="up"/><PopoverArrow id="arrow" side="up"/></uielement></uielement>)";
    const std::string css = std::string(kPopupCss) +
                            "#first { position: absolute; left: 20px; top: -12px; width: 20px; height: 12px; transform: scale(0); }\n"
                            "#arrow { position: absolute; left: 60px; top: -12px; width: 20px; height: 12px; }\n";
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, css);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    EXPECT_NEAR(PanelPointerAlong(fixture), 172.0f, 0.01f) << "the pointer is not the second arrow's";
}

// The bubble sits above the panel. The arrow sits on the panel's top edge at the hovered tile's
// center x, the same for the tile in the top row and for the tile in the bottom row.
TEST(PointerArrowTests, AnAnchoredTooltipsArrowLinesUpWithTheTileInEveryRow)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kGridXml, kGridCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    AnchorTilesToThePanel(fixture, kGridTiles, UIElement::TooltipPlacement::Above);
    const Box panel = LayoutBox(*fixture.Element("panel"), 1.0f);

    HoveredArrow top;
    ASSERT_TRUE(HoverTile(fixture, "row0-col1", top)) << "no arrow for the top row's tile";
    HoveredArrow bottom;
    ASSERT_TRUE(HoverTile(fixture, "row2-col1", bottom)) << "no arrow for the bottom row's tile";

    for (const HoveredArrow* hovered : {&top, &bottom})
    {
        EXPECT_LE(hovered->Bubble.Y + hovered->Bubble.H, panel.Y) << "the bubble covers the panel";
        EXPECT_NEAR(hovered->Tip.x, CenterX(hovered->Tile), 0.5f) << "the arrow is not at the tile's center x";
        EXPECT_GT(hovered->Tip.y, hovered->Bubble.Y + hovered->Bubble.H) << "the arrow does not point down";
        EXPECT_LE(hovered->Tip.y, panel.Y) << "the arrow reaches into the panel";
    }
    EXPECT_FLOAT_EQ(bottom.Tip.x, top.Tip.x) << "the rows of one column have different arrows";
}

// The bubble is as wide as the panel, so it stays in one place for every tile. The arrow moves
// to the center x of each tile the pointer goes to.
TEST(PointerArrowTests, AnAnchoredTooltipsArrowMovesBetweenColumnsWhileTheBubbleStays)
{
    std::string css = kGridCss;
    css += ".tooltip { width: 200px; }";
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kGridXml, css);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    AnchorTilesToThePanel(fixture, kGridTiles, UIElement::TooltipPlacement::Above);
    const Box panel = LayoutBox(*fixture.Element("panel"), 1.0f);

    HoveredArrow first;
    ASSERT_TRUE(HoverTile(fixture, "row0-col1", first));
    HoveredArrow second;
    ASSERT_TRUE(HoverTile(fixture, "row0-col2", second));

    ASSERT_FLOAT_EQ(first.Bubble.W, panel.W) << "the bubble must be as wide as the panel";
    EXPECT_FLOAT_EQ(second.Bubble.X, first.Bubble.X) << "the bubble moved";
    EXPECT_FLOAT_EQ(second.Bubble.Y, first.Bubble.Y) << "the bubble moved";
    EXPECT_NEAR(first.Tip.x, CenterX(first.Tile), 0.5f);
    EXPECT_NEAR(second.Tip.x, CenterX(second.Tile), 0.5f) << "the arrow did not move to the new column";
}

// The tiles at the two ends of the panel have their centers past the straight part of the
// bubble's edge. The arrow stops where the bubble's rounded corner starts, the same distance
// from each end, and still points down.
TEST(PointerArrowTests, AnAnchoredTooltipsArrowStopsAtTheBubblesStraightEdgeAtBothEnds)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kGridXml, kGridCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    AnchorTilesToThePanel(fixture, kGridTiles, UIElement::TooltipPlacement::Above);
    const Box panel = LayoutBox(*fixture.Element("panel"), 1.0f);

    HoveredArrow leftEnd;
    ASSERT_TRUE(HoverTile(fixture, "row0-col0", leftEnd));
    HoveredArrow rightEnd;
    ASSERT_TRUE(HoverTile(fixture, "row0-col3", rightEnd));

    // The bubble is as wide as its text, a fraction of a pixel short of a whole pixel.
    ASSERT_NEAR(leftEnd.Bubble.X, panel.X, 1.0f) << "the bubble must be held at the panel's left end";
    ASSERT_NEAR(rightEnd.Bubble.X + rightEnd.Bubble.W, panel.X + panel.W, 1.0f)
        << "the bubble must be held at the panel's right end";
    EXPECT_GT(leftEnd.Tip.x, CenterX(leftEnd.Tile)) << "the arrow is on the rounded corner";
    EXPECT_LT(rightEnd.Tip.x, CenterX(rightEnd.Tile)) << "the arrow is on the rounded corner";
    EXPECT_NEAR(leftEnd.Tip.x - leftEnd.Bubble.X, rightEnd.Bubble.X + rightEnd.Bubble.W - rightEnd.Tip.x, 0.5f)
        << "the arrow stops at a different distance from each end";
    for (const HoveredArrow* hovered : {&leftEnd, &rightEnd})
    {
        EXPECT_GT(hovered->Tip.y, hovered->Bubble.Y + hovered->Bubble.H) << "the arrow does not point down";
        ExpectOnTheStraightEdge(hovered->Arrow, kBubbleRadius);
    }
}

// The bubble sits right of the panel, then left of it. The arrow sits on the panel's facing edge
// at the hovered tile's center y: the same for both tiles of a row, and it moves to the next row.
TEST(PointerArrowTests, AnAnchoredTooltipsArrowOnTheRightOrLeftLinesUpWithTheTileInEveryColumn)
{
    using Placement = UIElement::TooltipPlacement;
    for (const Placement placement : {Placement::Right, Placement::Left})
    {
        SCOPED_TRACE(placement == Placement::Right ? "Right" : "Left");
        UITesting::IsolatedUIFixture fixture;
        const bool built = fixture.Build(1.0f, kColumnXml, kColumnCss);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built);
        AnchorTilesToThePanel(fixture, kColumnTiles, placement);
        const Box panel = LayoutBox(*fixture.Element("panel"), 1.0f);

        HoveredArrow leftColumn;
        ASSERT_TRUE(HoverTile(fixture, "left-row1", leftColumn));
        HoveredArrow rightColumn;
        ASSERT_TRUE(HoverTile(fixture, "right-row1", rightColumn));
        HoveredArrow nextRow;
        ASSERT_TRUE(HoverTile(fixture, "right-row2", nextRow));

        for (const HoveredArrow* hovered : {&leftColumn, &rightColumn, &nextRow})
        {
            EXPECT_NEAR(hovered->Tip.y, CenterY(hovered->Tile), 0.5f) << "the arrow is not at the tile's center y";
            if (placement == Placement::Right)
            {
                EXPECT_GE(hovered->Bubble.X, panel.X + panel.W) << "the bubble covers the panel";
                EXPECT_GE(hovered->Tip.x, panel.X + panel.W) << "the arrow reaches into the panel";
                EXPECT_LT(hovered->Tip.x, hovered->Bubble.X) << "the arrow does not point left";
            }
            else
            {
                EXPECT_LE(hovered->Bubble.X + hovered->Bubble.W, panel.X) << "the bubble covers the panel";
                EXPECT_LE(hovered->Tip.x, panel.X) << "the arrow reaches into the panel";
                EXPECT_GT(hovered->Tip.x, hovered->Bubble.X + hovered->Bubble.W) << "the arrow does not point right";
            }
        }
        EXPECT_FLOAT_EQ(rightColumn.Tip.y, leftColumn.Tip.y) << "the columns of one row have different arrows";
        EXPECT_GT(nextRow.Tip.y, rightColumn.Tip.y) << "the arrow did not move to the next row";
    }
}

// A popup with a border of 0, 1 or 3 px points its arrow at a place along its top edge: the tip lies
// on that place and the base on the popup's outer edge, on the first show and on the next one.
TEST(PointerArrowTests, AnArrowPointedAtAPlaceLiesThereWhateverThePopupsBorder)
{
    constexpr char kXml[] = R"(<uielement id="root"><uielement id="panel"><PopoverArrow id="arrow"/></uielement></uielement>)";
    constexpr float kAlong = 70.0f;
    constexpr float kTolerancePx = 0.01f;
    for (const int border : {0, 1, 3})
    {
        SCOPED_TRACE(std::to_string(border) + " px border");
        const std::string css = "#root { width: 400px; height: 300px; }\n"
                                "#panel { position: absolute; left: 100px; top: 60px; width: 200px; height: 120px; "
                                "display: none; background-color: #203040; border-style: solid; border-color: #c08020; "
                                "border-width: " + std::to_string(border) + "px; }\n"
                                "#arrow { width: 20px; height: 10px; }\n";
        UITesting::IsolatedUIFixture fixture;
        const bool built = fixture.Build(1.0f, kXml, css);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built);
        UIElement* panel = fixture.Element("panel");
        auto* arrow = dynamic_cast<PopoverArrow*>(fixture.Element("arrow"));
        ASSERT_NE(arrow, nullptr);
        for (const char* show : {"first show", "second show"})
        {
            SCOPED_TRACE(show);
            panel->Style().Set(Style::Display, DisplayMode::Flex);
            arrow->PointAt(kAlong);
            fixture.StepFrame();
            EXPECT_NEAR(arrow->GetLayoutX() + arrow->GetLayoutWidth() * 0.5f, panel->GetLayoutX() + kAlong, kTolerancePx)
                << "the tip is off its place";
            EXPECT_NEAR(arrow->GetLayoutY() + arrow->GetLayoutHeight(), panel->GetLayoutY(), kTolerancePx)
                << "the base is off the popup's outer edge";
            const std::optional<DrawnArrow> drawn = BubbleArrow(fixture, "panel");
            ASSERT_TRUE(drawn) << "the panel paints no arrow";
            EXPECT_NEAR(drawn->Tip.x, panel->GetLayoutX() + kAlong, kTolerancePx) << "the painted tip is off its place";
            panel->Style().Set(Style::Display, DisplayMode::None);
            fixture.StepFrame();
        }
    }
}

namespace
{

// A PopoverArrow that counts its post-layout calls: one for each layout solve of a frame.
class CountingArrow final : public PopoverArrow
{
public:
    void OnPostLayout() override
    {
        ++Passes;
        PopoverArrow::OnPostLayout();
    }

    int Passes = 0;
};

constexpr char kBorderedPanelXml[] = R"(<uielement id="root"><uielement id="panel"/></uielement>)";
constexpr char kBorderedPanelCss[] = "#root { width: 400px; height: 300px; }\n"
                                     "#panel { position: absolute; left: 100px; top: 60px; width: 200px; height: 120px; "
                                     "background-color: #203040; border-style: solid; border-color: #c08020; "
                                     "border-width: 1px; }\n"
                                     "#arrow { width: 20px; height: 10px; }\n";

} // namespace

// A popup whose arrow follows a moving anchor points it with one layout solve each frame: the arrow
// keeps where the layout puts its offsets, so the first place of each frame is right.
TEST(PointerArrowTests, AnArrowThatFollowsAMovingAnchorTakesOneLayoutSolveEachFrame)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kBorderedPanelXml, kBorderedPanelCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    UIElement* panel = fixture.Element("panel");
    auto owned = std::make_unique<CountingArrow>();
    CountingArrow* arrow = owned.get();
    arrow->SetId("arrow");
    panel->AddChild(std::move(owned));
    arrow->PointAt(40.0f);
    fixture.Settle();

    for (int frame = 1; frame <= 5; ++frame)
    {
        SCOPED_TRACE("frame " + std::to_string(frame));
        const float along = 40.0f + 9.0f * static_cast<float>(frame);
        arrow->Passes = 0;
        arrow->PointAt(along);
        fixture.StepFrame();
        EXPECT_EQ(arrow->Passes, 1) << "the frame solved the layout again to correct the arrow";
        EXPECT_NEAR(arrow->GetLayoutX() + arrow->GetLayoutWidth() * 0.5f, panel->GetLayoutX() + along, 0.01f)
            << "the tip is off its place";
    }
}

// An arrow pointed past its popup's edge stops at the end of that edge, so it still touches the
// popup: past the right end of the top edge, and before the top end of the left edge.
TEST(PointerArrowTests, AnArrowPointedPastItsPopupsEdgeStopsAtTheEndOfTheEdge)
{
    struct Case
    {
        UI::ArrowDirection Side;
        float Along;
        float WantedTipX;
        float WantedTipY;
    };
    // The panel's border box: x 100 to 300, y 60 to 180; the arrow box is 20 x 10, or 10 x 20 on the left.
    const Case kCases[] = {{UI::ArrowDirection::Up, 500.0f, 300.0f, 50.0f},
                           {UI::ArrowDirection::Left, -30.0f, 90.0f, 60.0f}};
    for (const Case& c : kCases)
    {
        SCOPED_TRACE(static_cast<int>(c.Side));
        UITesting::IsolatedUIFixture fixture;
        const bool built = fixture.Build(1.0f, kBorderedPanelXml, kBorderedPanelCss);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built);
        auto owned = std::make_unique<PopoverArrow>();
        PopoverArrow* arrow = owned.get();
        fixture.Element("panel")->AddChild(std::move(owned));
        arrow->SetSide(c.Side);
        const bool alongX = c.Side == UI::ArrowDirection::Up;
        arrow->SetSize(alongX ? Vector2(20.0f, 10.0f) : Vector2(10.0f, 20.0f));
        arrow->PointAt(c.Along);
        fixture.Settle();
        const float tipX = alongX ? arrow->GetLayoutX() + arrow->GetLayoutWidth() * 0.5f : arrow->GetLayoutX();
        const float tipY = alongX ? arrow->GetLayoutY() : arrow->GetLayoutY() + arrow->GetLayoutHeight() * 0.5f;
        EXPECT_NEAR(tipX, c.WantedTipX, 0.01f) << "the tip is past the end of the edge";
        EXPECT_NEAR(tipY, c.WantedTipY, 0.01f) << "the tip is past the end of the edge";
    }
}

// A code that sizes and points an arrow after the frame's layout, as the hover tooltip does, finds
// the arrow's laid-out box in place at once, and the next layout keeps it there.
TEST(PointerArrowTests, AnArrowSizedAndPointedAfterTheLayoutIsInPlaceInTheSameFrame)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kBorderedPanelXml, kBorderedPanelCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built);
    UIElement* panel = fixture.Element("panel");
    auto owned = std::make_unique<PopoverArrow>();
    PopoverArrow* arrow = owned.get();
    panel->AddChild(std::move(owned));
    arrow->PointAt(100.0f);
    fixture.Settle();

    arrow->SetSide(UI::ArrowDirection::Left);
    arrow->SetSize(Vector2(10.0f, 20.0f));
    arrow->PointAt(50.0f);
    for (const char* when : {"before the layout", "after the layout"})
    {
        SCOPED_TRACE(when);
        EXPECT_NEAR(arrow->GetLayoutX(), panel->GetLayoutX() - 10.0f, 0.01f) << "the base is off the left edge";
        EXPECT_NEAR(arrow->GetLayoutY(), panel->GetLayoutY() + 40.0f, 0.01f) << "the tip is off its place";
        EXPECT_NEAR(arrow->GetLayoutWidth(), 10.0f, 0.01f);
        EXPECT_NEAR(arrow->GetLayoutHeight(), 20.0f, 0.01f);
        fixture.Settle();
    }
}
