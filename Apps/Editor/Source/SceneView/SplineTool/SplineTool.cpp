#include "SceneView/SplineTool/SplineTool.h"

#include "Components/Spline/SplineComponent.h"
#include "Core/CpuProfiler.h"
#include "EditorChangeNotifications.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/Spline/SplinePointEdits.h"
#include "UndoRedo/Spline/SplineUndoHelpers.h"
#include "Scene/WorldSnapshotCommand.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Editor/Settings/SplineEditorSettings.h"
#include "Logger/Logger.h"
#include "Mathematics/BezierCurve.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/VectorOps.h"
#include "Mathematics/WorldPosition.h"
#include "Picking/ScenePick.h"
#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"
#include "Spline/SplineUtility.h"
#include "SplineECS/SplineService.h"
#include "Types/ColorUtils.h"
#include "Types/FlatMap.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Core/Engine.h"
#include "Input/KeyCodes.h"
#include "SceneView/SceneViewProjection.h"
#include "SceneView/SplineTool/SplineOwnerQuery.h"
#include "SceneView/SplineTool/SplineStrokeCapture.h"
#include "SceneView/TransformTool.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace GameEngine::Editor::SceneTools
{

using Mathematics::Vector3;

namespace
{
UndoRedoService::SnapshotTarget MakeSplinesEditableSnapshotTarget(
    SplineECS::SplineService* splineService,
    const std::vector<std::pair<ECS::EntityHandle, SplineECS::SplineHandle>>& splines,
    ECS::World* world, Editor::EditorChangeNotifications* notifications);

// Same basis as SceneViewTransformTool translate gizmo (constant screen size).
constexpr float kSplineScreenScaleRefAxisLength = 1.5f;
constexpr float kSplineScreenScaleBase            = 0.1875f;
constexpr float kAutoBezierTangentScale         = 1.0f / 6.0f;
constexpr float kBezierHandlePickRadiusScale    = 1.35f;
// The snap reach as a multiple of the knot's pick radius: an end aimed within one knot width of
// another spline's end, an area's outline or a road's band joins it.
constexpr float32 kSplineSnapReachScale = 2.0f;
// A stroke arms its loop close when a sample is farther from its start than this many snap reaches.
constexpr float32 kCloseLoopArmReachScale = 2.0f;
// The smallest pick radius of a knot or a handle, before the screen scale, in world meters.
constexpr float32 kSplineControlPickMinimumSize = 0.15f;

// Constant-screen-size scale for a gizmo `dist` world units from the camera
// (clamped to 1e-4), shared by drawing and picking so the two stay the same size.
float ScreenScaleAtDistance(float dist, bool smartDistanceScalingEnabled)
{
    if (dist < 1e-4f)
        dist = 1e-4f;

    const float linearScale =
        (dist * kSplineScreenScaleBase) / kSplineScreenScaleRefAxisLength;
    if (!smartDistanceScalingEnabled)
        return linearScale;

    return linearScale * std::sqrt(kGizmoSmartDistanceReference / dist);
}

} // namespace

SplineInteractionState::SplineInteractionState(ECS::World& world)
    : m_World(world), m_Generation(world.GetLifecycleResetGeneration())
{
}

void SplineInteractionState::Refresh()
{
    const uint64 generation = m_World.GetLifecycleResetGeneration();
    if (generation != m_Generation)
    {
        m_Generation = generation;
        m_Selection = {};
        m_Hover = {};
        m_SnapPreview = {};
    }
}

SplineSelection& SplineInteractionState::Selection()
{
    Refresh();
    return m_Selection;
}

void SplineInteractionState::ClearSelection()
{
    const SplineSelection& selection = Selection();
    if (!selection.Entity.IsValid() && selection.Controls.empty())
        return;
    m_Selection = {};
    m_Hover = {};
    m_SelectionChanged.Invoke();
}

SplineHover& SplineInteractionState::Hover()
{
    Refresh();
    return m_Hover;
}

SplineSnapPreview& SplineInteractionState::SnapPreview()
{
    Refresh();
    return m_SnapPreview;
}

std::shared_ptr<SplineInteractionState> AcquireSplineInteractionState(ECS::World& world)
{
    static FlatMap<uint64, std::weak_ptr<SplineInteractionState>> states;
    states.EraseIf([](uint64, const std::weak_ptr<SplineInteractionState>& state) { return state.expired(); });
    auto& slot = states.GetOrInsert(world.GetWorldId());
    if (auto state = slot.lock())
        return state;
    auto state = std::make_shared<SplineInteractionState>(world);
    slot = state;
    return state;
}

float ComputeSplineScreenScale(const GizmoRenderContext& context,
                               const GizmoPoint& pos,
                               bool constantScreenSizeEnabled,
                               bool smartDistanceScalingEnabled)
{
    if (!constantScreenSizeEnabled || !context.HasCameraWorldPosition())
        return 1.0f;

    const float dist = context.HasOrthoHeight()
        ? context.GetOrthoHeight() * kOrthoEffectiveDistanceFactor
        : (context.ToDrawFrame(*context.GetCameraWorldPosition()) - pos).Length();
    return ScreenScaleAtDistance(dist, smartDistanceScalingEnabled);
}

Mathematics::Vector3 SplineCirclePlaneNormal(const GizmoRenderContext& context, const GizmoPoint& pos)
{
    if (context.IsEditor2DMode() && context.HasCameraWorldPosition())
    {
        const Vector3 n = context.ToDrawFrame(*context.GetCameraWorldPosition()) - pos;
        const float lenSq = n.LengthSquared();
        if (lenSq > 1e-12f)
            return n * (1.0f / std::sqrt(lenSq));
    }
    return Vector3(0.0f, 1.0f, 0.0f);
}

namespace
{
// A solid marker's half extent as a fraction of the marker's radius.
constexpr float32 kSolidMarkerScale = 0.5f;

GizmoMarkerShape SolidMarkerShape()
{
    return Editor::SplineEditorSettings::Get().GetControlRenderShape() == Editor::SplineControlRenderShape::Sphere
               ? GizmoMarkerShape::Sphere
               : GizmoMarkerShape::Cube;
}

bool DrawsSolidMarkers()
{
    return Editor::SplineEditorSettings::Get().GetControlRenderShape() != Editor::SplineControlRenderShape::Ring;
}
} // namespace

float32 SplineControlMarkerWidth(float32 radius)
{
    return 2.0f * radius * (DrawsSolidMarkers() ? kSolidMarkerScale : 1.0f);
}

void SplineControlBatch::FlushSolids(GizmoRenderContext& context, const Color& color) const
{
    context.DrawMarkers(SolidMarkerShape(), Solids, color);
}

void DrawSplineControlMarker(GizmoRenderContext& context,
                             const GizmoPoint& pos,
                             float32 radius,
                             const Color& color,
                             float32 thickness,
                             bool constantScreen,
                             bool smartDistance,
                             SplineControlBatch* batch)
{
    if (DrawsSolidMarkers())
    {
        const GizmoMarker marker{pos.FromRenderOrigin(), radius * kSolidMarkerScale};
        if (batch)
            batch->Solids.push_back(marker);
        else
            context.DrawMarkers(SolidMarkerShape(), {&marker, 1u}, color);
        return;
    }
    const Vector3 ringNormal = SplineCirclePlaneNormal(context, pos);
    if (batch)
        AppendThickWireCircle(pos, ringNormal, radius, thickness, constantScreen, smartDistance, batch->Lines);
    else
        DrawThickWireCircle(context, pos, ringNormal, radius, color, thickness, constantScreen, smartDistance);
}

namespace
{

constexpr float32 kControlPointPickRadius = 1.5f;  // World-space pick radius for control points

// The hit of `ray` on the horizontal plane at height `planeY`, both in one frame.
bool RaycastHorizontalPlane(const GizmoRay& ray, float32 planeY, Vector3& outHit)
{
    if (std::abs(ray.direction.y) < 1e-6f)
        return false;
    const float32 t = (planeY - ray.origin.y) / ray.direction.y;
    if (t < 0.0f)
        return false;
    outHit = Vector3(ray.origin.x + ray.direction.x * t,
                planeY,
                ray.origin.z + ray.direction.z * t);
    return true;
}

} // anonymous namespace

// ---- SplineGizmo ----

void SplineGizmo::SetFrame(const Mathematics::WorldPosition& frame)
{
    const Vector3 shift = m_Frame - frame;
    for (Vector3& point : m_Points)
        point = point + shift;
    m_Frame = frame;
    m_Marquee.SetAnchor(frame);
}

void SplineGizmo::SetPoints(const std::vector<Vector3>& points, float32 radius)
{
    m_Points = points;
    m_Radius = radius;
}

void SplineGizmo::SetMarquee(bool active,
                             int32 shape,
                             const Mathematics::Vector3& start,
                             const Mathematics::Vector3& current,
                             const std::vector<Mathematics::Vector3>& lasso,
                             const Mathematics::Vector3& planeU,
                             const Mathematics::Vector3& planeV)
{
    m_Marquee.SetActive(active);
    m_Marquee.SetShape(shape);
    m_Marquee.SetRect(start, current, planeU, planeV);
    m_Marquee.SetLasso(lasso);
}

namespace
{
// Compute Catmull-Rom style centered-difference tangent for a polyline point.
// Used as an initial estimate when promoting a raw polyline to Cubic Bezier.
Vector3 CenteredDiffTangent(const std::vector<Vector3>& pts, uint32 i)
{
    const uint32 n = static_cast<uint32>(pts.size());
    if (n < 2) return Vector3(0.0f, 0.0f, 0.0f);
    const Vector3& prev = pts[i > 0 ? i - 1 : 0];
    const Vector3& next = pts[i + 1 < n ? i + 1 : n - 1];
    Vector3 diff = next - prev;
    return diff * 0.5f;
}
} // namespace

void SplineGizmo::Render(GizmoRenderContext& context)
{
    GE_CPU_PROFILE_SCOPE("Gizmo.SplineStroke");
    if (!m_Active)
        return;

    const auto& settings = Editor::SplineEditorSettings::Get();
    const Color splineColor   = ColorUtils::UnpackArgb(settings.GetSplineColor());
    const Color brushColor    = ColorUtils::UnpackArgb(settings.GetBrushStrokeColor());
    const Color knotColor     = ColorUtils::UnpackArgb(settings.GetKnotColor());
    const Color selectedColor = ColorUtils::UnpackArgb(settings.GetKnotSelectedColor());
    const Color handleColor   = ColorUtils::UnpackArgb(settings.GetHandleColor());
    const float32 lineThickness = settings.GetSplineThickness();
    const float32 knotRadius = settings.GetKnotSize();
    const float32 handleRadius = settings.GetHandleSize();
    const float32 handleThickness = settings.GetHandleThickness();
    const float32 knotWireThickness = settings.GetKnotThickness();
    const Editor::SplineCurveType curveType = settings.GetCurveType();
    const bool linear = curveType == Editor::SplineCurveType::Linear;
    const bool bezier = curveType == Editor::SplineCurveType::CubicBezier;
    const bool constantScreen = settings.GetConstantScreenSize();
    const bool smartDist = settings.GetSmartDistanceScaling();
    const bool lineSmart = constantScreen && smartDist;

    // Marquee preview overlay. Drawn independently of the authoring stroke so
    // that it remains visible when the tool is in selection mode with no
    // uncommitted points.
    m_Marquee.Render(context);

    // The stroke's points are 32-bit offsets from the gizmo's frame: they draw from it.
    const GizmoPoint frameOrigin = context.ToDrawFrame(m_Frame);

    // Draw single point if only one exists.
    if (m_Points.size() == 1)
    {
        const GizmoPoint p0 = frameOrigin + m_Points[0];
        const Vector3 up = SplineCirclePlaneNormal(context, p0);
        const float kr =
            knotRadius * ComputeSplineScreenScale(context, p0, constantScreen, smartDist);
        DrawThickWireCircle(context, p0, up, kr, knotColor, knotWireThickness, constantScreen,
                            lineSmart);
        return;
    }

    if (m_Points.size() < 2)
        return;

    const Color& lineColor = m_BrushMode ? brushColor : splineColor;
    constexpr uint32 kSegSubdivisions = 16; // smooth curve segments between control points
    const uint32 n = static_cast<uint32>(m_Points.size());

    // Draw spline curve through control points.
    for (uint32 seg = 0; seg + 1 < n; ++seg)
    {
        if (linear)
        {
            DrawThickLine(context, frameOrigin + m_Points[seg], frameOrigin + m_Points[seg + 1],
                          lineColor, lineThickness, constantScreen, lineSmart);
            continue;
        }

        Vector3 p0, p1, p2, p3;
        if (bezier)
        {
            // Preview-time Bezier: auto-compute tangents from neighbors so the
            // authoring stroke shows a plausible Bezier curve even though the
            // raw click points carry no explicit handles.
            const Vector3& kA = m_Points[seg];
            const Vector3& kB = m_Points[seg + 1];
            const Vector3 tA = CenteredDiffTangent(m_Points, seg) * kAutoBezierTangentScale;
            const Vector3 tB = CenteredDiffTangent(m_Points, seg + 1) * kAutoBezierTangentScale;
            p0 = kA;
            p1 = kA + tA;
            p2 = kB - tB;
            p3 = kB;
        }
        else // CatmullRom
        {
            p0 = m_Points[seg > 0 ? seg - 1 : 0];
            p1 = m_Points[seg];
            p2 = m_Points[seg + 1];
            p3 = m_Points[seg + 2 < n ? seg + 2 : n - 1];
        }

        Vector3 prev = bezier ? p0 : p1;
        for (uint32 s = 1; s <= kSegSubdivisions; ++s)
        {
            float32 t = static_cast<float32>(s) / static_cast<float32>(kSegSubdivisions);
            Vector3 curr = bezier ? Math::CubicBezier(p0, p1, p2, p3, t)
                             : Math::CatmullRom(p0, p1, p2, p3, t);

            DrawThickLine(context, frameOrigin + prev, frameOrigin + curr, lineColor, lineThickness, constantScreen,
                          lineSmart);
            prev = curr;
        }
    }

    // Bezier: visualize auto-computed tangent handles during authoring.
    if (bezier)
    {
        for (uint32 i = 0; i < n; ++i)
        {
            const Vector3 t = CenteredDiffTangent(m_Points, i) * kAutoBezierTangentScale;
            const GizmoPoint kp = frameOrigin + m_Points[i];
            if (i > 0)
            {
                const GizmoPoint hIn = frameOrigin + (m_Points[i] - t);
                DrawThickLine(context, kp, hIn, handleColor, handleThickness, constantScreen, lineSmart);
                const float hrIn =
                    handleRadius * ComputeSplineScreenScale(context, hIn, constantScreen, smartDist);
                DrawSplineControlMarker(context, hIn, hrIn, handleColor, handleThickness, constantScreen,
                                        lineSmart, nullptr);
            }
            if (i + 1 < n)
            {
                const GizmoPoint hOut = frameOrigin + (m_Points[i] + t);
                DrawThickLine(context, kp, hOut, handleColor, handleThickness, constantScreen, lineSmart);
                const float hrOut =
                    handleRadius * ComputeSplineScreenScale(context, hOut, constantScreen, smartDist);
                DrawSplineControlMarker(context, hOut, hrOut, handleColor, handleThickness, constantScreen,
                                        lineSmart, nullptr);
            }
        }
    }

    // Draw control point markers as small wireframe circles (no triangle fill
    // — avoids overflowing the gizmo triangle VB with many control points).
    for (size_t i = 0; i < m_Points.size(); ++i)
    {
        const GizmoPoint pos = frameOrigin + m_Points[i];
        const Color& col = (static_cast<int32>(i) == m_SelectedIndex) ? selectedColor : knotColor;
        const float kr =
            knotRadius * 0.5f * ComputeSplineScreenScale(context, pos, constantScreen, smartDist);
        DrawSplineControlMarker(context, pos, kr, col, knotWireThickness, constantScreen, lineSmart, nullptr);
    }

    // Close-loop preview: when mid-stroke the cursor is within the close-loop
    // tolerance of the stroke start, draw a dashed segment from the last point
    // back to the first and emphasize the start knot with a larger ring so the
    // user sees that releasing here will snap into a closed loop.
    if (m_CloseLoopHint && m_BrushMode && m_Points.size() >= 3)
    {
        const Vector3 first = m_Points.front();
        const Vector3 last  = m_Points.back();
        constexpr uint32 kDashCount = 12;
        for (uint32 i = 0; i < kDashCount; ++i)
        {
            if ((i & 1u) != 0u)
                continue;
            const float32 t0 = static_cast<float32>(i) / static_cast<float32>(kDashCount);
            const float32 t1 = static_cast<float32>(i + 1) / static_cast<float32>(kDashCount);
            const Vector3 a = last + (first - last) * t0;
            const Vector3 b = last + (first - last) * t1;
            DrawThickLine(context, frameOrigin + a, frameOrigin + b, selectedColor, lineThickness * 1.25f,
                          constantScreen, lineSmart);
        }
        const GizmoPoint firstPoint = frameOrigin + first;
        const float ringR =
            knotRadius * 1.1f * ComputeSplineScreenScale(context, firstPoint, constantScreen, smartDist);
        const Vector3 planeN = SplineCirclePlaneNormal(context, firstPoint);
        DrawThickWireCircle(context, firstPoint, planeN, ringR, selectedColor,
                            knotWireThickness * 1.5f, constantScreen, lineSmart);
    }
}

GizmoHitResult SplineGizmo::HitTest(const ScenePointerEvent& event)
{
    // The control points are offsets from the gizmo's frame: the anchor ray moves into it by whole sectors.
    GizmoRay ray = event.AnchorRay;
    ray.origin = ray.origin + (event.Anchor - m_Frame);
    GizmoHitResult result{};
    if (!m_Active || m_Points.empty())
        return result;

    // Test ray against each control point sphere.
    float32 bestDist = std::numeric_limits<float32>::max();
    int32 bestIdx = -1;

    for (size_t i = 0; i < m_Points.size(); ++i)
    {
        Vector3 toPoint = m_Points[i] - Vector3(ray.origin.x, ray.origin.y, ray.origin.z);
        Vector3 dir(ray.direction.x, ray.direction.y, ray.direction.z);
        float32 tProj = Vector3::Dot(toPoint, dir);
        if (tProj < 0.0f) continue;

        Vector3 closest = Vector3(ray.origin.x, ray.origin.y, ray.origin.z) + dir * tProj;
        Vector3 diff = closest - m_Points[i];
        float32 distSq = diff.LengthSquared();

        if (distSq < kControlPointPickRadius * kControlPointPickRadius && tProj < bestDist)
        {
            bestDist = tProj;
            bestIdx = static_cast<int32>(i);
        }
    }

    if (bestIdx >= 0)
    {
        result.hit = true;
        result.info.distance = bestDist;
        result.info.handleId = static_cast<uint32>(bestIdx);
    }

    return result;
}

// ---- SplineTool ----

SplineTool::SplineTool(ECS::World& world)
    : m_State(AcquireSplineInteractionState(world))
{
}

void SplineTool::OnActivated()
{
    m_Gizmo.SetActive(true);
    m_ClickPoints.clear();
    m_RawStrokePoints.clear();
    m_SimplifiedPoints.clear();
    m_IsDrawingBrush = false;
    m_HasStroke = false;
    m_SelectedPointIndex = -1;
}

void SplineTool::OnDeactivated()
{
    m_Gizmo.SetActive(false);
    if (m_TransformTool)
        m_TransformTool->ClearExternalPointTarget();
    CancelStroke();
    m_State->ClearSelection();
}

bool SplineTool::RaycastScene(const GizmoRay& ray, Vector3& outHit, bool mayWait, ECS::EntityHandle* hitEntity)
{
    if (hitEntity)
        *hitEntity = {};

    // The world's y = 0 plane in the tool's frame.
    const float32 groundY = (Mathematics::WorldPosition{} - m_Frame).y;
    auto* world = &m_State->World();
    if (!world)
        return RaycastHorizontalPlane(ray, groundY, outHit);

    // The spline tool's ray is an offset from its frame: its origin widens exactly.
    const Mathematics::WorldRay mathRay{m_Frame + ray.origin, ray.direction};

    const bool snapToMeshes = Editor::SplineEditorSettings::Get().GetSnapToMeshes();

    // No bounds fallback: a box is not a surface. A mesh with no CPU copy, or with its BVH still
    // building, gives no hit, and the ray lands on what is under it.
    Scene::PickOptions options;
    options.IncludeMeshes     = snapToMeshes;
    options.IncludePrimitives = snapToMeshes;
    options.IncludeTerrain    = true;
    // Generator output (paving, a road band) is rebuilt from its spline: the ray passes through
    // it to the ground under it, as the recipes' conform ray does.
    options.IncludeGenerated  = false;

    options.WaitForSceneTlas = mayWait;
    if (snapToMeshes && !mayWait && !m_SceneMeshes.Ready(*world))
        return false;

    const auto pick = Editor::Picking::PickScene(mathRay, *world, options);
    if (pick.Hit)
    {
        // A tool point is a 32-bit offset from the frame: the subtraction rounds the hit point once.
        outHit = pick.Best.Point - m_Frame;
        if (hitEntity)
        {
            const bool canStickToHit =
                (pick.Best.Kind == Scene::PickableKind::Mesh || pick.Best.Kind == Scene::PickableKind::Primitive) &&
                pick.Best.Entity.IsValid();
            *hitEntity = canStickToHit ? pick.Best.Entity : ECS::EntityHandle{};
        }
        return true;
    }

    return RaycastHorizontalPlane(ray, groundY, outHit);
}

bool SplineTool::RaycastEntityMesh(const GizmoRay& ray, ECS::EntityHandle entity, Vector3& outHit)
{
    if (!entity.IsValid())
        return false;

    auto* world = &m_State->World();
    if (!world)
        return false;

    // The spline tool's ray is an offset from its frame: its origin widens exactly.
    const Mathematics::WorldRay mathRay{m_Frame + ray.origin, ray.direction};

    Scene::PickOptions options;
    options.RestrictToEntity = entity;
    options.IncludeBoundsFallback = true;

    const auto pick = Editor::Picking::PickScene(mathRay, *world, options);
    if (!pick.Hit)
        return false;

    outHit = pick.Best.Point - m_Frame;
    return true;
}

bool SplineTool::RaycastEditingPlane(const GizmoRay& ray, Vector3& outHit)
{
    // The world origin in the tool's frame, and the world XY plane's normal.
    Vector3 origin = Mathematics::WorldPosition{} - m_Frame;
    Vector3 normal{0.0f, 0.0f, 1.0f};
    const auto selected = m_SelectionQuery ? m_SelectionQuery() : ECS::EntityHandle{};
    if (const auto* transform = m_State->World().GetComponent<Components::WorldTransform>(selected))
    {
        const auto matrix = transform->ToMatrix4x4(transform->GetPosition() - m_Frame);
        origin = matrix.TransformPoint(Vector3{0.0f, 0.0f, 0.0f});
        const auto axisX = matrix.TransformPoint({1.0f, 0.0f, 0.0f}) - origin;
        const auto axisY = matrix.TransformPoint({0.0f, 1.0f, 0.0f}) - origin;
        normal = Vector3::Cross(axisX, axisY).NormalizeOrZero();
    }
    float distance = 0.0f;
    return Mathematics::IntersectRayPlane(ray, origin, normal, distance, outHit) && distance >= 0.0f;
}

void SplineTool::AdoptFrame(const Mathematics::WorldPosition& anchor)
{
    if (anchor == m_Frame)
        return;
    const Vector3 shift = m_Frame - anchor;
    for (std::vector<Vector3>* points : {&m_RawStrokePoints, &m_SimplifiedPoints, &m_ClickPoints})
    {
        for (Vector3& point : *points)
            point = point + shift;
    }
    m_Frame = anchor;
    m_Gizmo.SetFrame(anchor);
}

Vector3 SplineTool::FromNetworkPoint(const Mathematics::WorldPosition& networkPoint) const
{
    return networkPoint - m_Frame;
}

void SplineTool::OnFrame(std::chrono::steady_clock::time_point /*now*/)
{
    // The moves of a stroke or a drag read the scene's meshes from a tree that this keeps current.
    const bool readsMeshes = (m_IsDrawingBrush || m_EditDragKind != 0) &&
                             Editor::SplineEditorSettings::Get().GetSnapToMeshes();
    if (readsMeshes)
        m_SceneMeshes.RequestNext(m_State->World());
    else
        m_SceneMeshes.Stop();
}

void SplineTool::OnPointerEvent(const ScenePointerEvent& event)
{
    // The tool's points are 32-bit offsets from the event's anchor: the anchor ray meets them.
    AdoptFrame(event.Anchor);
    const GizmoRay eventRay = event.AnchorRay;
    if (event.phase == PointerPhase::Move && m_TransformTool)
    {
        SyncTransformGizmoTarget();
        m_TransformTool->OnPointerEvent(event);
    }

    // Update hover highlight on any mouse move (regardless of button).
    if (event.phase == PointerPhase::Move && m_EditDragKind == 0)
        UpdateHover(event);

    // Only a press, a stroke and a release read the ground.
    if (event.button != PointerButton::Left)
        return;

    const bool stickyEnabled = Editor::SplineEditorSettings::Get().GetStickToMesh();

    Vector3 hitPos;
    bool hit = false;
    ECS::EntityHandle hitEntity;

    if (event.IsEditor2D)
    {
        // In 2D mode, the stroke lies in the selected entity's local XY plane, or in the
        // world XY plane when nothing is selected.
        hit = RaycastEditingPlane(eventRay, hitPos);
    }
    else if (stickyEnabled && m_IsDrawingBrush && m_StickyEntity.IsValid())
    {
        // A stroke that latched onto a mesh raycasts only that mesh, so the stroke stays on
        // the model when the cursor leaves its silhouette. A miss gives no sample and the
        // stroke pauses until the cursor is on the mesh again.
        hit = RaycastEntityMesh(eventRay, m_StickyEntity, hitPos);
        if (hit)
            hitEntity = m_StickyEntity;
    }
    else
    {
        hit = RaycastScene(eventRay, hitPos, /*mayWait=*/event.phase != PointerPhase::Move, &hitEntity);
    }

    // Marquee in progress: pump it directly so a drag-select stays consistent
    // even if the pointer leaves the world geometry mid-drag.
    if (m_MarqueeActive)
    {
        UpdateMarquee(event, hit, hitPos);
        if (event.phase == PointerPhase::Up)
        {
            FinishMarquee();
        }
        return;
    }

    // Edit mode: if a spline entity is selected, allow dragging knots and
    // bezier handles in place. A tool-level drag takes over when pointer-down
    // lands on a pickable handle; otherwise fall through to authoring below.
    if (TryBeginEditDrag(event, hit, hitPos))
        return;

    if (UpdateEditDrag(event, hit, hitPos))
        return;

    // Shift+click: add a single control point (precision mode).
    if (event.shift && event.phase == PointerPhase::Down && hit)
    {
        m_ClickPoints.push_back(hitPos);
        m_HasStroke = true;
        m_Gizmo.SetBrushMode(false);
        m_Gizmo.SetPoints(m_ClickPoints, Editor::SplineEditorSettings::Get().GetDefaultRadius());
        m_SelectedPointIndex = static_cast<int32>(m_ClickPoints.size() - 1);
        m_Gizmo.SetSelectedIndex(m_SelectedPointIndex);
        return;
    }

    // Default mode: click adds points, drag paints a brush stroke.
    // During drag: show the raw high-fidelity stroke for stable visual feedback.
    // On release: simplify with Douglas-Peucker to produce clean control points.
    if (event.phase == PointerPhase::Down && hit)
    {
        m_IsDrawingBrush = true;
        m_DragMoved = false;
        m_StrokeCloseLoopLatched = false;
        m_StrokeCloseLoopArmed = false;
        m_RawStrokePoints.clear();
        m_RawStrokePoints.push_back(hitPos);
        m_HasStroke = true;
        // The rest of the stroke raycasts only the entity the first sample hit. hitEntity names no
        // entity for terrain, the plane and generator output: then the stroke sticks to nothing.
        m_StickyEntity = hitEntity;

        // Show existing points + the new start point.
        auto preview = m_ClickPoints;
        preview.push_back(hitPos);
        m_Gizmo.SetBrushMode(true);
        m_Gizmo.SetPoints(preview);
    }
    else if (event.phase == PointerPhase::Move && m_IsDrawingBrush && hit)
    {
        if (!m_RawStrokePoints.empty())
        {
            if (CaptureSplineStroke(m_RawStrokePoints, hitPos, m_BrushMinDistance))
            {
                m_DragMoved = true;

                // Show existing click points + the full raw stroke (no simplification).
                // This gives stable, smooth visual feedback while painting.
                auto preview = m_ClickPoints;
                preview.insert(preview.end(), m_RawStrokePoints.begin(), m_RawStrokePoints.end());
                m_Gizmo.SetBrushMode(true);
                m_Gizmo.SetPoints(preview);
            }

            // Live close-loop preview within the snap reach of the stroke's start. The latch
            // arms only after a sample was twice the reach away, so the stroke must travel away
            // first. It is sticky: the stroke closes even when the release lands outside it.
            bool willClose = false;
            if (Editor::SplineEditorSettings::Get().GetAutoCloseLoop())
            {
                const Vector3 start = m_RawStrokePoints.front();
                const float32 reach = SplineSnapReach(eventRay, start);
                const float32 armDistance = kCloseLoopArmReachScale * reach;
                const float32 distanceSquared = (hitPos - start).LengthSquared();
                m_StrokeCloseLoopArmed = m_StrokeCloseLoopArmed || distanceSquared > armDistance * armDistance;
                willClose = distanceSquared <= reach * reach && m_StrokeCloseLoopArmed && m_RawStrokePoints.size() >= 3;
                if (willClose)
                    m_StrokeCloseLoopLatched = true;
            }
            m_Gizmo.SetCloseLoopHint(willClose || m_StrokeCloseLoopLatched);
            // Where the stroke's last point lands on a rim or a band when it is released here.
            ShowNetworkSnap(willClose || m_StrokeCloseLoopLatched ? std::nullopt
                                                                  : FindNetworkSnap(hitPos, eventRay, {}));
        }
    }
    else if (event.phase == PointerPhase::Up && m_IsDrawingBrush)
    {
        m_IsDrawingBrush = false;

        // Capture the final pointer position on release: close-loop detection
        // needs it when the user lifts near the stroke start.
        if (hit)
            EndSplineStroke(m_RawStrokePoints, hitPos);

        if (m_DragMoved && m_RawStrokePoints.size() >= 2)
        {
            // Simplify on release, optionally smooth, simplify again, then
            // create the entity. Surface conform snaps the simplified knots in
            // place instead of inserting extra authored points, so the
            // tolerance directly controls final knot count.
            // Pull tolerance / iterations from persisted settings so the menu
            // controls them without any intermediate wiring.
            const auto& s = Editor::SplineEditorSettings::Get();
            const float tolerance = s.GetSimplifyTolerance();
            const int iterations = s.GetSmoothingIterations();
            SimplifyPolyline(m_RawStrokePoints, tolerance, m_SimplifiedPoints);
            if (iterations > 0)
                SmoothPolyline(m_SimplifiedPoints, iterations);
            if (tolerance > 0.0f)
            {
                std::vector<Vector3> finalSimplified;
                SimplifyPolyline(m_SimplifiedPoints, tolerance, finalSimplified);
                m_SimplifiedPoints = std::move(finalSimplified);
            }
            if (s.GetConformToSurface())
                SnapPointsToSurface(m_SimplifiedPoints);
            m_ClickPoints = m_SimplifiedPoints;
            FinalizeSpline(eventRay);
        }
        ShowNetworkSnap(std::nullopt);

        // Clear for the next stroke (next drag = new entity).
        m_Gizmo.SetBrushMode(false);
        m_Gizmo.SetCloseLoopHint(false);
        m_Gizmo.SetPoints({});
        m_ClickPoints.clear();
        m_RawStrokePoints.clear();
        m_StrokeCloseLoopLatched = false;
        m_StrokeCloseLoopArmed = false;
        m_StickyEntity = {};
    }
}

bool SplineTool::OnKeyEvent(const SceneKeyEvent& event)
{
    // Escape cancels the current stroke mid-drag. The Scene View sends the input layer's key codes.
    if (!event.pressed || static_cast<int>(event.keyCode) != Input::kKeyCode_Escape)
        return false;
    CancelStroke();
    return true;
}

void SplineTool::GatherGizmos(GizmoCollector& collector)
{
    SyncTransformGizmoTarget();
    if (m_TransformTool)
        m_TransformTool->GatherGizmos(collector);
    collector.AddGizmo(&m_Gizmo);
}

bool SplineTool::GetActiveControlWorldPosition(ECS::World& boundWorld, Mathematics::WorldPosition& outWorldPosition)
{
    const auto state = AcquireSplineInteractionState(boundWorld);
    const SplineSelection& sel = state->Selection();
    SplineControlSelection active{};
    if (!sel.Controls.empty())
        active = sel.Controls.back();
    else
        active = {sel.Entity, sel.PointIndex, sel.Kind};

    if (!active.Entity.IsValid() || active.PointIndex < 0 || active.Kind == 0)
        return false;

    auto* world = &boundWorld;
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!world || !splineService || !world->IsValid(active.Entity))
        return false;

    const auto* comp = world->GetComponent<Components::SplineComponent>(active.Entity);
    if (!comp || !ECS::Entity(world, active.Entity).IsEnabled<Components::SplineComponent>())
        return false;

    SplineECS::SplineHandle handle(comp->SplineDataIndex, comp->SplineDataGeneration);
    const auto* data = splineService->GetSplineData(handle);
    if (!data || static_cast<uint32>(active.PointIndex) >= static_cast<uint32>(data->Points.size()))
        return false;

    const auto& point = data->Points[static_cast<uint32>(active.PointIndex)];
    Vector3 local = point.Position;
    if (active.Kind == 2)
        local = point.Position + point.TangentIn;
    else if (active.Kind == 3)
        local = point.Position + point.TangentOut;

    if (const auto* xf = world->GetComponent<Components::WorldTransform>(active.Entity))
    {
        // The knot is placed in the sector of the entity, whose origin is the world origin in sector (0,0,0).
        const Mathematics::WorldPosition frame = PointerAnchorOf(xf->GetPosition());
        const Mathematics::Matrix4x4 frameM = xf->ToMatrix4x4(xf->GetPosition() - frame);
        outWorldPosition = frame + frameM.TransformPoint(local);
    }
    else
    {
        outWorldPosition = Mathematics::WorldPosition::FromVector3(local);
    }
    return true;
}

