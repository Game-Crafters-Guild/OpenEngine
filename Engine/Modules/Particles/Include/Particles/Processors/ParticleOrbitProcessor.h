#pragma once

#include "Mathematics/Vector3.h"
#include "Particles/ParticleValue.h"
#include "Particles/Processors/ParticleProcessorTypes.h"

namespace GameEngine::Particles
{
struct ParticleProcessorDescriptor;

/// Accelerates particles away from an axis, around it and along it: swirls, vortices, orbits.
struct ParticleOrbitParameters
{
    /// The axis the particles turn around, in the space of Anchor.
    Mathematics::Vector3 Axis{0.0f, 1.0f, 0.0f};
    ParticleValueInput Input{};
    /// Units per second squared away from the axis; negative pulls towards it.
    ParticleValue Radial{0.0f};
    /// Units per second squared around the axis, in the direction of Axis cross the outward direction.
    ParticleValue Tangential{1.0f};
    /// Units per second squared along the axis.
    ParticleValue Axial{0.0f};
    /// Whose space Axis and Center are in.
    ParticleAnchor Anchor = ParticleAnchor::Emitter;
    /// A point the axis goes through.
    Mathematics::Vector3 Center{};
};

/// The registered "orbit" processor.
const ParticleProcessorDescriptor& ParticleOrbitProcessor();
} // namespace GameEngine::Particles
