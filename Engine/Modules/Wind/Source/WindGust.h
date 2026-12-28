#pragma once

#include "Mathematics/Vector2.h"
#include "Types/Types.h"

namespace GameEngine::Wind
{

// The numbers of the gust function. `Rendering/Shaders/Includes/wind_gust.glsl` holds the same numbers in the same
// expression order, and WindTests compares the two.
inline constexpr int32 kBroadOctaves = 4;
// Each octave turns the noise domain by 30 degrees and scales it by 1.93, so no octave repeats the
// lattice of the one before.
inline constexpr float32 kOctaveCosine = 0.86f * 1.93f;
inline constexpr float32 kOctaveSine = 0.50f * 1.93f;
// The detail octave: finer than the broad gusts, and it moves slower than the air.
inline constexpr float32 kDetailFrequency = 3.1f;
inline constexpr float32 kDetailTravel = 1.7f;
inline const Mathematics::Vector2 kDetailShift(17.0f, -9.0f);
// strength = kStrengthFloor + broad x kBroadWeight + detail x kDetailWeight, then clamped to [0, 1].
inline constexpr float32 kStrengthFloor = 0.28f;
inline constexpr float32 kBroadWeight = 0.62f;
inline constexpr float32 kDetailWeight = 0.10f;

// The broad gusts at `point`, in gust sizes: kBroadOctaves of simplex noise, each half the amplitude of
// the one before, in [0, 1].
float32 BroadGusts(Mathematics::Vector2 point, float32 seed);

/// The gust strength in [0, 1] at `point`, a ground position (world X, Z) in gust sizes, when the air
/// has moved `travel` gust sizes: layered simplex noise that moves downwind with the travel. Travel
/// accumulates per volume so a turn of the wind moves no gust. The GPU form is WindGustStrength in
/// `Engine/Modules/Rendering/Shaders/Includes/wind_gust.glsl`, in the same expression order.
float32 WindGustStrength(const Mathematics::Vector2& point, const Mathematics::Vector2& travel, float32 seed);

} // namespace GameEngine::Wind