void SplineTool::SyncTransformGizmoTarget()
{
    if (!m_TransformTool)
        return;

    Mathematics::WorldPosition pos;
    if (!GetActiveControlWorldPosition(m_State->World(), pos))
    {
        m_TransformTool->ClearExternalPointTarget();
        return;
    }

    m_TransformTool->SetExternalPointTarget({
        [this](Mathematics::WorldPosition& outWorldPosition) -> bool
        {
            return GetActiveControlWorldPosition(m_State->World(), outWorldPosition);
        },
        [this](const char* editName)
        {
            BeginSelectedControlTransformEdit(editName);
        },
        [this](const Vector3& deltaWorld)
        {
            ApplySelectedControlTransformDelta(deltaWorld);
        },
        [this]()
        {
            CommitSelectedControlTransformEdit();
        }
    });
}

void SplineTool::NotifyEditedSplineControls(ECS::World* world,
                                            Editor::EditorChangeNotifications::ChangeKind kind)
{
    if (!m_ChangeNotifications || !world)
        return;

    std::vector<ECS::EntityHandle> notified;
    for (const auto& dc : m_EditDragControls)
    {
        if (!dc.Entity.IsValid() || !world->IsValid(dc.Entity))
            continue;
        if (std::find(notified.begin(), notified.end(), dc.Entity) != notified.end())
            continue;

        m_ChangeNotifications->NotifyComponentChange<Components::SplineComponent>(world, dc.Entity, kind);
        notified.push_back(dc.Entity);
    }
}

