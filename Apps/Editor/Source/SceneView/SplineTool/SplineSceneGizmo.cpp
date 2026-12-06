#include "SceneView/SplineTool/SplineSceneGizmo.h"

#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/Query.h"
#include "Editor/Settings/SplineEditorSettings.h"
#include "Mathematics/BezierCurve.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/VectorOps.h"
#include "Scene/SceneTlas.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "SceneView/SplineTool/SplineDrapePolylines.h"
#include "SceneView/SplineTool/SplineOwnerQuery.h"
#include "SceneView/SplineTool/SplineTool.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "Types/ColorUtils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <span>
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
// Cache entries stop being refreshed when their spline is deleted, disabled,
// or switches draw mode; drop them once unseen for this many Render passes.
constexpr uint64_t kGizmoCacheEvictEpochs = 64;

bool IsClaimedSpline(const ECS::World& world, ECS::EntityHandle entity)
{
    return entity.IsValid() && QuerySplineOwner(world, entity).Claimed;
}

void FlushTriangleBatch(GizmoRenderContext& context,
                        const std::vector<GizmoPoint>& vertices,
                        const Color& color)
{
    if (!vertices.empty())
        context.DrawTriangles(vertices.data(), vertices.size(), color);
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

bool MatrixEquals(const float* a, const float* b)
{
    for (uint32 i = 0; i < 16u; ++i)
    {
        if (a[i] != b[i])
            return false;
    }
    return true;
}

void AppendLine(std::vector<Vector3>& vertices, const Vector3& a, const Vector3& b)
{
    vertices.push_back(a);
    vertices.push_back(b);
}

// Each knot's draped height in meters from `anchor`: the surface under the knot (the drape's own
// ray, Scene target) plus the drape's lift, NaN where the ray missed.
void DrapeKnots(ECS::World& world, const Spline::SplineData& data, const Mathematics::WorldPosition& anchor,
                const Mathematics::Matrix4x4& frameM, std::span<const ECS::EntityHandle> ignore,
                std::vector<float>& out, SplineRecipes::ConformMissTally& tally)
{
    out.clear();
    out.reserve(data.Points.size());
    for (const Spline::SplineControlPoint& point : data.Points)
    {
        float hitY = 0.0f;
        out.push_back(DrapeRayDown(world, anchor, frameM.TransformPoint(point.Position), ignore, hitY, &tally,
                                   Components::SplineConformTarget::Scene)
                          ? hitY + kDrapeSurfaceLiftMetres
                          : std::numeric_limits<float>::quiet_NaN());
    }
}

// The passive line of a spline placed by `frameM`, in meters from its anchor.
void RebuildPassiveLineCache(const Spline::SplineData& data,
                             const Mathematics::Matrix4x4& frameM,
                             std::vector<Vector3>& vertices)
{
    vertices.clear();

    const auto& srcPts = data.Points;
    const uint32 n = static_cast<uint32>(srcPts.size());
    const uint32 segCount = data.GetSegmentCount();
    if (segCount == 0u)
        return;

    const Vector3 origin = frameM.TransformPoint(Vector3(0, 0, 0));

    std::vector<Spline::SplineControlPoint> pts(srcPts.size());
    for (uint32 i = 0; i < n; ++i)
    {
        pts[i] = srcPts[i];
        pts[i].Position = frameM.TransformPoint(srcPts[i].Position);
        pts[i].TangentIn = frameM.TransformPoint(srcPts[i].TangentIn) - origin;
        pts[i].TangentOut = frameM.TransformPoint(srcPts[i].TangentOut) - origin;
    }

    const Spline::SplineType type = data.Type;
    const uint32 linesPerSegment = type == Spline::SplineType::Linear ? 1u : kPassiveSegSubdivisions;
    vertices.reserve(static_cast<size_t>(segCount) * linesPerSegment * 2u);

    for (uint32 seg = 0; seg < segCount; ++seg)
    {
        const uint32 i0 = seg;
        const uint32 i1 = (seg + 1u) % n;
        if (type == Spline::SplineType::Linear)
        {
            AppendLine(vertices, pts[i0].Position, pts[i1].Position);
            continue;
        }

        Vector3 p0, p1, p2, p3;
        if (type == Spline::SplineType::CubicBezier)
        {
            p0 = pts[i0].Position;
            p1 = pts[i0].Position + pts[i0].TangentOut;
            p2 = pts[i1].Position + pts[i1].TangentIn;
            p3 = pts[i1].Position;
        }
        else
        {
            const uint32 iPrev = data.IsEffectivelyClosed()
                ? ((i0 + n - 1u) % n)
                : (i0 > 0u ? i0 - 1u : 0u);
            const uint32 iNext = data.IsEffectivelyClosed()
                ? ((i1 + 1u) % n)
                : (i1 + 1u < n ? i1 + 1u : n - 1u);
            p0 = pts[iPrev].Position;
            p1 = pts[i0].Position;
            p2 = pts[i1].Position;
            p3 = pts[iNext].Position;
        }

        Vector3 prev = type == Spline::SplineType::CubicBezier ? p0 : p1;
        for (uint32 s = 1; s <= kPassiveSegSubdivisions; ++s)
        {
            const float32 t = static_cast<float32>(s) / static_cast<float32>(kPassiveSegSubdivisions);
            const Vector3 curr = type == Spline::SplineType::CubicBezier
                ? Math::CubicBezier(p0, p1, p2, p3, t)
                : Math::CatmullRom(p0, p1, p2, p3, t);
            AppendLine(vertices, prev, curr);
            prev = curr;
        }
    }
}

// Drops the cache entries whose spline stopped being rendered in that mode (deleted, disabled, or
// switched between passive and selected drawing). Without this, a map keyed on the entity grows
// for the session.
template <typename Cache>
void EvictStale(FlatMap<ECS::EntityHandle, Cache>& caches, uint64_t cacheEpoch)
{
    caches.EraseIf([cacheEpoch](ECS::EntityHandle, const Cache& cache)
                   { return cacheEpoch - cache.LastSeen > kGizmoCacheEvictEpochs; });
}

} // namespace

