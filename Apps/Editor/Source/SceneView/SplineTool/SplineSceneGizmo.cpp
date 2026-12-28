#include "SceneView/SplineTool/SplineSceneGizmo.h"

#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/Query.h"
#include "Editor/Settings/SplineEditorSettings.h"
#include "Mathematics/BezierCurve.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/VectorOps.h"
#include "SceneView/SplineTool/SplineOwnerQuery.h"
#include "SceneView/SplineTool/SplineTool.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "Types/ColorUtils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine::Editor::SceneTools
{
namespace
{

using Mathematics::Vector3;

constexpr uint32 kSegSubdivisions = 16;
constexpr uint32 kPassiveSegSubdivisions = 4;

// Width envelope (selected spline only): the spline color at reduced alpha.
constexpr float kEnvelopeAlphaScale = 0.55f;
// Band fill between the two draped edges; kept well below the edge alpha so
// the ground and tiles stay readable through it.
constexpr float kEnvelopeFillAlphaScale = 0.28f;
// With draping on, a knot stands at its authored height while its line lies on the surface; a
// stem in the spline color at this fraction of its alpha joins the knot to the draped line below
// or above it, so a knot off the ground still reads as part of its line. No stem shorter than the
// knot marker's radius. It draws at the handles' thickness and screen scaling.
constexpr float kKnotStemAlphaScale = 0.5f;
// The width in pixels, at the middle of the view (`IsNarrowerThan`), under which a knot or a handle of an unselected
// spline is not drawn. There it covers under one sixteenth of a pixel, so at 4x MSAA three of four such markers touch
// no sample and the others flicker.
constexpr float32 kNarrowestMarkerPixels = 0.25f;
// A hovered knot's or handle's lines are this much thicker.
constexpr float32 kHoverThicknessScale = 1.5f;

bool IsClaimedSpline(const ECS::World& world, ECS::EntityHandle entity)
{
    return entity.IsValid() && QuerySplineOwner(world, entity).Claimed;
}

// Hover: brighten the base color by blending toward white; alpha is kept.
Color HoverColor(const Color& base)
{
    constexpr float kTowardWhite = 0.4f;
    return Color(base.r + (1.0f - base.r) * kTowardWhite,
                 base.g + (1.0f - base.g) * kTowardWhite,
                 base.b + (1.0f - base.b) * kTowardWhite,
                 base.a);
}

// Builds the authored curve through the placed controls: a polyline of `subdivisions` steps for each segment, or one
// step for a Linear spline. A spline that is effectively closed gets one more segment from the last knot to the first,
// so the line has the topology that the evaluator generates.
void BuildAuthoredCurve(const Spline::SplineData& data, std::span<const Vector3> knots,
                        std::span<const Vector3> tipsIn, std::span<const Vector3> tipsOut, uint32 subdivisions,
                        std::vector<Vector3>& curve)
{
    curve.clear();
    const uint32 knotCount = static_cast<uint32>(knots.size());
    const uint32 segmentCount = data.GetSegmentCount();
    if (segmentCount == 0u || knotCount == 0u)
        return;
    const bool isClosed = data.IsEffectivelyClosed();
    const bool isBezier = data.Type == Spline::SplineType::CubicBezier;
    curve.push_back(knots.front());
    for (uint32 segment = 0; segment < segmentCount; ++segment)
    {
        const uint32 from = segment;
        const uint32 to = (segment + 1u) % knotCount;
        if (data.Type == Spline::SplineType::Linear)
        {
            curve.push_back(knots[to]);
            continue;
        }
        // The neighbors of a closed spline wrap. An open spline repeats its end knots, which doubles the end tangent.
        const uint32 previous = isClosed ? (from + knotCount - 1u) % knotCount : (from > 0u ? from - 1u : 0u);
        const uint32 next = isClosed ? (to + 1u) % knotCount : std::min(to + 1u, knotCount - 1u);
        for (uint32 step = 1; step <= subdivisions; ++step)
        {
            const float32 t = static_cast<float32>(step) / static_cast<float32>(subdivisions);
            curve.push_back(isBezier
                                ? Math::CubicBezier(knots[from], tipsOut[from], tipsIn[to], knots[to], t)
                                : Math::CatmullRom(knots[previous], knots[from], knots[to], knots[next], t));
        }
    }
}

} // namespace

struct SplineSceneGizmo::DrawStyle
{
    const SplineSelection& Selection;
    const SplineHover& Hover;
    Color SplineColor;
    Color KnotColor;
    Color HandleColor;
    Color SelectedColor;
    Color HoverKnotColor;
    Color HoverHandleColor;
    Color KnotStemColor;
    Color EnvelopeColor;
    Color EnvelopeFillColor;
    float32 LineThickness = 0.0f;
    float32 KnotRadius = 0.0f;
    float32 KnotThickness = 0.0f;
    float32 HandleRadius = 0.0f;
    float32 HandleThickness = 0.0f;
    bool ConstantScreen = false;
    bool SmartDistance = false;
    bool DrapeToSurface = false;
    bool ShowWidthEnvelope = false;
    bool LineSmart = false;
    bool CanBatchThickLines = false;
    bool ShowAllControls = false;
    ECS::EntityHandle SelectedSceneEntity{};
    uint64_t CacheEpoch = 0;
};

struct SplineSceneGizmo::SplineDrawFrame
{
    Mathematics::WorldPosition Anchor;
    Mathematics::Matrix4x4 FrameMatrix;
    GizmoPoint Base;
};

void SplineSceneGizmo::Render(GizmoRenderContext& context)
{
    GE_CPU_PROFILE_SCOPE("Gizmo.Splines");
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!splineService)
        return;

    auto* world = context.GetWorld();
    if (!world)
        return;

    const auto& settings = SplineEditorSettings::Get();
    const Color splineColor = ColorUtils::UnpackArgb(settings.GetSplineColor());
    const Color knotColor = ColorUtils::UnpackArgb(settings.GetKnotColor());
    const Color handleColor = ColorUtils::UnpackArgb(settings.GetHandleColor());
    const Color selectedColor = ColorUtils::UnpackArgb(settings.GetKnotSelectedColor());

    const SplineSelection& selection = m_State->Selection();
    const SplineHover& hover = m_State->Hover();
    const Color hoverKnotColor = HoverColor(knotColor);
    const Color hoverHandleColor = HoverColor(handleColor);
    const float32 lineThickness = settings.GetSplineThickness();
    const float32 knotRadius = settings.GetKnotSize();
    const float32 knotThickness = settings.GetKnotThickness();
    const float32 handleRadius = settings.GetHandleSize();
    const float32 handleThickness = settings.GetHandleThickness();
    const bool constantScreen = settings.GetConstantScreenSize();
    const bool smartDist = settings.GetSmartDistanceScaling();
    // A 2D view shows the authored curve. The ground drape, the knot stems and the width
    // envelope (draped on the ground) draw in 3D only.
    const bool is3DView = !context.IsEditor2DMode();
    const bool drapeToSurface = settings.GetDrapeToSurface() && is3DView;
    const bool showWidthEnvelope = settings.GetShowWidthEnvelope() && is3DView;
    const bool lineSmart = constantScreen && smartDist;
    const bool canBatchThickLines =
        context.HasCameraWorldPosition() &&
        lineThickness > kThinLineThickness &&
        knotThickness > kThinLineThickness &&
        handleThickness > kThinLineThickness;
    const ECS::EntityHandle selectedSceneEntity = m_SelectionQuery
        ? m_SelectionQuery()
        : ECS::EntityHandle{};
    // A spline another feature owns as its shape (a mark-up region's outline) is edited alone:
    // while it is selected, "show all controls" offers no other spline's knots, as SplineTool
    // picks (CollectEditableSplineEntities).
    const bool showAllControls = settings.GetShowAllControls() && !IsClaimedSpline(*world, selectedSceneEntity) &&
                                 !IsClaimedSpline(*world, selection.Entity);
    const uint64_t cacheEpoch = ++m_CacheEpoch;

    m_Batches.Clear();
    const Color knotStemColor(splineColor.r, splineColor.g, splineColor.b, splineColor.a * kKnotStemAlphaScale);

    // Width envelope: the spline color at reduced alpha, so the authored width
    // band reads as a tint of its own spline. The band interior fills at a
    // still lower alpha; the transparent-group sort in the overlay pass orders
    // fill and edges by depth, both blending over the scene.
    const Color envelopeColor(splineColor.r, splineColor.g, splineColor.b,
                              splineColor.a * kEnvelopeAlphaScale);
    const Color envelopeFillColor(splineColor.r, splineColor.g, splineColor.b,
                                  splineColor.a * kEnvelopeFillAlphaScale);
    m_Drapes.BeginPass(context.GetCameraWorldPosition());

    const DrawStyle style{.Selection = selection,
                          .Hover = hover,
                          .SplineColor = splineColor,
                          .KnotColor = knotColor,
                          .HandleColor = handleColor,
                          .SelectedColor = selectedColor,
                          .HoverKnotColor = hoverKnotColor,
                          .HoverHandleColor = hoverHandleColor,
                          .KnotStemColor = knotStemColor,
                          .EnvelopeColor = envelopeColor,
                          .EnvelopeFillColor = envelopeFillColor,
                          .LineThickness = lineThickness,
                          .KnotRadius = knotRadius,
                          .KnotThickness = knotThickness,
                          .HandleRadius = handleRadius,
                          .HandleThickness = handleThickness,
                          .ConstantScreen = constantScreen,
                          .SmartDistance = smartDist,
                          .DrapeToSurface = drapeToSurface,
                          .ShowWidthEnvelope = showWidthEnvelope,
                          .LineSmart = lineSmart,
                          .CanBatchThickLines = canBatchThickLines,
                          .ShowAllControls = showAllControls,
                          .SelectedSceneEntity = selectedSceneEntity,
                          .CacheEpoch = cacheEpoch};

    // Spline control points are stored in local space (relative to entity origin). Each spline
    // draws in the frame of its anchor (SplineDrawFrame).
    world->Query<ECS::Read<Components::SplineComponent>,
                 ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity,
                  const Components::SplineComponent& component,
                  const Components::WorldTransform& transform)
              { GatherSpline(context, *world, *splineService, style, entity, component, transform); });
    m_Drapes.CastRays(*world);
    for (const DrawnSpline& drawn : m_Batches.Splines)
        DrawSpline(context, style, drawn);

    // The solid markers go first, so a line draws over the knots that it passes. The stems are translucent and sort by
    // depth.
    context.DrawThickLines(m_Batches.KnotStems, knotStemColor);
    const std::array<std::pair<const SplineControlBatch*, Color>, 5> controls = {{
        {&m_Batches.Handle, handleColor},
        {&m_Batches.Knot, knotColor},
        {&m_Batches.HoverHandle, hoverHandleColor},
        {&m_Batches.HoverKnot, hoverKnotColor},
        {&m_Batches.Selected, selectedColor},
    }};
    for (const auto& [batch, color] : controls)
        batch->FlushSolids(context, color);
    // The band fill draws on top: it lies on the surface that it shows, and a depth test against that surface hides
    // it. The curve, the knots and the width edges keep the depth test.
    {
        GizmoDepthModeScope depthScope(context, GizmoDepthMode::AlwaysOnTop);
        context.DrawTriangles(m_Batches.EnvelopeFill.data(), m_Batches.EnvelopeFill.size(), envelopeFillColor);
    }
    context.DrawThickLines(m_Batches.Envelope, envelopeColor);
    context.DrawThickLines(m_Batches.Centerline, splineColor);
    for (const auto& [batch, color] : controls)
        batch->FlushLines(context, color);
    m_JunctionMarkers.Render(context, *world, *m_State);

    // A spline that is deleted, disabled or claimed is dropped: a map keyed on the entity would grow
    // for the session.
    m_PlacedSplines.EraseIf([cacheEpoch](ECS::EntityHandle, const PlacedSpline& spline)
                            { return cacheEpoch - spline.LastSeen > kSplineCacheEvictAfterPasses; });
}

