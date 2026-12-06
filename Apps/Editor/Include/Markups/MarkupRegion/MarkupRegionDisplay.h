#pragma once

#include "ECS/Entity.h"
#include "MarkupECS/MarkupRegionDisplayCache.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <optional>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{
class MarkupEditorBridge;

// What every region's ground shares in one frame: the scene's sea level and the terrain's ground
// revision. Read once per drawing, only when a region draws.
struct MarkupRegionFrameGround
{
    float32 SeaLevel = 0.0f;
    uint64 GroundRevision = 0;
};

// The scene's calm water height a region stands on where the ground is below it: the first enabled
// OceanSurface's (Ocean::ResolveOceanSeaLevel) while the ocean draws (Ocean::HasOceanWater), else
// a terrain's authored Terrain::SeaLevel, else Components::kNoTerrainSeaLevel (no water). Spline
// water above sea level (a river, a mountain lake) is not counted: a region over it stands on its
// bed.
float32 ResolveMarkupSeaLevel(ECS::World& world);

MarkupRegionFrameGround ReadMarkupRegionFrameGround(ECS::World& world);

// The display of the region or path `region` in the frame of MarkupRegionGroundKey::Anchor, rebuilt
// in `cache` when its key changed; each point stands on the terrain under it, raised to the sea
// level. Null for an entity without a mark-up's spline. Main thread only.
const MarkupECS::MarkupRegionDisplayCache::Entry* ResolveMarkupRegionDisplay(
    ECS::World& world, MarkupECS::MarkupRegionDisplayCache& cache, ECS::EntityHandle region,
    const MarkupRegionFrameGround& frameGround, uint64 frame);

// The display of the region or path `entity` this frame (Application's frame count), from the
// bridge's cache: built there now for one no view has drawn (markup_get, the inspector). Null
// without a display or with an empty outline.
const MarkupECS::MarkupRegionDisplayCache::Entry* ResolveMarkupDisplayNow(ECS::World& world,
                                                                         const MarkupEditorBridge& bridge,
                                                                         ECS::EntityHandle entity);

// The terrain's height under the world column (x, z) of `column`, its y ignored, the terrain only,
// from any altitude (the ray starts above any terrain); none off the terrain. Where a new region's
// label point and a new path's points stand.
std::optional<float32> MarkupTerrainHeightAt(ECS::World& world, const Mathematics::WorldPosition& column);

} // namespace GameEngine::Editor