void SplineTool::BeginSelectedControlTransformEdit(const char* editName)
{
    if (m_EditDragKind != 0)
        return;

    auto* world = &m_State->World();
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!world || !splineService)
        return;

    SplineSelection& sel = m_State->Selection();
    if (sel.Controls.empty() && sel.Entity.IsValid() && sel.Kind != 0 && sel.PointIndex >= 0)
        sel.Controls.push_back({sel.Entity, sel.PointIndex, sel.Kind});
    if (sel.Controls.empty())
        return;

    const SplineControlSelection active = sel.Controls.back();
    m_EditDragKind = active.Kind;
    m_EditDragPointIndex = active.PointIndex;
    m_EditDragEntity = active.Entity;
    m_EditDragControls.clear();
    m_EditDragAnchorWorld = Vector3(0.0f, 0.0f, 0.0f);
    m_EditDragAccumulatedWorldDelta = Vector3(0.0f, 0.0f, 0.0f);
    m_EditDragPlaneOrigin = Vector3(0.0f, 0.0f, 0.0f);
    m_EditDragPlaneNormal = Vector3(0.0f, 0.0f, 1.0f);
    m_EditDragPointerOffsetWorld = Vector3(0.0f, 0.0f, 0.0f);
    m_EditDragHasPlane = false;

    std::vector<std::pair<ECS::EntityHandle, SplineECS::SplineHandle>> undoSplines;
    std::vector<ECS::EntityHandle> undoEntities;
    for (const auto& c : sel.Controls)
    {
        if (c.PointIndex < 0 || c.Kind == 0 || !c.Entity.IsValid() || !world->IsValid(c.Entity))
            continue;
        const auto* comp = world->GetComponent<Components::SplineComponent>(c.Entity);
        if (!comp || !ECS::Entity(world, c.Entity).IsEnabled<Components::SplineComponent>())
            continue;

        SplineECS::SplineHandle handle(comp->SplineDataIndex, comp->SplineDataGeneration);
        auto* data = splineService->GetSplineData(handle);
        if (!data || static_cast<uint32>(c.PointIndex) >= static_cast<uint32>(data->Points.size()))
            continue;

        EditDragControl dc{};
        dc.Entity = c.Entity;
        dc.Handle = handle;
        dc.PointIndex = c.PointIndex;
        dc.Kind = c.Kind;
        const auto& point = data->Points[static_cast<uint32>(c.PointIndex)];
        dc.StartPosition = point.Position;
        dc.StartTangentIn = point.TangentIn;
        dc.StartTangentOut = point.TangentOut;

        const auto* xf = world->GetComponent<Components::WorldTransform>(c.Entity);
        dc.HasTransform = xf != nullptr;
        if (xf)
        {
            dc.WorldMatrix = xf->ToMatrix4x4(xf->GetPosition() - m_Frame);
            dc.InverseWorldMatrix = Mathematics::Inverse(dc.WorldMatrix);
        }
        dc.StartWorldPosition = dc.ToWorld(point.Position);
        Vector3 localHandle = point.Position;
        if (c.Kind == 2)
            localHandle = point.Position + point.TangentIn;
        else if (c.Kind == 3)
            localHandle = point.Position + point.TangentOut;
        dc.StartWorldHandle = dc.ToWorld(localHandle);
        if (c.Entity == active.Entity && c.Kind == active.Kind && c.PointIndex == active.PointIndex)
            m_EditDragAnchorWorld = c.Kind == 1 ? dc.StartWorldPosition : dc.StartWorldHandle;

        if (std::find(undoEntities.begin(), undoEntities.end(), c.Entity) == undoEntities.end())
        {
            undoEntities.push_back(c.Entity);
            undoSplines.emplace_back(c.Entity, handle);
        }
        m_EditDragControls.push_back(dc);
    }

    if (m_EditDragControls.empty())
    {
        ClearSelectedControlTransformEdit();
        return;
    }

    m_SplineDragUndo = {};
    if (m_UndoRedo)
    {
        const char* label = (editName && *editName) ? editName : "Transform Spline Control";
        m_SplineDragUndo = m_UndoRedo->BeginInteractiveEdit(
            label,
            MakeSplinesEditableSnapshotTarget(splineService, undoSplines, world, m_ChangeNotifications));
    }
}