void SplineSceneGizmo::GatherSpline(GizmoRenderContext& context, ECS::World& world,
                                    const SplineECS::SplineService& splineService, const DrawStyle& style,
                                    ECS::EntityHandle entity, const Components::SplineComponent& component,
                                    const Components::WorldTransform& transform)
{
    const SplineSelection& selection = style.Selection;
    const bool isSplinePointSelected =
        selection.Entity == entity && (selection.Kind != 0 || !selection.KnotIndices.empty());
    const bool hasSelectedControl = std::any_of(selection.Controls.begin(),
                                                selection.Controls.end(),
                                                [&](const SplineControlSelection& control) {
                                                    return control.Entity == entity && control.Kind != 0;
                                                });
    const bool isSelectedEntity =
        (m_IsEntitySelectedQuery ? m_IsEntitySelectedQuery(entity) : style.SelectedSceneEntity == entity) ||
        isSplinePointSelected || hasSelectedControl;
    // A spline another feature owns as its shape draws no centerline (its owner draws
    // it) and shows its knots only while it is selected and its owner is not hidden.
    const SplineOwnerClaim claim = QuerySplineOwner(world, entity);
    if (claim.Claimed && (!isSelectedEntity || claim.Hidden))
        return;

    SplineECS::SplineHandle handle(component.SplineDataIndex, component.SplineDataGeneration);
    const auto* data = splineService.GetSplineData(handle);
    if (!data || !data->IsValid())
        return;

    const auto [anchor, frameM] = transform.ToFrame();
    const SplineDrawFrame frame{.Anchor = anchor, .FrameMatrix = frameM, .Base = context.ToDrawFrame(anchor)};
    Place(splineService, entity, component, *data, frame, isSelectedEntity).LastSeen = style.CacheEpoch;

    // One cache entry holds the draped centerline and the band's edges, so the two agree. The edges are two thirds of
    // the rays and are cast only when the band shows. A spline outside the view keeps its drape, ready for the camera.
    const bool wantEnvelope = isSelectedEntity && style.ShowWidthEnvelope;
    const bool wantDrape = !claim.Claimed && (style.DrapeToSurface || wantEnvelope);
    if (wantDrape)
        m_Drapes.Request(world, splineService, entity, component, *data, frame.Anchor, frame.FrameMatrix,
                         /*wantEdges=*/wantEnvelope, /*selected=*/isSelectedEntity);
    m_Batches.Splines.push_back({.Entity = entity,
                                 .Data = data,
                                 .Base = frame.Base,
                                 .Selected = isSelectedEntity,
                                 .Claimed = claim.Claimed,
                                 .HasDrape = wantDrape});
}

