#pragma once

#include "ECS/ECS.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Mathematics/WorldRay.h"
#include "Rendering/RenderLayerMask.h"
#include "Types/Types.h"

#include <limits>
#include <span>
#include <vector>

namespace GameEngine::Scene
{

/// What kind of object a scene ray hit. A caller branches on this when its follow-up action
/// depends on the surface (a terrain brush against a mesh selection).
enum class PickableKind : uint8
{
    None,
    Mesh,
    Terrain,
    Primitive,
    Bounds,
};

/// The terrain heights that a pick lands on.
enum class TerrainPickHeights : uint8
{
    /// Loads the finest height page under the hit when that page is not loaded, on the calling
    /// thread, and casts again, and loads the pages that the hit's normal reads. For a click or a placement.
    Finest,
    /// Uses only the loaded height pages and never loads one. Far from the camera the hit can stand on a
    /// coarser page (PickHit::CoarseHeight). Where no page is loaded, it misses. For a display that casts
    /// rays every frame, or a query that must never wait on a page.
    Loaded,
};

/// Options for RaycastScene and RaycastSceneAll. The defaults test every category, so a caller
/// sets only what it wants to change.
struct PickOptions
{
    bool                          IncludeMeshes        = true;
    bool                          IncludeTerrain       = true;
    bool                          IncludePrimitives    = true;
    /// A renderer with no CPU mesh, or a mesh still preparing its picking data, answers where the ray
    /// enters its world box; a ray that starts inside the box answers at its own origin. A model that still
    /// loads answers by its recorded box, but not to a ray that starts inside it. Off by
    /// default: a box is not a surface. A click that selects sets it.
    bool                          IncludeBoundsFallback = false;
    bool                          IncludeDisabled      = false;   ///< Include ECS::Disabled entities.
    /// Include the renderers marked Components::RuntimeOnlyEntity, which no scene file holds: the pieces of a spline
    /// recipe, the HLOD proxies, and what a game's own generator marks. Off, the ray passes through them, also
    /// through the RestrictToEntity one. A terrain is always tested.
    bool                          IncludeGenerated     = true;
    Rendering::RenderLayerMask    LayerMask            = Rendering::RenderLayerMask::All();
    /// The farthest hit, in units of the ray direction's length: meters for a unit direction.
    float32                       MaxDistance          = std::numeric_limits<float32>::infinity();
    /// Entities the ray passes through, such as a drag-drop preview's own entities.
    std::span<const ECS::EntityHandle> IgnoreEntities{};
    /// When valid, the ray tests only this entity's mesh and nothing else. A spline stroke uses it
    /// to stay on one surface.
    ECS::EntityHandle RestrictToEntity{};

    /// Whether the ray first brings the scene TLAS current (SceneTlas::WaitCurrent), which blocks
    /// while it refits after something moved. False for a caller that already saw
    /// RequestCurrent or CheckRequest report Ready this frame.
    bool WaitForSceneTlas = true;

    /// Whether a mesh whose picking data is not ready gets it before the ray tests it
    /// (MeshBvhCache::GetOrBuild): one build or one disk-cache load on the calling thread, so the
    /// answer is exact and never MeshBvhPending. False: the ray starts a job and the mesh gives no hit.
    bool WaitForMeshBvh = false;

    /// The terrain heights that a hit lands on: Finest loads the page under the hit, Loaded never loads one.
    TerrainPickHeights TerrainHeights = TerrainPickHeights::Finest;
};

/// One hit. The world position and normal are filled for every kind; the triangle index and
/// barycentrics only for a mesh or primitive hit.
struct PickHit
{
    PickableKind                  Kind          = PickableKind::None;
    ECS::EntityHandle             Entity{};
    uint32                        SubmeshIndex  = 0u;
    uint32                        TriangleIndex = ~0u;
    Mathematics::Vector3          Barycentrics{};
    /// The hit in world meters: the ray's origin plus an offset along the ray, added in double. A hit
    /// on a planet's ground is the planet's center plus an offset solved in double.
    Mathematics::WorldPosition    Point{};
    Mathematics::Vector3          WorldNormal{};
    /// The distance along the ray, in units of the direction's length, from the ray's exact origin.
    float32                       Distance      = 0.0f;
    /// A Bounds hit standing in for a mesh still preparing its picking data, or for a model that still loads. A
    /// caller that would write the hit into the scene refuses it and asks again later.
    bool                          MeshBvhPending = false;
    /// A terrain hit whose height or normal came from a page coarser than the finest: a finest page there was
    /// not loaded (TerrainPickHeights::Loaded) or could not load, so a later pick can move or tilt the hit.
    bool                          CoarseHeight   = false;
};

struct PickResult
{
    bool    Hit = false;
    PickHit Best{};
    /// The ray crossed the box of a mesh still preparing its picking data, nearer than the hit,
    /// and IncludeBoundsFallback was clear, so that mesh gave no hit this time. A caller that
    /// measures the ground holds its result and asks again: the hit may change once it is ready.
    bool    MeshBvhPending = false;
};

/// Casts `ray` against the scene and returns the closest hit: every renderer with a WorldTransform
/// and a MeshRenderer, through the scene TLAS, and the terrain. A mesh and the terrain at the same
/// distance (within 1e-5 of it) answer with the mesh: a mesh laid flush on the ground is what the
/// author put on top of it. A ray whose origin is more than about 2.2e12 m from the world origin on an axis
/// (outside WorldPosition::IsInSectorRange) gives no hit.
///
/// Each mesh and each planar terrain is tested in the frame of the ray's exact origin. The
/// scene TLAS holds each box in its sector's frame: within about 16 km of the ray's origin it finds a
/// mesh the ray passes 1 mm inside of. A planet's ground reads its height in a 32-bit direction from
/// the planet's center: on a slope of a large planet, the ground can answer in front of a flush mesh.
///
/// Main thread: it reads the live world and the CPU meshes of resident models, which a hot
/// reload mutates there. The BVH cache under it is thread-safe and builds on the job system.
/// The first call registers an asset-event callback that drops a model's cached BVH when the
/// model is modified, reloaded or destroyed.
PickResult RaycastScene(const Mathematics::WorldRay& ray,
                        ECS::World& world,
                        const PickOptions& options = {});

/// Casts `ray` and returns every hit along it, sorted front to back, for a caller
/// that steps through stacked entities, under the same tie rule as RaycastScene. The terrain
/// contributes at most its nearest hit. Returns true when a mesh on the ray is still preparing
/// its picking data and gave no hit (IncludeBoundsFallback off): ask again on a later frame. A ray whose origin
/// is outside WorldPosition::IsInSectorRange gives an empty list and false.
bool RaycastSceneAll(const Mathematics::WorldRay& ray,
                     ECS::World& world,
                     std::vector<PickHit>& outHits,
                     const PickOptions& options = {});

} // namespace GameEngine::Scene
