#pragma once

#include "TerrainECS/CoarseTileStandIn.h"

#include <span>
#include <vector>

namespace GameEngine::TerrainECS
{

/// Upsamples `coarseSplat` (coarseSplatDim square, RGBA8) to tileRes into `out.Splatmap` and keeps the
/// bytes it came from. Leaves the splat empty when either size is below 2.
void UpsampleCoarseSplatIntoStandIn(std::span<const uint8> coarseSplat, uint32 coarseSplatDim, uint32 tileRes,
                                    CoarseTileStandIn& out);

/// A coarse tile's splat at tileRes: the stand-in's when it holds `coarseSplat` upsampled, else `coarseSplat`
/// upsampled into `scratch` on the calling thread. `standIn` may be null. Below a coarseSplatDim of 2 nothing is
/// upsampled, and `scratch` is returned as it was.
const uint8* CoarseSplatAtTileRes(const CoarseTileStandIn* standIn, std::span<const uint8> coarseSplat,
                                  uint32 coarseSplatDim, uint32 tileRes, std::vector<uint8>& scratch);

} // namespace GameEngine::TerrainECS