void SplineTool::ApplySelectedControlTransformDelta(const Vector3& deltaWorld)
{
    if (m_EditDragKind == 0 || m_EditDragControls.empty())
        return;
    if (m_SplineDragUndo.HasEndedEarly())
    {
        ClearSelectedControlTransformEdit();
        return;
    }

    auto* splineService = SplineECS::SplineService::TryGet();
    if (!splineService)
        return;

    m_EditDragAccumulatedWorldDelta = m_EditDragAccumulatedWorldDelta + deltaWorld;
    const Vector3 delta = m_EditDragAccumulatedWorldDelta;
    std::vector<SplineECS::SplineHandle> rebuilt;
    auto apply = [&]()
    {
        for (const auto& dc : m_EditDragControls)
        {
            auto* data = splineService->GetSplineData(dc.Handle);
            if (!data || dc.PointIndex < 0 ||
                static_cast<uint32>(dc.PointIndex) >= static_cast<uint32>(data->Points.size()))
                continue;

            const uint32 i = static_cast<uint32>(dc.PointIndex);
            if (dc.Kind == 1)
            {
                const Vector3 worldPos = dc.StartWorldPosition + delta;
                const Vector3 localPos = dc.ToLocal(worldPos);
                data->SetPointPosition(i, localPos);
            }
            else
            {
                const Vector3 worldHandle = dc.StartWorldHandle + delta;
                const Vector3 localHandle = dc.ToLocal(worldHandle);
                const Vector3 offset = localHandle - data->Points[i].Position;
                Vector3 tangentIn = data->Points[i].TangentIn;
                Vector3 tangentOut = data->Points[i].TangentOut;
                if (dc.Kind == 2)
                {
                    tangentIn = offset;
                    tangentOut = Vector3(0.0f, 0.0f, 0.0f) - offset;
                }
                else
                {
                    tangentOut = offset;
                    tangentIn = Vector3(0.0f, 0.0f, 0.0f) - offset;
                }
                data->SetPointTangents(i, tangentIn, tangentOut);
            }

            if (std::find(rebuilt.begin(), rebuilt.end(), dc.Handle) == rebuilt.end())
            {
                splineService->RebuildCache(dc.Handle);
                rebuilt.push_back(dc.Handle);
            }
        }
    };

    if (m_SplineDragUndo)
        m_SplineDragUndo.Preview(apply);
    else
    {
        apply();
        auto* world = &m_State->World();
        NotifyEditedSplineControls(world, Editor::EditorChangeNotifications::ChangeKind::Preview);
    }
}

void SplineTool::CommitSelectedControlTransformEdit()
{
    CommitControlEdit();
    ClearSelectedControlTransformEdit();
}

void SplineTool::CommitControlEdit()
{
    if (m_SplineDragUndo)
        m_SplineDragUndo.Commit();
    else if (!m_SplineDragUndo.HasEndedEarly())
        NotifyEditedSplineControls(&m_State->World(), Editor::EditorChangeNotifications::ChangeKind::Commit);
    m_SplineDragUndo = {};
}

void SplineTool::ClearSelectedControlTransformEdit()
{
    m_EditDragKind = 0;
    m_EditDragPointIndex = -1;
    m_EditDragEntity = {};
    m_EditDragControls.clear();
    m_EditDragAccumulatedWorldDelta = Vector3(0.0f, 0.0f, 0.0f);
    m_EditDragPlaneOrigin = Vector3(0.0f, 0.0f, 0.0f);
    m_EditDragPlaneNormal = Vector3(0.0f, 0.0f, 1.0f);
    m_EditDragPointerOffsetWorld = Vector3(0.0f, 0.0f, 0.0f);
    m_EditDragHasPlane = false;
    m_EditDragAwaitingMotion = false;
}

void SplineTool::FinalizeSpline(const GizmoRay& releaseRay)
{
    if (m_UndoRedo)
        m_UndoRedo->CommitPendingEdit();

    const auto& points = m_ClickPoints;
    auto* world = &m_State->World();
    if (points.size() < 2 || !world)
    {
        CancelStroke();
        return;
    }

    // Create an entity with Transform + SplineComponent.
    // Users can add a TerrainModifierVolume or other components via the inspector.
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!splineService)
    {
        CancelStroke();
        return;
    }

    // Map the editor's curve-type setting to the engine's SplineType enum.
    // Note the enums disagree on value order, so this cannot be a static_cast.
    Spline::SplineType engineType = Spline::SplineType::CatmullRom;
    switch (Editor::SplineEditorSettings::Get().GetCurveType())
    {
        case Editor::SplineCurveType::CatmullRom:  engineType = Spline::SplineType::CatmullRom;  break;
        case Editor::SplineCurveType::Linear:      engineType = Spline::SplineType::Linear;      break;
        case Editor::SplineCurveType::CubicBezier: engineType = Spline::SplineType::CubicBezier; break;
    }

    // Auto-connect to an existing spline if the stroke starts or ends near an
    // existing spline endpoint. "AutoConnect" setting gates this behavior so
    // users can turn it off when they want isolated strokes.
    const bool autoConnect = Editor::SplineEditorSettings::Get().GetAutoConnect();

    // Detect closed-loop authoring first: use the latched preview flag so
    // the actual closure matches exactly what the live indicator showed
    // during the stroke — independent of whether the release pointer event
    // happened to land inside the tolerance ring. Trim any tail points that
    // the user dragged through the close-loop zone so the loop is watertight.
    // Takes priority over auto-connect so a nearby existing spline endpoint
    // doesn't hijack the stroke and prevent closing.
    bool closed = false;
    std::vector<Vector3> pointsCopy = points;
    if (m_StrokeCloseLoopLatched && pointsCopy.size() >= 3)
    {
        const Vector3 first = pointsCopy.front();
        const float32 closeLoopReach = SplineSnapReach(releaseRay, first);
        const float32 closeLoopTolSq = closeLoopReach * closeLoopReach;
        int32 trimTo = static_cast<int32>(pointsCopy.size());
        for (int32 i = static_cast<int32>(pointsCopy.size()) - 1; i >= 2; --i)
        {
            const Vector3 diff = pointsCopy[i] - first;
            if (diff.LengthSquared() <= closeLoopTolSq)
                trimTo = i;
            else
                break;
        }
        pointsCopy.resize(static_cast<size_t>(trimTo));
        closed = true;
    }

    if (!closed && autoConnect && TryExtendExistingSpline(points, releaseRay))
    {
        CancelStroke();
        return;
    }
    // A new open spline's last point lands on the rim or the band within the reach.
    if (!closed)
    {
        if (const auto snap = FindNetworkSnap(pointsCopy.back(), releaseRay, {}))
            pointsCopy.back() = FromNetworkPoint(snap->Point);
    }

    const bool undoNewSplineEntity = static_cast<bool>(m_UndoRedo) && world;
    std::vector<uint8_t> worldUndoBefore;
    if (undoNewSplineEntity)
        worldUndoBefore = Editor::StepCapture(*world).WholeWorld();

    auto handle = splineService->CreateSpline(engineType, closed);
    auto* data = splineService->GetSplineData(handle);
    if (!data)
    {
        CancelStroke();
        return;
    }

    // Store points in local space (relative to entity origin at first point).
    // TerrainModifierSystem applies the entity's WorldTransform to bring them
    // back to world space, so moving/rotating/scaling the entity works correctly.
    const Vector3 origin = pointsCopy[0];
    const float32 defaultRadius = Editor::SplineEditorSettings::Get().GetDefaultRadius();
    for (const auto& pt : pointsCopy)
        data->AddPoint(pt - origin, defaultRadius);

    // For Bezier, seed reasonable initial handle offsets from centered-
    // difference neighbors. Without this, every point has zero tangents and
    // the resulting curve degenerates into straight chords.
    if (engineType == Spline::SplineType::CubicBezier)
    {
        const uint32 count = static_cast<uint32>(pointsCopy.size());
        for (uint32 i = 0; i < count; ++i)
        {
            Vector3 t = CenteredDiffTangent(pointsCopy, i) * kAutoBezierTangentScale;
            Vector3 tNeg = t * -1.0f;
            data->SetPointTangents(i, tNeg, t);
        }
    }

    splineService->RebuildCache(handle);

    Components::Transform xf{};
    xf.SetIdentity();
    xf.Position = m_Frame + pointsCopy[0];
    const ECS::EntityHandle entity = Editor::MakeSceneEntity(*world, "Spline", xf);
    if (!entity.IsValid())
    {
        CancelStroke();
        return;
    }

    Components::SplineComponent splineComp{};
    splineComp.SplineDataIndex = handle.Index();
    splineComp.SplineDataGeneration = handle.Generation();
    splineComp.DefaultRadius = defaultRadius;
    world->AddComponentImmediate(entity, splineComp);

    if (undoNewSplineEntity && m_UndoRedo)
    {
        std::vector<uint8_t> worldAfter = Editor::StepCapture(*world).WholeWorld();
        if (worldAfter != worldUndoBefore)
        {
            m_UndoRedo->CommitAlreadyApplied(std::make_unique<GameEngine::Editor::WorldSnapshotCommand>(
                "Create Spline",
                world,
                m_ChangeNotifications,
                std::move(worldUndoBefore),
                std::move(worldAfter)),
                Editor::WorldStructureNotifier(m_ChangeNotifications, world));
        }
    }
    else
        Editor::NotifyWorldStructure(m_ChangeNotifications, world);

    if (m_OnSplineCreated)
        m_OnSplineCreated(entity);

    CancelStroke();
}

void SplineTool::CancelStroke()
{
    m_SplineDragUndo = {};
    ClearSelectedControlTransformEdit();
    m_ClickPoints.clear();
    m_RawStrokePoints.clear();
    m_SimplifiedPoints.clear();
    m_IsDrawingBrush = false;
    m_HasStroke = false;
    m_StrokeCloseLoopLatched = false;
    m_StrokeCloseLoopArmed = false;
    m_StickyEntity = {};
    m_SelectedPointIndex = -1;
    m_Gizmo.SetPoints({});
    m_Gizmo.SetSelectedIndex(-1);
    m_Gizmo.SetCloseLoopHint(false);
    ShowNetworkSnap(std::nullopt);
}

void SplineTool::SimplifyPolyline(const std::vector<Vector3>& input,
                                   float32 tolerance,
                                   std::vector<Vector3>& output)
{
    Spline::SimplifyPolyline(input, tolerance, output);
}

float32 PickScreenScale(const GizmoRay& ray,
                        const Mathematics::Vector3& worldPosition,
                        bool constantScreenSizeEnabled,
                        bool smartDistanceScalingEnabled)
{
    if (!constantScreenSizeEnabled)
        return 1.0f;

    return ScreenScaleAtDistance((ray.origin - worldPosition).Length(), smartDistanceScalingEnabled);
}

float32 SplineKnotPickBase()
{
    return std::max(Editor::SplineEditorSettings::Get().GetKnotSize(), kSplineControlPickMinimumSize);
}

float32 SplineSnapReach(const GizmoRay& ray, const Vector3& worldPosition)
{
    const auto& settings = Editor::SplineEditorSettings::Get();
    return kSplineSnapReachScale * SplineKnotPickBase() *
           PickScreenScale(ray, worldPosition, settings.GetConstantScreenSize(), settings.GetSmartDistanceScaling());
}

std::optional<SplineECS::SplineSnapTarget> SplineTool::FindNetworkSnap(const Vector3& point,
                                                                       const GizmoRay& ray,
                                                                       ECS::EntityHandle exclude) const
{
    SplineECS::SplineNetwork* network = SplineECS::SplineNetwork::TryGet();
    if (!network || !Editor::SplineEditorSettings::Get().GetAutoConnect())
        return std::nullopt;
    // The tool's point is an offset from its frame: it widens exactly for the network's query.
    return network->FindSnapTarget(m_State->World(), m_Frame + point, SplineSnapReach(ray, point), exclude);
}

void SplineTool::ShowNetworkSnap(const std::optional<SplineECS::SplineSnapTarget>& snap)
{
    SplineSnapPreview& preview = m_State->SnapPreview();
    preview = snap ? SplineSnapPreview{snap->Member, snap->Point} : SplineSnapPreview{};
    m_HoverText.clear();
    if (!snap)
        return;
    m_HoverText = "Snap to " + EntityDisplayName(m_State->World(), snap->Member);
}