struct SplineSceneGizmo::DrapePassState
{
    // The scene TLAS that the mesh term reads, brought current on the first drape. Null while its
    // work is in flight.
    std::optional<Scene::SceneTlas*> SceneTlas;
    // The conform-ray exclusions, gathered on the first drape that rebuilds.
    std::optional<std::vector<ECS::EntityHandle>> ConformIgnore;
    // The ground stamp (ConformGroundWatch), read on the first drape, so a scene with no splines
    // pays no terrain scan.
    std::optional<uint64_t> GroundStamp;
};

const SplineSceneGizmo::DrapeCache& SplineSceneGizmo::RefreshDrapeCache(ECS::World& world,
                                                                       const SplineECS::SplineService& splineService,
                                                                       DrapePassState& pass,
                                                                       ECS::EntityHandle e,
                                                                       const Components::SplineComponent& comp,
                                                                       const Spline::SplineData& data,
                                                                       const Mathematics::WorldPosition& anchor,
                                                                       const Mathematics::Matrix4x4& frameM,
                                                                       bool wantEdges)
{
    DrapeCache& cache = m_DrapeCache.GetOrInsert(e);
    if (!pass.SceneTlas.has_value())
    {
        Scene::SceneTlas& tlas = Scene::GetSceneTlas(world);
        pass.SceneTlas = tlas.RequestCurrent(world) == Scene::SceneTlas::Readiness::Ready ? &tlas : nullptr;
    }
    const bool runChanged =
        cache.DataIndex != comp.SplineDataIndex ||
        cache.Generation != comp.SplineDataGeneration ||
        cache.DataVersion != data.Version ||
        cache.Anchor != anchor ||
        !MatrixEquals(cache.FrameMatrix.Data(), frameM.Data());
    // The rays also land on meshes, so the meshes under the run are inputs too. They are read
    // again only when the run or the scene TLAS changed.
    if (runChanged)
    {
        // The scene digest reads the run's bounds in the frame of the anchor.
        cache.RunBounds =
            SplineRecipes::RunFrameBounds(splineService, comp.SplineDataIndex, comp.SplineDataGeneration, frameM);
        // The ground read takes a 32-bit world box. Its edges round by at most 1.5 steps of a 32-bit value
        // (47 mm at 300 km, 1.5 m at 10,000 km), inside the read's slack of kGroundReadSlackMetres.
        const Mathematics::Matrix4x4 worldBoxM =
            Mathematics::Matrix4x4::Translation(anchor - Mathematics::WorldPosition{}) * frameM;
        cache.GroundReach = SplineRecipes::GroundReach(
            SplineRecipes::RunFrameBounds(splineService, comp.SplineDataIndex, comp.SplineDataGeneration, worldBoxM),
            SplineRecipes::kGroundReadSlackMetres);
        cache.SceneDigest.TlasVersion = SplineRecipes::SceneConformDigest::kNotRead;
    }
    if (*pass.SceneTlas != nullptr && (*pass.SceneTlas)->Version() != cache.SceneDigest.TlasVersion)
    {
        ++m_SceneDigestRefreshCount;
        SplineRecipes::RefreshSceneConformDigest(world, **pass.SceneTlas, anchor, cache.RunBounds, cache.SceneDigest);
    }
    // The drape measures the ground under the run, so that ground is one of its inputs: without
    // it the displayed centerline keeps a pre-bake (or pre-sculpt) altitude while the placed
    // pieces, which observe the same revision, move off it.
    if (!pass.GroundStamp.has_value())
        pass.GroundStamp = SplineRecipes::ConformSurfaceRevision(world, /*conforms by raycast*/ nullptr,
                                                                 SplineRecipes::UnboundedConformRun());
    const uint64_t surfaceRevision =
        cache.Ground.Revision(world, /*conforms by raycast*/ nullptr, cache.GroundReach, *pass.GroundStamp);
    const bool dirty =
        runChanged ||
        cache.HasEdges != wantEdges ||
        cache.SurfaceRevision != surfaceRevision ||
        cache.SceneRevision != cache.SceneDigest.Value ||
        cache.OverPendingMesh;
    if (dirty)
    {
        cache.DataIndex = comp.SplineDataIndex;
        cache.Generation = comp.SplineDataGeneration;
        cache.DataVersion = data.Version;
        cache.HasEdges = wantEdges;
        cache.SurfaceRevision = surfaceRevision;
        cache.SceneRevision = cache.SceneDigest.Value;
        cache.Anchor = anchor;
        cache.FrameMatrix = frameM;
        if (!pass.ConformIgnore.has_value())
            pass.ConformIgnore = SplineRecipes::CollectConformRayIgnoreList(world);
        SplineRecipes::ConformMissTally tally;
        BuildSplineDrapedPolylines(world, data, anchor, frameM, *pass.ConformIgnore, wantEdges,
                                   Components::SplineConformTarget::Scene, cache.Polylines, &tally);
        DrapeKnots(world, data, anchor, frameM, *pass.ConformIgnore, cache.KnotDrapedY, tally);
        cache.OverPendingMesh = tally.PendingBvh > 0u;
    }
    cache.LastSeen = m_CacheEpoch;
    return cache;
}

