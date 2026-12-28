#include "ShapeGroupPainter.h"

#include "Logger/Logger.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/MatrixOps.h"
#include "UI/BasicShape.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIElement.h"
#include "UI/UIPrimitive.h"
#include "UI/UITransform.h"

#include "../UIManager/UIManager_Internal.h"
#include "../UIManager/UIRenderCacheAccess.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <string>

namespace GameEngine::UI
{

namespace
{

using Mathematics::Vector2;
using Mathematics::Vector4;
using Mistake = ShapeGroupPainter::Mistake;
using RenderCache = UIRenderCacheAccess::RenderCache;

// Physical px: a point this close outside a shape lies on it, so an edge there joins.
constexpr float kOnShapeTolerancePx = 1.0f;
// Physical px: a part this far from the rest of the shape does not touch it.
constexpr float kGapWarningPx = 0.5f;
// Physical px past the parts' bounds that the quad covers, for the anti-aliased edge.
constexpr float kReachMarginPx = 2.0f;
// Physical px that the inner contour of a side on the rest of the shape runs past every ring of the
// shape, so no ring crosses the join.
constexpr float kJoinedEdgeRunPx = 1.0f;
// Physical px that the outer contour of a side on the rest of the shape runs at least into the part
// it lies on: the anti-aliased edges of two parts that only touch then leave no dip at the joint.
constexpr float kJoinedEdgeOuterPx = 1.0f;
// Physical px outside an edge where a part that the edge faces is looked for.
constexpr float kFacingProbePx = 0.5f;
// Physical px outside the other parts that a moved joined edge may lie, for rounding.
constexpr float kInsidePx = 0.05f;
// CSS px: the widest gap that the gap line offers to bridge with a round.
constexpr float kBridgeableGapCssPx = 4.0f;
// The round, in gaps, that bridges a gap with a neck: at twice the gap the neck has no width.
constexpr float kBridgeRoundPerGap = 3.0f;

// The outward normals of a box part's sides, left, top, right, bottom, in part space (y down).
const Vector2 kSideNormals[4] = {{-1.0f, 0.0f}, {0.0f, -1.0f}, {1.0f, 0.0f}, {0.0f, 1.0f}};

constexpr const char* kSideNames[4] = {"left", "top", "right", "bottom"};

std::string ShortName(const UIElement& element)
{
    if (!element.GetId().empty())
        return "#" + element.GetId();
    if (!element.GetClasses().empty())
        return "." + element.GetClasses().front();
    return "an element";
}

const VisualStyle& Visual(const UIElement& element)
{
    return element.GetResolvedStyle().Visual;
}

const ShapeStyle& ShapeOf(const VisualStyle& vs)
{
    return GetShapeStyle(vs.ShapeStyleIndex);
}

bool IsDisplayed(const UIElement& element)
{
    return element.GetResolvedStyle().Layout.DisplayMode != DisplayMode::None;
}

// A shown element with `shape-join` and no `shape-group` of its own. A part at opacity 0 leaves the shape.
bool IsPart(const UIElement& element)
{
    const VisualStyle& vs = Visual(element);
    return ShapeOf(vs).Join != ShapeJoinOperation::None && ShapeOf(vs).Group == ShapeGroupMode::None &&
           IsDisplayed(element) && vs.Visible && vs.LocalOpacity > 0.0f;
}

ShapePartOperation ToOperation(ShapeJoinOperation operation)
{
    switch (operation)
    {
    case ShapeJoinOperation::Subtract:
        return ShapePartOperation::Subtract;
    case ShapeJoinOperation::Intersect:
        return ShapePartOperation::Intersect;
    default:
        return ShapePartOperation::Add;
    }
}

float ResolvePx(const StyleLength& length, float extentPx, float contentScale)
{
    if (length.IsPercent())
        return length.Value * 0.01f * extentPx;
    if (length.IsPx())
        return length.Value * contentScale;
    return 0.0f;
}

// A circle's or an ellipse's radius along one axis: a percentage is of `percentBase` (the box's size on
// that axis, or a circle's normalized diagonal); the keywords take the given distances to the sides.
float ResolveRadius(const BasicShapeRadius& radius, float percentBase, float closest, float farthest,
                    float contentScale)
{
    switch (radius.Kind)
    {
    case BasicShapeRadius::Keyword::ClosestSide:
        return closest;
    case BasicShapeRadius::Keyword::FarthestSide:
        return farthest;
    default:
        return std::max(0.0f, ResolvePx(radius.Length, percentBase, contentScale));
    }
}

// The signed distance, positive inside, to a box centered on 0 with corner semi-axes (TL, TR, BR,
// BL): the C++ form of roundedRectSDF in UI/sdf_functions.glsl.
float RoundedBoxDistance(Vector2 q, Vector2 half, const Vector4& radiiX, const Vector4& radiiY)
{
    const bool left = q.x < 0.0f;
    const bool top = q.y < 0.0f;
    const size_t corner = left ? (top ? 0u : 3u) : (top ? 1u : 2u);
    float radiusX = std::min(radiiX[corner], half.x);
    float radiusY = std::min(radiiY[corner], half.y);
    if (radiusX <= 0.0f || radiusY <= 0.0f)
        radiusX = radiusY = 0.0f;
    const float ax = std::abs(q.x) - half.x;
    const float ay = std::abs(q.y) - half.y;
    const float dx = std::max(ax + radiusX, 0.0f);
    const float dy = std::max(ay + radiusY, 0.0f);
    if (dx <= 0.0f && dy <= 0.0f)
        return -std::max(ax, ay);
    if (radiusX == radiusY)
        return -(std::sqrt(dx * dx + dy * dy) - radiusX);
    const float ellipseValue = std::sqrt((dx / radiusX) * (dx / radiusX) + (dy / radiusY) * (dy / radiusY));
    const float gradientX = dx / (radiusX * radiusX);
    const float gradientY = dy / (radiusY * radiusY);
    const float gradientLength = std::sqrt(gradientX * gradientX + gradientY * gradientY);
    return -((ellipseValue - 1.0f) * ellipseValue / std::max(gradientLength, 1e-12f));
}

// The signed distance, positive inside, to a polygon: the C++ form of polygonPartFields.
float PolygonDistance(Vector2 q, std::span<const Vector2> corners)
{
    float nearest = 1e30f;
    for (size_t i = 0; i < corners.size(); ++i)
        nearest = std::min(nearest, Mathematics::DistanceToSegment(q, corners[i], corners[(i + 1) % corners.size()]));
    return Mathematics::PointInPolygon(q, corners) ? nearest : -nearest;
}

Vector2 ToPartSpace(const ShapePartRecord& record, Vector2 p)
{
    return {record.ToPart[0] * p.x + record.ToPart[2] * p.y + record.ToPartOffset[0],
            record.ToPart[1] * p.x + record.ToPart[3] * p.y + record.ToPartOffset[1]};
}

// Part-space px for each group-space px across a line whose part-space normal is the unit `normal`:
// a ring keeps its width under any linear map of the part.
float PartPxAcross(const ShapePartRecord& record, Vector2 normal)
{
    const float x = record.ToPart[0] * normal.x + record.ToPart[1] * normal.y;
    const float y = record.ToPart[2] * normal.x + record.ToPart[3] * normal.y;
    return std::sqrt(x * x + y * y);
}

// The point where the line through `a` along `alongA` meets the line through `b` along `alongB`;
// the middle of `a` and `b` when the lines run side by side.
Vector2 LineIntersection(Vector2 a, Vector2 alongA, Vector2 b, Vector2 alongB)
{
    const float denominator = alongA.x * alongB.y - alongA.y * alongB.x;
    if (std::abs(denominator) <= 1e-6f * alongA.Length() * alongB.Length())
        return (a + b) * 0.5f;
    const Vector2 between = b - a;
    const float t = (between.x * alongB.y - between.y * alongB.x) / denominator;
    return a + alongA * t;
}

// A layout coordinate in the group's paint space moved as the paint snaps the group's box to device
// pixels: a coordinate on or beyond an edge moves with that edge, one between the edges in proportion.
float FollowSnappedEdges(float layout, float layoutStart, float layoutEnd, float snappedStart, float snappedEnd)
{
    const float startShift = snappedStart - layoutStart;
    const float endShift = snappedEnd - layoutEnd;
    if (layout <= layoutStart || layoutEnd <= layoutStart)
        return layout + startShift;
    if (layout >= layoutEnd)
        return layout + endShift;
    return layout + Math::Lerp(startShift, endShift, (layout - layoutStart) / (layoutEnd - layoutStart));
}

// The side of the group's box (0 left, 1 top, 2 right, 3 bottom) that `center` lies beyond: the
// one it lies farthest beyond, or the nearest when it lies inside.
uint32_t FacingSideOf(const Mathematics::Rect& box, Vector2 center)
{
    const Vector4 beyond{box.X - center.x, box.Y - center.y, center.x - box.Right(), center.y - box.Bottom()};
    uint32_t side = 0;
    for (uint32_t other = 1; other < 4; ++other)
        side = beyond[other] > beyond[side] ? other : side;
    return side;
}

// The packed color of one side of `border`.
uint32_t PackedSideColor(const SolidBorderSides& border, BoxSide side)
{
    switch (side)
    {
    case BoxSide::Top:
        return border.Colors.Top;
    case BoxSide::Right:
        return border.Colors.Right;
    case BoxSide::Bottom:
        return border.Colors.Bottom;
    default:
        return border.Colors.Left;
    }
}

// True when `element` paints a border of its own.
bool HasOwnBorder(const UIElement& element)
{
    const ResolvedStyle& style = element.GetResolvedStyle();
    const Box4& widths = style.Layout.BorderWidth;
    return style.Visual.BorderStyle != BorderStyle::None &&
           (widths.Top > 0.0f || widths.Right > 0.0f || widths.Bottom > 0.0f || widths.Left > 0.0f);
}

// True when a side of `element`'s own border has another color than that side of the group's.
bool HasOwnBorderColor(const UIElement& element, const UIElement& group)
{
    const BorderColorsTRBL& own = Visual(element).BorderColor;
    const BorderColorsTRBL& groups = Visual(group).BorderColor;
    return HasOwnBorder(element) && (own.Top != groups.Top || own.Right != groups.Right ||
                                     own.Bottom != groups.Bottom || own.Left != groups.Left);
}

// Calls `visit(element, clipper)` for each shown element under `node`, in tree order, that can be a part
// of `group`: `clipper` is the nearest element between them that clips its children, else null.
template <typename Visit>
void VisitPartCandidates(const UIElement& group, const UIElement& node, const UIElement* clipper, Visit&& visit)
{
    const bool explicitGroup = ShapeOf(Visual(group)).Group != ShapeGroupMode::None;
    for (const auto& child : node.GetChildren())
    {
        UIElement& element = *child;
        if (!IsDisplayed(element) || ShapeOf(Visual(element)).Group != ShapeGroupMode::None)
            continue;
        visit(element, clipper);
        if (explicitGroup)
        {
            const bool clips = element.GetResolvedStyle().Layout.Overflow != Overflow::Visible;
            VisitPartCandidates(group, element, clipper ? clipper : (clips ? &element : nullptr), visit);
        }
    }
}

// Appends the parts of `group` in tree order, and clears the joined mark of every element it passes.
void AppendParts(ShapeGroupPainter& painter, UIElement& group, std::vector<UIElement*>& parts)
{
    VisitPartCandidates(group, group, nullptr, [&](UIElement& element, const UIElement* clipper) {
        UIRenderCacheAccess::Cache(element).ShapeLinks &= static_cast<uint8_t>(~RenderCache::ShapeJoined);
        if (IsPart(element) && !clipper)
            parts.push_back(&element);
        else if (IsPart(element) && painter.MarkWarned(element, Mistake::ClipBetween))
            Logger::Log::Warning("[UI] Shape part {} cannot join {} through {}, which clips its children "
                                 "(overflow: hidden). Move shape-group to {}, or remove the clip.",
                                 ShortName(element), ShortName(group), ShortName(*clipper), ShortName(*clipper));
    });
}

// A part's outline in its own untransformed layout space, physical px, and the map from that space to
// its group's paint space.
struct Silhouette
{
    Mathematics::Matrix3x3 GroupFromPart = Mathematics::Matrix3x3::Identity();
    // The outline's box with its corner semi-axes (TL, TR, BR, BL): the border box, the box of a circle
    // or an ellipse, or an inset. A polygon's box is the border box.
    Mathematics::Rect Box{};
    Vector4 RadiiX{};
    Vector4 RadiiY{};
    // A polygon's corners; none for the other outlines.
    std::array<Vector2, kMaxShapePartPoints> Corners{};
    uint32_t CornerCount = 0;
    // The bounds of the outline.
    Mathematics::Rect Bounds{};
};

// The basic shape of a part's outline: null for its border box, and for a polygon with more points than a
// part takes.
const BasicShape* OutlineShape(const VisualStyle& vs)
{
    const BasicShape* shape = ShapeOf(vs).Part.get();
    const bool tooManyPoints =
        shape && shape->Kind == BasicShapeKind::Polygon && shape->Points.size() > kMaxShapePartPoints;
    return tooManyPoints ? nullptr : shape;
}

// The outline of `element`, a part of `group` whose box paints at `snapped`, physical px.
Silhouette ResolveSilhouette(const UIElement& group, const Mathematics::Rect& snapped, float cs, const UIElement& element)
{
    // A part's box moves with its group's box as the paint snaps that box to device pixels: a side on
    // or beyond a side of the group stays on it, at every scale.
    const float groupLeft = group.GetLayoutX() * cs;
    const float groupTop = group.GetLayoutY() * cs;
    const float groupRight = (group.GetLayoutX() + group.GetLayoutWidth()) * cs;
    const float groupBottom = (group.GetLayoutY() + group.GetLayoutHeight()) * cs;
    const float boxX = FollowSnappedEdges(element.GetLayoutX() * cs, groupLeft, groupRight, snapped.X, snapped.Right());
    const float boxY = FollowSnappedEdges(element.GetLayoutY() * cs, groupTop, groupBottom, snapped.Y, snapped.Bottom());
    const float boxW = FollowSnappedEdges((element.GetLayoutX() + element.GetLayoutWidth()) * cs, groupLeft, groupRight,
                                          snapped.X, snapped.Right()) - boxX;
    const float boxH = FollowSnappedEdges((element.GetLayoutY() + element.GetLayoutHeight()) * cs, groupTop,
                                          groupBottom, snapped.Y, snapped.Bottom()) - boxY;

    Silhouette out;
    // The transform of the part and of each element between it and the group, as paint and hit testing
    // compose them.
    for (const UIElement* e = &element; e && e != &group; e = e->GetParent())
    {
        Mathematics::Matrix3x3 own;
        if (ComputeElementTransform(Visual(*e),
                                    Mathematics::Rect{e->GetLayoutX(), e->GetLayoutY(), e->GetLayoutWidth(),
                                                      e->GetLayoutHeight()},
                                    cs, own))
            out.GroupFromPart = own * out.GroupFromPart;
    }

    const VisualStyle& vs = Visual(element);
    const BasicShape* shape = OutlineShape(vs);
    out.Box = {boxX, boxY, boxW, boxH};
    if (!shape)
    {
        const CornerRadiiTLTRBRBL used = UsedBorderRadius(vs, element.GetLayoutWidth(), element.GetLayoutHeight());
        out.RadiiX = Vector4{used.TopLeft.X, used.TopRight.X, used.BottomRight.X, used.BottomLeft.X} * cs;
        out.RadiiY = Vector4{used.TopLeft.Y, used.TopRight.Y, used.BottomRight.Y, used.BottomLeft.Y} * cs;
    }
    else if (shape->Kind == BasicShapeKind::Circle || shape->Kind == BasicShapeKind::Ellipse)
    {
        const float centerInBoxX = ResolvePx(shape->Center.X, boxW, cs);
        const float centerInBoxY = ResolvePx(shape->Center.Y, boxH, cs);
        const bool circle = shape->Kind == BasicShapeKind::Circle;
        const float diagonal = std::sqrt((boxW * boxW + boxH * boxH) * 0.5f);
        const float closestX = std::min(centerInBoxX, boxW - centerInBoxX);
        const float closestY = std::min(centerInBoxY, boxH - centerInBoxY);
        const float farthestX = std::max(centerInBoxX, boxW - centerInBoxX);
        const float farthestY = std::max(centerInBoxY, boxH - centerInBoxY);
        const float radiusX = circle ? ResolveRadius(shape->RadiusX, diagonal, std::min(closestX, closestY),
                                                     std::max(farthestX, farthestY), cs)
                                     : ResolveRadius(shape->RadiusX, boxW, closestX, farthestX, cs);
        const float radiusY = circle ? radiusX : ResolveRadius(shape->RadiusY, boxH, closestY, farthestY, cs);
        out.Box = {boxX + centerInBoxX - radiusX, boxY + centerInBoxY - radiusY, radiusX * 2.0f, radiusY * 2.0f};
        out.RadiiX = Vector4{radiusX, radiusX, radiusX, radiusX};
        out.RadiiY = Vector4{radiusY, radiusY, radiusY, radiusY};
    }
    else if (shape->Kind == BasicShapeKind::Inset)
    {
        const float left = ResolvePx(shape->InsetLeft, boxW, cs);
        const float top = ResolvePx(shape->InsetTop, boxH, cs);
        out.Box = {boxX + left, boxY + top, std::max(0.0f, boxW - left - ResolvePx(shape->InsetRight, boxW, cs)),
                   std::max(0.0f, boxH - top - ResolvePx(shape->InsetBottom, boxH, cs))};
        for (size_t i = 0; i < 4; ++i)
        {
            out.RadiiX[i] = ResolvePx(shape->InsetRadii[i].Horizontal, out.Box.Width, cs);
            out.RadiiY[i] = ResolvePx(shape->InsetRadii[i].Vertical, out.Box.Height, cs);
        }
    }
    out.Bounds = out.Box;
    if (shape && shape->Kind == BasicShapeKind::Polygon)
    {
        out.CornerCount = static_cast<uint32_t>(shape->Points.size());
        Vector2 low{1e30f, 1e30f};
        Vector2 high{-1e30f, -1e30f};
        for (uint32_t i = 0; i < out.CornerCount; ++i)
        {
            const Vector2 corner{ResolvePx(shape->Points[i].X, boxW, cs) + boxX,
                                 ResolvePx(shape->Points[i].Y, boxH, cs) + boxY};
            out.Corners[i] = corner;
            low = {std::min(low.x, corner.x), std::min(low.y, corner.y)};
            high = {std::max(high.x, corner.x), std::max(high.y, corner.y)};
        }
        out.Bounds = Mathematics::Rect::FromEdges(low.x, low.y, high.x, high.y);
    }
    return out;
}

} // namespace

UIElement* ShapeGroupPainter::FindGroup(const UIElement& part)
{
    for (UIElement* ancestor = part.GetParent(); ancestor; ancestor = ancestor->GetParent())
    {
        if (ShapeOf(Visual(*ancestor)).Group != ShapeGroupMode::None)
            return ancestor;
    }
    return part.GetParent();
}

bool ShapeGroupPainter::PaintsJoinedShape(const UIElement& element)
{
    if (ShapeOf(Visual(element)).Group != ShapeGroupMode::None)
        return true;
    for (const auto& child : element.GetChildren())
    {
        if (ShapeOf(Visual(*child)).Join != ShapeJoinOperation::None && FindGroup(*child) == &element)
            return true;
    }
    return false;
}

Mathematics::Rect ShapeGroupPainter::JoinedBounds(const UIElement& group, float contentScale)
{
    float x = group.GetLayoutX() * contentScale;
    float y = group.GetLayoutY() * contentScale;
    float w = group.GetLayoutWidth() * contentScale;
    float h = group.GetLayoutHeight() * contentScale;
    SnapPaintRect(x, y, w, h);
    const Mathematics::Rect box{x, y, w, h};
    Mathematics::Rect bounds = box;
    VisitPartCandidates(group, group, nullptr, [&](const UIElement& element, const UIElement* clipper) {
        if (clipper || !IsPart(element) || ShapeOf(Visual(element)).Join != ShapeJoinOperation::Add)
            return;
        const Silhouette silhouette = ResolveSilhouette(group, box, contentScale, element);
        bounds = bounds.Union(Mathematics::TransformRectBounds2D(silhouette.GroupFromPart, silhouette.Bounds));
    });
    return bounds.Inflated(kReachMarginPx);
}

void ShapeGroupPainter::CollectParts(UIElement& group, bool groupPaints)
{
    m_Parts.clear();
    const VisualStyle& vs = Visual(group);
    if (ShapeOf(vs).Group != ShapeGroupMode::None && ShapeOf(vs).Join != ShapeJoinOperation::None &&
        MarkWarned(group, Mistake::GroupAndPart))
    {
        Logger::Log::Warning("[UI] {} has both shape-group and shape-join; a group is never a part. Remove one.",
                             ShortName(group));
    }
    AppendParts(*this, group, m_Parts);
    if (!groupPaints && !m_Parts.empty() && vs.Visible && MarkWarned(group, Mistake::UnpaintedGroup))
    {
        Logger::Log::Warning("[UI] Shape group {} paints nothing of its own (no background, border, shadow or glow), "
                             "so its parts show nothing. Give {} the paint: a part paints none of its own.",
                             ShortName(group), ShortName(group));
    }

    const size_t room = kMaxShapeParts - (ShapeOf(vs).Group == ShapeGroupMode::Parts ? 0u : 1u);
    if (m_Parts.size() > room)
    {
        if (MarkWarned(group, Mistake::TooManyParts))
            Logger::Log::Warning("[UI] Shape group {} has {} parts; a group joins at most {}. Put some parts in a "
                                 "nested element with shape-group, or join fewer parts.",
                                 ShortName(group), m_Parts.size(), room);
        m_Parts.resize(room);
    }
    for (UIElement* part : m_Parts)
    {
        // The part and every element up to its group feed the group's paint.
        for (UIElement* element = part; element && element != &group; element = element->GetParent())
            UIRenderCacheAccess::Cache(*element).ShapeLinks |= RenderCache::ShapeFeedsGroup;
        UIRenderCacheAccess::Cache(*part).ShapeLinks |= RenderCache::ShapeJoined;
        if (HasOwnBorderColor(*part, group) && MarkWarned(*part, Mistake::OwnBorderColor))
            Logger::Log::Warning("[UI] Shape part {} sets border-color; a joined shape has one border color, from {}. "
                                 "Set the color on {}.",
                                 ShortName(*part), ShortName(group), ShortName(group));
        const float opacity = Visual(*part).LocalOpacity;
        if (opacity < 1.0f && MarkWarned(*part, Mistake::PartOpacity))
            Logger::Log::Warning("[UI] Shape part {} sets opacity {}; its piece of the joined shape paints at the "
                                 "opacity of {}. Set the opacity on {}, or hide the part with visibility: hidden or "
                                 "transform: scale(0).",
                                 ShortName(*part), opacity, ShortName(group), ShortName(group));
    }
}

bool ShapeGroupPainter::PlacePart(const UIElement& group, const GroupBox& geometry, UIElement& element,
                                  PlacedPart& out)
{
    const float cs = geometry.ContentScale;
    const VisualStyle& vs = Visual(element);
    const BasicShape* authored = ShapeOf(vs).Part.get();
    if (authored && authored->Kind == BasicShapeKind::Polygon && authored->Points.size() > kMaxShapePartPoints &&
        MarkWarned(element, Mistake::TooManyPoints))
    {
        Logger::Log::Warning("[UI] The shape-part polygon of {} has {} points; a part takes at most {}. Use "
                             "fewer points.",
                             ShortName(element), authored->Points.size(), kMaxShapePartPoints);
    }

    const Silhouette silhouette = ResolveSilhouette(group, geometry.Box, cs, element);
    const Mathematics::Matrix3x3& groupFromPart = silhouette.GroupFromPart;
    Mathematics::Matrix3x3 partFromGroup;
    if (!Mathematics::TryInverseAffine2D(groupFromPart, partFromGroup))
        return false;
    const float distanceScale =
        std::sqrt(std::abs(groupFromPart[0][0] * groupFromPart[1][1] - groupFromPart[1][0] * groupFromPart[0][1]));
    if (!(distanceScale > 0.0f))
        return false;

    out = {};
    out.Element = &element;
    out.Operation = ToOperation(ShapeOf(vs).Join);
    out.GroupFromPart = groupFromPart;
    const Mathematics::Rect& box = silhouette.Box;
    out.Center = {box.X + box.Width * 0.5f, box.Y + box.Height * 0.5f};
    ShapePartRecord& record = out.Record;
    record.ToPart[0] = partFromGroup[0][0];
    record.ToPart[1] = partFromGroup[0][1];
    record.ToPart[2] = partFromGroup[1][0];
    record.ToPart[3] = partFromGroup[1][1];
    record.ToPartOffset[0] = partFromGroup[2][0] - out.Center.x;
    record.ToPartOffset[1] = partFromGroup[2][1] - out.Center.y;
    record.HalfSize[0] = box.Width * 0.5f;
    record.HalfSize[1] = box.Height * 0.5f;
    for (size_t i = 0; i < 4; ++i)
    {
        record.RadiiX[i] = silhouette.RadiiX[i];
        record.RadiiY[i] = silhouette.RadiiY[i];
    }
    record.BlendWidth = ShapeOf(vs).RoundPx * cs;
    record.DistanceScale = distanceScale;
    record.Bits = static_cast<uint32_t>(out.Operation) << kShapePartOperationShift;

    if (silhouette.CornerCount > 0)
    {
        const uint32_t count = silhouette.CornerCount;
        float signedArea = 0.0f;
        for (uint32_t i = 0; i < count; ++i)
            out.Corners[i] = silhouette.Corners[i] - out.Center;
        for (uint32_t i = 0; i < count; ++i)
        {
            const Vector2& a = out.Corners[i];
            const Vector2& b = out.Corners[(i + 1) % count];
            signedArea += a.x * b.y - b.x * a.y;
        }
        // The shader's half planes have the inside on the left of each edge (y down): reverse a
        // polygon that runs the other way.
        if (signedArea < 0.0f)
            std::reverse(out.Corners.begin(), out.Corners.begin() + static_cast<std::ptrdiff_t>(count));
        bool convex = true;
        for (uint32_t i = 0; i < count; ++i)
        {
            const Vector2 a = out.Corners[i];
            const Vector2 b = out.Corners[(i + 1) % count];
            const Vector2 c = out.Corners[(i + 2) % count];
            if ((b.x - a.x) * (c.y - b.y) - (b.y - a.y) * (c.x - b.x) < -1e-4f)
                convex = false;
        }
        out.CornerCount = count;
        record.Bits |= static_cast<uint32_t>(ShapePartKind::Polygon) | (count << kShapePartPointCountShift) |
                       (convex ? kShapePartConvexBit : 0u);
    }
    out.Bounds = Mathematics::TransformRectBounds2D(groupFromPart, silhouette.Bounds);

    // The ring along this part: the ring of the group's side it lies beyond, at its own border's
    // width when it sets one.
    const Box4& widths = element.GetResolvedStyle().Layout.BorderWidth;
    out.FacingSide = FacingSideOf(geometry.Box, groupFromPart.TransformPoint(out.Center));
    out.OwnRing = HasOwnBorder(element)
                      ? SnapBorderWidth(std::max({widths.Top, widths.Right, widths.Bottom, widths.Left}) * cs)
                      : 0.0f;
    return true;
}

namespace
{

// The outer distance of `part` at the group-space point `p`, physical px, positive inside.
float PartDistance(const ShapePartRecord& record, std::span<const Vector2> corners, Vector2 p)
{
    const Vector2 q = ToPartSpace(record, p);
    const float distance =
        !corners.empty()
            ? PolygonDistance(q, corners)
            : RoundedBoxDistance(q, {record.HalfSize[0], record.HalfSize[1]},
                                 Vector4{record.RadiiX[0], record.RadiiX[1], record.RadiiX[2], record.RadiiX[3]},
                                 Vector4{record.RadiiY[0], record.RadiiY[1], record.RadiiY[2], record.RadiiY[3]});
    return distance * record.DistanceScale;
}

// The unit normal, in the group's paint space, of a line whose unit normal in part space is `normal`.
Vector2 GroupNormal(const ShapePartRecord& record, Vector2 normal)
{
    const Vector2 n{record.ToPart[0] * normal.x + record.ToPart[1] * normal.y,
                    record.ToPart[2] * normal.x + record.ToPart[3] * normal.y};
    return n * (1.0f / std::max(n.Length(), 1e-6f));
}

bool InBounds(const Mathematics::Rect& bounds, Vector2 p)
{
    return p.x >= bounds.X && p.x <= bounds.Right() && p.y >= bounds.Y && p.y <= bounds.Bottom();
}

// The point at step `step` of `steps` from `start` to `end`.
Vector2 StepAlong(Vector2 start, Vector2 end, int step, int steps)
{
    return Mathematics::Lerp(start, end, static_cast<float>(step) / static_cast<float>(steps));
}

// The steps, one tolerance apart, along a segment from `start` to `end`: at least one.
int StepsAlong(Vector2 start, Vector2 end)
{
    return std::max(1, static_cast<int>(std::ceil((end - start).Length() / kOnShapeTolerancePx)));
}

// Group px from a joined edge's moved outer contour to its inner contour, which lies at least
// `runPastPx` past the edge.
float InnerRunPx(float runPastPx, float outerRun)
{
    return std::max(0.0f, runPastPx - outerRun);
}

} // namespace

bool ShapeGroupPainter::AnotherAddHolds(size_t self, Vector2 p, float least) const
{
    for (size_t other = 0; other < m_Placed.size(); ++other)
    {
        const PlacedPart& part = m_Placed[other];
        if (other == self || part.Operation != ShapePartOperation::Add)
            continue;
        const std::span<const Vector2> corners(part.Corners.data(), part.CornerCount);
        if (PartDistance(part.Record, corners, p) >= least)
            return true;
    }
    return false;
}

uint32_t ShapeGroupPainter::EdgeCount(const PlacedPart& part)
{
    return part.CornerCount > 0 ? part.CornerCount : 4u;
}

ShapeGroupPainter::PartEdge ShapeGroupPainter::EdgeOf(const PlacedPart& part, uint32_t edge)
{
    if (part.CornerCount > 0)
    {
        const Vector2 a = part.Corners[edge];
        const Vector2 b = part.Corners[(edge + 1) % part.CornerCount];
        const Vector2 along = b - a;
        return {a, b, Vector2{along.y, -along.x} * (1.0f / std::max(along.Length(), 1e-6f))};
    }
    const float halfX = part.Record.HalfSize[0];
    const float halfY = part.Record.HalfSize[1];
    // The corners TL, TR, BR, BL; side s (left, top, right, bottom) runs between two of them.
    const Vector2 corners[4] = {{-halfX, -halfY}, {halfX, -halfY}, {halfX, halfY}, {-halfX, halfY}};
    constexpr uint32_t kSideStart[4] = {3, 0, 1, 2};
    return {corners[kSideStart[edge]], corners[(kSideStart[edge] + 1) % 4], kSideNormals[edge]};
}

bool ShapeGroupPainter::EdgeOnAnotherAdd(size_t self, Vector2 a, Vector2 b) const
{
    const PlacedPart& part = m_Placed[self];
    const Vector2 start = part.GroupFromPart.TransformPoint(a + part.Center);
    const Vector2 end = part.GroupFromPart.TransformPoint(b + part.Center);
    // Both ends first: most edges lie on no other part, and stop there.
    if (!AnotherAddHolds(self, start, -kOnShapeTolerancePx) || !AnotherAddHolds(self, end, -kOnShapeTolerancePx))
        return false;
    // Then the points between, one tolerance apart, so an edge that leaves the other parts between
    // its ends does not count.
    const int steps = StepsAlong(start, end);
    for (int step = 1; step < steps; ++step)
    {
        if (!AnotherAddHolds(self, StepAlong(start, end, step, steps), -kOnShapeTolerancePx))
            return false;
    }
    return true;
}

bool ShapeGroupPainter::EdgeFacesAnotherAdd(size_t self, const PartEdge& edge) const
{
    const PlacedPart& part = m_Placed[self];
    const Vector2 start = part.GroupFromPart.TransformPoint(edge.Start + part.Center);
    const Vector2 end = part.GroupFromPart.TransformPoint(edge.End + part.Center);
    const Vector2 probe = GroupNormal(part.Record, edge.Outward) * kFacingProbePx;
    const int steps = StepsAlong(start, end);
    for (size_t other = 0; other < m_Placed.size(); ++other)
    {
        const PlacedPart& neighbor = m_Placed[other];
        if (other == self || neighbor.Operation != ShapePartOperation::Add)
            continue;
        const Mathematics::Rect reach = neighbor.Bounds.Inflated(kFacingProbePx);
        const std::span<const Vector2> corners(neighbor.Corners.data(), neighbor.CornerCount);
        // The ends are left out: the slanted edges of an arrow end on the edge that they stand on.
        for (int step = 1; step < steps; ++step)
        {
            const Vector2 p = StepAlong(start, end, step, steps) + probe;
            if (InBounds(reach, p) && PartDistance(neighbor.Record, corners, p) >= kFacingProbePx * 0.5f)
                return true;
        }
    }
    return false;
}

bool ShapeGroupPainter::RunFits(size_t self, uint32_t edge, float depth) const
{
    const PlacedPart& part = m_Placed[self];
    const PartEdge line = EdgeOf(part, edge);
    const Vector2 shift = line.Outward * (depth * PartPxAcross(part.Record, line.Outward));
    Vector2 movedStart = line.Start + shift;
    Vector2 movedEnd = line.End + shift;
    if (part.CornerCount > 0)
    {
        // A polygon's moved edge ends where it meets the lines of the edges beside it.
        const uint32_t count = part.CornerCount;
        const Vector2 before = part.Corners[(edge + count - 1) % count];
        const Vector2 after = part.Corners[(edge + 2) % count];
        movedStart = LineIntersection(movedStart, line.End - line.Start, line.Start, line.Start - before);
        movedEnd = LineIntersection(movedEnd, line.End - line.Start, line.End, after - line.End);
    }
    const Vector2 start = part.GroupFromPart.TransformPoint(movedStart + part.Center);
    const Vector2 end = part.GroupFromPart.TransformPoint(movedEnd + part.Center);
    const int steps = StepsAlong(start, end);
    for (int step = 0; step <= steps; ++step)
    {
        if (!AnotherAddHolds(self, StepAlong(start, end, step, steps), -kInsidePx))
            return false;
    }
    return true;
}

void ShapeGroupPainter::MarkJoinedEdges()
{
    // An edge of an adding part that lies on or inside another adding part, along its whole length,
    // has no ring: it runs on past the ring of the other, so the join shows no line. An edge that
    // faces into another part along only some of its length touches that part there.
    for (size_t self = 0; self < m_Placed.size(); ++self)
    {
        PlacedPart& part = m_Placed[self];
        part.JoinedEdges = 0;
        part.TouchesAlongPartOfAnEdge = false;
        if (part.Operation != ShapePartOperation::Add)
            continue;
        for (uint32_t edge = 0; edge < EdgeCount(part); ++edge)
        {
            const PartEdge line = EdgeOf(part, edge);
            if (EdgeOnAnotherAdd(self, line.Start, line.End))
                part.JoinedEdges |= 1u << edge;
            else if (!part.TouchesAlongPartOfAnEdge && EdgeFacesAnotherAdd(self, line))
                part.TouchesAlongPartOfAnEdge = true;
        }
    }
}

float ShapeGroupPainter::DeepestRun(size_t self, uint32_t edge, float depthCap) const
{
    // Halvings of the depth between the one pixel that always holds and the first that does not.
    constexpr int kRefineSteps = 5;
    if (RunFits(self, edge, depthCap))
        return depthCap;
    float holds = kJoinedEdgeOuterPx;
    float fails = depthCap;
    for (int step = 0; step < kRefineSteps; ++step)
    {
        const float depth = (holds + fails) * 0.5f;
        if (RunFits(self, edge, depth))
            holds = depth;
        else
            fails = depth;
    }
    return holds;
}

bool ShapeGroupPainter::CornerHolds(size_t self, uint32_t edge) const
{
    const PlacedPart& part = m_Placed[self];
    const uint32_t next = (edge + 1) % EdgeCount(part);
    const PartEdge first = EdgeOf(part, edge);
    const PartEdge second = EdgeOf(part, next);
    const Vector2 moved = LineIntersection(
        first.End + first.Outward * (part.JoinedRun[edge] * PartPxAcross(part.Record, first.Outward)), first.End - first.Start,
        second.Start + second.Outward * (part.JoinedRun[next] * PartPxAcross(part.Record, second.Outward)),
        second.End - second.Start);
    return AnotherAddHolds(self, part.GroupFromPart.TransformPoint(moved + part.Center), -kInsidePx);
}

void ShapeGroupPainter::MeasureJoinedRuns(float depthCap)
{
    for (size_t self = 0; self < m_Placed.size(); ++self)
    {
        PlacedPart& part = m_Placed[self];
        part.JoinedRun.fill(kJoinedEdgeOuterPx);
        if (part.JoinedEdges == 0u || depthCap <= kJoinedEdgeOuterPx)
            continue;
        const uint32_t count = EdgeCount(part);
        for (uint32_t edge = 0; edge < count; ++edge)
        {
            if ((part.JoinedEdges & (1u << edge)) != 0u)
                part.JoinedRun[edge] = DeepestRun(self, edge, depthCap);
        }
        // Two joined edges that meet at a corner move it by both runs: where no other part holds the
        // moved corner, both keep the one pixel.
        for (uint32_t edge = 0; edge < count; ++edge)
        {
            const uint32_t next = (edge + 1) % count;
            const bool bothJoined =
                (part.JoinedEdges & (1u << edge)) != 0u && (part.JoinedEdges & (1u << next)) != 0u;
            const bool deeper = part.JoinedRun[edge] > kJoinedEdgeOuterPx || part.JoinedRun[next] > kJoinedEdgeOuterPx;
            if (bothJoined && deeper && !CornerHolds(self, edge))
                part.JoinedRun[edge] = part.JoinedRun[next] = kJoinedEdgeOuterPx;
        }
    }
}

void ShapeGroupPainter::WriteVariant(const PlacedPart& part, const RingVariant& variant, bool groupBox, bool patterned,
                                     float runPastPx, uint32_t pointSlot, uint32_t slot)
{
    ShapePartRecord record = part.Record;
    // The group's box rings its own sides; a part takes the ring of the side it lies beyond.
    const float sideRing = variant.Ring[part.FacingSide];
    const float partRing = sideRing > 0.0f ? (part.OwnRing > 0.0f ? part.OwnRing : sideRing) : 0.0f;
    // A joined edge's outer contour runs its measured run into the part it lies on, and its inner
    // contour at least `runPastPx` from the edge, past every ring of the shape. Each length is across
    // the edge, in part space; the inner one is from the moved outer edge.
    if (part.CornerCount == 0)
    {
        Vector4 outerRun{};
        for (uint32_t side = 0; side < 4; ++side)
        {
            const float across = PartPxAcross(record, kSideNormals[side]);
            const float ring = groupBox ? (patterned ? 0.0f : variant.Ring[side]) : partRing;
            const bool joined = (part.JoinedEdges & (1u << side)) != 0u;
            outerRun[side] = joined ? part.JoinedRun[side] * across : 0.0f;
            record.Inset[side] = joined ? -InnerRunPx(runPastPx, part.JoinedRun[side]) * across : ring * across;
        }
        // The box grows by the outer runs and stays centered on 0 in part space.
        const Vector2 shift{(outerRun[2] - outerRun[0]) * 0.5f, (outerRun[3] - outerRun[1]) * 0.5f};
        record.HalfSize[0] += (outerRun[0] + outerRun[2]) * 0.5f;
        record.HalfSize[1] += (outerRun[1] + outerRun[3]) * 0.5f;
        record.ToPartOffset[0] -= shift.x;
        record.ToPartOffset[1] -= shift.y;
    }
    else
    {
        const uint32_t count = part.CornerCount;
        std::array<Vector2, kMaxShapePartPoints> outward{};
        std::array<float, kMaxShapePartPoints> outerRun{};
        ShapePartPoints points{};
        for (uint32_t edge = 0; edge < count; ++edge)
        {
            const Vector2 along = part.Corners[(edge + 1) % count] - part.Corners[edge];
            outward[edge] = Vector2{along.y, -along.x} * (1.0f / std::max(along.Length(), 1e-6f));
            const float across = PartPxAcross(record, outward[edge]);
            const bool joined = (part.JoinedEdges & (1u << edge)) != 0u;
            outerRun[edge] = joined ? part.JoinedRun[edge] * across : 0.0f;
            points.EdgeInsets[edge] = joined ? -InnerRunPx(runPastPx, part.JoinedRun[edge]) * across : partRing * across;
        }
        // Each corner moves to where its two edges meet after the joined ones moved out.
        for (uint32_t corner = 0; corner < count; ++corner)
        {
            const uint32_t before = (corner + count - 1) % count;
            const Vector2 cornerPoint = part.Corners[corner];
            const Vector2 moved =
                outerRun[before] == 0.0f && outerRun[corner] == 0.0f
                    ? cornerPoint
                    : LineIntersection(cornerPoint + outward[before] * outerRun[before],
                                       cornerPoint - part.Corners[before],
                                       cornerPoint + outward[corner] * outerRun[corner],
                                       part.Corners[(corner + 1) % count] - cornerPoint);
            points.Points[corner * 2] = moved.x;
            points.Points[corner * 2 + 1] = moved.y;
        }
        record.Inset[0] = partRing / record.DistanceScale;
        record.PointSlot = pointSlot;
        m_Records[pointSlot] = std::bit_cast<ShapePartRecord>(points);
    }
    m_Records[slot] = record;
}

void ShapeGroupPainter::FillPatternGaps(const GroupBox& geometry)
{
    m_Gaps.clear();
    const Mathematics::Rect& box = geometry.Box;
    for (const PlacedPart& part : m_Placed)
    {
        if (!part.Element || part.Operation != ShapePartOperation::Add)
            continue;
        const Mathematics::Rect& b = part.Bounds;
        const bool spansX = b.X < box.Right() && b.Right() > box.X;
        const bool spansY = b.Y < box.Bottom() && b.Bottom() > box.Y;
        if (spansX && b.Y < box.Y + kOnShapeTolerancePx && b.Bottom() > box.Y - kOnShapeTolerancePx)
            m_Gaps.push_back({BoxSide::Top, b.X, b.Right()});
        if (spansX && b.Y < box.Bottom() + kOnShapeTolerancePx && b.Bottom() > box.Bottom() - kOnShapeTolerancePx)
            m_Gaps.push_back({BoxSide::Bottom, b.X, b.Right()});
        if (spansY && b.X < box.X + kOnShapeTolerancePx && b.Right() > box.X - kOnShapeTolerancePx)
            m_Gaps.push_back({BoxSide::Left, b.Y, b.Bottom()});
        if (spansY && b.X < box.Right() + kOnShapeTolerancePx && b.Right() > box.Right() - kOnShapeTolerancePx)
            m_Gaps.push_back({BoxSide::Right, b.Y, b.Bottom()});
    }
}

void ShapeGroupPainter::WarnAboutPlacement(const UIElement& group, const GroupBox& geometry)
{
    const Mathematics::Rect& box = geometry.Box;
    uint32_t firstSide = 4;
    for (size_t i = 0; i < m_Placed.size(); ++i)
    {
        const PlacedPart& part = m_Placed[i];
        if (!part.Element || part.Operation != ShapePartOperation::Add)
            continue;
        // A dotted or dashed group rings its parts in one color: that of the first part's side.
        if (geometry.PatternedBorder && firstSide < 4 &&
            geometry.SideColors[part.FacingSide] != geometry.SideColors[firstSide] &&
            MarkWarned(*part.Element, Mistake::SideColors))
        {
            Logger::Log::Warning("[UI] Shape part {} is on the {} side of {}, whose dotted or dashed border has another "
                                 "color than the {} side of its first part; the outline of its parts takes one color. "
                                 "Give the sides one color.",
                                 ShortName(*part.Element), kSideNames[part.FacingSide], ShortName(group),
                                 kSideNames[firstSide]);
        }
        if (firstSide >= 4)
            firstSide = part.FacingSide;
        // A part beyond two sides in different colors takes the color of one of them.
        const Mathematics::Rect& b = part.Bounds;
        const bool beyond[4] = {b.X < box.X - kOnShapeTolerancePx, b.Y < box.Y - kOnShapeTolerancePx,
                                b.Right() > box.Right() + kOnShapeTolerancePx,
                                b.Bottom() > box.Bottom() + kOnShapeTolerancePx};
        for (uint32_t side = 0; side < 4; ++side)
        {
            const uint32_t next = (side + 1) % 4;
            if (beyond[side] && beyond[next] && geometry.SideWidths[side] > 0.0f && geometry.SideWidths[next] > 0.0f &&
                geometry.SideColors[side] != geometry.SideColors[next] && MarkWarned(*part.Element, Mistake::SideColors))
            {
                Logger::Log::Warning("[UI] Shape part {} lies beyond the {} and {} sides of {}, which have different "
                                     "border colors, so its outline takes the color of the {} side. Give the two "
                                     "sides one color, or move the part to one side.",
                                     ShortName(*part.Element), kSideNames[side], kSideNames[next], ShortName(group),
                                     kSideNames[part.FacingSide]);
            }
        }
        float gap = 1e30f;
        for (size_t j = 0; j < m_Placed.size(); ++j)
        {
            const PlacedPart& other = m_Placed[j];
            if (j == i || other.Operation != ShapePartOperation::Add)
                continue;
            const Mathematics::Rect& self = part.Bounds;
            const Mathematics::Rect& neighbor = other.Bounds;
            const float dx = std::max({0.0f, neighbor.X - self.Right(), self.X - neighbor.Right()});
            const float dy = std::max({0.0f, neighbor.Y - self.Bottom(), self.Y - neighbor.Bottom()});
            gap = std::min(gap, std::sqrt(dx * dx + dy * dy));
        }
        // A round of three gaps or more bridges the gap with a neck: the part joins.
        const bool bridged = part.Record.BlendWidth >= kBridgeRoundPerGap * gap;
        if (gap <= kGapWarningPx || gap >= 1e29f || bridged || !MarkWarned(*part.Element, Mistake::PartGap))
            continue;
        const float gapCssPx = std::ceil(gap / geometry.ContentScale);
        if (gapCssPx <= kBridgeableGapCssPx)
            Logger::Log::Warning("[UI] Shape part {} does not touch the shape of {} (a gap of {} px), so it paints as "
                                 "a separate piece. Move it to overlap the edge, or bridge the gap with "
                                 "'shape-join: add round {}px'.",
                                 ShortName(*part.Element), ShortName(group), gapCssPx, gapCssPx * kBridgeRoundPerGap);
        else
            Logger::Log::Warning("[UI] Shape part {} does not touch the shape of {} (a gap of {} px), so it paints as "
                                 "a separate piece. Move it to overlap the edge.",
                                 ShortName(*part.Element), ShortName(group), gapCssPx);
    }
}

uint32_t ShapeGroupPainter::AllocateRange(UIElement& group, uint16_t slots)
{
    if (std::pair<uint32_t, uint16_t>* owned = m_Ranges.Find(&group))
    {
        if (owned->second >= slots)
            return owned->first;
        m_Allocator.Free(owned->first, owned->second);
    }
    uint16_t cap = 0;
    const uint32_t start = m_Allocator.Allocate(slots, cap);
    m_Ranges.InsertOrAssign(&group, {start, cap});
    UIRenderCacheAccess::Cache(group).ShapeLinks |= RenderCache::ShapeOwnsParts;
    if (m_Records.size() < static_cast<size_t>(start) + cap)
        m_Records.resize(static_cast<size_t>(start) + cap);
    return start;
}

bool ShapeGroupPainter::WriteRecords(UIElement& group, const GroupBox& geometry, std::span<const RingVariant> variants,
                                     JoinedShape& out)
{
    const VisualStyle& vs = Visual(group);
    const bool ownBox = ShapeOf(vs).Group != ShapeGroupMode::Parts;
    const Mathematics::Rect& box = geometry.Box;
    m_Placed.clear();
    if (ownBox)
    {
        PlacedPart self;
        self.Center = {box.X + box.Width * 0.5f, box.Y + box.Height * 0.5f};
        ShapePartRecord& record = self.Record;
        record.ToPartOffset[0] = -self.Center.x;
        record.ToPartOffset[1] = -self.Center.y;
        record.HalfSize[0] = box.Width * 0.5f;
        record.HalfSize[1] = box.Height * 0.5f;
        for (size_t i = 0; i < 4; ++i)
        {
            record.RadiiX[i] = geometry.RadiiX[i];
            record.RadiiY[i] = geometry.RadiiY[i];
        }
        self.Bounds = box;
        m_Placed.push_back(self);
    }
    // Adds join first, then subtracts and intersects, each in tree order.
    for (const bool adds : {true, false})
    {
        for (UIElement* element : m_Parts)
        {
            const bool isAdd = ShapeOf(Visual(*element)).Join == ShapeJoinOperation::Add;
            PlacedPart placed;
            if (isAdd == adds && PlacePart(group, geometry, *element, placed))
                m_Placed.push_back(placed);
        }
    }
    const auto isAdd = [](const PlacedPart& p) { return p.Operation == ShapePartOperation::Add; };
    if (std::none_of(m_Placed.begin(), m_Placed.end(), isAdd))
    {
        if (!m_Parts.empty() && MarkWarned(group, Mistake::NoAddingPart))
            Logger::Log::Warning("[UI] Shape group {} has no part that adds area. Add 'shape-join: add' to a part, or "
                                 "use shape-group: box.",
                                 ShortName(group));
        return false;
    }
    if ((m_Placed.size() == 1 && ownBox) || variants.empty() || variants.size() > kMaxRingVariants)
        return false;
    if (!ownBox && vs.BorderStyle != BorderStyle::None && vs.BorderStyle != BorderStyle::Solid &&
        MarkWarned(group, Mistake::PatternOnParts))
    {
        Logger::Log::Warning("[UI] {} has a {} border, but its shape has no box of its own (shape-group: parts); a "
                             "joined shape is patterned on the group's own box only, so its outline is solid. Use "
                             "shape-group: box, or a solid border.",
                             ShortName(group), vs.BorderStyle == BorderStyle::Dotted ? "dotted" : "dashed");
    }

    MarkJoinedEdges();
    // A shadow reads the shape's field inside the shape, up to its offset and two blurs from the edge
    // (ui_sdf.frag): a joined edge runs that deep into the part it lies on, so near a joint the field
    // there is the depth to the shape's edge and not to the joint.
    const bool hasShadow = (vs.ShadowColor & 0xFF000000u) != 0u &&
                           (vs.ShadowSoftness > 0.0f || vs.ShadowOffsetX != 0.0f || vs.ShadowOffsetY != 0.0f);
    const float shadowReach =
        (std::abs(vs.ShadowOffsetX) + std::abs(vs.ShadowOffsetY) + 2.0f * vs.ShadowSoftness) * geometry.ContentScale +
        kReachMarginPx;
    MeasureJoinedRuns(hasShadow ? shadowReach : kJoinedEdgeOuterPx);
    WarnAboutPlacement(group, geometry);
    FillPatternGaps(geometry);

    // How far past the edge a joined edge's inner contour lies at least: the one-pixel outer run, the
    // widest ring of the shape and one device pixel more.
    float runPastPx = std::max({geometry.SideWidths[0], geometry.SideWidths[1], geometry.SideWidths[2],
                                geometry.SideWidths[3]});
    for (const PlacedPart& part : m_Placed)
        runPastPx = std::max(runPastPx, part.OwnRing);
    runPastPx += kJoinedEdgeRunPx + kJoinedEdgeOuterPx;

    const bool cutFollows = !std::all_of(m_Placed.begin(), m_Placed.end(), isAdd);
    const uint32_t partSlots = static_cast<uint32_t>(m_Placed.size());
    const uint32_t pointSlots = static_cast<uint32_t>(
        std::count_if(m_Placed.begin(), m_Placed.end(), [](const PlacedPart& p) { return p.CornerCount > 0; }));
    const uint32_t variantSlots = partSlots + pointSlots;
    const uint32_t first = AllocateRange(group, static_cast<uint16_t>(variantSlots * variants.size()));
    for (size_t v = 0; v < variants.size(); ++v)
    {
        const uint32_t base = first + static_cast<uint32_t>(v) * variantSlots;
        uint32_t pointSlot = base + partSlots;
        for (uint32_t i = 0; i < partSlots; ++i)
        {
            PlacedPart& part = m_Placed[i];
            if (cutFollows)
                part.Record.Bits |= kShapePartCutFollowsBit;
            if (part.TouchesAlongPartOfAnEdge)
                part.Record.Bits |= kShapePartTouchBit;
            const bool hasPoints = part.CornerCount > 0;
            WriteVariant(part, variants[v], ownBox && i == 0, geometry.PatternedBorder, runPastPx,
                         hasPoints ? pointSlot : 0u, base + i);
            pointSlot += hasPoints ? 1u : 0u;
        }
        out.TextureIndex[v] = base | ((partSlots - 1u) << kShapePartCountShift);
    }
    ++m_Version;

    const auto firstPart = std::find_if(m_Placed.begin() + (ownBox ? 1 : 0), m_Placed.end(), isAdd);
    out.FirstPartSide = firstPart != m_Placed.end() ? firstPart->FacingSide : 1u;

    Mathematics::Rect reach = box;
    for (const PlacedPart& part : m_Placed)
    {
        if (part.Operation == ShapePartOperation::Add)
            reach = reach.Union(part.Bounds);
    }
    const auto past = [](float beyond) { return beyond > 0.0f ? beyond + kReachMarginPx : 0.0f; };
    out.Reach = {past(box.X - reach.X), past(box.Y - reach.Y), past(reach.Right() - box.Right()),
                 past(reach.Bottom() - box.Bottom())};
    out.PatternGaps = m_Gaps;
    return true;
}

bool ShapeGroupPainter::JoinRect(UIElement& group, UIPrimitive& box, const SolidBorderSides& border, uint32_t ringColor,
                                 bool patterned, float contentScale, JoinedBands& bands)
{
    // GroupBox and RingVariant index the sides left, top, right, bottom; BoxSide runs top, right,
    // bottom, left.
    constexpr BoxSide kLtrb[4] = {BoxSide::Left, BoxSide::Top, BoxSide::Right, BoxSide::Bottom};

    GroupBox geometry;
    geometry.Box = {box.X, box.Y, box.W, box.H};
    geometry.RadiiX = Vector4{box.Radii[0], box.Radii[1], box.Radii[2], box.Radii[3]};
    geometry.RadiiY = Vector4{box.RadiiY[0], box.RadiiY[1], box.RadiiY[2], box.RadiiY[3]};
    geometry.ContentScale = contentScale;
    geometry.PatternedBorder = patterned;
    for (size_t i = 0; i < 4; ++i)
    {
        geometry.SideWidths[i] = BorderSideWidth(border.Widths, kLtrb[i]);
        geometry.SideColors[i] = PackedSideColor(border, kLtrb[i]);
    }

    // The ring color's Rect, then one for each side in another color, as an ordinary box paints them.
    std::array<RingVariant, kMaxRingVariants> variants{};
    std::array<BoxSide, kMaxRingVariants> bandSides{};
    size_t variantCount = 1;
    for (size_t i = 0; i < 4; ++i)
    {
        const BoxSide side = kLtrb[i];
        const bool inRing = PackedSideColor(border, side) == ringColor;
        variants[0].Ring[i] = (patterned || inRing) ? geometry.SideWidths[i] : 0.0f;
        if (!patterned && !inRing && geometry.SideWidths[i] > 0.0f && (PackedSideColor(border, side) >> 24) != 0u)
        {
            variants[variantCount].Ring[i] = geometry.SideWidths[i];
            bandSides[variantCount] = side;
            ++variantCount;
        }
    }

    JoinedShape joined;
    if (!WriteRecords(group, geometry, std::span<const RingVariant>(variants.data(), variantCount), joined))
        return false;

    box.ModeAndFlags |= kPrimShapePartsBit;
    box.TextureIndex = joined.TextureIndex[0];
    // A dotted or dashed group's parts take the width and color of their side, as a solid line; the
    // pattern paints the box's own sides. A side of no width gives its parts no line.
    if (patterned)
    {
        const uint32_t side = joined.FirstPartSide;
        AddBorderLTRB(box, side == 0 ? geometry.SideWidths[0] : 0.0f, side == 1 ? geometry.SideWidths[1] : 0.0f,
                      side == 2 ? geometry.SideWidths[2] : 0.0f, side == 3 ? geometry.SideWidths[3] : 0.0f,
                      geometry.SideColors[side]);
    }
    bands = {};
    bands.Reach = joined.Reach;
    bands.PatternGaps = joined.PatternGaps;
    for (size_t v = 1; v < variantCount; ++v)
        bands.TextureIndex[static_cast<size_t>(bandSides[v])] = joined.TextureIndex[v];
    return true;
}

void ShapeGroupPainter::FreeRecords(UIElement& group)
{
    if (const std::pair<uint32_t, uint16_t>* owned = m_Ranges.Find(&group))
    {
        m_Allocator.Free(owned->first, owned->second);
        m_Ranges.Erase(&group);
    }
    UIRenderCacheAccess::Cache(group).ShapeLinks &= static_cast<uint8_t>(~RenderCache::ShapeOwnsParts);
}

size_t ShapeGroupPainter::SlotCount() const
{
    return std::max<size_t>(1, m_Allocator.GetTotalSlots());
}

bool ShapeGroupPainter::MarkWarned(const UIElement& element, Mistake mistake)
{
    constexpr uint32_t kMistakeBits = 4;
    static_assert(static_cast<uint32_t>(Mistake::PartOpacity) < (1u << kMistakeBits));
    return m_Warned.Insert((element.GetInstanceId() << kMistakeBits) | static_cast<uint32_t>(mistake));
}

} // namespace GameEngine::UI