bool SplineTool::IsDraggingOneEndKnot() const
{
    if (m_EditDragKind != 1 || m_EditDragControls.size() != 1u)
        return false;
    const EditDragControl& control = m_EditDragControls.front();
    const auto* splineService = SplineECS::SplineService::TryGet();
    const auto* data = splineService ? splineService->GetSplineData(control.Handle) : nullptr;
    if (!data || data->Closed || data->Points.size() < 2u)
        return false;
    return control.PointIndex == 0 || control.PointIndex == static_cast<int32>(data->Points.size() - 1u);
}

namespace
{

// Closest-approach point of a ray to a world-space point. Returns the
// squared distance (clamped to positive-t half of the ray).
float32 RayPointDistSq(const GizmoRay& ray, const Vector3& p, float32& outT)
{
    Vector3 ro(ray.origin.x, ray.origin.y, ray.origin.z);
    Vector3 rd(ray.direction.x, ray.direction.y, ray.direction.z);
    Vector3 toP = p - ro;
    float32 t = Vector3::Dot(toP, rd);
    if (t < 0.0f) t = 0.0f;
    Vector3 closest = ro + rd * t;
    Vector3 diff = closest - p;
    outT = t;
    return diff.LengthSquared();
}

struct SplineControlPick
{
    ECS::EntityHandle Entity{};
    SplineECS::SplineHandle Handle{};
    int32 Kind = 0;
    int32 PointIndex = -1;
    float32 DistSq = std::numeric_limits<float32>::max();
    float32 RayT = std::numeric_limits<float32>::max();
};

bool SameControl(const SplineControlSelection& a,
                 ECS::EntityHandle entity,
                 int32 kind,
                 int32 pointIndex)
{
    return a.Entity == entity && a.Kind == kind && a.PointIndex == pointIndex;
}

bool ContainsControl(const std::vector<SplineControlSelection>& controls,
                     ECS::EntityHandle entity,
                     int32 kind,
                     int32 pointIndex)
{
    return std::any_of(controls.begin(), controls.end(), [&](const SplineControlSelection& c) {
        return SameControl(c, entity, kind, pointIndex);
    });
}

// False means "v holds no usable direction" and is the only signal callers
// have to step their fallback ladder, so non-finite input must report false
// rather than be normalized into a NaN the caller then trusts. NaN compares
// false against everything, so a bare `lenSq < eps` test would report success
// on it; an infinite lenSq needs the finite test for the same reason.
bool NormalizeVector(Vector3& v)
{
    const float32 lenSq = v.LengthSquared();
    if (!std::isfinite(lenSq) || lenSq < 1.0e-8f)
        return false;
    v = v * (1.0f / std::sqrt(lenSq));
    return true;
}

void SyncLegacySplineSelection(SplineSelection& sel)
{
    sel.KnotIndices.clear();
    if (sel.Controls.empty())
    {
        sel.Entity = {};
        sel.Kind = 0;
        sel.PointIndex = -1;
        return;
    }

    const auto& active = sel.Controls.back();
    sel.Entity = active.Entity;
    sel.Kind = active.Kind;
    sel.PointIndex = active.PointIndex;
    for (const auto& c : sel.Controls)
    {
        if (c.Entity == sel.Entity && c.Kind == 1)
            sel.KnotIndices.push_back(c.PointIndex);
    }
}

bool FindBestControlOnSpline(ECS::World* world,
                             SplineECS::SplineService* splineService,
                             ECS::EntityHandle entity,
                             const ScenePointerEvent& event,
                             float32 knotBase,
                             float32 handleBase,
                             bool constScreen,
                             bool smartDist,
                             SplineControlPick& best)
{
    // Spline points are 32-bit offsets from the event's anchor: the anchor ray meets them.
    const GizmoRay eventRay = event.AnchorRay;
    if (!world || !splineService || !entity.IsValid() || !world->IsValid(entity))
        return false;

    const auto* comp = world->GetComponent<Components::SplineComponent>(entity);
    if (!comp || !ECS::Entity(world, entity).IsEnabled<Components::SplineComponent>())
        return false;

    SplineECS::SplineHandle handle(comp->SplineDataIndex, comp->SplineDataGeneration);
    const auto* data = splineService->GetSplineData(handle);
    if (!data || !data->IsValid())
        return false;

    const bool bezier = data->Type == Spline::SplineType::CubicBezier;
    const auto* xf = world->GetComponent<Components::WorldTransform>(entity);
    Mathematics::Matrix4x4 worldM;
    if (xf)
        worldM = xf->ToMatrix4x4(xf->GetPosition() - event.Anchor);

    const auto& pts = data->Points;
    const uint32 n = static_cast<uint32>(pts.size());
    bool found = false;
    for (uint32 i = 0; i < n; ++i)
    {
        float32 t = 0.0f;
        const Vector3 worldPt = xf ? worldM.TransformPoint(pts[i].Position) : pts[i].Position;
        const float32 pickR = knotBase * PickScreenScale(eventRay, worldPt, constScreen, smartDist);
        const float32 d = RayPointDistSq(eventRay, worldPt, t);
        if (d < pickR * pickR && t < best.RayT)
        {
            best = {entity, handle, 1, static_cast<int32>(i), d, t};
            found = true;
        }

        if (!bezier)
            continue;

        if (i > 0)
        {
            Vector3 hIn = pts[i].Position + pts[i].TangentIn;
            if (xf) hIn = worldM.TransformPoint(hIn);
            const float32 hPickR =
                handleBase * kBezierHandlePickRadiusScale *
                PickScreenScale(eventRay, hIn, constScreen, smartDist);
            const float32 dh = RayPointDistSq(eventRay, hIn, t);
            if (dh < hPickR * hPickR && t < best.RayT)
            {
                best = {entity, handle, 2, static_cast<int32>(i), dh, t};
                found = true;
            }
        }
        if (i + 1 < n)
        {
            Vector3 hOut = pts[i].Position + pts[i].TangentOut;
            if (xf) hOut = worldM.TransformPoint(hOut);
            const float32 hPickR =
                handleBase * kBezierHandlePickRadiusScale *
                PickScreenScale(eventRay, hOut, constScreen, smartDist);
            const float32 dh = RayPointDistSq(eventRay, hOut, t);
            if (dh < hPickR * hPickR && t < best.RayT)
            {
                best = {entity, handle, 3, static_cast<int32>(i), dh, t};
                found = true;
            }
        }
    }
    return found;
}

std::vector<ECS::EntityHandle> CollectEditableSplineEntities(
    ECS::World* world,
    const std::vector<ECS::EntityHandle>& selectedEntities,
    bool includeAllSplines)
{
    std::vector<ECS::EntityHandle> entities;
    entities.reserve(selectedEntities.size());
    // A spline another feature owns (SplineOwnerQuery) offers its knots only while selected and
    // not hidden, and editing it offers no other spline's.
    bool claimedSelected = false;
    for (const auto& entity : selectedEntities)
    {
        if (!entity.IsValid() || std::find(entities.begin(), entities.end(), entity) != entities.end())
            continue;
        const Editor::SplineOwnerClaim claim =
            world ? Editor::QuerySplineOwner(*world, entity) : Editor::SplineOwnerClaim{};
        if (claim.Claimed && claim.Hidden)
            continue;
        claimedSelected = claimedSelected || claim.Claimed;
        entities.push_back(entity);
    }

    if (!includeAllSplines || !world || claimedSelected)
        return entities;

    world->Query<ECS::Read<Components::SplineComponent>>()
        .Each([&](ECS::EntityHandle entity, const Components::SplineComponent&)
        {
            if (Editor::QuerySplineOwner(*world, entity).Claimed)
                return;
            if (std::find(entities.begin(), entities.end(), entity) == entities.end())
                entities.push_back(entity);
        });

    return entities;
}

// What a multi-spline undo step keeps: the spline service and each spline with its entity.
struct MultiSplineEditTarget
{
    SplineECS::SplineService* Service = nullptr;
    std::vector<std::pair<ECS::EntityHandle, SplineECS::SplineHandle>> Splines;
    ECS::World* World = nullptr;
    Editor::EditorChangeNotifications* Notifications = nullptr;
};

bool CaptureMultiSplineEdit(const MultiSplineEditTarget& target, UndoRedoService::SnapshotTarget::Snapshot& out)
{
    out.clear();
    const uint32_t count = static_cast<uint32_t>(target.Splines.size());
    out.resize(4u);
    std::memcpy(out.data(), &count, 4u);
    for (const auto& entry : target.Splines)
    {
        UndoRedoService::SnapshotTarget::Snapshot one;
        const auto currentHandle = Editor::SplineUndo::ResolveSplineUndoHandle(target.World, entry.first, entry.second);
        const auto* data = target.Service ? target.Service->GetSplineData(currentHandle) : nullptr;
        if (!Editor::SplineUndo::EncodeSplineConfig(data, one))
            return false;
        const uint32_t bytes = static_cast<uint32_t>(one.size());
        const size_t oldSize = out.size();
        out.resize(oldSize + 4u + one.size());
        std::memcpy(out.data() + oldSize, &bytes, 4u);
        std::memcpy(out.data() + oldSize + 4u, one.data(), one.size());
    }
    return true;
}

bool ApplyMultiSplineEdit(const MultiSplineEditTarget& target, const UndoRedoService::SnapshotTarget::Snapshot& snap)
{
    if (snap.size() < 4u)
        return false;
    uint32_t count = 0;
    std::memcpy(&count, snap.data(), 4u);
    if (count != target.Splines.size())
        return false;

    size_t offset = 4u;
    for (uint32_t i = 0; i < count; ++i)
    {
        if (offset + 4u > snap.size())
            return false;
        uint32_t bytes = 0;
        std::memcpy(&bytes, snap.data() + offset, 4u);
        offset += 4u;
        if (offset + bytes > snap.size())
            return false;

        UndoRedoService::SnapshotTarget::Snapshot one(bytes);
        if (bytes > 0u)
            std::memcpy(one.data(), snap.data() + offset, bytes);
        offset += bytes;

        const auto currentHandle =
            Editor::SplineUndo::ResolveSplineUndoHandle(target.World, target.Splines[i].first, target.Splines[i].second);
        if (!Editor::SplineUndo::RestoreSplineConfig(target.Service, currentHandle, one))
            return false;
    }
    return offset == snap.size();
}

void NotifyMultiSplineEdit(const MultiSplineEditTarget& target, Editor::EditorChangeNotifications::ChangeKind kind)
{
    if (!target.Notifications)
        return;
    for (const auto& entry : target.Splines)
        target.Notifications->NotifyComponentChange<Components::SplineComponent>(target.World, entry.first, kind);
}

UndoRedoService::SnapshotTarget MakeMultiSplineEditableSnapshotTarget(
    SplineECS::SplineService* splineService,
    const std::vector<std::pair<ECS::EntityHandle, SplineECS::SplineHandle>>& splines,
    ECS::World* world,
    Editor::EditorChangeNotifications* notifications)
{
    return UndoRedoService::SnapshotTarget(MultiSplineEditTarget{splineService, splines, world, notifications},
                                           &CaptureMultiSplineEdit, &ApplyMultiSplineEdit, &NotifyMultiSplineEdit);
}

// The undo target of an edit over `splines`: one spline takes the single-spline target, more take the multi-spline one.
UndoRedoService::SnapshotTarget MakeSplinesEditableSnapshotTarget(
    SplineECS::SplineService* splineService,
    const std::vector<std::pair<ECS::EntityHandle, SplineECS::SplineHandle>>& splines,
    ECS::World* world, Editor::EditorChangeNotifications* notifications)
{
    if (splines.size() == 1u)
        return Editor::SplineUndo::MakeSplineEditableSnapshotTarget(splineService, splines.front().second, world,
                                                                    splines.front().first, notifications);
    return MakeMultiSplineEditableSnapshotTarget(splineService, splines, world, notifications);
}

} // namespace

