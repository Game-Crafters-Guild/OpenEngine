#pragma once

#include "TerrainECS/GrassWindVolumeRing.h"
#include "Types/Types.h"

#include <cstddef>

namespace GameEngine::TerrainGrass
{

// The wind kernel's per-frame parameters: the std140 mirror of GrassWindParamsBuffer in terrain_grass_wind.comp.
struct alignas(16) GrassWindParamsGPU
{
    float TimeSeconds = 0.0f;     // ViewTemporalHistory::ResolveDeformationClock of the frame
    float PrevTimeSeconds = 0.0f; // the deformation clock of the view's previous rendered frame
    // 1 when the draws export a previous motion endpoint: the kernel resolves the previous lean. 0: the previous
    // lean is the lean.
    uint32 ResolvePrevious = 0;
    uint32 VolumeMask = 0; // bit 0 for the current slot, bit 1 for the previous slot
    GrassSceneWind Scene{};
    GrassSceneWind PrevScene{};
};
static_assert(sizeof(GrassSceneWind) == 128);
static_assert(offsetof(GrassSceneWind, Seed) == 16);
static_assert(offsetof(GrassSceneWind, Profile) == 32);
static_assert(offsetof(GrassSceneWind, Planet) == 112);
static_assert(sizeof(GrassWindParamsGPU) == 272);
static_assert(offsetof(GrassWindParamsGPU, VolumeMask) == 12);
static_assert(offsetof(GrassWindParamsGPU, Scene) == 16);
static_assert(offsetof(GrassWindParamsGPU, PrevScene) == 144);

} // namespace GameEngine::TerrainGrass
