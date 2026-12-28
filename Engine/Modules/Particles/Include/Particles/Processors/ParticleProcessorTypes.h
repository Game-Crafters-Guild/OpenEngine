#pragma once

#include "Types/Types.h"

namespace GameEngine::Particles
{

/// The space a processor's vectors are authored in. Simulation is the space particles are stored
/// in: world space, or emitter-local space when the emitter simulates locally.
enum class ParticleSpace : uint8
{
    Simulation,
    World,
    Local
};

/// The space a processor's place and axis are given in: the emitter's, the world's, or that of the entity in one of
/// the emitter's target slots.
enum class ParticleAnchor : uint8
{
    Emitter,
    World,
    Target1,
    Target2,
    Target3,
    Target4
};

/// How a Property processor combines its value with the basis.
enum class ParticleOperation : uint8
{
    Set,
    Add,
    Multiply
};

} // namespace GameEngine::Particles