bool SplineTool::DeleteSelectedControlPoints()
{
    auto* world = &m_State->World();
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!world || !splineService)
        return false;

    SplineSelection& sel = m_State->Selection();

    // Only knots are erasable: a Bezier handle is a property of the point that
    // carries it, not a control that can be removed on its own.
    std::vector<SplineControlSelection> knots;
    for (const auto& control : sel.Controls)
    {
        if (control.Kind == 1 && control.PointIndex >= 0 && control.Entity.IsValid())
            knots.push_back(control);
    }
    if (knots.empty() && sel.Entity.IsValid() && sel.Kind == 1 && sel.PointIndex >= 0)
        knots.push_back({sel.Entity, sel.PointIndex, 1});

    if (knots.empty())
        return false;

    struct RemovalTarget
    {
        ECS::EntityHandle Entity{};
        SplineECS::SplineHandle Handle{};
        // Descending, so each erase leaves the not-yet-erased indices valid.
        std::vector<uint32> Indices;
        uint32 LowestIndex = 0;
    };

    std::vector<RemovalTarget> targets;
    for (const auto& knot : knots)
    {
        if (!world->IsValid(knot.Entity))
            continue;

        auto it = std::find_if(targets.begin(), targets.end(),
                               [&](const RemovalTarget& t) { return t.Entity == knot.Entity; });
        if (it == targets.end())
        {
            const auto* comp = world->GetComponent<Components::SplineComponent>(knot.Entity);
            if (!comp)
                continue;

            RemovalTarget target;
            target.Entity = knot.Entity;
            target.Handle = SplineECS::SplineHandle(comp->SplineDataIndex, comp->SplineDataGeneration);
            if (!splineService->GetSplineData(target.Handle))
                continue;

            targets.push_back(std::move(target));
            it = targets.end() - 1;
        }
        it->Indices.push_back(static_cast<uint32>(knot.PointIndex));
    }

    std::vector<RemovalTarget> removable;
    for (RemovalTarget& target : targets)
    {
        const auto* data = splineService->GetSplineData(target.Handle);
        if (!data)
            continue;
        const size_t pointCount = data->Points.size();

        std::sort(target.Indices.begin(), target.Indices.end(), std::greater<uint32>());
        target.Indices.erase(std::unique(target.Indices.begin(), target.Indices.end()),
                             target.Indices.end());
        target.Indices.erase(std::remove_if(target.Indices.begin(), target.Indices.end(),
                                            [pointCount](uint32 index) { return index >= pointCount; }),
                             target.Indices.end());
        if (target.Indices.empty())
            continue;

        // All-or-nothing per spline: erasing only the knots that fit under the
        // floor would leave the author guessing which ones survived.
        if (pointCount < Spline::SplineData::kMinPointCount + target.Indices.size())
        {
            Logger::Log::Info(
                "SplineTool: refused to delete {} of {} spline points - a spline keeps at least {}.",
                target.Indices.size(), pointCount, Spline::SplineData::kMinPointCount);
            continue;
        }

        target.LowestIndex = target.Indices.back();
        removable.push_back(std::move(target));
    }

    // A knot was selected, so Delete belongs to the spline either way: refusing
    // the removal must not fall through to deleting the whole entity.
    if (removable.empty())
        return true;

    const ECS::EntityHandle activeEntity =
        sel.Controls.empty() ? sel.Entity : sel.Controls.back().Entity;

    std::vector<std::pair<ECS::EntityHandle, SplineECS::SplineHandle>> undoSplines;
    undoSplines.reserve(removable.size());
    for (const auto& target : removable)
        undoSplines.emplace_back(target.Entity, target.Handle);

    const std::string editName =
        (removable.size() == 1u && removable.front().Indices.size() == 1u)
            ? std::string("Delete Spline Point")
            : std::string("Delete Spline Points");

    // The removal and what the recipes on these splines re-address because of
    // it undo as one step.
    if (m_UndoRedo)
        m_UndoRedo->BeginCompound(editName);

    UndoRedoService::InteractiveEdit edit;
    if (m_UndoRedo)
    {
        edit = m_UndoRedo->BeginInteractiveEdit(
            editName,
            MakeSplinesEditableSnapshotTarget(splineService, undoSplines, world, m_ChangeNotifications));
    }

    ECS::EntityHandle survivorEntity{};
    uint32 survivorIndex = 0;
    std::vector<std::pair<ECS::EntityHandle, Editor::SplinePointRenumbering>> renumberings;
    renumberings.reserve(removable.size());

    for (const RemovalTarget& target : removable)
    {
        auto* data = splineService->GetSplineData(target.Handle);
        if (!data)
            continue;

        const uint32 countBefore = static_cast<uint32>(data->Points.size());
        for (uint32 index : target.Indices)
            (void)data->RemovePoint(index);
        splineService->RebuildCache(target.Handle);
        renumberings.emplace_back(target.Entity,
                                  Editor::SplinePointRenumbering::Removed(
                                      countBefore, target.Indices, data->IsEffectivelyClosed()));

        if (!survivorEntity.IsValid() || target.Entity == activeEntity)
        {
            survivorEntity = target.Entity;
            const uint32 remaining = static_cast<uint32>(data->Points.size());
            survivorIndex = (remaining == 0u) ? 0u : std::min(target.LowestIndex, remaining - 1u);
        }
    }

    if (edit)
    {
        edit.Commit();
    }
    else if (m_ChangeNotifications)
    {
        for (const RemovalTarget& target : removable)
        {
            m_ChangeNotifications->NotifyComponentChange<Components::SplineComponent>(
                world, target.Entity, Editor::EditorChangeNotifications::ChangeKind::Commit);
        }
    }
    for (const auto& [entity, renumbering] : renumberings)
        Editor::SplinePointEdited().Invoke({world, entity, m_UndoRedo, m_ChangeNotifications, &renumbering});
    if (m_UndoRedo)
        m_UndoRedo->EndCompound();

    // Land on the point that took the erased one's place — or the new last
    // point when the tail went — so repeated Delete walks the spline instead of
    // dropping the author out of point editing.
    sel.Controls.clear();
    if (survivorEntity.IsValid() && world->IsValid(survivorEntity))
        sel.Controls.push_back({survivorEntity, static_cast<int32>(survivorIndex), 1});
    SyncLegacySplineSelection(sel);

    // The Spline section states the number of points, so it is built again.
    if (m_ChangeNotifications)
    {
        for (const RemovalTarget& target : removable)
            m_ChangeNotifications->NotifyComponentChange<Components::SplineComponent>(
                world, target.Entity, Editor::EditorChangeNotifications::ChangeKind::InspectorRebuild);
    }

    SyncTransformGizmoTarget();
    return true;
}

void SplineTool::UpdateHover(const ScenePointerEvent& event)
{
    auto& hover = m_State->Hover();
    hover.Kind = 0;
    hover.PointIndex = -1;
    hover.Entity = {};

    auto* world = &m_State->World();
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!world || !splineService)
        return;

    std::vector<ECS::EntityHandle> selectedEntities;
    if (m_SelectionListQuery)
        selectedEntities = m_SelectionListQuery();
    else if (m_SelectionQuery)
        selectedEntities.push_back(m_SelectionQuery());

    const auto& settings = Editor::SplineEditorSettings::Get();
    selectedEntities = CollectEditableSplineEntities(world, selectedEntities, settings.GetShowAllControls());
    if (selectedEntities.empty())
        return;

    const float32 knotBase   = SplineKnotPickBase();
    const float32 handleBase = std::max(settings.GetHandleSize(), kSplineControlPickMinimumSize);
    const bool constScreen = settings.GetConstantScreenSize();
    const bool smartDist = settings.GetSmartDistanceScaling();

    SplineControlPick best;
    for (const auto& entity : selectedEntities)
        FindBestControlOnSpline(world, splineService, entity, event, knotBase, handleBase,
                                constScreen, smartDist, best);

    if (best.PointIndex >= 0)
    {
        hover.Entity = best.Entity;
        hover.PointIndex = best.PointIndex;
        hover.Kind = best.Kind;
    }
}

bool SplineTool::TryBeginEditDrag(const ScenePointerEvent& event,
                                  bool hit,
                                  const Vector3& hitPos)
{
    // Spline points are 32-bit offsets from the event's anchor: the anchor ray meets them.
    const GizmoRay eventRay = event.AnchorRay;
    (void)hit;
    (void)hitPos;
    if (event.phase != PointerPhase::Down || event.button != PointerButton::Left)
        return false;
    if (m_EditDragKind != 0)
        return false;

    auto* world = &m_State->World();
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!world || !splineService)
        return false;

    std::vector<ECS::EntityHandle> selectedEntities;
    if (m_SelectionListQuery)
        selectedEntities = m_SelectionListQuery();
    else if (m_SelectionQuery)
        selectedEntities.push_back(m_SelectionQuery());

    const auto& settings = Editor::SplineEditorSettings::Get();
    selectedEntities = CollectEditableSplineEntities(world, selectedEntities, settings.GetShowAllControls());
    if (selectedEntities.empty())
    {
        Logger::Log::Trace("SplineTool::EditDrag: no selected entity");
        return false;
    }

    const float32 knotBase   = SplineKnotPickBase();
    const float32 handleBase = std::max(settings.GetHandleSize(), kSplineControlPickMinimumSize);
    const bool constScreen = settings.GetConstantScreenSize();
    const bool smartDist = settings.GetSmartDistanceScaling();

    SplineControlPick best;
    for (const auto& entity : selectedEntities)
        FindBestControlOnSpline(world, splineService, entity, event, knotBase, handleBase,
                                constScreen, smartDist, best);

    if (best.PointIndex < 0)
    {
        Logger::Log::Trace("SplineTool::EditDrag: no knot hit (n={}, bestDist={})",
                           0, best.DistSq);
        SplineSelection& s = m_State->Selection();
        s.Kind = 0;
        s.PointIndex = -1;
        s.KnotIndices.clear();
        s.Controls.clear();
        m_State->SelectionChanged().Invoke();
        return false;
    }

    const bool additive = event.shift || event.ctrl;

    // Record selection so the scene gizmo can highlight the picked knot or
    // handle. Drag continues regardless — selection and drag coexist.
    SplineSelection& sel = m_State->Selection();
    const bool alreadySelected =
        ContainsControl(sel.Controls, best.Entity, best.Kind, best.PointIndex);
    {
        if (additive)
        {
            if (event.ctrl && !event.shift)
            {
                sel.Controls.erase(
                    std::remove_if(sel.Controls.begin(), sel.Controls.end(), [&](const SplineControlSelection& c) {
                        return SameControl(c, best.Entity, best.Kind, best.PointIndex);
                    }),
                    sel.Controls.end());
                SyncLegacySplineSelection(sel);
                m_State->SelectionChanged().Invoke();
                return true;
            }

            if (event.shift && !event.ctrl && alreadySelected)
            {
                sel.Controls.erase(
                    std::remove_if(sel.Controls.begin(), sel.Controls.end(), [&](const SplineControlSelection& c) {
                        return SameControl(c, best.Entity, best.Kind, best.PointIndex);
                    }),
                    sel.Controls.end());
                SyncLegacySplineSelection(sel);
                m_State->SelectionChanged().Invoke();
                return true;
            }

            if (!alreadySelected)
                sel.Controls.push_back({best.Entity, best.PointIndex, best.Kind});
        }
        else if (!alreadySelected || sel.Controls.size() <= 1u)
        {
            sel.Controls = {{best.Entity, best.PointIndex, best.Kind}};
        }

        if (sel.Controls.empty())
            sel.Controls.push_back({best.Entity, best.PointIndex, best.Kind});

        auto activeIt = std::find_if(sel.Controls.begin(), sel.Controls.end(), [&](const SplineControlSelection& c) {
            return SameControl(c, best.Entity, best.Kind, best.PointIndex);
        });
        if (activeIt != sel.Controls.end())
            std::rotate(activeIt, activeIt + 1, sel.Controls.end());
        SyncLegacySplineSelection(sel);
        m_State->SelectionChanged().Invoke();
    }

    m_EditDragKind = best.Kind;
    m_EditDragPointIndex = best.PointIndex;
    m_EditDragEntity = best.Entity;
    m_SelectedPointIndex = best.PointIndex;
    m_EditDragControls.clear();
    m_EditDragAnchorWorld = Vector3(0.0f, 0.0f, 0.0f);
    m_EditDragAccumulatedWorldDelta = Vector3(0.0f, 0.0f, 0.0f);
    m_EditDragPlaneOrigin = Vector3(0.0f, 0.0f, 0.0f);
    m_EditDragPlaneNormal = Vector3(0.0f, 0.0f, 1.0f);
    m_EditDragPointerOffsetWorld = Vector3(0.0f, 0.0f, 0.0f);
    m_EditDragStartViewX = event.viewX;
    m_EditDragStartViewY = event.viewY;
    m_EditDragHasPlane = false;
    m_EditDragAwaitingMotion = true;

    std::vector<std::pair<ECS::EntityHandle, SplineECS::SplineHandle>> undoSplines;
    std::vector<ECS::EntityHandle> undoEntities;
    for (const auto& c : sel.Controls)
    {
        if (c.PointIndex < 0 || c.Kind == 0 || !c.Entity.IsValid() || !world->IsValid(c.Entity))
            continue;
        const auto* comp = world->GetComponent<Components::SplineComponent>(c.Entity);
        if (!comp || !ECS::Entity(world, c.Entity).IsEnabled<Components::SplineComponent>())
            continue;

        SplineECS::SplineHandle handle(comp->SplineDataIndex, comp->SplineDataGeneration);
        auto* data = splineService->GetSplineData(handle);
        if (!data || static_cast<uint32>(c.PointIndex) >= static_cast<uint32>(data->Points.size()))
            continue;

        EditDragControl dc{};
        dc.Entity = c.Entity;
        dc.Handle = handle;
        dc.PointIndex = c.PointIndex;
        dc.Kind = c.Kind;
        const auto& point = data->Points[static_cast<uint32>(c.PointIndex)];
        dc.StartPosition = point.Position;
        dc.StartTangentIn = point.TangentIn;
        dc.StartTangentOut = point.TangentOut;

        const auto* xf = world->GetComponent<Components::WorldTransform>(c.Entity);
        dc.HasTransform = xf != nullptr;
        if (xf)
        {
            dc.WorldMatrix = xf->ToMatrix4x4(xf->GetPosition() - m_Frame);
            dc.InverseWorldMatrix = Mathematics::Inverse(dc.WorldMatrix);
        }
        dc.StartWorldPosition = dc.ToWorld(point.Position);
        Vector3 localHandle = point.Position;
        if (c.Kind == 2)
            localHandle = point.Position + point.TangentIn;
        else if (c.Kind == 3)
            localHandle = point.Position + point.TangentOut;
        dc.StartWorldHandle = dc.ToWorld(localHandle);
        if (SameControl(c, best.Entity, best.Kind, best.PointIndex))
            m_EditDragAnchorWorld = c.Kind == 1 ? dc.StartWorldPosition : dc.StartWorldHandle;

        if (std::find(undoEntities.begin(), undoEntities.end(), c.Entity) == undoEntities.end())
        {
            undoEntities.push_back(c.Entity);
            undoSplines.emplace_back(c.Entity, handle);
        }
        m_EditDragControls.push_back(dc);
    }

    if (m_EditDragControls.empty())
    {
        m_EditDragKind = 0;
        m_EditDragPointIndex = -1;
        m_EditDragEntity = {};
        m_EditDragAwaitingMotion = false;
        m_EditDragHasPlane = false;
        return false;
    }

    m_EditDragPlaneOrigin = m_EditDragAnchorWorld;
    m_EditDragPlaneNormal = event.CameraForward;
    if (!NormalizeVector(m_EditDragPlaneNormal))
    {
        m_EditDragPlaneNormal = Vector3(eventRay.direction.x, eventRay.direction.y, eventRay.direction.z);
        if (!NormalizeVector(m_EditDragPlaneNormal))
            m_EditDragPlaneNormal = Vector3(0.0f, 0.0f, 1.0f);
    }
    {
        float32 rayT = 0.0f;
        Vector3 planeHit;
        if (Mathematics::IntersectRayPlane(eventRay, m_EditDragPlaneOrigin, m_EditDragPlaneNormal, rayT, planeHit) &&
            rayT >= 0.0f)
        {
            m_EditDragPointerOffsetWorld = m_EditDragAnchorWorld - planeHit;
            m_EditDragHasPlane = true;
        }
    }

    m_SplineDragUndo = {};
    if (m_UndoRedo)
    {
        m_SplineDragUndo = m_UndoRedo->BeginInteractiveEdit(
            "Edit Spline",
            MakeSplinesEditableSnapshotTarget(splineService, undoSplines, world, m_ChangeNotifications));
    }
    return true;
}