void SplineSceneGizmo::DrawSpline(GizmoRenderContext& context, const DrawStyle& style, const DrawnSpline& drawn)
{
    PlacedSpline& spline = *m_PlacedSplines.Find(drawn.Entity);
    const SplineDrapeCache::Drape* drape = drawn.HasDrape ? &m_Drapes.DrapeOf(drawn.Entity) : nullptr;
    const bool showEditControls = drawn.Selected || style.ShowAllControls;
    const bool drawDrapedCenterline =
        style.DrapeToSurface && drape && drape->Polylines.Center.size() >= 2u;

    // The centerline is the draped polyline, or the authored curve with draping off and while a drape waits for its
    // build. A claimed spline has none: its owner draws the outline.
    std::span<const Vector3> centerline;
    Mathematics::AABB centerlineBounds = Mathematics::AABB::Empty();
    if (drawDrapedCenterline)
    {
        centerline = drape->Polylines.Center;
        centerlineBounds = drape->Bounds;
    }
    else if (!drawn.Claimed)
    {
        const uint32 subdivisions = showEditControls ? kSegSubdivisions : kPassiveSegSubdivisions;
        if (spline.CurveSubdivisions != subdivisions)
        {
            BuildAuthoredCurve(*drawn.Data, spline.Knots, spline.TipsIn, spline.TipsOut, subdivisions, spline.Curve);
            spline.CurveSubdivisions = subdivisions;
            spline.CurveBounds = Mathematics::AABB::FromPoints(spline.Curve);
        }
        centerline = spline.Curve;
        centerlineBounds = spline.CurveBounds;
        if (drape)
            centerlineBounds.Expand(drape->Bounds); // the envelope's edges
    }

    if (!IsSplineInView(context, style, spline, centerlineBounds, drawn.Base))
        return;
    if (showEditControls)
        DrawSplineWithControls(context, style, drawn.Entity, spline, centerline, drape, drawn.Base, drawn.Selected,
                               drawDrapedCenterline);
    else
        DrawPassiveLine(context, style, centerline, drawn.Base);
}

