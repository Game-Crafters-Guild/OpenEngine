#pragma once

#include "Types/Types.h"

#include <span>
#include <vector>

namespace GameEngine::TerrainECS
{

struct ResolvedModifier;
struct TerrainGrassField;

// The lattice of a grass field in the bake frame of its terrain: Width x Height samples that span SizeX x SizeZ meters
// from (OriginX, OriginZ).
struct TerrainGrassLattice
{
    uint32 Width = 0;
    uint32 Height = 0;
    float32 SizeX = 0.0f;
    float32 SizeZ = 0.0f;
    float32 OriginX = 0.0f;
    float32 OriginZ = 0.0f;
    // The exact world position of each column and row (FillExactGridAxes, or the page lattice's). A sample past the near
    // band evaluates each region in its own frame from them. Empty only for a lattice inside the near band, where every
    // sample evaluates at its frame value.
    std::span<const float64> ExactX;
    std::span<const float64> ExactZ;
};

// Composes the texels of a grass field from neutral through the ordered regions. A texel depends only on its position
// and the regions, so rows compose in any order, on any thread, with the same bytes. One composer serves one thread.
class TerrainGrassRowComposer
{
public:
    TerrainGrassRowComposer(const TerrainGrassLattice& lattice, std::span<const ResolvedModifier> modifiers);

    // Composes the columns [minX, maxX] of row `z` into `pixels` (kTerrainGrassFieldChannels bytes a texel) and, when
    // it is not null, the Darken Ground scale into `darkening` (one byte a texel).
    void ComposeRow(int32 z, int32 minX, int32 maxX, uint8* pixels, uint8* darkening);

private:
    struct RowModifier
    {
        const ResolvedModifier* Mod = nullptr;
        bool InBand = true; // its box is in the near band: it evaluates at the frame values
    };

    TerrainGrassLattice m_Lattice;
    std::span<const ResolvedModifier> m_Modifiers;
    // The regions whose Z extent holds the current row, in stack order. A scene can hold hundreds of regions while a
    // row crosses a few.
    std::vector<RowModifier> m_RowModifiers;
};

// What writing rows did to a field: the change in its counts of nonneutral texels and whether a texel changed.
struct TerrainGrassWrite
{
    int64 NonNeutralDelta = 0;
    int64 NonNeutralDarkeningDelta = 0;
    bool Changed = false;

    void Add(const TerrainGrassWrite& other)
    {
        NonNeutralDelta += other.NonNeutralDelta;
        NonNeutralDarkeningDelta += other.NonNeutralDarkeningDelta;
        Changed = Changed || other.Changed;
    }
};

// Writes `count` composed texels into row `z` of `field` from column `minX`. A null `pixels` or `darkening` leaves that
// channel. Does not write the counts and the version of the field: disjoint rows are written on several threads.
TerrainGrassWrite WriteTerrainGrassRow(TerrainGrassField& field, int32 z, int32 minX, uint32 count, const uint8* pixels,
                                       const uint8* darkening);

// Adds `write` to the counts of `field` and frees a channel that holds no nonneutral texel.
void FinishTerrainGrassWrite(TerrainGrassField& field, const TerrainGrassWrite& write);

// True when a region of the stack can darken the ground. Without one every texel's Darken Ground
// scale stays 1, so a field without a darkening channel needs none.
bool AnyRegionDarkensGround(std::span<const ResolvedModifier> modifiers);

} // namespace GameEngine::TerrainECS