bool SplineTool::UpdateEditDrag(const ScenePointerEvent& event,
                                bool hit,
                                const Vector3& hitPos)
{
    // Spline points are 32-bit offsets from the event's anchor: the anchor ray meets them.
    const GizmoRay eventRay = event.AnchorRay;
    if (m_EditDragKind == 0)
        return false;

    auto* world = &m_State->World();
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!world || !splineService || m_EditDragControls.empty() || m_SplineDragUndo.HasEndedEarly())
    {
        ShowNetworkSnap(std::nullopt);
        m_SplineDragUndo = {};
        ClearSelectedControlTransformEdit();
        return false;
    }

    if (event.phase == PointerPhase::Move)
    {
        Vector3 currentAnchor = m_EditDragAnchorWorld;

        if (m_EditDragHasPlane)
        {
            float32 rayT = 0.0f;
            Vector3 planeHit;
            if (!Mathematics::IntersectRayPlane(eventRay, m_EditDragPlaneOrigin, m_EditDragPlaneNormal, rayT, planeHit) ||
                rayT < 0.0f)
            {
                return true;
            }
            currentAnchor = planeHit + m_EditDragPointerOffsetWorld;
        }
        else if (m_EditDragKind == 1) // knot
        {
            if (!hit)
                return true;
            currentAnchor = hitPos;
        }
        else
        {
            // Intersect ray with the horizontal plane through the active
            // handle's knot, then translate every selected handle endpoint by
            // the same world delta.
            auto activeIt = std::find_if(m_EditDragControls.begin(), m_EditDragControls.end(),
                [&](const EditDragControl& c) {
                    return c.Entity == m_EditDragEntity && c.Kind == m_EditDragKind &&
                           c.PointIndex == m_EditDragPointIndex;
                });
            if (activeIt == m_EditDragControls.end())
                return true;

            if (std::abs(eventRay.direction.y) > 1e-6f)
            {
                const float32 t = (activeIt->StartWorldPosition.y - eventRay.origin.y) /
                                  eventRay.direction.y;
                if (t >= 0.0f)
                {
                    currentAnchor = Vector3(eventRay.origin.x + eventRay.direction.x * t,
                                       activeIt->StartWorldPosition.y,
                                       eventRay.origin.z + eventRay.direction.z * t);
                }
                else
                    return true;
            }
            else
                return true;
        }

        if (m_EditDragAwaitingMotion)
        {
            constexpr float32 kStartDragThresholdPx = 3.0f;
            const float32 dx = event.viewX - m_EditDragStartViewX;
            const float32 dy = event.viewY - m_EditDragStartViewY;
            if (dx * dx + dy * dy < kStartDragThresholdPx * kStartDragThresholdPx)
                return true;

            m_EditDragAwaitingMotion = false;
        }

        Vector3 deltaWorld = currentAnchor - m_EditDragAnchorWorld;
        if (IsDraggingOneEndKnot())
        {
            const EditDragControl& end = m_EditDragControls.front();
            const auto snap = FindNetworkSnap(end.StartWorldPosition + deltaWorld, eventRay, end.Entity);
            if (snap)
                deltaWorld = FromNetworkPoint(snap->Point) - end.StartWorldPosition;
            ShowNetworkSnap(snap);
        }
        std::vector<SplineECS::SplineHandle> rebuilt;
        for (const auto& dc : m_EditDragControls)
        {
            auto* data = splineService->GetSplineData(dc.Handle);
            if (!data || dc.PointIndex < 0 ||
                static_cast<uint32>(dc.PointIndex) >= static_cast<uint32>(data->Points.size()))
            {
                continue;
            }

            const uint32 i = static_cast<uint32>(dc.PointIndex);
            if (dc.Kind == 1)
            {
                const Vector3 worldPos = dc.StartWorldPosition + deltaWorld;
                const Vector3 localPos = dc.ToLocal(worldPos);
                data->SetPointPosition(i, localPos);
            }
            else
            {
                const Vector3 worldHandle = dc.StartWorldHandle + deltaWorld;
                const Vector3 localHandle = dc.ToLocal(worldHandle);
                const Vector3 offset = localHandle - data->Points[i].Position;
                Vector3 tangentIn = data->Points[i].TangentIn;
                Vector3 tangentOut = data->Points[i].TangentOut;
                if (dc.Kind == 2)
                {
                    tangentIn = offset;
                    tangentOut = Vector3(0.0f, 0.0f, 0.0f) - offset;
                }
                else
                {
                    tangentOut = offset;
                    tangentIn = Vector3(0.0f, 0.0f, 0.0f) - offset;
                }
                data->SetPointTangents(i, tangentIn, tangentOut);
            }

            if (std::find(rebuilt.begin(), rebuilt.end(), dc.Handle) == rebuilt.end())
            {
                splineService->RebuildCache(dc.Handle);
                rebuilt.push_back(dc.Handle);
            }
        }
        if (m_SplineDragUndo)
            m_SplineDragUndo.Preview([splineService, rebuilt]() {
                for (const auto& h : rebuilt)
                    splineService->RebuildCache(h);
            });
        else
        {
            NotifyEditedSplineControls(world, Editor::EditorChangeNotifications::ChangeKind::Preview);
        }
        return true;
    }

    if (event.phase == PointerPhase::Up)
    {
        // Close-loop-on-drag: releasing an endpoint knot near the opposite
        // endpoint of an open spline converts it into a closed loop. Mirrors
        // the stroke-time detection in FinalizeSpline so dragging matches the
        // authoring behavior the user already expects.
        // Closing the loop removes the dragged endpoint, which renumbers the
        // points after it for every recipe addressed by point.
        std::optional<Editor::SplinePointRenumbering> closedLoop;
        ECS::EntityHandle closedLoopEntity{};
        if (m_EditDragKind == 1 && m_EditDragControls.size() == 1u)
        {
            const auto& dc = m_EditDragControls.front();
            auto* data = splineService->GetSplineData(dc.Handle);
            if (data && !data->Closed && data->Points.size() >= 3)
            {
                const uint32 dragged = static_cast<uint32>(dc.PointIndex);
                const uint32 last = static_cast<uint32>(data->Points.size() - 1);
                const bool isEndpoint = (dragged == 0 || dragged == last);
                if (isEndpoint && Editor::SplineEditorSettings::Get().GetAutoCloseLoop())
                {
                    const uint32 other = (dragged == 0) ? last : 0;
                    const Vector3 otherWorld = dc.ToWorld(data->Points[other].Position);
                    const float32 reach = SplineSnapReach(eventRay, otherWorld);
                    if ((dc.ToWorld(data->Points[dragged].Position) - otherWorld).LengthSquared() <= reach * reach)
                    {
                        const uint32 countBefore = static_cast<uint32>(data->Points.size());
                        data->RemovePoint(dragged);
                        data->Closed = true;
                        data->MarkDirty();
                        splineService->RebuildCache(dc.Handle);
                        const uint32 removed[1] = {dragged};
                        closedLoop = Editor::SplinePointRenumbering::Removed(
                            countBefore, removed, data->IsEffectivelyClosed());
                        closedLoopEntity = dc.Entity;
                    }
                }
            }
        }

        ShowNetworkSnap(std::nullopt);
        if (closedLoop && m_UndoRedo)
            m_UndoRedo->BeginCompound("Close Spline Loop");
        CommitControlEdit();
        if (closedLoop)
        {
            Editor::SplinePointEdited().Invoke(
                {world, closedLoopEntity, m_UndoRedo, m_ChangeNotifications, &*closedLoop});
            if (m_UndoRedo)
                m_UndoRedo->EndCompound();
            // The Spline section states the number of points, so it is built again.
            if (m_ChangeNotifications)
                m_ChangeNotifications->NotifyComponentChange<Components::SplineComponent>(
                    world, closedLoopEntity, Editor::EditorChangeNotifications::ChangeKind::InspectorRebuild);
        }

        ClearSelectedControlTransformEdit();
        return true;
    }

    return true;
}

