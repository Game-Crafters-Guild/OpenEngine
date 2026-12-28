#pragma once

#include "TerrainRowBands.h"
#include "Types/Types.h"

#include <span>
#include <vector>

namespace JobSystem { class WorkStealingThreadPool; }

namespace GameEngine::TerrainECS
{

struct ResolvedModifier;
struct TerrainGrassField;
struct TerrainGrassLattice;

// The texels of some rects of a grass field, composed apart from the live field: a job composes them, and the frame
// thread writes them into the field (WriteTerrainGrassPatches).
struct TerrainGrassPatches
{
    // Inclusive, and no two share a texel. The request writes them.
    std::vector<BakeBandRegion> Rects;
    // The channels the live field holds when the request is made.
    bool FieldHasPixels = false;
    bool FieldHasDarkening = false;
    // The texels of the rects, one rect after the other, row by row.
    std::vector<uint8> Pixels;
    std::vector<uint8> GroundDarkening; // empty when neither the field nor a region darkens the ground
    // A whole neutral channel for a field that holds none, made here because it can have millions of texels. Empty
    // when the field holds the channel or the patches hold no nonneutral texel of it.
    std::vector<uint8> NeutralPixels;
    std::vector<uint8> NeutralDarkening;
};

// Composes the texels of `patches.Rects` through the ordered regions (row bands across `jobs` when given). Legal on a
// pool worker.
void ComposeTerrainGrassPatches(TerrainGrassPatches& patches, const TerrainGrassLattice& lattice,
                                std::span<const ResolvedModifier> modifiers, JobSystem::WorkStealingThreadPool* jobs);

// Writes composed patches into the field they were requested for. Moves its version when a texel changed, and its upload
// rect grows by the rects that changed. The field has not changed since the request.
void WriteTerrainGrassPatches(TerrainGrassPatches& patches, TerrainGrassField& field);

} // namespace GameEngine::TerrainECS