SplineSceneGizmo::PlacedSpline& SplineSceneGizmo::Place(const SplineECS::SplineService& splineService,
                                                        ECS::EntityHandle entity,
                                                        const Components::SplineComponent& component,
                                                        const Spline::SplineData& data, const SplineDrawFrame& frame,
                                                        bool selected)
{
    PlacedSpline& spline = m_PlacedSplines.GetOrInsert(entity);
    const uint64_t editEpoch = splineService.GetEditEpoch();
    if (!selected && spline.LastSeen != 0u && spline.DataIndex == component.SplineDataIndex &&
        spline.Generation == component.SplineDataGeneration && spline.DataVersion == data.Version &&
        spline.EditEpoch == editEpoch && spline.FrameMatrix == frame.FrameMatrix)
        return spline;

    spline.DataIndex = component.SplineDataIndex;
    spline.Generation = component.SplineDataGeneration;
    spline.DataVersion = data.Version;
    spline.EditEpoch = editEpoch;
    spline.FrameMatrix = frame.FrameMatrix;
    spline.CurveSubdivisions = 0u;
    spline.Knots.clear();
    spline.TipsIn.clear();
    spline.TipsOut.clear();
    // Tangents are direction vectors: the point difference applies the rotation and the scale without the translation.
    const Vector3 origin = frame.FrameMatrix.TransformPoint(Vector3(0, 0, 0));
    for (const Spline::SplineControlPoint& point : data.Points)
    {
        const Vector3 knot = frame.FrameMatrix.TransformPoint(point.Position);
        spline.Knots.push_back(knot);
        if (data.Type != Spline::SplineType::CubicBezier)
            continue;
        spline.TipsIn.push_back(knot + (frame.FrameMatrix.TransformPoint(point.TangentIn) - origin));
        spline.TipsOut.push_back(knot + (frame.FrameMatrix.TransformPoint(point.TangentOut) - origin));
    }
    spline.ControlBounds = Mathematics::AABB::FromPoints(spline.Knots);
    spline.ControlBounds.Expand(Mathematics::AABB::FromPoints(spline.TipsIn));
    spline.ControlBounds.Expand(Mathematics::AABB::FromPoints(spline.TipsOut));
    return spline;
}

