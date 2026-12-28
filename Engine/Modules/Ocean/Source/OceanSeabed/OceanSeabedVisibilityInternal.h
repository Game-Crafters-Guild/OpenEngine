#pragma once

#include "Ocean/OceanRecentMaximum.h"
#include "Ocean/OceanSeabedVisibility.h"
#include "Ocean/OceanTypes.h"

#include <chrono>

namespace GameEngine::Rendering
{
struct CameraData;
}

namespace GameEngine::Ocean
{

// The share of the seabed's color, in every channel, at or below which the seabed reads as deep water through the
// surface's depth fog. The CBT terrain refines such seabed coarser: its shape is still faintly seen.
inline constexpr float32 kOceanSeabedFaintTransmittance = 0.02f;
// The bound on the seabed's exposed luminance before caustics (a white bed in full sun, in each channel), and the
// steepest slope of one display channel in 8-bit codes per unit of exposed luminance: Neutral moves a
// channel above the least one with slope 1, and the sRGB toe encodes 255 x 12.92 codes a unit.
inline constexpr float32 kOceanSeabedExposedLuminanceBound = 1.0f;
inline constexpr float32 kOceanSteepestDisplayCodesPerLuminance = 3295.0f;
// The window of the seabed floor's hold: a floor that moves restarts the terrain update.
inline constexpr std::chrono::seconds kOceanSeabedFloorHold{10};

// The wave bound (m, rounded up to whole meters) for the seabed floor at `now`: the largest that `hold` took over the
// last one to two kOceanSeabedFloorHold. So the floor falls at once and rises only after a hold.
float32 OceanSeabedHeldWaveBound(OceanRecentMaximum& hold, float32 waveBoundM,
                                 OceanRecentMaximum::Clock::time_point now);

// The share of the seabed's color past which the terrain draws no seabed. The bed adds at most share x bound x the
// brightest caustics to each channel of the water, which moves that channel's display code by that x the steepest
// slope: the share keeps that under one code.
float32 OceanSeabedHiddenTransmittance(const OceanParamsGPU& params);

// The shortest eye-depth water path (m) at which the surface's depth fog lets through at most `transmittance` of the
// seabed's color in every channel (WaterDepthFogAlpha x WaterShallowFogScale in Water/water_shading.glsl). Infinity
// when the fog never gets there: a channel with no density, or a linear or smooth falloff that ends first.
float32 OceanSeabedHiddenPathM(const OceanParamsGPU& params, float32 transmittance);

// The cover of a surface within `waveBoundM` of the sea level for a perspective `camera`; its floor is the sea level
// less the bound in whole meters. No cover when the lowest point of the near plane, `nearM` ahead, lies under
// kSurfaceCullClearance above `eyeCrestM`, the surface's highest rise over the sea level under the eye.
OceanSeabedCover OceanSeabedCoverOfCamera(const OceanParamsGPU& params, float32 waveBoundM, float32 eyeCrestM,
                                          float32 nearM, const Rendering::CameraData& camera);

} // namespace GameEngine::Ocean
