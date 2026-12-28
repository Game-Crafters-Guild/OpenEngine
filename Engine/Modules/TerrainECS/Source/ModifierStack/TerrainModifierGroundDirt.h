#pragma once

#include "Mathematics/WorldBounds.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::TerrainECS
{

class TerrainBakeFrame;
struct BakeBandRegion;

// A box of ground on X and Z in the bake frame of one terrain. A side is infinite for a global modifier.
struct GroundBox
{
    float32 MinX = 0.0f;
    float32 MinZ = 0.0f;
    float32 MaxX = 0.0f;
    float32 MaxZ = 0.0f;
};

// The ground a change of the modifier stack touches, in the bake frame of one terrain (GroundDirt::InFrame).
struct FrameGroundDirt
{
    std::vector<GroundBox> Boxes; // they can overlap

    bool Any() const { return !Boxes.empty(); }
    // The box around every box. Call it only when Any() is true.
    GroundBox Bounds() const;
};

// The ground a change of the modifier stack touches, in world meters: one box for each place, never one box around
// places that lie apart.
struct GroundDirt
{
    std::vector<Mathematics::WorldBounds> Boxes; // Y unused; they can overlap

    bool Any() const { return !Boxes.empty(); }
    // Adds a box. An inverted box, the bounds of a modifier with no curve, covers no ground and adds nothing.
    void Add(const Mathematics::WorldBounds& box);
    // The boxes in `frame`: each side minus the frame's anchor, rounded outward to 32 bits. Near the origin a side of
    // a 32-bit box keeps its value; an infinite side stays infinite.
    FrameGroundDirt InFrame(const TerrainBakeFrame& frame) const;
};

// A lattice of Width x Height samples that span SizeX x SizeZ meters from (OriginX, OriginZ) in a bake frame.
struct GroundLattice
{
    float32 OriginX = 0.0f;
    float32 OriginZ = 0.0f;
    float32 SizeX = 0.0f;
    float32 SizeZ = 0.0f;
    uint32 Width = 0;
    uint32 Height = 0;
};

// Appends the samples of `lattice` under each box of `dirt`, grown by `pad` samples on each side. A box farther than
// `reach` samples from the lattice adds none. The rects can overlap.
void AppendSampleRects(const FrameGroundDirt& dirt, const GroundLattice& lattice, int32 pad, int32 reach,
                       std::vector<BakeBandRegion>& rects);

} // namespace GameEngine::TerrainECS