bool SplineSceneGizmo::IsSplineInView(const GizmoRenderContext& context, const DrawStyle& style,
                                      const PlacedSpline& spline, const Mathematics::AABB& centerline,
                                      const GizmoPoint& base)
{
    Mathematics::AABB box = spline.ControlBounds;
    box.Expand(centerline);
    if (box.IsEmpty())
        return false;
    // A marker and a thick line reach out of the box of their points. With a constant screen size they are largest in
    // meters at the point farthest from the eye.
    const Mathematics::BoundingBox sphere = Mathematics::BoundingBox::FromMinMax(box.min, box.max);
    GizmoPoint farthest = base + sphere.center;
    if (const Mathematics::WorldPosition* eye = context.GetCameraWorldPosition())
        farthest = farthest + (farthest - context.ToDrawFrame(*eye)).NormalizeOrZero() * sphere.Radius();
    const float32 markerRadius =
        std::max(style.KnotRadius, style.HandleRadius) *
        ComputeSplineScreenScale(context, farthest, style.ConstantScreen, style.SmartDistance);
    const float32 thickness = std::max({style.LineThickness, style.KnotThickness, style.HandleThickness}) *
                              kHoverThicknessScale;
    const float32 margin = markerRadius + ThickLineHalfWidth(context, farthest, thickness, style.ConstantScreen,
                                                            style.LineSmart);
    box.Inflate(Vector3(margin, margin, margin));
    return context.IsInView(base, box);
}

