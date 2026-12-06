#pragma once

#include "SceneView/SceneViewGizmos.h"
#include "SceneView/SplineTool/SplineTool.h"

#include "ECS/Entity.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/WorldPosition.h"
#include "SceneView/SplineTool/SplineDrapePolylines.h"
#include "SceneView/SplineTool/SplineJunctionMarkers.h"
#include "Spline/SplineTypes.h"
#include "SplineRecipes/ConformGroundWatch.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "Types/FlatMap.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace GameEngine::Components { struct SplineComponent; struct WorldTransform; }

namespace GameEngine::Editor::SceneTools
{

// Persistent gizmo that renders CatmullRom curves for ALL SplineComponent
// entities in the scene. Unlike SplineGizmo (which only renders the active
// tool stroke), this gizmo keeps splines visible after creation.
class SplineSceneGizmo : public IGizmo
{
public:
    explicit SplineSceneGizmo(ECS::World& world) : m_State(AcquireSplineInteractionState(world)) {}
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
    uint64_t GetSceneDigestRefreshCountForTesting() const { return m_SceneDigestRefreshCount; }

private:
    std::shared_ptr<SplineInteractionState> m_State;
    SplineJunctionMarkers m_JunctionMarkers;
    // Each spline draws in the frame of its anchor (WorldPosition::FrameAnchor of its position): a cache keys on
    // the placement relative to the anchor and holds meters from the anchor. Only the drape keys on the anchor
    // too, because its rays read the ground there.
    struct PassiveLineCache
    {
        uint32_t DataIndex = 0;
        uint32_t Generation = 0;
        uint64_t DataVersion = 0;
        Mathematics::Matrix4x4 FrameMatrix{};
        std::vector<Mathematics::Vector3> Vertices;
        uint64_t LastSeen = 0;
    };

    // The draped polylines of one spline in its frame: the centerline, and the width edges of the selected spline.
    // They rebuild only when the spline, its placement, the edge request or the ground under it changes; the view
    // does not change them.
    struct DrapeCache
    {
        uint32_t DataIndex = 0;
        uint32_t Generation = 0;
        uint64_t DataVersion = 0;
        Mathematics::WorldPosition Anchor{};
        Mathematics::Matrix4x4 FrameMatrix{};
        bool HasEdges = false;
        // The ground these polylines were draped onto (ConformSurfaceRevision).
        // The drape is MEASURED, so a bake, a sculpt or a moved terrain
        // invalidates it with no spline-side input changing — and the displayed
        // centerline must not disagree with where the placement controllers put
        // the pieces, which observe the same revision.
        uint64_t SurfaceRevision = 0;
        // The run's bounds at the keys above, in meters from Anchor.
        Mathematics::AABB RunBounds = Mathematics::AABB::Empty();
        // The 32-bit world box that the ground read watches: the run's bounds and the ground read's slack.
        Mathematics::AABB GroundReach = Mathematics::AABB::Empty();
        // The terrain ground under the run, folded again only when the ground stamp or the run changed.
        SplineRecipes::ConformGroundWatch Ground;
        // The meshes under the run the drape can land on. A mesh that arrives, moves or leaves
        // there changes SceneDigest.Value, and the drape is rebuilt when it differs from SceneRevision.
        SplineRecipes::SceneConformDigest SceneDigest;
        uint64_t SceneRevision = 0;
        // A ray crossed a mesh whose picking data was not ready, so the drape missed that mesh.
        // The entry is rebuilt on the next frame until no ray waits.
        bool OverPendingMesh = false;
        SplineDrapedPolylines Polylines;
        // Each knot's draped height (the surface under it plus the drape's lift), NaN where the
        // conform ray missed: the foot of the knot's stem.
        std::vector<float> KnotDrapedY;
        uint64_t LastSeen = 0;
    };

    std::function<ECS::EntityHandle()> m_SelectionQuery;
    std::function<bool(ECS::EntityHandle)> m_IsEntitySelectedQuery;
    mutable uint64_t m_CacheEpoch = 0;
    uint64_t m_SceneDigestRefreshCount = 0;
    mutable FlatMap<ECS::EntityHandle, PassiveLineCache> m_PassiveLineCache;
    mutable FlatMap<ECS::EntityHandle, DrapeCache> m_DrapeCache;

    // What one Render pass reads for all its drapes, once and only when a spline is draped.
    struct DrapePassState;
    // Refreshes (and rebuilds when dirty) the drape cache entry of one spline; wantEdges adds the
    // ±width envelope edges. The reference is valid until the next call or the end of Render,
    // because an insert or an eviction moves the entries.
    const DrapeCache& RefreshDrapeCache(ECS::World& world,
                                        const SplineECS::SplineService& splineService,
                                        DrapePassState& pass,
                                        ECS::EntityHandle e,
                                        const Components::SplineComponent& comp,
                                        const Spline::SplineData& data,
                                        const Mathematics::WorldPosition& anchor,
                                        const Mathematics::Matrix4x4& frameM,
                                        bool wantEdges);

    // The vertex lists one Render fills and flushes. Render clears them and keeps their
    // capacity, so a frame that draws what the frame before drew allocates nothing. The batches
    // that span splines hold drawn points; the lists of one spline hold meters from its anchor.
    struct DrawBatches
    {
        std::vector<GizmoPoint> Centerline;
        std::vector<GizmoPoint> Knot;
        std::vector<GizmoPoint> Handle;
        std::vector<GizmoPoint> Selected;
        std::vector<GizmoPoint> HoverKnot;
        std::vector<GizmoPoint> HoverHandle;
        std::vector<GizmoPoint> Envelope;
        std::vector<GizmoPoint> EnvelopeFill;
        std::vector<Mathematics::Vector3> KnotStems;
        // The line pairs of one passive draped centerline.
        std::vector<Mathematics::Vector3> PassiveDraped;

        void Clear()
        {
            for (std::vector<GizmoPoint>* batch : {&Centerline, &Knot, &Handle, &Selected, &HoverKnot, &HoverHandle,
                                                   &Envelope, &EnvelopeFill})
                batch->clear();
            for (std::vector<Mathematics::Vector3>* batch : {&KnotStems, &PassiveDraped})
                batch->clear();
        }
    };
    DrawBatches m_Batches;
    // One spline's control points in the frame of its anchor, rebuilt for each spline that shows its controls.
    std::vector<Spline::SplineControlPoint> m_FramePoints;
};

} // namespace GameEngine::Editor::SceneTools
