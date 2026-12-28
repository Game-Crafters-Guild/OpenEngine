#pragma once

#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainSurface/TerrainRuleRowWeights/TerrainRuleRowWeights.h" // TerrainECS/Source

namespace GameEngine::TerrainECS
{
// The tests' access to the private members of TerrainModifierSystem.
struct TerrainModifierSystemTestAccess
{
    // Stores walls of the test's own on `tiled`, as a landed measure does, which moves the revision on.
    static void StoreFlattenWalls(TiledTerrainData& tiled, std::vector<FlattenWall> walls)
    {
        TerrainModifierSystem::StoreFlattenWalls(tiled, std::move(walls));
    }

    // The inputs of the system's stack with an empty footprint. The tests read only the stack, so the height scale
    // is not set.
    static void FillBakeInputsWithTheStack(const TerrainModifierSystem& system, ModifierBakeInputs& inputs)
    {
        FillModifierBakeInputs({}, kHeightScaleNotSet, /*terrainOriginY*/ 0.0f, system.m_Stack, inputs);
    }

    // The stack of the last gather.
    static std::shared_ptr<const ModifierStack> StackOf(const TerrainModifierSystem& system) { return system.m_Stack; }

    // Registers the system's grass gate on `tracker`, as Update does on the engine's tracker.
    static void ReportLoadingWork(TerrainModifierSystem& system, SceneLoadTracker& tracker)
    {
        system.ReportLoadingWork(tracker);
    }

    // The bake's splat pass alone, in one call over all of `splatmap` of the tile at `coord`: the reference a tile
    // compose's splat must equal. Its rules read the window past the tile's edge composed from `placement`.
    static void ApplySplatModifiers(std::vector<uint8>& splatmap, const Terrain::HeightfieldData& heights,
                                    const TiledTerrainPlacement& placement, TileCoord coord,
                                    const SplatTexelLattice& lattice, float32 heightScale, float32 terrainOriginY,
                                    const std::vector<ResolvedModifier>& modifiers)
    {
        const int32 maxX = static_cast<int32>(heights.GetWidth()) - 1;
        const int32 maxZ = static_cast<int32>(heights.GetHeight()) - 1;
        TerrainModifierSystem::TileRuleHeights window;
        TerrainModifierSystem::BuildTileRuleHeights(placement, /*bakedTiles*/ nullptr, coord, heights, heightScale,
                                                    terrainOriginY, modifiers, 0, 0, maxX, maxZ, window);
        RuleRowWeights rowWeights;
        BakeWarningLatch layerClampWarnings;
        BakeWarningLatch unaddressableRulesWarnings;
        TerrainModifierSystem::ApplySplatModifiers(splatmap, heights.GetWidth(), heights.GetHeight(), window.View,
                                                   lattice, heightScale, modifiers, 0, 0, maxX, maxZ, rowWeights,
                                                   layerClampWarnings, unaddressableRulesWarnings);
    }

    // The step of the composed range's grid in bake samples (TerrainModifierSystem::ComposedRangeStride).
    static uint32 ComposedRangeStride(const TiledTerrainConfig& config)
    {
        return TerrainModifierSystem::ComposedRangeStride(config);
    }

    // The composed range of a tiled terrain on the grid (TerrainModifierSystem::ComposedNormalizedRange).
    static std::optional<TerrainHeightRange> ComposedNormalizedRange(const TiledTerrainPlacement& placement,
                                                                     float32 heightScale, float32 terrainOriginY,
                                                                     const std::vector<ResolvedModifier>& modifiers,
                                                                     JobSystem::WorkStealingThreadPool* pool)
    {
        return TerrainModifierSystem::ComposedNormalizedRange(placement, heightScale, terrainOriginY, modifiers, pool);
    }
};
} // namespace GameEngine::TerrainECS