void SplineSceneGizmo::DrawPassiveLine(GizmoRenderContext& context, const DrawStyle& style,
                                       std::span<const Vector3> centerline, const GizmoPoint& base)
{
    std::vector<Vector3>& lines = m_Batches.PassiveLine;
    lines.clear();
    for (size_t i = 1; i < centerline.size(); ++i)
    {
        lines.push_back(centerline[i - 1]);
        lines.push_back(centerline[i]);
    }
    context.DrawColoredLines(base, lines.data(), lines.size() / 2u, style.SplineColor, 1.0f);
}

void SplineSceneGizmo::DrawSplineWithControls(GizmoRenderContext& context, const DrawStyle& style,
                                              ECS::EntityHandle entity, const PlacedSpline& spline,
                                              std::span<const Vector3> centerline,
                                              const SplineDrapeCache::Drape* drape, const GizmoPoint& base,
                                              bool isSelectedEntity, bool drawDrapedCenterline)
{
    DrawThickPolyline(context, style, centerline, base, style.SplineColor, m_Batches.Centerline);

    // Width envelope for the selected spline: ±width offset polylines
    // draped on the scene by the same conform rays tile placement
    // uses, from the same cache entry as the draped centerline.
    if (isSelectedEntity && style.ShowWidthEnvelope && drape)
        DrawWidthEnvelope(context, style, *drape, base);

    // Bezier tangent handles: line from knot to handle endpoint
    // plus a small marker at the endpoint. Only a CubicBezier spline has tips.
    DrawTangentHandles(context, style, entity, spline, isSelectedEntity, base);

    DrawKnots(context, style, entity, spline, isSelectedEntity, base, drape, drawDrapedCenterline);
}

void SplineSceneGizmo::DrawThickPolyline(GizmoRenderContext& context, const DrawStyle& style,
                                         std::span<const Vector3> polyline, const GizmoPoint& base, const Color& color,
                                         std::vector<GizmoThickLine>& batch)
{
    if (style.CanBatchThickLines)
    {
        AppendThickPolyline(base, polyline, style.LineThickness, style.ConstantScreen, style.LineSmart, batch);
        return;
    }
    for (size_t i = 1; i < polyline.size(); ++i)
        DrawThickLine(context, base + polyline[i - 1], base + polyline[i], color, style.LineThickness,
                      style.ConstantScreen, style.LineSmart);
}

void SplineSceneGizmo::DrawWidthEnvelope(GizmoRenderContext& context, const DrawStyle& style,
                                         const SplineDrapeCache::Drape& drape, const GizmoPoint& base)
{
    const std::vector<Vector3>& leftEdge = drape.Polylines.Left;
    const std::vector<Vector3>& rightEdge = drape.Polylines.Right;

    // Fill the band between the draped edges: two triangles for each sample pair, placed by `base`.
    std::vector<GizmoPoint>& envelopeFillBatch = m_Batches.EnvelopeFill;
    const size_t rungCount = std::min(leftEdge.size(), rightEdge.size());
    for (size_t sampleIndex = 1; sampleIndex < rungCount; ++sampleIndex)
    {
        const GizmoPoint leftStart = base + leftEdge[sampleIndex - 1];
        const GizmoPoint rightStart = base + rightEdge[sampleIndex - 1];
        const GizmoPoint leftEnd = base + leftEdge[sampleIndex];
        const GizmoPoint rightEnd = base + rightEdge[sampleIndex];
        const GizmoPoint quad[6] = {leftStart, rightStart, rightEnd, leftStart, rightEnd, leftEnd};
        envelopeFillBatch.insert(envelopeFillBatch.end(), std::begin(quad), std::end(quad));
    }

    DrawThickPolyline(context, style, leftEdge, base, style.EnvelopeColor, m_Batches.Envelope);
    DrawThickPolyline(context, style, rightEdge, base, style.EnvelopeColor, m_Batches.Envelope);
}

