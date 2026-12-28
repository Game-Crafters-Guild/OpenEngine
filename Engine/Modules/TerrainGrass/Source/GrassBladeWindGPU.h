#pragma once

#include "Types/Types.h"

#include <cstddef>

namespace GameEngine::TerrainGrass
{

// One blade's wind for one frame: the std430 mirror of GrassBladeWind in grass_blade_wind.glsl, written by
// terrain_grass_wind.comp and read by terrain_grass_vertex_modifier.glsl.
struct GrassBladeWindGPU
{
    float LeanX = 0.0f;
    float LeanZ = 0.0f;
    float Gate = 0.0f;
    uint32 GustAndRestDir = 0; // grass_blade_wind.glsl owns the packing
    float PrevLeanX = 0.0f;    // the lean at the clock of the view's previous frame
    float PrevLeanZ = 0.0f;
};
static_assert(sizeof(GrassBladeWindGPU) == 24u);
static_assert(offsetof(GrassBladeWindGPU, GustAndRestDir) == 12u);
static_assert(offsetof(GrassBladeWindGPU, PrevLeanX) == 16u);

} // namespace GameEngine::TerrainGrass
