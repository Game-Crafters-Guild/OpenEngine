#pragma once

namespace GameEngine::TerrainGrass
{

// The wind kernel's per-frame parameters: the std140 mirror of GrassWindParamsBuffer in terrain_grass_wind.comp.
struct alignas(16) GrassWindParamsGPU
{
    float TimeSeconds = 0.0f; // ViewTemporalHistory::ResolveDeformationClock of the frame
    float Pad0 = 0.0f;
    float Pad1 = 0.0f;
    float Pad2 = 0.0f;
};
static_assert(sizeof(GrassWindParamsGPU) == 16);

} // namespace GameEngine::TerrainGrass
