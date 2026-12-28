#include "Particles/Processors/ParticleOrbitProcessor.h"

#include "Processors/ParticleAnchorPlace.h"
#include "Processors/ParticleBuiltInProcessors.h"
#include "Processors/ParticleProcessorOptions.h"
#include "Processors/ParticleValueSamples.h"

#include <cmath>

GE_REFLECT(GameEngine::Particles::ParticleOrbitParameters, Axis, Input, Radial, Tangential, Axial, Anchor,
           Center);

namespace GameEngine::Particles
{
namespace
{
using Mathematics::Vector3;
using Parameters = ParticleOrbitParameters;

constexpr float kMinimumLength = 1e-6f;

bool UsesCurves(const void* parameters)
{
    const auto& settings = *static_cast<const Parameters*>(parameters);
    return settings.Radial.UsesCurve() || settings.Tangential.UsesCurve() || settings.Axial.UsesCurve();
}

constexpr ParticleParameterField kFields[] = {
    {.Name = "Anchor", .Label = "Anchor", .Tooltip = "What the axis moves and turns with: the emitter, nothing, or the entity in a target slot of the emitter", .Kind = ParticleParameterKind::Enum, .Options = kParticleAnchorOptions},
    {.Name = "Center", .Label = "Center", .Tooltip = "A point the axis goes through, in the space of the anchor", .Kind = ParticleParameterKind::Vector3, .ComponentLabels = kParticleVectorLabels},
    {.Name = "Axis", .Label = "Axis", .Tooltip = "Axis the particles turn around, in the space of the anchor", .Kind = ParticleParameterKind::Vector3, .ComponentLabels = kParticleVectorLabels},
    {.Name = "Input", .Label = "Curve Input", .Tooltip = "What the curves are evaluated at", .Kind = ParticleParameterKind::ValueInput, .Visible = UsesCurves},
    {.Name = "Radial", .Label = "Radial", .Tooltip = "Acceleration away from the axis; negative pulls towards it", .Kind = ParticleParameterKind::Value},
    {.Name = "Tangential", .Label = "Tangential", .Tooltip = "Acceleration around the axis", .Kind = ParticleParameterKind::Value},
    {.Name = "Axial", .Label = "Lift", .Tooltip = "Acceleration along the axis; negative pulls the other way", .Kind = ParticleParameterKind::Value},
};

void Validate(const ParticleValidationContext& context)
{
    if (static_cast<const Parameters*>(context.Parameters)->Axis.Length() < kMinimumLength)
        context.Error("The orbit needs an axis");
}

uint32 TargetSlots(const void* parameters)
{
    return AnchorTargetSlots(static_cast<const Parameters*>(parameters)->Anchor);
}

void Execute(ParticleProcessorContext& context)
{
    const auto& parameters = context.Params<Parameters>();
    // The axis and its center once per batch, in simulation space.
    auto place = PlaceOfAnchor(context.Emitter, parameters.Anchor, parameters.Center, parameters.Axis);
    // An orbit around the emitter goes on where the emitter's scale leaves the axis no direction.
    if (!place && parameters.Anchor == ParticleAnchor::Emitter)
    {
        place = PlaceOfAnchor(context.Emitter, parameters.Anchor, parameters.Center);
        place->Axis = context.Emitter.LocalToSimulationVector(parameters.Axis);
    }
    if (!place)
        return;
    const ParticleValue values[] = {parameters.Radial, parameters.Tangential, parameters.Axial};
    const auto samples = SampleParticleValues(context, parameters.Input, values);
    const auto positions = context.Channels.Positions();
    auto velocities = context.Channels.Velocities();
    const float dt = context.DeltaTime;
    const float length = place->Axis.Length();
    const Vector3 axis = length < kMinimumLength ? Vector3{0.0f, 1.0f, 0.0f} : place->Axis / length;
    for (size_t k = 0; k < context.Particles.size(); ++k)
    {
        const uint32 i = context.Particles[k];
        const Vector3 offset = positions[i] - place->Point;
        const Vector3 outward = offset - axis * Vector3::Dot(offset, axis);
        const float distance = outward.Length();
        Vector3 acceleration{};
        // On the axis no direction leads away from it, and only the lift acts.
        if (distance >= kMinimumLength)
        {
            const Vector3 radial = outward / distance;
            acceleration = radial * samples.Get(0, k) + Vector3::Cross(axis, radial) * samples.Get(1, k);
        }
        velocities[i] = velocities[i] + (acceleration + axis * samples.Get(2, k)) * dt;
    }
}
} // namespace

ParticleProcessorDescriptor MakeOrbitProcessorDescriptor()
{
    ParticleProcessorDescriptor descriptor;
    descriptor.Id = "orbit";
    descriptor.DisplayName = "Orbit";
    descriptor.Description = "Accelerates particles away from, around and along an axis: swirls, vortices and orbits";
    descriptor.IconClass = "particle-choice-loop";
    descriptor.Category = "Forces";
    descriptor.Stages = StageBit(ParticleStage::Update);
    descriptor.DefaultStage = ParticleStage::Update;
    descriptor.Reads = ChannelBits(ParticleChannel::Position, ParticleChannel::Velocity);
    descriptor.Writes = ChannelBit(ParticleChannel::Velocity);
    descriptor.TargetSlots = TargetSlots;
    descriptor.Validate = Validate;
    descriptor.Execute = Execute;
    BindParticleParameters<Parameters>(descriptor, kFields);
    return descriptor;
}

const ParticleProcessorDescriptor& ParticleOrbitProcessor()
{
    return FindBuiltInParticleProcessor("orbit");
}

} // namespace GameEngine::Particles
