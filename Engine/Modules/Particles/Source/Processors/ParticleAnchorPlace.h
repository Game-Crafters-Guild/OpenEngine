#pragma once

#include "Mathematics/Vector3.h"
#include "Particles/ParticleProcessor/ParticleProcessorRegistry.h"
#include "Particles/Processors/ParticleProcessorTypes.h"

#include <optional>

namespace GameEngine::Particles
{
// A place and a direction of an anchor's space, in simulation space.
struct ParticleAnchorPlace
{
    Mathematics::Vector3 Point{};
    Mathematics::Vector3 Axis{};
};

// Where `point` and `axis` of the anchor's space are in `frame`, once for the whole batch. Nothing for a target slot
// with no entity, and for an axis that a scale leaves no direction in the world. On a planar emitter the place lies on the
// emitter's plane.
std::optional<ParticleAnchorPlace> PlaceOfAnchor(const ParticleEmitterFrame& frame, ParticleAnchor anchor,
                                                 const Mathematics::Vector3& point,
                                                 const Mathematics::Vector3& axis = {});

// The bit of the target slot that `anchor` names, 0 for an anchor that is no target.
uint32 AnchorTargetSlots(ParticleAnchor anchor);

// The anchor whose origin `driver` measures the distance to; nothing for a driver that is no distance.
std::optional<ParticleAnchor> AnchorOfDriver(ParticleDriver driver);

// What a driver measures a distance to, in the world: a scale of zero has no way back into Local Space.
struct ParticleDistanceFrame
{
    Mathematics::Vector3 Origin{};
    // The unit direction across the plane of a planar emitter, which has no part in the distance; zero for the others.
    Mathematics::Vector3 Across{};
};

// Nothing for a target slot with no entity, and for a driver that is no distance.
std::optional<ParticleDistanceFrame> DistanceFrameOf(const ParticleEmitterFrame& frame, ParticleDriver driver);
} // namespace GameEngine::Particles
