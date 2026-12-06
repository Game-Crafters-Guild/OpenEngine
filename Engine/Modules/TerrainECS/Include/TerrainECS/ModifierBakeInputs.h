#pragma once

#include "TerrainECS/BakeWarningLatch.h"
#include "TerrainECS/TerrainService.h"

#include <limits>
#include <memory>

namespace GameEngine::TerrainECS
{

/// The height scale of inputs that no terrain filled: a quiet NaN, which no terrain has. ComposeTile refuses it.
inline constexpr float32 kHeightScaleNotSet = std::numeric_limits<float32>::quiet_NaN();

/// What an off-frame modifier bake reads: the lattice by value and the stack of the last gather, shared and never
/// written again. A caller fills it from a tiled terrain's placement and GatheredModifierStack. ModifierStack is an
/// incomplete type here.
struct ModifierBakeInputs
{
    TiledTerrainConfig Config;
    float32 WorldOriginX = 0.0f; ///< The corner of tile (0, 0) in the terrain's bake frame (TerrainBakeFrame).
    float32 WorldOriginZ = 0.0f;
    float32 NoiseAnchorX = 0.0f; ///< The bake frame's anchor in 32 bits: the base noise reads anchor + frame value.
    float32 NoiseAnchorZ = 0.0f;
    /// The world corner of tile (0, 0), exact, Y 0 (TiledTerrainPlacement::ExactCorner).
    Mathematics::WorldPosition ExactCorner;
    /// The terrain's world Y. Effects authored in world Y measure against it.
    float32 WorldOriginY = 0.0f;
    /// The terrain component's height scale, which the bake reads; any value but kHeightScaleNotSet, 0 and below
    /// included. Config.HeightScale is the value at the set's creation, which only a height function's base reads.
    float32 HeightScale = kHeightScaleNotSet;
    std::shared_ptr<const ModifierStack> Stack;
    /// The splat pass of these inputs reports each distinct problem once.
    mutable BakeWarningLatch LayerClampWarnings;
    mutable BakeWarningLatch UnaddressableRulesWarnings;
};

/// Fills every field of `inputs` but its latches: the lattice `footprint`, the terrain component's height scale and
/// world Y, and a gather's `stack`, shared. Every bake fills its inputs here. A job reads only the inputs it was given.
inline void FillModifierBakeInputs(const TiledTerrainPlacement& footprint, float32 heightScale, float32 terrainOriginY,
                                   const std::shared_ptr<const ModifierStack>& stack, ModifierBakeInputs& inputs)
{
    inputs.Config = footprint.Config;
    inputs.WorldOriginX = footprint.WorldOriginX;
    inputs.WorldOriginZ = footprint.WorldOriginZ;
    inputs.NoiseAnchorX = footprint.NoiseAnchorX;
    inputs.NoiseAnchorZ = footprint.NoiseAnchorZ;
    inputs.ExactCorner = footprint.ExactCorner;
    inputs.WorldOriginY = terrainOriginY;
    inputs.HeightScale = heightScale;
    inputs.Stack = stack;
}

} // namespace GameEngine::TerrainECS