void SplineSceneGizmo::DrawTangentHandles(GizmoRenderContext& context, const DrawStyle& style,
                                          ECS::EntityHandle entity, const PlacedSpline& spline, bool isSelectedEntity,
                                          const GizmoPoint& base)
{
    const uint32 tipCount = static_cast<uint32>(spline.TipsIn.size());
    for (uint32 knotIndex = 0; knotIndex < tipCount; ++knotIndex)
    {
        if (knotIndex > 0)
            DrawTangentHandle(context, style, entity, spline, isSelectedEntity, base, knotIndex,
                              spline.TipsIn[knotIndex], 2);
        if (knotIndex + 1 < tipCount)
            DrawTangentHandle(context, style, entity, spline, isSelectedEntity, base, knotIndex,
                              spline.TipsOut[knotIndex], 3);
    }
}

void SplineSceneGizmo::DrawTangentHandle(GizmoRenderContext& context, const DrawStyle& style,
                                         ECS::EntityHandle entity, const PlacedSpline& spline, bool isSelectedEntity,
                                         const GizmoPoint& base, uint32 knotIndex, const Vector3& tip, int32 kind)
{
    const SplineSelection& selection = style.Selection;
    const SplineHover& hover = style.Hover;
    const GizmoPoint knotPoint = base + spline.Knots[knotIndex];
    const GizmoPoint tipPoint = base + tip;
    const float radius =
        style.HandleRadius * ComputeSplineScreenScale(context, tipPoint, style.ConstantScreen, style.SmartDistance);
    if (!isSelectedEntity && context.IsNarrowerThan(tipPoint, SplineControlMarkerWidth(radius), kNarrowestMarkerPixels))
        return;
    const int32 pointIndex = static_cast<int32>(knotIndex);
    const bool isSelected =
        isSelectedEntity &&
        ((selection.Entity == entity && selection.Kind == kind && selection.PointIndex == pointIndex) ||
         std::any_of(selection.Controls.begin(), selection.Controls.end(),
                     [&](const SplineControlSelection& control)
                     { return control.Entity == entity && control.Kind == kind && control.PointIndex == pointIndex; }));
    const bool isHovered = isSelectedEntity && hover.Entity == entity && hover.Kind == kind &&
                           hover.PointIndex == pointIndex;
    const Color& color = isSelected ? style.SelectedColor : (isHovered ? style.HoverHandleColor : style.HandleColor);
    const float thickness = isHovered ? style.HandleThickness * kHoverThicknessScale : style.HandleThickness;
    if (style.CanBatchThickLines)
    {
        auto& batch = isSelected ? m_Batches.Selected : (isHovered ? m_Batches.HoverHandle : m_Batches.Handle);
        AppendThickLine(knotPoint, tipPoint, thickness, style.ConstantScreen, style.LineSmart, batch.Lines);
        DrawSplineControlMarker(context, tipPoint, radius, color, thickness, style.ConstantScreen,
                                style.LineSmart, &batch);
    }
    else
    {
        DrawThickLine(context, knotPoint, tipPoint, color, thickness, style.ConstantScreen, style.LineSmart);
        DrawSplineControlMarker(context, tipPoint, radius, color, thickness, style.ConstantScreen,
                                style.LineSmart, nullptr);
    }
}

