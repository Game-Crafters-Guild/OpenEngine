#pragma once

#include "Types/Types.h"

namespace GameEngine::Ocean
{

struct OceanParamsGPU;

// The water that covers the seabed from one camera, for OceanSeabedCoverHidesBox in Ocean/ocean_seabed_cover.glsl.
// Each path is an eye-depth difference under SurfaceFloorY, as the surface's depth fog measures it; 0 hides nothing.
struct OceanSeabedCover
{
    float32 SurfaceFloorY = 0.0f;   // the lowest world Y that the displaced surface reaches (m)
    float32 FaintPathM = 0.0f;      // the path past which the seabed shows kOceanSeabedFaintTransmittance (m)
    float32 HiddenPathM = 0.0f;     // the path past which the seabed shows OceanSeabedHiddenTransmittance (m)
    float32 RefractionReach = 0.0f; // the most that the refraction turns a read ray: drop (m) a meter of eye depth
    float32 SteepestRayDrop = 0.0f; // the most that a ray of the camera drops (m) a meter of eye depth; 0 = none drops
};

// The deepest result of OceanSeabedVisibleDepthM (m): no fog setting the inspector allows shows the seabed past it.
inline constexpr float32 kOceanSeabedVisibleDepthMaxM = 100.0f;

/// How deep (m, vertically under the calm surface) the seabed stays visible through this ocean seen from above, for
/// a camera that has no seabed cover: the largest of the fog density's Beer-Lambert depth to
/// kOceanSeabedFaintTransmittance on the least absorbed channel, an authored fog end, and the shallow clarity window.
float32 OceanSeabedVisibleDepthM(const OceanParamsGPU& params);

} // namespace GameEngine::Ocean