void SplineSceneGizmo::Render(GizmoRenderContext& context)
{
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
    const bool canBatchThickTriangles =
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
    std::vector<GizmoPoint>& splineTriBatch = m_Batches.Centerline;
    std::vector<GizmoPoint>& knotTriBatch = m_Batches.Knot;
    std::vector<GizmoPoint>& handleTriBatch = m_Batches.Handle;
    std::vector<GizmoPoint>& selectedTriBatch = m_Batches.Selected;
    std::vector<GizmoPoint>& hoverKnotTriBatch = m_Batches.HoverKnot;
    std::vector<GizmoPoint>& hoverHandleTriBatch = m_Batches.HoverHandle;
    std::vector<Vector3>& knotStems = m_Batches.KnotStems;
    const Color knotStemColor(splineColor.r, splineColor.g, splineColor.b, splineColor.a * kKnotStemAlphaScale);

    // Width envelope: the spline color at reduced alpha, so the authored width
    // band reads as a tint of its own spline. The band interior fills at a
    // still lower alpha; the transparent-group sort in the overlay pass orders
    // fill and edges by depth, both blending over the scene.
    const Color envelopeColor(splineColor.r, splineColor.g, splineColor.b,
                              splineColor.a * kEnvelopeAlphaScale);
    const Color envelopeFillColor(splineColor.r, splineColor.g, splineColor.b,
                                  splineColor.a * kEnvelopeFillAlphaScale);
    std::vector<GizmoPoint>& envelopeTriBatch = m_Batches.Envelope;
    std::vector<GizmoPoint>& envelopeFillBatch = m_Batches.EnvelopeFill;
    std::vector<Vector3>& passiveDrapedVerts = m_Batches.PassiveDraped;
    DrapePassState drapePass;

    // Spline control points are stored in local space (relative to entity origin). Each spline
    // draws in the frame of its anchor (WorldPosition::FrameAnchor of its position): its points are
    // meters from the anchor, and `base`, the anchor in the drawn frame, places them.
    world->Query<ECS::Read<Components::SplineComponent>,
                 ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle e,
                  const Components::SplineComponent& comp,
                  const Components::WorldTransform& xf)
        {

            const bool isSplinePointSelected =
                selection.Entity == e && (selection.Kind != 0 || !selection.KnotIndices.empty());
            const bool hasSelectedControl = std::any_of(selection.Controls.begin(),
                                                        selection.Controls.end(),
                                                        [&](const SplineControlSelection& c) {
                                                            return c.Entity == e && c.Kind != 0;
                                                        });
            const bool isSelectedEntity =
                (m_IsEntitySelectedQuery ? m_IsEntitySelectedQuery(e) : selectedSceneEntity == e) ||
                isSplinePointSelected || hasSelectedControl;
            // A spline another feature owns as its shape draws no centerline (its owner draws
            // it) and shows its knots only while it is selected and its owner is not hidden.
            const SplineOwnerClaim claim = QuerySplineOwner(*world, e);
            if (claim.Claimed && (!isSelectedEntity || claim.Hidden))
                return;
            const bool showEditControls = isSelectedEntity || showAllControls;

            SplineECS::SplineHandle handle(comp.SplineDataIndex, comp.SplineDataGeneration);
            const auto* data = splineService->GetSplineData(handle);
            if (!data || !data->IsValid())
                return;

            const auto [anchor, frameM] = xf.ToFrame();
            const GizmoPoint base = context.ToDrawFrame(anchor);

            if (!showEditControls)
            {
                if (drapeToSurface)
                {
                    const DrapeCache& drape =
                        RefreshDrapeCache(*world, *splineService, drapePass, e, comp, *data, anchor, frameM,
                                          /*wantEdges=*/false);
                    const auto& center = drape.Polylines.Center;
                    if (center.size() >= 2u)
                    {
                        passiveDrapedVerts.clear();
                        passiveDrapedVerts.reserve((center.size() - 1u) * 2u);
                        for (size_t i = 1; i < center.size(); ++i)
                            AppendLine(passiveDrapedVerts, center[i - 1], center[i]);
                        context.DrawColoredLines(base, passiveDrapedVerts.data(),
                                                 passiveDrapedVerts.size() / 2u,
                                                 splineColor, 1.0f);
                        return;
                    }
                    // Zero-length spline: fall through to the analytic line.
                }
                PassiveLineCache& cache = m_PassiveLineCache.GetOrInsert(e);
                const bool cacheDirty =
                    cache.DataIndex != comp.SplineDataIndex ||
                    cache.Generation != comp.SplineDataGeneration ||
                    cache.DataVersion != data->Version ||
                    !MatrixEquals(cache.FrameMatrix.Data(), frameM.Data());
                if (cacheDirty)
                {
                    cache.DataIndex = comp.SplineDataIndex;
                    cache.Generation = comp.SplineDataGeneration;
                    cache.DataVersion = data->Version;
                    cache.FrameMatrix = frameM;
                    RebuildPassiveLineCache(*data, frameM, cache.Vertices);
                }
                cache.LastSeen = cacheEpoch;
                if (!cache.Vertices.empty())
                    context.DrawColoredLines(base, cache.Vertices.data(), cache.Vertices.size() / 2u,
                                             splineColor, 1.0f);
                return;
            }

            const auto& srcPts = data->Points;
            const uint32 n = static_cast<uint32>(srcPts.size());
            // The control points in the spline's frame.
            std::vector<Spline::SplineControlPoint>& pts = m_FramePoints;
            pts.resize(srcPts.size());
            for (uint32 i = 0; i < n; ++i)
            {
                pts[i] = srcPts[i];
                pts[i].Position = frameM.TransformPoint(srcPts[i].Position);
                // TangentIn/Out are direction vectors — transform via point
                // difference to apply rotation+scale without translation.
                Vector3 origin = frameM.TransformPoint(Vector3(0, 0, 0));
                pts[i].TangentIn = frameM.TransformPoint(srcPts[i].TangentIn) - origin;
                pts[i].TangentOut = frameM.TransformPoint(srcPts[i].TangentOut) - origin;
            }
            const Spline::SplineType type = data->Type;

            // Draped polylines: the centerline when draping is on, plus the
            // ±width envelope edges when the selected spline shows its band —
            // one cache entry serves both, so the drawn centerline and the
            // envelope cannot disagree. The band's edge rays are the expensive
            // two-thirds, so the setting gates the cast, not just the draw.
            const bool wantEnvelope = isSelectedEntity && showWidthEnvelope;
            const DrapeCache* drape = nullptr;
            if (!claim.Claimed && (drapeToSurface || wantEnvelope))
                drape = &RefreshDrapeCache(*world, *splineService, drapePass, e, comp, *data, anchor, frameM,
                                           /*wantEdges=*/wantEnvelope);
            const bool drawDrapedCenterline =
                drapeToSurface && drape && drape->Polylines.Center.size() >= 2u;

            // Draw the spline centerline. With draping on it follows the
            // cached draped polyline (matching the envelope and placed tiles);
            // otherwise the authored curve is subdivided analytically using
            // the spline's own stored type (not the editor's authoring
            // setting). When the spline is effectively closed, one extra
            // segment wraps from the last knot back to the first so the
            // visualization matches the evaluator's topology.
            if (claim.Claimed)
            {
                // The owner draws the outline; only the knots below draw here.
            }
            else if (drawDrapedCenterline)
            {
                const auto& center = drape->Polylines.Center;
                for (size_t i = 1; i < center.size(); ++i)
                {
                    if (canBatchThickTriangles)
                        AppendThickLineTriangles(context, base + center[i - 1], base + center[i],
                                                 lineThickness, constantScreen, lineSmart, splineTriBatch);
                    else
                        DrawThickLine(context, base + center[i - 1], base + center[i], splineColor,
                                      lineThickness, constantScreen, lineSmart);
                }
            }
            else
            {
                const uint32 segCount = data->GetSegmentCount();
                for (uint32 seg = 0; seg < segCount; ++seg)
                {
                    const uint32 i0 = seg;
                    const uint32 i1 = (seg + 1) % n;

                    if (type == Spline::SplineType::Linear)
                    {
                        if (canBatchThickTriangles)
                        {
                            AppendThickLineTriangles(context, base + pts[i0].Position,
                                                     base + pts[i1].Position, lineThickness,
                                                     constantScreen, lineSmart, splineTriBatch);
                        }
                        else
                        {
                            DrawThickLine(context, base + pts[i0].Position, base + pts[i1].Position,
                                          splineColor, lineThickness, constantScreen, lineSmart);
                        }
                        continue;
                    }

                    Vector3 p0, p1, p2, p3;
                    if (type == Spline::SplineType::CubicBezier)
                    {
                        p0 = pts[i0].Position;
                        p1 = pts[i0].Position + pts[i0].TangentOut;
                        p2 = pts[i1].Position + pts[i1].TangentIn;
                        p3 = pts[i1].Position;
                    }
                    else // CatmullRom
                    {
                        // For closed splines, neighbor indices wrap; for open splines
                        // they clamp at the ends (duplicating the endpoint tangent).
                        const uint32 iPrev = data->IsEffectivelyClosed()
                            ? ((i0 + n - 1) % n)
                            : (i0 > 0 ? i0 - 1 : 0);
                        const uint32 iNext = data->IsEffectivelyClosed()
                            ? ((i1 + 1) % n)
                            : (i1 + 1 < n ? i1 + 1 : n - 1);
                        p0 = pts[iPrev].Position;
                        p1 = pts[i0].Position;
                        p2 = pts[i1].Position;
                        p3 = pts[iNext].Position;
                    }

                    Vector3 prev = (type == Spline::SplineType::CubicBezier) ? p0 : p1;
                    for (uint32 s = 1; s <= kSegSubdivisions; ++s)
                    {
                        float32 t = static_cast<float32>(s) / static_cast<float32>(kSegSubdivisions);
                        Vector3 curr = (type == Spline::SplineType::CubicBezier)
                            ? Math::CubicBezier(p0, p1, p2, p3, t)
                            : Math::CatmullRom (p0, p1, p2, p3, t);

                        if (canBatchThickTriangles)
                        {
                            AppendThickLineTriangles(context, base + prev, base + curr, lineThickness,
                                                     constantScreen, lineSmart, splineTriBatch);
                        }
                        else
                        {
                            DrawThickLine(context, base + prev, base + curr, splineColor, lineThickness,
                                          constantScreen, lineSmart);
                        }
                        prev = curr;
                    }
                }
            }

            // Width envelope for the selected spline: ±width offset polylines
            // draped on the scene by the same conform rays tile placement
            // uses, from the same cache entry as the draped centerline; the
            // camera-facing thick-line expansion below runs per frame.
            if (wantEnvelope && drape)
            {
                const std::vector<Vector3>& envLeft = drape->Polylines.Left;
                const std::vector<Vector3>& envRight = drape->Polylines.Right;

                // Fill the band between the draped edges: two triangles for each sample pair, placed by `base`.
                const size_t rungCount = std::min(envLeft.size(), envRight.size());
                for (size_t i = 1; i < rungCount; ++i)
                {
                    const GizmoPoint l0 = base + envLeft[i - 1];
                    const GizmoPoint r0 = base + envRight[i - 1];
                    const GizmoPoint l1 = base + envLeft[i];
                    const GizmoPoint r1 = base + envRight[i];
                    const GizmoPoint quad[6] = {l0, r0, r1, l0, r1, l1};
                    envelopeFillBatch.insert(envelopeFillBatch.end(), std::begin(quad), std::end(quad));
                }

                for (const auto* side : {&envLeft, &envRight})
                {
                    const std::vector<Vector3>& polyline = *side;
                    for (size_t i = 1; i < polyline.size(); ++i)
                    {
                        if (canBatchThickTriangles)
                            AppendThickLineTriangles(context, base + polyline[i - 1],
                                                     base + polyline[i], lineThickness, constantScreen,
                                                     lineSmart, envelopeTriBatch);
                        else
                            DrawThickLine(context, base + polyline[i - 1], base + polyline[i],
                                          envelopeColor, lineThickness, constantScreen, lineSmart);
                    }
                }
            }

            // Draw Bezier tangent handles: line from knot to handle endpoint
            // plus a small circle marker at the endpoint.
            if (showEditControls && type == Spline::SplineType::CubicBezier)
            {
                for (uint32 i = 0; i < n; ++i)
                {
                    const GizmoPoint knot = base + pts[i].Position;
                    const GizmoPoint hIn = base + (pts[i].Position + pts[i].TangentIn);
                    const GizmoPoint hOut = base + (pts[i].Position + pts[i].TangentOut);

                    if (i > 0)
                    {
                        bool sel = selection.Entity == e &&
                            selection.Kind == 2 && selection.PointIndex == static_cast<int32>(i);
                        if (!sel)
                        {
                            sel = std::any_of(selection.Controls.begin(), selection.Controls.end(),
                                              [&](const SplineControlSelection& c) {
                                                  return c.Entity == e && c.Kind == 2 &&
                                                         c.PointIndex == static_cast<int32>(i);
                                              });
                        }
                        const bool hov = isSelectedEntity && hover.Entity == e &&
                            hover.Kind == 2 && hover.PointIndex == static_cast<int32>(i);
                        const Color& col = sel ? selectedColor : (hov ? hoverHandleColor : handleColor);
                        const float ht = hov ? handleThickness * 1.5f : handleThickness;
                        const float hrIn =
                            handleRadius * ComputeSplineScreenScale(context, hIn, constantScreen, smartDist);
                        if (canBatchThickTriangles)
                        {
                            auto& batch = sel ? selectedTriBatch : (hov ? hoverHandleTriBatch : handleTriBatch);
                            AppendThickLineTriangles(context, knot, hIn, ht, constantScreen, lineSmart, batch);
                            DrawSplineControlMarker(context, hIn, hrIn, col, ht, constantScreen,
                                                    lineSmart, &batch);
                        }
                        else
                        {
                            DrawThickLine(context, knot, hIn, col, ht, constantScreen, lineSmart);
                            DrawSplineControlMarker(context, hIn, hrIn, col, ht, constantScreen,
                                                    lineSmart, nullptr);
                        }
                    }
                    if (i + 1 < n)
                    {
                        bool sel = selection.Entity == e &&
                            selection.Kind == 3 && selection.PointIndex == static_cast<int32>(i);
                        if (!sel)
                        {
                            sel = std::any_of(selection.Controls.begin(), selection.Controls.end(),
                                              [&](const SplineControlSelection& c) {
                                                  return c.Entity == e && c.Kind == 3 &&
                                                         c.PointIndex == static_cast<int32>(i);
                                              });
                        }
                        const bool hov = isSelectedEntity && hover.Entity == e &&
                            hover.Kind == 3 && hover.PointIndex == static_cast<int32>(i);
                        const Color& col = sel ? selectedColor : (hov ? hoverHandleColor : handleColor);
                        const float ht = hov ? handleThickness * 1.5f : handleThickness;
                        const float hrOut =
                            handleRadius * ComputeSplineScreenScale(context, hOut, constantScreen, smartDist);
                        if (canBatchThickTriangles)
                        {
                            auto& batch = sel ? selectedTriBatch : (hov ? hoverHandleTriBatch : handleTriBatch);
                            AppendThickLineTriangles(context, knot, hOut, ht, constantScreen, lineSmart, batch);
                            DrawSplineControlMarker(context, hOut, hrOut, col, ht, constantScreen,
                                                    lineSmart, &batch);
                        }
                        else
                        {
                            DrawThickLine(context, knot, hOut, col, ht, constantScreen, lineSmart);
                            DrawSplineControlMarker(context, hOut, hrOut, col, ht, constantScreen,
                                                    lineSmart, nullptr);
                        }
                    }
                }
            }

            // Draw control point (knot) markers. A knot is highlighted when
            // either the single-pick selection points at it, or it is part of
            // the multi-selection produced by a marquee drag.
            if (showEditControls)
            {
                knotStems.clear();
                for (uint32 i = 0; i < n; ++i)
                {
                    const Vector3& pos = pts[i].Position;
                    const GizmoPoint knot = base + pos;
                    bool sel = selection.Entity == e &&
                        selection.Kind == 1 && selection.PointIndex == static_cast<int32>(i);
                    if (!sel && selection.Entity == e)
                    {
                        for (int32 idx : selection.KnotIndices)
                        {
                            if (idx == static_cast<int32>(i)) { sel = true; break; }
                        }
                    }
                    if (!sel)
                    {
                        sel = std::any_of(selection.Controls.begin(), selection.Controls.end(),
                                          [&](const SplineControlSelection& c) {
                                              return c.Entity == e && c.Kind == 1 &&
                                                     c.PointIndex == static_cast<int32>(i);
                                          });
                    }
                    const bool hovered = isSelectedEntity && hover.Entity == e &&
                        hover.Kind == 1 && hover.PointIndex == static_cast<int32>(i);
                    const Color& col = sel ? selectedColor : (hovered ? hoverKnotColor : knotColor);
                    const float thickness = hovered ? knotThickness * 1.5f : knotThickness;
                    const float kr =
                        knotRadius * ComputeSplineScreenScale(context, knot, constantScreen, smartDist);
                    if (drawDrapedCenterline && i < drape->KnotDrapedY.size() &&
                        std::isfinite(drape->KnotDrapedY[i]) && std::abs(drape->KnotDrapedY[i] - pos.y) > kr)
                        AppendLine(knotStems, pos, Vector3(pos.x, drape->KnotDrapedY[i], pos.z));
                    if (canBatchThickTriangles)
                    {
                        auto& batch = sel ? selectedTriBatch : (hovered ? hoverKnotTriBatch : knotTriBatch);
                        DrawSplineControlMarker(context, knot, kr, col, thickness,
                                                constantScreen, lineSmart, &batch);
                    }
                    else
                    {
                        DrawSplineControlMarker(context, knot, kr, col, thickness,
                                                constantScreen, lineSmart, nullptr);
                    }
                }
                // At the handles' thickness and screen scaling, as the selected spline's other strokes.
                for (std::size_t s = 0; s + 1 < knotStems.size(); s += 2)
                    DrawThickLine(context, base + knotStems[s], base + knotStems[s + 1], knotStemColor,
                                  handleThickness, constantScreen, lineSmart);
            }
        });

    // The band fill needs no camera-dependent expansion, so it flushes also when thick-line batching is not available.
    // It draws on top: it lies on the surface that it shows, and a depth test against that surface hides it. The
    // curve, the knots and the width edges keep the depth test.
    {
        GizmoDepthModeScope depthScope(context, GizmoDepthMode::AlwaysOnTop);
        if (!envelopeFillBatch.empty())
            context.DrawTriangles(envelopeFillBatch.data(), envelopeFillBatch.size(), envelopeFillColor);
    }
    if (canBatchThickTriangles)
    {
        FlushTriangleBatch(context, envelopeTriBatch, envelopeColor);
        FlushTriangleBatch(context, splineTriBatch, splineColor);
        FlushTriangleBatch(context, handleTriBatch, handleColor);
        FlushTriangleBatch(context, knotTriBatch, knotColor);
        FlushTriangleBatch(context, hoverHandleTriBatch, hoverHandleColor);
        FlushTriangleBatch(context, hoverKnotTriBatch, hoverKnotColor);
        FlushTriangleBatch(context, selectedTriBatch, selectedColor);
    }
    m_JunctionMarkers.Render(context, *world, *m_State);

    EvictStale(m_PassiveLineCache, cacheEpoch);
    EvictStale(m_DrapeCache, cacheEpoch);
}

} // namespace GameEngine::Editor::SceneTools
