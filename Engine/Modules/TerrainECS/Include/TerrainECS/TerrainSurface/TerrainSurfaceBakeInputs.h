#pragma once

#include "TerrainECS/TerrainColorMap/TerrainColorMap.h"
#include "TerrainECS/ModifierBakeInputs.h"

namespace GameEngine::TerrainECS
{

/// What a surface page bake reads (design page-streaming 3.8): the lattice and the modifier stack of a tiled
/// terrain, shared, the component's height scale and its ground write. A job bakes from it while the scene
/// changes. TerrainModifierSystem::SnapshotSurfaceBake makes it.
struct TerrainSurfaceBakeInputs : ModifierBakeInputs
{
    /// The component's height scale, which the page bakes read. The base's HeightScale stays not set, so ComposeTile
    /// refuses these inputs.
    float32 SurfaceHeightScale = kHeightScaleNotSet;
    TerrainColorGroundWrite GroundWrite;
};

} // namespace GameEngine::TerrainECS
