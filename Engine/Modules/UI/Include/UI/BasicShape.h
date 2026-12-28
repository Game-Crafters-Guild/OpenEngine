#pragma once

#include "UI/UIStyle.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace GameEngine
{

// The kinds of CSS basic shape that `shape-part` takes (css-shapes-1, section 3.1).
enum class BasicShapeKind : uint8_t
{
    Polygon,
    Circle,
    Ellipse,
    Inset,
};

// A radius of circle() or ellipse(): a length, a percentage, or a side keyword.
struct BasicShapeRadius
{
    enum class Keyword : uint8_t
    {
        Length,
        ClosestSide,
        FarthestSide,
    };

    Keyword Kind = Keyword::ClosestSide;
    StyleLength Length{};
    bool operator==(const BasicShapeRadius&) const = default;
};

// A point of a basic shape, from the top-left corner of the element's border box.
// A percentage is of the border box's width (X) or height (Y).
struct BasicShapePoint
{
    StyleLength X = StyleLength::Percent(50.0f);
    StyleLength Y = StyleLength::Percent(50.0f);
    bool operator==(const BasicShapePoint&) const = default;
};

// One parsed basic shape, in CSS px or percentages of the border box. The painter resolves it
// against the laid-out box (ShapeGroupPainter).
struct BasicShape
{
    BasicShapeKind Kind = BasicShapeKind::Polygon;
    // polygon(): its points in order. The parser keeps every point; the painter refuses more than
    // UI::kMaxShapePartPoints.
    std::vector<BasicShapePoint> Points;
    // circle(): RadiusX. ellipse(): RadiusX and RadiusY. Both: Center.
    BasicShapeRadius RadiusX{};
    BasicShapeRadius RadiusY{};
    BasicShapePoint Center{};
    // inset(): the distances of the edges from the border box, TRBL, and the corner radii (TL, TR,
    // BR, BL) of `round`.
    StyleLength InsetTop = StyleLength::Px(0.0f);
    StyleLength InsetRight = StyleLength::Px(0.0f);
    StyleLength InsetBottom = StyleLength::Px(0.0f);
    StyleLength InsetLeft = StyleLength::Px(0.0f);
    CornerRadiusValue InsetRadii[4]{};

    bool operator==(const BasicShape&) const = default;
};

// The joined-shape style of an element (ShapeJoin/ShapeParts.h): `shape-join` with its blend width (CSS px),
// the `shape-part` silhouette (null for `auto`) and `shape-group`. Not inherited.
struct ShapeStyle
{
    ShapeJoinOperation Join = ShapeJoinOperation::None;
    float RoundPx = 0.0f;
    std::shared_ptr<const BasicShape> Part;
    ShapeGroupMode Group = ShapeGroupMode::None;

    bool operator==(const ShapeStyle& other) const
    {
        return Join == other.Join && RoundPx == other.RoundPx && Group == other.Group &&
               ShapePartValue{Part} == ShapePartValue{other.Part};
    }
};

// Interns `style`, so a resolved style holds a 16-bit index (VisualStyle::ShapeStyleIndex) and
// sizeof(UIElement) does not grow. Index 0 is the initial style. Past 65535 distinct styles it logs
// once and returns 0. Thread-safe; an entry lives as long as the process.
uint16_t InternShapeStyle(const ShapeStyle& style);

// The style an index names; lock-free.
const ShapeStyle& GetShapeStyle(uint16_t index);

} // namespace GameEngine
