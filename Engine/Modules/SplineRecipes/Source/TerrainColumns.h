#pragma once

#include "Types/Types.h"

#include <optional>
#include <vector>

namespace GameEngine::ECS
{
class World;
}
namespace GameEngine::Mathematics
{
struct Vector3;
struct WorldPosition;
} // namespace GameEngine::Mathematics
namespace GameEngine::TerrainECS
{
class SurfaceHeightQuery;
}

namespace GameEngine::SplineRecipes
{

struct ConformMissTally;

// The planar terrains of a world, taken once for the heights under all samples of a run. Main thread only, within one
// update: it points at the terrains' loaded heights.
class TerrainColumns
{
public:
    TerrainColumns();
    ~TerrainColumns();

    // Takes the planar terrains of `world`. False when one is spherical: only a ray finds its ground.
    [[nodiscard]] bool Collect(ECS::World& world);

    // The height, in the build frame of `anchor`, of the ground where the conform ray of `sample` lands on terrain
    // (ConformRayDown). None when the ray meets no ground, also when all ground is above its start. `tally` counts it.
    [[nodiscard]] std::optional<float32> HeightUnder(const Mathematics::WorldPosition& anchor,
                                                     const Mathematics::Vector3& sample, ConformMissTally& tally) const;

private:
    std::vector<TerrainECS::SurfaceHeightQuery> m_Terrains;
};

} // namespace GameEngine::SplineRecipes
