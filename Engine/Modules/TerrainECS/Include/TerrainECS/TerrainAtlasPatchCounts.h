#pragma once

#include "Types/Types.h"

namespace GameEngine::TerrainECS
{

/// What the atlas patch of one tiled terrain did in its newest extraction frame. TerrainExtractionSystem
/// sets the counts to zero at the start of each atlas frame, so a parked camera reads all zeros. A terrain
/// that renders through the unified textures keeps all zeros.
struct TerrainAtlasPatchCounts
{
    /// Whole-slot packs of a tile from its coarse stand-in (height, normal and splat).
    uint32 CoarsePacks = 0;
    /// Whole-slot packs of a Full tile from its own maps (height, normal and splat).
    uint32 FullPacks = 0;
    /// Slot packs of the splat alone.
    uint32 SplatOnlyPacks = 0;
    /// Slot packs of a coarse splat that took the stand-in's splat, upsampled by the Coarse job, not by the frame.
    uint32 CoarseSplatsFromStandIn = 0;
    /// Upload buffers the patch created: the slot maps, the sculpt edit regions, the edge normal strips of
    /// the Full neighbors of a Full pack, and the coarse field.
    uint32 UploadBuffersCreated = 0;
    /// Bytes the patch copied into those upload buffers.
    uint64 BytesStaged = 0;
    /// Rebuilds of the out-of-window coarse field (height, splat and normal): 0 or 1.
    uint32 CoarseFieldRebuilds = 0;
};

} // namespace GameEngine::TerrainECS
