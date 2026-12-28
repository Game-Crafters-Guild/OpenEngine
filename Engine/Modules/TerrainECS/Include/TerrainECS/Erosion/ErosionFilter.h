// SPDX-License-Identifier: MPL-2.0
//
// Erosion filter, from the technique "Fast and Gorgeous Erosion Filter" by Rune
// Skovbo Johansen (https://blog.runevision.com/2026/03/fast-and-gorgeous-erosion-filter.html),
// lineage Clay John 2018 / Felix Westin 2023 / Johansen 2026.
// Adapted here as an additive offset over the engine's own fBM basis, with an
// analytic gradient and an authorable edge-rounding knob; the modifications are
// listed in ThirdParty/RunevisionErosionFilter/UPSTREAM.md.
//
// MPL v2 covers this file and ErosionFilter.cpp and nothing else — every
// modification to the technique stays inside the pair. Including this header
// does not place the including file under MPL. The fBM basis this filter carves
// is the engine's own (Engine/Modules/Noise) and stays under the engine's
// licence; calling it from here does not extend MPL to it.

#pragma once

#include "Types/Types.h"

namespace GameEngine::Noise
{
struct NoiseFramePoint2D;
}

namespace GameEngine::TerrainECS::Erosion
{

// Erosion block parameters, mirroring TerrainNoiseEffect's Erosion* fields one
// for one and named so they lift onto a standalone erosion component without a
// rename. TerrainNoiseEffect owns the authoring defaults; this struct carries
// none deliberately, because it is stored inside a union whose other members
// would leave it indeterminate — a value-initialized ErosionParams must mean
// "disarmed", and all-zero Strength is exactly that.
struct ErosionParams
{
    // 0 disables the filter. Callers take the untouched fBM path in that case,
    // which is what makes strength 0 byte-identical to a pre-erosion bake.
    float32 Strength;

    uint32 Octaves;

    // Multiplier on the base noise frequency: where the first gully octave sits
    // relative to the terrain it carves.
    float32 Frequency;

    // How tightly the finer octaves stay confined to already-steep ground.
    // Below 1 tightens the confinement; 1 is none; above 1 opens it up.
    float32 Detail;

    // How strongly a gully's own slope steers the next octave's flow direction.
    // This is what makes gullies branch rather than repeat.
    float32 GullyWeight;

    // How the finer gullies branch. 0 = they run straight and meet the coarser
    // ones at sharp angles. 1 = they bend and curl where they branch off,
    // and fewer of them reach the coarser ridges.
    float32 EdgeRounding;

    // How completely gullies fade out at peaks and valleys, where the flow
    // direction is undefined and unfaded stripes read as noise.
    float32 Fade;
};

// fBM with the erosion filter applied, a pure function of the frame point. It is
// the plain fBM when params.Strength <= 0; callers skip the call in that case.
float32 ErodedFBMNoise2D(const Noise::NoiseFramePoint2D& point, float32 frequency, float32 amplitude,
                         uint32 octaves, uint32 seed, float32 lacunarity, float32 persistence,
                         const ErosionParams& params);

} // namespace GameEngine::TerrainECS::Erosion
