#pragma once

#include "Ocean/OceanSurfaceMaterial.h"

#include <cstddef>

namespace GameEngine::Ocean
{

/// The index of the registration of `program` with `passKeywords & kOceanSurfacePassKeywords`, below
/// kOceanSurfaceRegistrationCount.
std::size_t OceanSurfaceRegistrationIndex(Rendering::MaterialKeyword passKeywords, OceanSurfaceProgram program);

/// The surface has a hole where its clip state is above this (ocean_surface.glsl).
inline constexpr float kOceanClippedAbove = 0.5f;

/// The program that draws the holes of a view. `clipCascadeBound`: the draw binds the clip cascade, so a clip source
/// exists. `defaultClipState`: the clip state outside each source (OceanParamsGPU::DefaultClippingState).
constexpr OceanSurfaceProgram NeededOceanSurfaceProgram(bool clipCascadeBound, float defaultClipState)
{
    return clipCascadeBound || defaultClipState > kOceanClippedAbove ? OceanSurfaceProgram::Clipped
                                                                    : OceanSurfaceProgram::Open;
}

} // namespace GameEngine::Ocean