// A knot is highlighted when either the single-pick selection points at it, or it is part of
// the multi-selection produced by a marquee drag. Only a selected spline has highlighted knots.
// The knot of an unselected spline and its stem are not drawn where the marker is under kNarrowestMarkerPixels.
void SplineSceneGizmo::DrawKnots(GizmoRenderContext& context, const DrawStyle& style, ECS::EntityHandle entity,
                                 const PlacedSpline& spline, bool isSelectedEntity, const GizmoPoint& base,
                                 const SplineDrapeCache::Drape* drape, bool drawDrapedCenterline)
{
    const SplineSelection& selection = style.Selection;
    const SplineHover& hover = style.Hover;
    // No marker is wider on screen than one at the spline's nearest point to the eye.
    if (const Mathematics::WorldPosition* eye = context.GetCameraWorldPosition(); eye && !isSelectedEntity)
    {
        const GizmoPoint nearest =
            base + Mathematics::ClosestPointOnAABB(context.ToDrawFrame(*eye) - base, spline.ControlBounds);
        const float32 radius =
            style.KnotRadius * ComputeSplineScreenScale(context, nearest, style.ConstantScreen, style.SmartDistance);
        if (context.IsNarrowerThan(nearest, SplineControlMarkerWidth(radius), kNarrowestMarkerPixels))
            return;
    }
    const uint32 pointCount = static_cast<uint32>(spline.Knots.size());
    for (uint32 knotIndex = 0; knotIndex < pointCount; ++knotIndex)
    {
        const Vector3& knotPosition = spline.Knots[knotIndex];
        const GizmoPoint knotPoint = base + knotPosition;
        const float markerRadius =
            style.KnotRadius * ComputeSplineScreenScale(context, knotPoint, style.ConstantScreen, style.SmartDistance);
        if (!isSelectedEntity &&
            context.IsNarrowerThan(knotPoint, SplineControlMarkerWidth(markerRadius), kNarrowestMarkerPixels))
            continue;
        const int32 pointIndex = static_cast<int32>(knotIndex);
        const bool isSelected =
            isSelectedEntity &&
            ((selection.Entity == entity &&
              ((selection.Kind == 1 && selection.PointIndex == pointIndex) ||
               std::find(selection.KnotIndices.begin(), selection.KnotIndices.end(), pointIndex) !=
                   selection.KnotIndices.end())) ||
             std::any_of(selection.Controls.begin(), selection.Controls.end(),
                         [&](const SplineControlSelection& control)
                         { return control.Entity == entity && control.Kind == 1 && control.PointIndex == pointIndex; }));
        const bool isHovered = isSelectedEntity && hover.Entity == entity &&
            hover.Kind == 1 && hover.PointIndex == pointIndex;
        const Color& color = isSelected ? style.SelectedColor : (isHovered ? style.HoverKnotColor : style.KnotColor);
        const float thickness = isHovered ? style.KnotThickness * kHoverThicknessScale : style.KnotThickness;
        if (drawDrapedCenterline && knotIndex < drape->KnotDrapedY.size() &&
            std::abs(drape->KnotDrapedY[knotIndex] - knotPosition.y) > markerRadius)
        {
            // At the handles' thickness and screen scaling, as the selected spline's other strokes.
            const GizmoPoint foot = base + Vector3(knotPosition.x, drape->KnotDrapedY[knotIndex], knotPosition.z);
            if (style.CanBatchThickLines)
                AppendThickLine(knotPoint, foot, style.HandleThickness, style.ConstantScreen, style.LineSmart,
                                m_Batches.KnotStems);
            else
                DrawThickLine(context, knotPoint, foot, style.KnotStemColor, style.HandleThickness,
                              style.ConstantScreen, style.LineSmart);
        }
        SplineControlBatch* batch = nullptr;
        if (style.CanBatchThickLines)
            batch = isSelected ? &m_Batches.Selected : (isHovered ? &m_Batches.HoverKnot : &m_Batches.Knot);
        DrawSplineControlMarker(context, knotPoint, markerRadius, color, thickness, style.ConstantScreen,
                                style.LineSmart, batch);
    }
}

} // namespace GameEngine::Editor::SceneTools
