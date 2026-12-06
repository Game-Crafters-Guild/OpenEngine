#pragma once

#include <cstdint>

namespace GameEngine::CBTTerrainECS
{

// Where the water plane of the CBT classify comes from (CBTRenderFeature::BuildFrameParams).
enum class CBTWaterPlaneSource : uint8_t
{
    NotResolved,     // no frame built yet
    SwitchedOff,     // GE_CBT_WATER_PLANE=0
    NoWater,         // no ocean drawn and no authored sea level
    Ocean,           // the Ocean module's sea level
    TerrainSeaLevel, // the Terrain component's authored SeaLevel
};

// The water plane that the last built frame gave Kernel_Classify. With a plane, the seabed more than MarginM
// below SurfaceY splits and merges at SubmergedCoarsen times the pixel target. The kernels apply it on a planar
// domain only.
struct CBTWaterPlane
{
    CBTWaterPlaneSource Source = CBTWaterPlaneSource::NotResolved;
    float SurfaceY = 0.0f;         // world Y of the calm water surface (m)
    float MarginM = 0.0f;          // the seabed within this depth below the surface refines at full detail (m)
    float SubmergedCoarsen = 0.0f; // the threshold multiplier of the seabed below the margin

    bool HasPlane() const
    {
        return Source == CBTWaterPlaneSource::Ocean || Source == CBTWaterPlaneSource::TerrainSeaLevel;
    }
};

} // namespace GameEngine::CBTTerrainECS
