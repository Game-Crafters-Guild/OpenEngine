#pragma once

// The Scene script API: rays against what the scene draws (the meshes, the built-in primitives and the
// terrain), not against physics bodies. Every marked declaration is generated into the C# binding (Scene);
// a native script calls the same functions.

#include "ECS/ECS.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

#include <cstdint>
#include <span>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene::Script
{

/// The render layer mask that holds every render layer: the Bits of RenderLayerMask.All.
inline constexpr std::uint32_t kAllRenderLayers = 0xFFFFFFFFu;

/// The kind of surface a scene ray hit.
// @ge-script
enum class SceneHitKind : std::uint8_t
{
    None,
    Mesh,
    Primitive,
    Terrain,
};

/// Where a ray hit the drawn scene: the entity that draws the surface (in a model or a prefab, the child that
/// has the MeshRenderer), the hit point, the normal of the face there, the distance from the ray's origin in
/// meters, and the kind of surface (a mesh of a model, a built-in primitive or the terrain).
// @ge-script
struct SceneHit
{
    ECS::EntityHandle Entity{};
    Mathematics::WorldPosition Point;
    Mathematics::Vector3 Normal{0.0f, 1.0f, 0.0f};
    float Distance = 0.0f;
    SceneHitKind Kind = SceneHitKind::None;
};

/// Casts a ray against what the scene draws and finds the nearest hit within maxDistance: the meshes and
/// the built-in primitives of the enabled entities with a MeshRenderer, and the terrain unless
/// includeTerrain is false. False when it hits nothing. The direction need not be of length 1. Only
/// renderers on a render layer of renderLayers (the Bits of a RenderLayerMask, not physics layers) are hit;
/// the mask does not apply to the terrain. The answer is exact on the first ray: a mesh of 256 triangles or
/// more whose picking data is not ready gets it first, once, on this thread. After a miss, hit holds its
/// defaults. The call also returns false, with hit at its defaults, for a NaN or infinite origin or
/// direction, an origin more than about 2.2e12 m from the world origin on an axis, a direction shorter than
/// about 1e-19 or longer than about 1.8e19, and a maxDistance that is zero, negative, NaN or infinite.
// @ge-script @ge-script-try @ge-context
bool RayCast(ECS::World& world, Mathematics::WorldPosition origin, Mathematics::Vector3 direction, SceneHit& hit,
             float maxDistance = 1000.0f, std::uint32_t renderLayers = kAllRenderLayers, bool includeTerrain = true);

/// Casts a ray against what the scene draws and writes every hit within maxDistance into hits, nearest
/// first: each renderer once, at its nearest hit, and the terrain once. Returns the number of hits there
/// are. When that is more than hits holds, the nearest ones that fit are written: call again with a larger
/// buffer to get all of them. A buffer of length 0 asks the number only. The direction, renderLayers,
/// includeTerrain and the picking data work as for RayCast; 0, with nothing written, for the inputs RayCast
/// refuses.
// @ge-script @ge-context
std::int32_t RayCastAll(ECS::World& world, Mathematics::WorldPosition origin, Mathematics::Vector3 direction,
                        std::span<SceneHit> hits, float maxDistance = 1000.0f,
                        std::uint32_t renderLayers = kAllRenderLayers, bool includeTerrain = true);

} // namespace GameEngine::Scene::Script
