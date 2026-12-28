#pragma once

#include "Mathematics/Vector3.h"
#include "Particles/Processors/ParticleProcessorTypes.h"
#include "Types/Types.h"

namespace GameEngine::Particles
{
struct ParticleProcessorDescriptor;

enum class ParticleCollisionSource : uint8
{
    /// An infinite plane in world space.
    Plane,
    /// A swept query against the physics world.
    Physics,
    /// A solid sphere around a place of an anchor. A tick tests the particle's path against the sphere's own, from where
    /// each begins the tick to where it ends it.
    Sphere
};

/// Bounces particles off a plane, the physics world or a sphere and raises Collision event rules.
struct ParticleCollisionParameters
{
    ParticleCollisionSource Source = ParticleCollisionSource::Plane;
    Mathematics::Vector3 PlaneNormal{0.0f, 1.0f, 0.0f};
    /// Signed distance of the plane from the world origin along its normal.
    float PlaneOffset = 0.0f;
    /// Contact radius as a multiple of particle size.
    float Radius = 1.0f;
    /// Fraction of the normal speed kept after contact.
    float Bounce = 0.0f;
    /// Fraction of the whole velocity lost at contact; with no bounce, 1 settles the particle.
    float Damping = 0.0f;
    bool KillOnContact = false;
    /// Physics layers the sweep hits.
    uint32 LayerMask = 0xFFFFFFFFu;
    /// Whose space the sphere's Center is in.
    ParticleAnchor Anchor = ParticleAnchor::Emitter;
    Mathematics::Vector3 Center{};
    /// Radius of the sphere in world units, whatever the scale of the emitter or the anchor.
    float SphereRadius = 0.25f;
};

/// The registered "collision" processor.
const ParticleProcessorDescriptor& ParticleCollisionProcessor();
} // namespace GameEngine::Particles
