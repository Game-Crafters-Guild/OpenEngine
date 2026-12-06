#pragma once

#include "Mathematics/Interpolation.h"
#include "Mathematics/WorldPosition.h"
#include "Noise/FractalNoise.h"
#include "Noise/Gradient/GradientNoise2D.h"
#include "Types/Types.h"

namespace GameEngine::TerrainECS
{

// The field a surface rule's Noise condition bands: the engine's gradient-noise basis at
// unit amplitude, remapped from its roughly [-1,1] range into [0,1] so a band can be
// authored against a fixed domain. ONE octave — a condition wants broad blotches to break
// up a material edge, not a heightfield's detail; a second scale is a second condition.
//
// This calls the lattice DIRECTLY where the bake calls FBMNoise2D(..., 1.0f, 1, seed, ...).
// The two are bit-identical rather than merely equivalent: at octaves = 1 the fBM loop runs
// exactly one iteration, so it reduces to `GradientNoise2D(coordinate at frequency, seed)`
// scaled by 1.0f — and multiplying a float by 1.0f is the identity for every value, NaN and
// the infinities included.
//
// `point` is the texel in its bake frame, and `anchorCells` the frame anchor's split at
// `frequency` (NoiseAnchorCells2D::Split; value-initialized for the anchor 0), split once a row.
//
// The basis itself is shared (Engine/Modules/Noise) because three things must agree on it to
// the bit: this bake, the GPU height kernel's mirror in terrain_height_bake.comp, and the GPU
// splat kernel's mirror in terrain_surface_rules.glsl. Swept against the GLSL mirror by
// TerrainSurfaceRuleGpuParity.NoiseFieldMatchesExactly.
inline float32 SurfaceRuleNoiseSample(const Noise::NoiseAnchorCells2D& anchorCells, Mathematics::Vector2 point,
                                      float32 frequency, uint32 seed)
{
    const Noise::NoiseLatticeCoordinate2D coordinate =
        Noise::NoiseLatticeCoordinate2D::FromAnchorCells(anchorCells, point, frequency);
    return Math::Clamp01(Math::MulAdd(0.5f, Noise::GradientNoise2D(coordinate, seed), 0.5f));
}

// The planet's Noise field: the same contract (one octave, unit amplitude, [0, 1]) as 3D
// gradient noise at the planet-local position in meters, so a direction has one value on
// every face, chart and level.
inline float32 PlanetRuleNoiseSample(const Mathematics::WorldPosition& position, float32 frequency,
                                     uint32 seed)
{
    const Noise::NoiseSample3D noise = Noise::FractalNoise3D(position, frequency, 1u, 1.0f, seed);
    return Math::Clamp01(Math::MulAdd(0.5f, noise.Value, 0.5f));
}

} // namespace GameEngine::TerrainECS
