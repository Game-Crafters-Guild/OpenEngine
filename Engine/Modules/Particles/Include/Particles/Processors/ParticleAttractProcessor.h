#pragma once

#include "Mathematics/Vector3.h"
#include "Particles/ParticleValue.h"
#include "Particles/Processors/ParticleProcessorTypes.h"
#include "Types/Types.h"

namespace GameEngine::Particles
{
struct ParticleProcessorDescriptor;

/// What an Attract processor pulls toward.
enum class ParticleAttractShape : uint8
{
    Point,
    /// The endless line through the center along the axis: the pull has no part along it.
    Line
};

/// How the pull changes with the distance from the center, from the core's edge outward.
enum class ParticleFalloff : uint8
{
    Constant,
    /// Fades evenly to nothing at the radius.
    Linear,
    /// Strength times core radius over distance.
    Inverse,
    /// Strength times the square of core radius over distance: gravity.
    InverseSquare
};

/// Accelerates particles toward a point or a line, or away from it: gravity wells, magnets, blasts. Distances and
/// the strength are in world units, whatever the scale of the emitter or the anchor.
struct ParticleAttractParameters
{
    /// Whose space Center and Axis are in.
    ParticleAnchor Anchor = ParticleAnchor::Emitter;
    ParticleAttractShape Shape = ParticleAttractShape::Point;
    Mathematics::Vector3 Center{};
    Mathematics::Vector3 Axis{0.0f, 1.0f, 0.0f};
    ParticleValueInput Input{};
    /// Units per second squared at the core's edge, the most that the pull reaches; negative pushes away.
    ParticleValue Strength{10.0f};
    ParticleFalloff Falloff = ParticleFalloff::Constant;
    /// Particles farther away than this are left alone.
    float Radius = 10.0f;
    /// Inside this distance the pull eases to nothing at the center. A strength that is too much for the tick rate has a
    /// wider core, so a particle does not gain speed at every pass. Each processor has its own limit.
    float CoreRadius = 0.25f;
};

/// The registered "attract" processor.
const ParticleProcessorDescriptor& ParticleAttractProcessor();
} // namespace GameEngine::Particles
