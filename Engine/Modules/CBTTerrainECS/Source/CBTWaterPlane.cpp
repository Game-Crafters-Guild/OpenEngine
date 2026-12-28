#include "CBTTerrainECS/CBTWaterPlane.h"

#include "CBTTerrain/CBTLayout.h"
#include "Ocean/OceanSeabedVisibility.h"

#include <algorithm>

namespace GameEngine::CBTTerrainECS
{

CBTWaterPlane ResolveOceanWaterPlane(float seaLevel, float visibleDepthM, const Ocean::OceanSeabedCover& cover)
{
    const float shoreSlackM = CBTTerrain::kCBTWaterShoreSlackM;
    const float visibleM = std::max(visibleDepthM, shoreSlackM);
    if (cover.FaintPathM > 0.0f)
    {
        // The cover's floor lies under the sea level, so the seabed past the visible depth lies less deep under it.
        const float opaqueDepthM = std::max(cover.SurfaceFloorY - seaLevel + visibleM, shoreSlackM);
        return {CBTWaterPlaneSource::Ocean, cover.SurfaceFloorY,   cover.FaintPathM,      kCBTSubmergedCoarsen,
                shoreSlackM,                cover.RefractionReach, cover.SteepestRayDrop, opaqueDepthM};
    }
    return {CBTWaterPlaneSource::Ocean, seaLevel, 0.0f, kCBTSubmergedCoarsen, visibleM, 0.0f, 0.0f, visibleM};
}

} // namespace GameEngine::CBTTerrainECS
