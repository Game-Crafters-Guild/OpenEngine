#pragma once

#include <cstdint>

namespace GameEngine::Ocean
{
struct OceanSeabedCover;
}

namespace GameEngine::CBTTerrainECS
{

// Where the water plane of the CBT classify comes from (CBTRenderFeature::BuildFrameParams).
enum class CBTWaterPlaneSource : uint8_t
{
    NotResolved,     // no frame built yet
    NoWater,         // no ocean drawn and no authored sea level
    Ocean,           // the Ocean module's sea level
    TerrainSeaLevel, // the Terrain component's authored SeaLevel
};

// The threshold multiplier of the seabed that the water hides: 8 x the pixel target, 1/64 the triangles. A facet of
// about 64 px at TPE 8 still finds a rise inside it and gives the water's depth fog a smooth depth buffer.
inline constexpr float kCBTSubmergedCoarsen = 8.0f;

// The water plane of the last built frame for Kernel_Classify. On a planar domain, for an eye over SurfaceY, seabed
// ShoreDepthM under SurfaceY refines SubmergedCoarsen times coarser when the water is opaque, when it lies OpaqueDepthM
// under SurfaceY or behind view 0's eye plane, or when every refracted read reaches it past MarginM of eye depth.
struct CBTWaterPlane
{
    CBTWaterPlaneSource Source = CBTWaterPlaneSource::NotResolved;
    float SurfaceY = 0.0f;         // world Y of the water's lowest surface (m): the ocean's cover floor or the sea level
    float MarginM = 0.0f;          // the eye-depth path under SurfaceY past which the seabed shows faintly (m); 0 = opaque
    float SubmergedCoarsen = 0.0f; // the threshold multiplier of that seabed; 0 = the seabed refines at full detail
    float ShoreDepthM = 0.0f;      // the depth under SurfaceY within which the seabed refines at full detail (m)
    float RefractionReach = 0.0f;  // the most that the refraction turns a read ray: drop (m) a meter of eye depth
    float SteepestRayDrop = 0.0f;  // the most that a ray of view 0 drops (m) a meter of eye depth; 0 = no bound
    float OpaqueDepthM = 0.0f;     // the depth under SurfaceY past which no ray shows the seabed (m), with a MarginM

    bool HasPlane() const
    {
        return Source == CBTWaterPlaneSource::Ocean || Source == CBTWaterPlaneSource::TerrainSeaLevel;
    }
};

/// The water plane of an ocean whose calm surface lies at `seaLevel` for a view with `cover`
/// (Ocean::OceanRenderFeature::GetSeabedCover). The seabed `visibleDepthM` under the sea level refines coarser for an
/// eye over the sea level. With a cover, the seabed past its faint path also refines coarser.
CBTWaterPlane ResolveOceanWaterPlane(float seaLevel, float visibleDepthM, const Ocean::OceanSeabedCover& cover);

} // namespace GameEngine::CBTTerrainECS
