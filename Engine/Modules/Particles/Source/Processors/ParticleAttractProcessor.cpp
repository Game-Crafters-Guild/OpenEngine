#include "Particles/Processors/ParticleAttractProcessor.h"

#include "Processors/ParticleAnchorPlace.h"
#include "Processors/ParticleBuiltInProcessors.h"
#include "Processors/ParticleProcessorOptions.h"
#include "Processors/ParticleValueSamples.h"

#include <algorithm>
#include <array>
#include <span>

GE_REFLECT(GameEngine::Particles::ParticleAttractParameters, Anchor, Shape, Center, Axis, Input, Strength, Falloff,
           Radius, CoreRadius);

namespace GameEngine::Particles
{
namespace
{
using Mathematics::Vector3;
using Parameters = ParticleAttractParameters;

// Shortest offset and axis that still give a direction.
constexpr float kMinimumLength = 1e-6f;
constexpr float kMinimumRadius = 0.001f;

// The most acceleration per unit of distance that a tick can follow, times the square of the longest tick. Above it a
// fast particle jumps over the center and gains speed at every pass. A pull that weakens outward needs the lower limit:
// a small gain near the center carries a particle far out.
constexpr float kStiffest = 0.1f;
constexpr float kStiffestWeakeningPull = 0.02f;

constexpr std::array<ParticleEnumOption, 2> kShapes = {{
    {"point", "Point", static_cast<uint32>(ParticleAttractShape::Point)},
    {"line", "Line", static_cast<uint32>(ParticleAttractShape::Line)},
}};

constexpr std::array<ParticleEnumOption, 4> kFalloffs = {{
    {"constant", "Constant", static_cast<uint32>(ParticleFalloff::Constant)},
    {"linear", "Linear", static_cast<uint32>(ParticleFalloff::Linear)},
    {"inverse", "Inverse", static_cast<uint32>(ParticleFalloff::Inverse)},
    {"inverseSquare", "Inverse Square", static_cast<uint32>(ParticleFalloff::InverseSquare)},
}};

bool UsesLine(const void* parameters)
{
    return static_cast<const Parameters*>(parameters)->Shape == ParticleAttractShape::Line;
}

bool UsesCurves(const void* parameters)
{
    return static_cast<const Parameters*>(parameters)->Strength.UsesCurve();
}

constexpr ParticleParameterField kFields[] = {
    {.Name = "Anchor", .Label = "Anchor", .Tooltip = "What the center moves and turns with: the emitter, nothing, or the entity in a target slot of the emitter", .Kind = ParticleParameterKind::Enum, .Options = kParticleAnchorOptions},
    {.Name = "Shape", .Label = "Pull Toward", .Tooltip = "The center itself, or the nearest point of an endless line through it", .Kind = ParticleParameterKind::Enum, .Options = kShapes},
    {.Name = "Center", .Label = "Center", .Tooltip = "Where the pull goes, in the space of the anchor", .Kind = ParticleParameterKind::Vector3, .ComponentLabels = kParticleVectorLabels},
    {.Name = "Axis", .Label = "Axis", .Tooltip = "Direction of the line, in the space of the anchor", .Kind = ParticleParameterKind::Vector3, .ComponentLabels = kParticleVectorLabels, .Visible = UsesLine},
    {.Name = "Input", .Label = "Curve Input", .Tooltip = "What the curves are evaluated at", .Kind = ParticleParameterKind::ValueInput, .Visible = UsesCurves},
    {.Name = "Strength", .Label = "Strength", .Tooltip = "Acceleration at the edge of the core, in units per second squared; negative pushes away", .Kind = ParticleParameterKind::Value},
    {.Name = "Falloff", .Label = "Falloff", .Tooltip = "How the pull weakens from the core outward: not at all, evenly to nothing at the radius, or by the distance or its square", .Kind = ParticleParameterKind::Enum, .Options = kFalloffs},
    {.Name = "Radius", .Label = "Radius", .Tooltip = "Distance the pull reaches, in units; particles farther away are left alone", .Kind = ParticleParameterKind::Float, .Minimum = kMinimumRadius},
    {.Name = "CoreRadius", .Label = "Core Radius", .Tooltip = "Distance inside which the pull eases to nothing, in units, so particles do not shoot out of the middle; wider when the strength is too much for the emitter's tick rate", .Kind = ParticleParameterKind::Float, .Minimum = kMinimumRadius},
};

void Validate(const ParticleValidationContext& context)
{
    if (UsesLine(context.Parameters) &&
        static_cast<const Parameters*>(context.Parameters)->Axis.Length() < kMinimumLength)
        context.Error("The line needs an axis");
}

uint32 TargetSlots(const void* parameters)
{
    return AnchorTargetSlots(static_cast<const Parameters*>(parameters)->Anchor);
}

// The share of the strength at `distance`, which is at most the radius: 1 at the core's edge.
float Share(const Parameters& parameters, float distance)
{
    if (distance <= parameters.CoreRadius)
        return distance / parameters.CoreRadius;
    const float closeness = parameters.CoreRadius / distance;
    switch (parameters.Falloff)
    {
    case ParticleFalloff::Linear:
        return (parameters.Radius - distance) / (parameters.Radius - parameters.CoreRadius);
    case ParticleFalloff::Inverse:
        return closeness;
    case ParticleFalloff::InverseSquare:
        return closeness * closeness;
    case ParticleFalloff::Constant:
    default:
        return 1.0f;
    }
}

void Execute(ParticleProcessorContext& context)
{
    const auto& parameters = context.Params<Parameters>();
    const auto& frame = context.Emitter;
    const float dt = context.DeltaTime;
    // Newborn particles pass with a tick length of 0: a force has nothing to add.
    if (dt <= 0.0f)
        return;
    const bool line = parameters.Shape == ParticleAttractShape::Line;
    const auto place = PlaceOfAnchor(frame, parameters.Anchor, parameters.Center, line ? parameters.Axis : Vector3{});
    if (!place)
        return;
    const Vector3 axis = line ? frame.SimulationToWorldVector(place->Axis).Normalize() : Vector3{};
    const auto samples = SampleParticleValues(context, parameters.Input, std::span(&parameters.Strength, 1));
    const auto positions = context.Channels.Positions();
    auto velocities = context.Channels.Velocities();
    // The limits widen the core of a pull or a push that is too strong for the tick rate. They stay the same while the
    // tick length changes: a core that changes under a passing particle adds speed.
    const float perStiffness = 1.0f / (frame.LongestTick * frame.LongestTick);
    const float mostPush = kStiffest * perStiffness;
    const float mostPull = parameters.Falloff == ParticleFalloff::Constant ? mostPush : kStiffestWeakeningPull * perStiffness;
    for (size_t k = 0; k < context.Particles.size(); ++k)
    {
        const uint32 i = context.Particles[k];
        Vector3 toward = frame.SimulationToWorldVector(place->Point - positions[i]);
        if (line)
            toward = toward - axis * Vector3::Dot(toward, axis);
        const float distance = toward.Length();
        if (distance < kMinimumLength || distance > parameters.Radius)
            continue;
        // Acceleration per unit of distance: `toward` is not normalized.
        const float pull = std::clamp(samples.Get(0, k) * Share(parameters, distance) / distance, -mostPush, mostPull);
        velocities[i] = velocities[i] + frame.WorldToSimulationVector(toward * (pull * dt));
    }
}
} // namespace

ParticleProcessorDescriptor MakeAttractProcessorDescriptor()
{
    ParticleProcessorDescriptor descriptor;
    descriptor.Id = "attract";
    descriptor.DisplayName = "Attract";
    descriptor.Description = "Pulls particles toward a point, a line or another entity, or pushes them away: gravity wells, magnets, blasts";
    descriptor.IconClass = "particle-choice-attract";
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

const ParticleProcessorDescriptor& ParticleAttractProcessor()
{
    return FindBuiltInParticleProcessor("attract");
}

} // namespace GameEngine::Particles
