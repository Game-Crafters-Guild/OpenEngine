#pragma once

#include "SceneView/SceneViewGizmos.h"
#include "SceneView/SplineTool/SplineTool.h"

#include "ECS/Entity.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/WorldPosition.h"
#include "SceneView/SplineTool/SplineDrapeCache.h"
#include "SceneView/SplineTool/SplineJunctionMarkers.h"
#include "Types/FlatMap.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace GameEngine::Components { struct SplineComponent; struct WorldTransform; }
namespace GameEngine::Spline { class SplineData; }
namespace GameEngine::SplineECS { class SplineService; }

namespace GameEngine::Editor::SceneTools
{

// Persistent gizmo that renders CatmullRom curves for ALL SplineComponent
// entities in the scene. Unlike SplineGizmo (which only renders the active
// tool stroke), this gizmo keeps splines visible after creation.
class SplineSceneGizmo : public IGizmo
{
public:
    // `drapeClock` measures the conform rays of the drapes.
    explicit SplineSceneGizmo(ECS::World& world,
                              SplineDrapeCache::Clock drapeClock = &std::chrono::steady_clock::now)
        : m_State(AcquireSplineInteractionState(world)), m_Drapes(drapeClock)
    {
    }
    SplineInteractionState& State() const { return *m_State; }

    void SetSelectionQuery(std::function<ECS::EntityHandle()> query)
    {
        m_SelectionQuery = std::move(query);
    }

    void SetIsEntitySelectedQuery(std::function<bool(ECS::EntityHandle)> query)
    {
        m_IsEntitySelectedQuery = std::move(query);
    }

    /// Picks the junction marker under the pointer, whatever tool is active.
    void UpdateMarkerHover(const ScenePointerEvent& event) { m_JunctionMarkers.UpdateHover(m_State->World(), event); }
    /// The hovered junction marker's text; empty for none.
    const std::string& GetMarkerHoverText() const { return m_JunctionMarkers.GetHoverText(); }

    // IGizmo
    void Render(GizmoRenderContext& context) override;

    /// Test seam: the reads of the meshes under a draped spline since construction.
    uint64_t GetSceneDigestRefreshCountForTesting() const { return m_Drapes.GetSceneDigestRefreshCountForTesting(); }

private:
    // What one Render pass reads once for every spline: the settings, the selection and the view.
    struct DrawStyle;

    // Where one spline draws: its anchor (WorldPosition::FrameAnchor of its position), its placement relative to
    // the anchor, and the anchor in the drawn frame. Its points are meters from the anchor, and Base places them.
    struct SplineDrawFrame;

    // One spline's controls and authored curve, in meters from its anchor.
    struct PlacedSpline
    {
        // The data and the placement that the points were built from.
        uint32_t DataIndex = 0;
        uint32_t Generation = 0;
        uint64_t DataVersion = 0;
        uint64_t EditEpoch = 0; // SplineService::GetEditEpoch: an edit that leaves the version moves it
        Mathematics::Matrix4x4 FrameMatrix{};

        std::vector<Mathematics::Vector3> Knots;
        // The ends of the tangent handles of a CubicBezier spline, one of each for a knot. Other types have none.
        std::vector<Mathematics::Vector3> TipsIn;
        std::vector<Mathematics::Vector3> TipsOut;
        Mathematics::AABB ControlBounds = Mathematics::AABB::Empty();

        // The authored curve as a polyline of CurveSubdivisions steps for each segment, built when a pass draws it.
        std::vector<Mathematics::Vector3> Curve;
        uint32_t CurveSubdivisions = 0;
        Mathematics::AABB CurveBounds = Mathematics::AABB::Empty();

        uint64_t LastSeen = 0;
    };

    // One spline that the pass draws.
    struct DrawnSpline
    {
        ECS::EntityHandle Entity{};
        const Spline::SplineData* Data = nullptr;
        GizmoPoint Base;
        bool Selected = false;
        bool Claimed = false;
        bool HasDrape = false;
    };

