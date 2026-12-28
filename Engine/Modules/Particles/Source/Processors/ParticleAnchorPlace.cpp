#include "Processors/ParticleAnchorPlace.h"

#include "Components/Rendering/Particles.h"
#include "Processors/ParticleProcessorOptions.h"

namespace GameEngine::Particles
{
using Mathematics::Vector3;

namespace
{
// Shortest axis, in the world, that still gives a direction.
constexpr float kMinimumAxisLength = 1e-6f;
constexpr uint32 kFirstTarget = static_cast<uint32>(ParticleAnchor::Target1);
static_assert(kParticleAnchorOptions.size() == kFirstTarget + Components::ParticleMaxTargets,
              "every target slot of an emitter has an anchor");

// The entity in the slot that `anchor` names; null for a slot with no entity.
const ParticleTargetFrame* FindTarget(const ParticleEmitterFrame& frame, ParticleAnchor anchor)
{
    const uint32 slot = static_cast<uint32>(anchor) - kFirstTarget;
    return slot < frame.Targets.size() && frame.Targets[slot].IsSet ? &frame.Targets[slot] : nullptr;
}

// Places a point and an axis of the anchor's space, without regard to the emitter's plane.
std::optional<ParticleAnchorPlace> PlaceInSpace(const ParticleEmitterFrame& frame, ParticleAnchor anchor,
                                                const Vector3& point, const Vector3& axis)
{
    if (anchor == ParticleAnchor::Emitter)
        return ParticleAnchorPlace{frame.LocalToSimulationPoint(point), frame.LocalToSimulationVector(axis)};
    if (anchor == ParticleAnchor::World)
    {
        const Vector3 world = Mathematics::WorldPosition::FromVector3(point) - frame.SimulationOrigin;
        return ParticleAnchorPlace{frame.WorldToSimulationPoint(world), frame.WorldToSimulationVector(axis)};
    }
    const ParticleTargetFrame* target = FindTarget(frame, anchor);
    if (!target)
        return std::nullopt;
    const auto toWorld = [target](const Vector3& vector)
    { return target->Axis[0] * vector.x + target->Axis[1] * vector.y + target->Axis[2] * vector.z; };
    return ParticleAnchorPlace{frame.WorldToSimulationPoint(toWorld(point) + target->Origin),
                               frame.WorldToSimulationVector(toWorld(axis))};
}
} // namespace

std::optional<ParticleAnchorPlace> PlaceOfAnchor(const ParticleEmitterFrame& frame, ParticleAnchor anchor,
                                                 const Vector3& point, const Vector3& axis)
{
    auto place = PlaceInSpace(frame, anchor, point, axis);
    if (place && axis.LengthSquared() > 0.0f && frame.SimulationToWorldVector(place->Axis).Length() < kMinimumAxisLength)
        return std::nullopt;
    if (place && frame.Planar)
        place->Point.z = frame.LocalSpace ? 0.0f : frame.Origin.z;
    return place;
}

uint32 AnchorTargetSlots(ParticleAnchor anchor)
{
    const uint32 value = static_cast<uint32>(anchor);
    return value < kFirstTarget ? 0u : 1u << (value - kFirstTarget);
}

std::optional<ParticleAnchor> AnchorOfDriver(ParticleDriver driver)
{
    switch (driver)
    {
    case ParticleDriver::DistanceToEmitter:
        return ParticleAnchor::Emitter;
    case ParticleDriver::DistanceToTarget1:
        return ParticleAnchor::Target1;
    case ParticleDriver::DistanceToTarget2:
        return ParticleAnchor::Target2;
    case ParticleDriver::DistanceToTarget3:
        return ParticleAnchor::Target3;
    case ParticleDriver::DistanceToTarget4:
        return ParticleAnchor::Target4;
    default:
        return std::nullopt;
    }
}

std::optional<ParticleDistanceFrame> DistanceFrameOf(const ParticleEmitterFrame& frame, ParticleDriver driver)
{
    const auto anchor = AnchorOfDriver(driver);
    if (!anchor)
        return std::nullopt;
    ParticleDistanceFrame distance{.Origin = frame.Origin};
    if (*anchor != ParticleAnchor::Emitter)
    {
        const ParticleTargetFrame* target = FindTarget(frame, *anchor);
        if (!target)
            return std::nullopt;
        distance.Origin = target->Origin;
    }
    if (frame.Planar)
    {
        const Vector3 normal = frame.LocalSpace ? Vector3::Cross(frame.Axis[0], frame.Axis[1]) : Vector3{0, 0, 1};
        const float length = normal.Length();
        distance.Across = length > kMinimumAxisLength ? normal / length : Vector3{0, 0, 1};
    }
    return distance;
}
} // namespace GameEngine::Particles