bool SplineTool::TryExtendExistingSpline(std::vector<Vector3> stroke, const GizmoRay& ray)
{
    if (stroke.size() < 2)
        return false;

    auto* world = &m_State->World();
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!world || !splineService)
        return false;

    const Vector3 strokeStart = stroke.front();
    const Vector3 strokeEnd   = stroke.back();
    const float32 reachStart = SplineSnapReach(ray, strokeStart);
    const float32 reachEnd = SplineSnapReach(ray, strokeEnd);

    struct Match
    {
        ECS::EntityHandle entity{};
        SplineECS::SplineHandle handle;
        Mathematics::Matrix4x4 worldMatrix{};
        Mathematics::Matrix4x4 inverseWorldMatrix{};
        bool hasTransform = false;
        // Which endpoint of the target spline matched:
        // 0 = target start (stroke prepends), 1 = target end (stroke appends).
        int targetSide = 0;
        // Which endpoint of the stroke matched the target:
        // 0 = stroke start, 1 = stroke end.
        int strokeSide = 0;
        float32 distSq = std::numeric_limits<float32>::max();
    };
    Match best;

    world->Query<ECS::Read<Components::SplineComponent>>()
        .Each([&](ECS::EntityHandle e, const Components::SplineComponent& comp)
        {
            SplineECS::SplineHandle h(comp.SplineDataIndex, comp.SplineDataGeneration);
            const auto* data = splineService->GetSplineData(h);
            if (!data || !data->IsValid() || data->Closed)
                return;
            Mathematics::Matrix4x4 worldM;
            Mathematics::Matrix4x4 inverseWorldM;
            bool hasTransform = false;
            if (const auto* xf = world->GetComponent<Components::WorldTransform>(e))
            {
                worldM = xf->ToMatrix4x4(xf->GetPosition() - m_Frame);
                inverseWorldM = Mathematics::Inverse(worldM);
                hasTransform = true;
            }

            const Vector3 targetStart = hasTransform
                ? worldM.TransformPoint(data->Points.front().Position)
                : data->Points.front().Position;
            const Vector3 targetEnd = hasTransform
                ? worldM.TransformPoint(data->Points.back().Position)
                : data->Points.back().Position;

            auto check = [&](int targetSide, const Vector3& targetPos)
            {
                auto considered = [&](int strokeSide, const Vector3& sp)
                {
                    Vector3 d = sp - targetPos;
                    float32 dsq = d.LengthSquared();
                    const float32 reach = strokeSide == 0 ? reachStart : reachEnd;
                    if (dsq <= reach * reach && dsq < best.distSq)
                    {
                        best.entity = e;
                        best.handle = h;
                        best.worldMatrix = worldM;
                        best.inverseWorldMatrix = inverseWorldM;
                        best.hasTransform = hasTransform;
                        best.targetSide = targetSide;
                        best.strokeSide = strokeSide;
                        best.distSq = dsq;
                    }
                };
                considered(0, strokeStart);
                considered(1, strokeEnd);
            };
            check(0, targetStart);
            check(1, targetEnd);
        });

    if (!best.entity.IsValid())
        return false;

    if (!splineService->GetSplineData(best.handle))
        return false;

    // A stroke that extends a spline at its start places its end: that end snaps to a rim or
    // a band as a new spline's last point does.
    if (best.strokeSide == 0)
    {
        if (const auto snap = FindNetworkSnap(stroke.back(), ray, best.entity))
            stroke.back() = FromNetworkPoint(snap->Point);
    }

    // Assemble the ordered list of points to append. If the matching stroke
    // side is the END, we reverse the stroke so the appended sequence starts
    // at the target endpoint. Skip the first element of the sequence since
    // it duplicates the target endpoint itself.
    std::vector<Vector3> toAppend;
    toAppend.reserve(stroke.size());
    if (best.strokeSide == 0)
        toAppend.assign(stroke.begin(), stroke.end());
    else
        toAppend.assign(stroke.rbegin(), stroke.rend());

    // Extending an EXISTING spline uses that spline's own DefaultRadius — the value
    // the spline inspector's "Default Radius" field edits — so a per-spline width
    // survives a later stroke. The editor-wide setting seeds only a NEW spline.
    const auto* targetSpline = world->GetComponent<Components::SplineComponent>(best.entity);
    const float32 defaultRadius = targetSpline
                                      ? targetSpline->DefaultRadius
                                      : Editor::SplineEditorSettings::Get().GetDefaultRadius();

    // Extending at the start inserts the new points before every existing one,
    // which renumbers them for every recipe addressed by point; appending at
    // the end renumbers nothing.
    const auto* extended = splineService->GetSplineData(best.handle);
    const uint32 countBefore = extended ? static_cast<uint32>(extended->Points.size()) : 0u;
    const uint32 prepended = best.targetSide == 1 || toAppend.size() < 2u
                                 ? 0u
                                 : static_cast<uint32>(toAppend.size() - 1u);
    if (prepended > 0u && m_UndoRedo)
        m_UndoRedo->BeginCompound("Extend Spline");

    Editor::SplineUndo::CommitSplineDataOneShot(
        splineService,
        best.handle,
        world,
        best.entity,
        m_ChangeNotifications,
        m_UndoRedo,
        "Extend Spline",
        [best, defaultRadius, toAppend = std::move(toAppend)](GameEngine::Spline::SplineData* data) {
            if (best.targetSide == 1) // append after last point
            {
                for (size_t i = 1; i < toAppend.size(); ++i)
                {
                    const Vector3 localPoint = best.hasTransform
                        ? best.inverseWorldMatrix.TransformPoint(toAppend[i])
                        : toAppend[i];
                    data->AddPoint(localPoint, defaultRadius);
                }
            }
            else
            {
                for (size_t i = 1; i < toAppend.size(); ++i)
                {
                    const Vector3 p = best.hasTransform
                        ? best.inverseWorldMatrix.TransformPoint(toAppend[i])
                        : toAppend[i];
                    data->InsertPoint(0, p, defaultRadius);
                }
            }

            if (data->Type == Spline::SplineType::CubicBezier)
            {
                const uint32 n = static_cast<uint32>(data->Points.size());
                std::vector<Vector3> positions;
                positions.reserve(n);
                for (uint32 i = 0; i < n; ++i)
                    positions.push_back(data->Points[i].Position);
                for (uint32 i = 0; i < n; ++i)
                {
                    Vector3 t = CenteredDiffTangent(positions, i) * kAutoBezierTangentScale;
                    Vector3 tNeg = t * -1.0f;
                    data->SetPointTangents(i, tNeg, t);
                }
            }
        });

    if (prepended > 0u)
    {
        const auto* after = splineService->GetSplineData(best.handle);
        const Editor::SplinePointRenumbering renumbering = Editor::SplinePointRenumbering::Inserted(
            countBefore, 0u, prepended, after && after->IsEffectivelyClosed());
        Editor::SplinePointEdited().Invoke(
            {world, best.entity, m_UndoRedo, m_ChangeNotifications, &renumbering});
        if (m_UndoRedo)
            m_UndoRedo->EndCompound();
    }

    if (m_ChangeNotifications)
    {
        // The Spline section states the number of points, so it is built again.
        m_ChangeNotifications->NotifyComponentChange<Components::SplineComponent>(
            world, best.entity, Editor::EditorChangeNotifications::ChangeKind::InspectorRebuild);
    }

    return true;
}

void SplineTool::SmoothPolyline(std::vector<Vector3>& points, int32 iterations)
{
    if (iterations <= 0 || points.size() < 3)
        return;

    // Chaikin corner-cutting: replaces each interior segment with two points
    // at 1/4 and 3/4 along it. Endpoints are preserved so the spline still
    // terminates at the original start / end positions.
    for (int32 it = 0; it < iterations; ++it)
    {
        std::vector<Vector3> next;
        next.reserve(points.size() * 2);
        next.push_back(points.front());
        for (size_t i = 0; i + 1 < points.size(); ++i)
        {
            const Vector3& a = points[i];
            const Vector3& b = points[i + 1];
            next.push_back(a * 0.75f + b * 0.25f);
            next.push_back(a * 0.25f + b * 0.75f);
        }
        next.push_back(points.back());
        points = std::move(next);
    }
}

void SplineTool::SnapPointsToSurface(std::vector<Vector3>& points)
{
    if (points.empty())
        return;

    // Drop from the stroke's own Y bounds + a safety margin so the ray starts
    // above any geometry the original samples came from.
    float32 yMax = points.front().y;
    for (const auto& p : points)
        yMax = std::max(yMax, p.y);
    const float32 dropHeight = yMax + 100.0f;

    for (auto& point : points)
    {
        GizmoRay downRay;
        downRay.origin    = {point.x, dropHeight, point.z};
        downRay.direction = {0.0f, -1.0f, 0.0f};
        Vector3 snapped;
        if (RaycastScene(downRay, snapped, /*mayWait=*/true))
            point = snapped;
    }
}

bool SplineTool::BeginMarquee(const ScenePointerEvent& event,
                              bool hit,
                              const Vector3& hitPos)
{
    // Spline points are 32-bit offsets from the event's anchor: the anchor ray meets them.
    const GizmoRay eventRay = event.AnchorRay;
    (void)hit;
    // Build a click plane through the cursor hit position (or ray origin +
    // some distance along the ray if no hit) that faces the camera. Knot
    // inclusion is tested in this plane's 2D basis.
    Vector3 planePoint;
    if (hit)
    {
        planePoint = hitPos;
    }
    else
    {
        const Vector3 rd(eventRay.direction.x, eventRay.direction.y, eventRay.direction.z);
        const Vector3 ro(eventRay.origin.x,    eventRay.origin.y,    eventRay.origin.z);
        planePoint = ro + rd * 50.0f;
    }

    const Vector3 rd(eventRay.direction.x, eventRay.direction.y, eventRay.direction.z);
    // Plane normal faces the camera (opposite of ray direction).
    Vector3 n = rd * -1.0f;
    const float nLenSq = n.LengthSquared();
    if (nLenSq < 1.0e-8f)
        return false;
    n = n * (1.0f / std::sqrt(nLenSq));

    // Orthonormal basis (u, v) on the plane.
    Vector3 u;
    Vector3 v;
    BuildPlaneBasis(n, u, v);

    m_MarqueeActive = true;
    m_MarqueeStart = planePoint;
    m_MarqueeCurrent = planePoint;
    m_MarqueePlaneU = u;
    m_MarqueePlaneV = v;
    m_MarqueePlaneNormal = n;
    m_MarqueeLassoPoints.clear();
    m_MarqueeLassoPoints.push_back(planePoint);

    const Editor::SplineSelectionShape shape = Editor::SplineEditorSettings::Get().GetSelectionShape();
    m_Gizmo.SetMarquee(true,
                       shape == Editor::SplineSelectionShape::Lasso ? 1 : 0,
                       m_MarqueeStart,
                       m_MarqueeCurrent,
                       m_MarqueeLassoPoints,
                       m_MarqueePlaneU,
                       m_MarqueePlaneV);
    return true;
}

void SplineTool::UpdateMarquee(const ScenePointerEvent& event,
                               bool hit,
                               const Vector3& hitPos)
{
    // Spline points are 32-bit offsets from the event's anchor: the anchor ray meets them.
    const GizmoRay eventRay = event.AnchorRay;
    (void)hit;
    (void)hitPos;
    if (!m_MarqueeActive)
        return;

    float rayT = 0.0f;
    Vector3 cur;
    if (!Mathematics::IntersectRayPlane(eventRay, m_MarqueeStart, m_MarqueePlaneNormal, rayT, cur) ||
        rayT < 0.0f)
        return;
    m_MarqueeCurrent = cur;

    const Editor::SplineSelectionShape shape = Editor::SplineEditorSettings::Get().GetSelectionShape();
    if (shape == Editor::SplineSelectionShape::Lasso)
    {
        if (m_MarqueeLassoPoints.empty() ||
            Vector3::Dot(cur - m_MarqueeLassoPoints.back(), cur - m_MarqueeLassoPoints.back()) > 0.0625f)
        {
            m_MarqueeLassoPoints.push_back(cur);
        }
    }

    m_Gizmo.SetMarquee(true,
                       shape == Editor::SplineSelectionShape::Lasso ? 1 : 0,
                       m_MarqueeStart,
                       m_MarqueeCurrent,
                       m_MarqueeLassoPoints,
                       m_MarqueePlaneU,
                       m_MarqueePlaneV);
}

void SplineTool::FinishMarquee()
{
    if (!m_MarqueeActive)
        return;

    auto* world = &m_State->World();

    // Gather knots of the currently selected spline into the plane basis and
    // run a point-in-shape test.
    std::vector<int32> picked;
    ECS::EntityHandle targetEntity;

    if (m_SelectionQuery)
    {
        auto selected = m_SelectionQuery();
        auto* splineService = SplineECS::SplineService::TryGet();
        if (selected.IsValid() && world && splineService && world->IsValid(selected))
        {
            const auto* comp = world->GetComponent<Components::SplineComponent>(selected);
            if (comp && ECS::Entity(world, selected).IsEnabled<Components::SplineComponent>())
            {
                SplineECS::SplineHandle handle(comp->SplineDataIndex, comp->SplineDataGeneration);
                const auto* data = splineService->GetSplineData(handle);
                if (data && data->IsValid())
                {
                    targetEntity = selected;

                    const Editor::SplineSelectionShape shape =
                        Editor::SplineEditorSettings::Get().GetSelectionShape();

                    // Compute rectangle bounds in plane basis.
                    const Vector3 d = m_MarqueeCurrent - m_MarqueeStart;
                    const float u0 = 0.0f;
                    const float v0 = 0.0f;
                    const float u1 = Vector3::Dot(d, m_MarqueePlaneU);
                    const float v1 = Vector3::Dot(d, m_MarqueePlaneV);
                    const float uMin = std::min(u0, u1);
                    const float uMax = std::max(u0, u1);
                    const float vMin = std::min(v0, v1);
                    const float vMax = std::max(v0, v1);

                    // Precompute lasso polygon in plane basis.
                    std::vector<Mathematics::Vector2> lassoPoly;
                    if (shape == Editor::SplineSelectionShape::Lasso)
                    {
                        lassoPoly.reserve(m_MarqueeLassoPoints.size());
                        for (const auto& p : m_MarqueeLassoPoints)
                        {
                            const Vector3 rel = p - m_MarqueeStart;
                            lassoPoly.emplace_back(Vector3::Dot(rel, m_MarqueePlaneU),
                                                   Vector3::Dot(rel, m_MarqueePlaneV));
                        }
                    }

                    const auto& pts = data->Points;
                    for (size_t i = 0; i < pts.size(); ++i)
                    {
                        // Project knot onto the click plane along the plane normal.
                        const Vector3 rel = pts[i].Position - m_MarqueeStart;
                        const float pu = Vector3::Dot(rel, m_MarqueePlaneU);
                        const float pv = Vector3::Dot(rel, m_MarqueePlaneV);

                        bool include = false;
                        if (shape == Editor::SplineSelectionShape::Rectangle)
                            include = (pu >= uMin && pu <= uMax && pv >= vMin && pv <= vMax);
                        else
                            include = Mathematics::PointInPolygon(Mathematics::Vector2(pu, pv), lassoPoly);

                        if (include)
                            picked.push_back(static_cast<int32>(i));
                    }
                }
            }
        }
    }

    SplineSelection& sel = m_State->Selection();
    if (!picked.empty() && targetEntity.IsValid())
    {
        sel.Entity = targetEntity;
        sel.KnotIndices = std::move(picked);
        sel.Controls.clear();
        sel.Controls.reserve(sel.KnotIndices.size());
        for (int32 idx : sel.KnotIndices)
            sel.Controls.push_back({targetEntity, idx, 1});
        sel.Kind = 1;
        sel.PointIndex = sel.KnotIndices.front();
        m_State->SelectionChanged().Invoke();
    }
    else
    {
        sel.Kind = 0;
        sel.PointIndex = -1;
        sel.KnotIndices.clear();
        sel.Controls.clear();
        m_State->SelectionChanged().Invoke();
    }

    CancelMarquee();
}

void SplineTool::CancelMarquee()
{
    m_MarqueeActive = false;
    m_MarqueeLassoPoints.clear();
    m_Gizmo.SetMarquee(false, 0, m_MarqueeStart, m_MarqueeCurrent,
                       m_MarqueeLassoPoints, m_MarqueePlaneU, m_MarqueePlaneV);
}

Vector3 SplineTool::EditDragControl::ToWorld(const Vector3& local) const
{
    return HasTransform ? WorldMatrix.TransformPoint(local) : local;
}

Vector3 SplineTool::EditDragControl::ToLocal(const Vector3& world) const
{
    return HasTransform ? InverseWorldMatrix.TransformPoint(world) : world;
}

} // namespace GameEngine::Editor::SceneTools