    // Places one spline of the pass, requests its drape and adds it to the splines that the pass draws.
    void GatherSpline(GizmoRenderContext& context, ECS::World& world, const SplineECS::SplineService& splineService,
                      const DrawStyle& style, ECS::EntityHandle entity, const Components::SplineComponent& component,
                      const Components::WorldTransform& transform);
    // Draws one spline of the pass: its passive line, or its line and its controls when it shows them.
    void DrawSpline(GizmoRenderContext& context, const DrawStyle& style, const DrawnSpline& drawn);
    // The controls of the spline in the frame of its anchor, kept while its data and its placement stay the same. A
    // `selected` spline is placed on each pass: a drag writes its points before it marks them edited.
    PlacedSpline& Place(const SplineECS::SplineService& splineService, ECS::EntityHandle entity,
                        const Components::SplineComponent& component, const Spline::SplineData& data,
                        const SplineDrawFrame& frame, bool selected);
    // False when no line and no marker of the spline can be in the view. `centerline` bounds the line it draws.
    static bool IsSplineInView(const GizmoRenderContext& context, const DrawStyle& style, const PlacedSpline& spline,
                               const Mathematics::AABB& centerline, const GizmoPoint& base);
    // A spline that shows no controls: a thin line along `centerline`.
    void DrawPassiveLine(GizmoRenderContext& context, const DrawStyle& style,
                         std::span<const Mathematics::Vector3> centerline, const GizmoPoint& base);
    // A spline that shows its controls: its centerline, its width band, its tangent handles and its knots.
    void DrawSplineWithControls(GizmoRenderContext& context, const DrawStyle& style, ECS::EntityHandle entity,
                                const PlacedSpline& spline, std::span<const Mathematics::Vector3> centerline,
                                const SplineDrapeCache::Drape* drape, const GizmoPoint& base, bool isSelectedEntity,
                                bool drawDrapedCenterline);
    void DrawThickPolyline(GizmoRenderContext& context, const DrawStyle& style,
                           std::span<const Mathematics::Vector3> polyline, const GizmoPoint& base, const Color& color,
                           std::vector<GizmoThickLine>& batch);
    void DrawWidthEnvelope(GizmoRenderContext& context, const DrawStyle& style, const SplineDrapeCache::Drape& drape,
                           const GizmoPoint& base);
    void DrawTangentHandles(GizmoRenderContext& context, const DrawStyle& style, ECS::EntityHandle entity,
                            const PlacedSpline& spline, bool isSelectedEntity, const GizmoPoint& base);
    // One handle line from knot `knotIndex` to `tip`, in meters from the anchor, and its marker. `kind` is the
    // selection kind of the handle.
    void DrawTangentHandle(GizmoRenderContext& context, const DrawStyle& style, ECS::EntityHandle entity,
                           const PlacedSpline& spline, bool isSelectedEntity, const GizmoPoint& base, uint32 knotIndex,
                           const Mathematics::Vector3& tip, int32 kind);
    void DrawKnots(GizmoRenderContext& context, const DrawStyle& style, ECS::EntityHandle entity,
                   const PlacedSpline& spline, bool isSelectedEntity, const GizmoPoint& base,
                   const SplineDrapeCache::Drape* drape, bool drawDrapedCenterline);

    std::shared_ptr<SplineInteractionState> m_State;
    SplineJunctionMarkers m_JunctionMarkers;
    std::function<ECS::EntityHandle()> m_SelectionQuery;
    std::function<bool(ECS::EntityHandle)> m_IsEntitySelectedQuery;
    uint64_t m_CacheEpoch = 0;
    // Each spline draws in the frame of its anchor (WorldPosition::FrameAnchor of its position): this cache keys on the
    // placement relative to the anchor. Only the drape (SplineDrapeCache) keys on the anchor too, because its rays read
    // the ground there.
    FlatMap<ECS::EntityHandle, PlacedSpline> m_PlacedSplines;
    // The draped polylines of the splines this view draws.
    SplineDrapeCache m_Drapes;

    // The lists one Render fills and flushes. Render clears them and keeps their capacity, so a frame that draws what
    // the frame before drew allocates nothing. The batches that span splines hold drawn points; PassiveLine holds the
    // line pairs of one spline in meters from its anchor.
    struct DrawBatches
    {
        std::vector<GizmoThickLine> Centerline;
        std::vector<GizmoThickLine> Envelope;
        std::vector<GizmoThickLine> KnotStems;
        SplineControlBatch Knot;
        SplineControlBatch Handle;
        SplineControlBatch Selected;
        SplineControlBatch HoverKnot;
        SplineControlBatch HoverHandle;
        std::vector<GizmoPoint> EnvelopeFill;
        std::vector<Mathematics::Vector3> PassiveLine;
        std::vector<DrawnSpline> Splines;

        void Clear()
        {
            for (std::vector<GizmoThickLine>* lines : {&Centerline, &Envelope, &KnotStems})
                lines->clear();
            for (SplineControlBatch* controls : {&Knot, &Handle, &Selected, &HoverKnot, &HoverHandle})
                controls->Clear();
            EnvelopeFill.clear();
            PassiveLine.clear();
            Splines.clear();
        }
    };
    DrawBatches m_Batches;
};

} // namespace GameEngine::Editor::SceneTools
