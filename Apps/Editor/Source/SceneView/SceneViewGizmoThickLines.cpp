// Thick gizmo lines: camera-facing quads for widths the line pipeline cannot draw. The CPU emits one GizmoThickLine
// for each line, and gizmo_thick_line.vert makes its quad.

#include "SceneView/SceneViewGizmos.h"

#include "Mathematics/Vector2.h"
#include "SceneView/Gizmos/GizmoUnitCircle.h"

#include <cmath>
#include <optional>

namespace GameEngine::Editor::SceneTools
{

using Mathematics::Vector2;
using Mathematics::Vector3;

namespace
{
constexpr float kThickLineWorldHalfWidthScale = 0.01f; // thickness 2 -> 0.02 world half-width
// Constant-screen-size thick lines: world half-width per unit thickness per unit distance.
constexpr float kScreenThicknessWorldScale = 0.0011f;
constexpr float kDegenerateLengthSq = 1.0e-8f;

// The width of a thick line as its vertex stage reads it: `HalfWidth` meters times the view distance to the power
// `DistancePower`.
struct ThickPen
{
    float HalfWidth = 0.0f;
    float DistancePower = 0.0f;
};

ThickPen MakePen(float thickness, bool constantScreenSpaceWidth, bool smartDistanceScaling)
{
    if (!constantScreenSpaceWidth)
        return {thickness * kThickLineWorldHalfWidthScale, 0.0f};
    // sqrt(distance * reference), with the reference folded into the width.
    if (smartDistanceScaling)
        return {thickness * kScreenThicknessWorldScale * std::sqrt(kGizmoSmartDistanceReference), 0.5f};
    return {thickness * kScreenThicknessWorldScale, 1.0f};
}

GizmoThickLine MakeLine(const ThickPen& pen, const Vector3& from, const Vector3& to)
{
    return GizmoThickLine{.From = from, .HalfWidth = pen.HalfWidth, .To = to, .DistancePower = pen.DistancePower};
}

// The radius vectors of a wire circle in the plane of its normal.
struct CircleRadii
{
    Vector3 A;
    Vector3 B;
};

// Empty for a non-positive radius, fewer than 3 segments or a degenerate normal.
std::optional<CircleRadii> MakeCircleRadii(const Vector3& normal, float radius, int segments)
{
    if (radius <= 0.0f || segments < 3 || normal.LengthSquared() < kDegenerateLengthSq)
        return std::nullopt;
    Vector3 tangent;
    Vector3 bitangent;
    BuildPlaneBasis(normal.NormalizeOrZero(), tangent, bitangent);
    return CircleRadii{tangent * radius, bitangent * radius};
}
} // namespace

float ThickLineHalfWidth(const GizmoRenderContext& context,
                         const GizmoPoint& point,
                         float thickness,
                         bool constantScreenSpaceWidth,
                         bool smartDistanceScaling)
{
    const ThickPen pen = MakePen(thickness, constantScreenSpaceWidth, smartDistanceScaling);
    const Mathematics::WorldPosition* eye = context.GetCameraWorldPosition();
    if (pen.DistancePower == 0.0f || !eye)
        return pen.HalfWidth;
    const float distance = context.HasOrthoHeight() ? context.GetOrthoHeight() * kOrthoEffectiveDistanceFactor
                                                    : (point - context.ToDrawFrame(*eye)).Length();
    return pen.HalfWidth * std::pow(distance, pen.DistancePower);
}

void DrawThickLine(GizmoRenderContext& context,
                   const GizmoPoint& a,
                   const GizmoPoint& b,
                   const Color& color,
                   float thickness,
                   bool constantScreenSpaceWidth,
                   bool smartDistanceScaling)
{
    // Thin lines: keep the line-pipeline path so single-pixel strokes still
    // share groups with other gizmo line draws.
    if (thickness <= kThinLineThickness || !context.HasCameraWorldPosition())
    {
        context.DrawColoredLine(a, b, color, thickness);
        return;
    }
    if ((b - a).LengthSquared() < kDegenerateLengthSq)
        return;
    const GizmoThickLine line = MakeLine(MakePen(thickness, constantScreenSpaceWidth, smartDistanceScaling),
                                         a.FromRenderOrigin(), b.FromRenderOrigin());
    context.DrawThickLines({&line, 1u}, color);
}

void AppendThickLine(const GizmoPoint& a,
                     const GizmoPoint& b,
                     float thickness,
                     bool constantScreenSpaceWidth,
                     bool smartDistanceScaling,
                     std::vector<GizmoThickLine>& outLines)
{
    if (thickness <= kThinLineThickness || (b - a).LengthSquared() < kDegenerateLengthSq)
        return;
    outLines.push_back(MakeLine(MakePen(thickness, constantScreenSpaceWidth, smartDistanceScaling),
                                a.FromRenderOrigin(), b.FromRenderOrigin()));
}

void AppendThickPolyline(const GizmoPoint& base,
                         std::span<const Vector3> offsets,
                         float thickness,
                         bool constantScreenSpaceWidth,
                         bool smartDistanceScaling,
                         std::vector<GizmoThickLine>& outLines)
{
    if (thickness <= kThinLineThickness || offsets.size() < 2u)
        return;
    const ThickPen pen = MakePen(thickness, constantScreenSpaceWidth, smartDistanceScaling);
    const Vector3& origin = base.FromRenderOrigin();
    Vector3 from = origin + offsets.front();
    for (const Vector3& offset : offsets.subspan(1))
    {
        const Vector3 to = origin + offset;
        if ((to - from).LengthSquared() >= kDegenerateLengthSq)
            outLines.push_back(MakeLine(pen, from, to));
        from = to;
    }
}

void DrawThickWireCircle(GizmoRenderContext& context,
                         const GizmoPoint& center,
                         const Vector3& normal,
                         float radius,
                         const Color& color,
                         float thickness,
                         bool constantScreenSpaceLineWidth,
                         bool smartDistanceScaling,
                         int segments)
{
    if (thickness <= kThinLineThickness || !context.HasCameraWorldPosition())
    {
        if (const std::optional<CircleRadii> radii = MakeCircleRadii(normal, radius, segments))
        {
            GizmoLineBatch batch(context, color, thickness);
            DrawCircleInto(batch, center, radii->A, 1.0f, radii->B, 1.0f, segments);
        }
        return;
    }
    static thread_local std::vector<GizmoThickLine> s_Lines;
    s_Lines.clear();
    AppendThickWireCircle(center, normal, radius, thickness, constantScreenSpaceLineWidth, smartDistanceScaling, s_Lines,
                          segments);
    context.DrawThickLines(s_Lines, color);
}

void AppendThickWireCircle(const GizmoPoint& center,
                           const Vector3& normal,
                           float radius,
                           float thickness,
                           bool constantScreenSpaceLineWidth,
                           bool smartDistanceScaling,
                           std::vector<GizmoThickLine>& outLines,
                           int segments)
{
    const std::optional<CircleRadii> radii = MakeCircleRadii(normal, radius, segments);
    if (!radii || thickness <= kThinLineThickness)
        return;
    const ThickPen pen = MakePen(thickness, constantScreenSpaceLineWidth, smartDistanceScaling);
    const Vector3& middle = center.FromRenderOrigin();
    Vector3 from = middle + radii->A;
    for (const Vector2& unitPoint : UnitCircle(segments).subspan(1))
    {
        const Vector3 to = middle + radii->A * unitPoint.x + radii->B * unitPoint.y;
        outLines.push_back(MakeLine(pen, from, to));
        from = to;
    }
}

} // namespace GameEngine::Editor::SceneTools
