#pragma once

#include "Mathematics/Rect.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/WorldPosition.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "Types/Types.h"

#include <cstddef>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::SplineRecipes
{

struct PavingGroup;
struct PavingPlan;
struct PavingWorld;

// One copied subgrid of a planar terrain's level-0 height lattice, read on a worker thread. Its origin, footprint
// and heights are in the build frame of the paving group it was copied for (PavingGroup::Anchor).
struct PlanarGroundPatch
{
    uint32 TerrainIndex = 0;
    float32 OriginX = 0.0f;
    float32 OriginZ = 0.0f;
    float32 SpacingX = 1.0f;
    float32 SpacingZ = 1.0f;
    Mathematics::Rect Footprint{};
    uint32 CountX = 0;
    uint32 CountZ = 0;
    // Height in meters in the group's frame, or quiet_NaN when unsampled.
    std::vector<float32> Heights;
    // Non-zero when the sample came from a coarse page.
    std::vector<uint8> Coarse;
};

// Thread-safe copy of the planar terrain height patches under one paving group's plan, in the group's build frame.
struct PlanarGroundSnapshot
{
    // Footprint of every valid planar terrain in the world, in the group's frame, indexed by
    // PlanarGroundPatch::TerrainIndex.
    std::vector<Mathematics::Rect> TerrainFootprints;
    std::vector<PlanarGroundPatch> Patches;

    // Samples the lifted ground height at `xz`, in the group's frame. Sets `outIncomplete` when `xz` lies inside a
    // terrain footprint that no copied patch covers.
    float32 Sample(const Mathematics::Vector2& xz, float32 ceilingY, float32 fallbackY,
                   ConformMissTally& misses, bool& outIncomplete) const;
};

// GroundSampler adapter over a PlanarGroundSnapshot.
struct SnapshotGround
{
    const PlanarGroundSnapshot* Snapshot = nullptr;
    ConformMissTally* Misses = nullptr;
    bool* Incomplete = nullptr;
    float32 CeilingY = 0.0f;
    float32 FallbackY = 0.0f;

    float32 operator()(const Mathematics::Vector2& xz) const
    {
        return Snapshot->Sample(xz, CeilingY, FallbackY, *Misses, *Incomplete);
    }
};

// Asks for the finest terrain heights under `plan`, the plan of `group` of `paved`, and returns whether none is on its
// way (TerrainECS::RequestFinestSurfaceHeights). The snapshot and the live rays then read no file.
bool PlanHeightsLanded(ECS::World& world, const PavingWorld& paved, const PavingGroup& group, const PavingPlan& plan);

// Copies the planar terrain height patches under `plan`, the plan of `group` of `paved`, on the main thread for worker
// meshing, in the group's build frame. `totalSamples` counts the samples that the rebuild copied before. Returns
// false on Scene conform, spherical terrain, or when the rebuild's samples exceed kMaxPlanarSnapshotSamples.
bool BuildPlanarGroundSnapshot(ECS::World& world, const PavingWorld& paved, const PavingGroup& group,
                               const PavingPlan& plan, size_t& totalSamples, PlanarGroundSnapshot& outSnapshot);

} // namespace GameEngine::SplineRecipes
