#include "CoarseTileStandInSplat.h"
#include "TerrainECS/CoarseTileStandIn.h"

#include "TerrainECS/TerrainService.h"

#include "Core/CpuProfiler.h"

#include <algorithm>

namespace GameEngine::TerrainECS
{

bool CoarseTileStandIn::Matches(uint32 tileRes, float32 tileWorldSize, float32 heightScale,
                                uint64 heightfieldVersion) const
{
    return Heights.GetWidth() == tileRes && Heights.GetHeight() == tileRes &&
           Normalmap.size() == static_cast<size_t>(tileRes) * tileRes * 4u && TileWorldSize == tileWorldSize &&
           HeightScale == heightScale && HeightfieldVersion == heightfieldVersion;
}

void BuildCoarseTileStandIn(const Terrain::HeightfieldData& coarse, uint32 tileRes, float32 tileWorldSize,
                            float32 heightScale, CoarseTileStandIn& out)
{
    out = CoarseTileStandIn{};
    const uint32 coarseRes = coarse.GetWidth();
    if (coarseRes < 2 || coarse.GetHeight() != coarseRes || tileRes < 2)
        return;
    std::vector<float32> upsampled;
    UpsampleHeightfieldBilinear(coarse.GetRawSamples(), coarseRes, upsampled, tileRes);
    out.Heights.Resize(tileRes, tileRes, 0.0f);
    std::copy(upsampled.begin(), upsampled.end(), out.Heights.GetMutableSamples());
    uint32 normalW = 0;
    uint32 normalH = 0;
    GenerateNormalmapFromHeightfield(out.Heights, tileWorldSize, tileWorldSize, heightScale, out.Normalmap, normalW,
                                     normalH);
    out.TileWorldSize = tileWorldSize;
    out.HeightScale = heightScale;
}

namespace
{
// True when the stand-in's splat is `coarseSplat` upsampled to tileRes. The size guards the reader of tileRes^2 texels.
// std::equal compares the two lengths first, and two square RGBA8 splats of one length have one side.
bool HoldsSplatUpsampledFrom(const CoarseTileStandIn& standIn, std::span<const uint8> coarseSplat, uint32 tileRes)
{
    return standIn.Splatmap.size() == static_cast<size_t>(tileRes) * tileRes * 4u &&
           std::equal(coarseSplat.begin(), coarseSplat.end(), standIn.CoarseSplat.begin(), standIn.CoarseSplat.end());
}
} // namespace

void UpsampleCoarseSplatIntoStandIn(std::span<const uint8> coarseSplat, uint32 coarseSplatDim, uint32 tileRes,
                                    CoarseTileStandIn& out)
{
    out.Splatmap.clear();
    out.CoarseSplat.clear();
    if (coarseSplatDim < 2 || tileRes < 2 ||
        coarseSplat.size() != static_cast<size_t>(coarseSplatDim) * coarseSplatDim * 4u)
        return;
    UpsampleSplatmapBilinear(coarseSplat.data(), coarseSplatDim, out.Splatmap, tileRes);
    out.CoarseSplat.assign(coarseSplat.begin(), coarseSplat.end());
}

const uint8* CoarseSplatAtTileRes(const CoarseTileStandIn* standIn, std::span<const uint8> coarseSplat,
                                  uint32 coarseSplatDim, uint32 tileRes, std::vector<uint8>& scratch)
{
    if (standIn && HoldsSplatUpsampledFrom(*standIn, coarseSplat, tileRes))
        return standIn->Splatmap.data();
    GE_CPU_PROFILE_SCOPE("Terrain.CoarseSplatUpsample");
    UpsampleSplatmapBilinear(coarseSplat.data(), coarseSplatDim, scratch, tileRes);
    return scratch.data();
}

} // namespace GameEngine::TerrainECS
