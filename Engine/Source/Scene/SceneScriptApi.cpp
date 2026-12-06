#include "Scene/SceneScriptApi.h"

#include "Mathematics/Ray.h"
#include "Rendering/RenderLayerMask.h"
#include "Scene/SceneRaycast.h"
#include "Types/ScriptCallback.h"

#include <vector>

namespace GameEngine::Scene::Script
{
namespace
{

// The ray and the options of a script cast, or false for the inputs TryNormalizeRayCast refuses. The ray keeps
// the exact origin; the scene raycast refuses one outside the sector range. A script gets the exact answer on
// its first cast, so the ray waits for the picking data of a mesh.
bool MakeSceneRay(Mathematics::WorldPosition origin, Mathematics::Vector3 direction, float maxDistance,
                  std::uint32_t renderLayers, bool includeTerrain, Mathematics::WorldRay& outRay, PickOptions& outOptions)
{
    Mathematics::Vector3 unitDirection;
    if (!Mathematics::TryNormalizeRayCast(origin, direction, maxDistance, unitDirection))
        return false;
    outRay.Origin = origin;
    outRay.Direction = unitDirection;
    outOptions.LayerMask = Rendering::RenderLayerMask{renderLayers};
    outOptions.IncludeTerrain = includeTerrain;
    outOptions.MaxDistance = maxDistance;
    outOptions.WaitForMeshBvh = true;
    return true;
}

SceneHitKind ToScript(PickableKind kind)
{
    switch (kind)
    {
    case PickableKind::Mesh: return SceneHitKind::Mesh;
    case PickableKind::Primitive: return SceneHitKind::Primitive;
    case PickableKind::Terrain: return SceneHitKind::Terrain;
    case PickableKind::Bounds:
    case PickableKind::None: return SceneHitKind::None;
    }
    return SceneHitKind::None;
}

SceneHit ToScript(const PickHit& pick)
{
    SceneHit hit;
    hit.Entity = pick.Entity;
    hit.Point = pick.Point;
    hit.Normal = pick.WorldNormal;
    hit.Distance = pick.Distance;
    hit.Kind = ToScript(pick.Kind);
    return hit;
}

} // namespace

bool RayCast(ECS::World& world, Mathematics::WorldPosition origin, Mathematics::Vector3 direction, SceneHit& hit,
             float maxDistance, std::uint32_t renderLayers, bool includeTerrain)
{
    hit = SceneHit{};
    Mathematics::WorldRay ray;
    PickOptions options;
    if (!MakeSceneRay(origin, direction, maxDistance, renderLayers, includeTerrain, ray, options))
        return false;
    const PickResult result = RaycastScene(ray, world, options);
    if (!result.Hit)
        return false;
    hit = ToScript(result.Best);
    return true;
}

std::int32_t RayCastAll(ECS::World& world, Mathematics::WorldPosition origin, Mathematics::Vector3 direction,
                        std::span<SceneHit> hits, float maxDistance, std::uint32_t renderLayers, bool includeTerrain)
{
    Mathematics::WorldRay ray;
    PickOptions options;
    if (!MakeSceneRay(origin, direction, maxDistance, renderLayers, includeTerrain, ray, options))
        return 0;
    std::vector<PickHit>& results = ScriptResultScratch<PickHit>();
    RaycastSceneAll(ray, world, results, options);
    return WriteScriptResults(results, hits, [](const PickHit& pick) { return ToScript(pick); });
}

} // namespace GameEngine::Scene::Script
