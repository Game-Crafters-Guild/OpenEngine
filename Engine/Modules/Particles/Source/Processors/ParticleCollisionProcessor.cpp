#include "Particles/Processors/ParticleCollisionProcessor.h"

#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Particles/ParticleRuntime.h"
#include "Processors/ParticleAnchorPlace.h"
#include "Processors/ParticleBuiltInProcessors.h"
#include "Processors/ParticleProcessorOptions.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

GE_REFLECT(GameEngine::Particles::ParticleCollisionParameters, Source, PlaneNormal, PlaneOffset, Radius, Bounce,
           Damping, KillOnContact, LayerMask, Anchor, Center, SphereRadius);

namespace GameEngine::Particles
{
namespace
{
using Mathematics::Vector3;
using Parameters = ParticleCollisionParameters;

constexpr float kMinimumNormalLength = 1e-6f;
// A contact leaves a particle on the surface of the sphere, rounded to either side of it: this close, in units, it
// counts as outside.
constexpr float kSurfaceSlack = 1e-3f;

constexpr std::array<ParticleEnumOption, 3> kSources = {{
    {"plane", "Plane", static_cast<uint32>(ParticleCollisionSource::Plane), "particle-choice-collision"},
    {"physics", "Physics World", static_cast<uint32>(ParticleCollisionSource::Physics), "particle-choice-collision"},
    {"sphere", "Sphere", static_cast<uint32>(ParticleCollisionSource::Sphere), "particle-choice-collision"},
}};

bool UsesPlane(const void* parameters)
{
    return static_cast<const Parameters*>(parameters)->Source == ParticleCollisionSource::Plane;
}

bool UsesPhysics(const void* parameters)
{
    return static_cast<const Parameters*>(parameters)->Source == ParticleCollisionSource::Physics;
}

bool UsesSphere(const void* parameters)
{
    return static_cast<const Parameters*>(parameters)->Source == ParticleCollisionSource::Sphere;
}

constexpr ParticleParameterField kFields[] = {
    {.Name = "Source", .Label = "Collide With", .Tooltip = "An infinite plane, everything in the physics world, or a sphere that can follow the emitter or a target", .Kind = ParticleParameterKind::Enum, .Options = kSources},
    {.Name = "PlaneNormal", .Label = "Plane Normal", .Tooltip = "World-space direction the plane faces", .Kind = ParticleParameterKind::Vector3, .ComponentLabels = kParticleVectorLabels, .Visible = UsesPlane},
    {.Name = "PlaneOffset", .Label = "Plane Offset", .Tooltip = "Distance of the plane from the world origin along its normal", .Kind = ParticleParameterKind::Float, .Visible = UsesPlane},
    {.Name = "Anchor", .Label = "Anchor", .Tooltip = "What the sphere moves with: the emitter, nothing, or the entity in a target slot of the emitter", .Kind = ParticleParameterKind::Enum, .Options = kParticleAnchorOptions, .Visible = UsesSphere},
    {.Name = "Center", .Label = "Center", .Tooltip = "Middle of the sphere, in the space of the anchor", .Kind = ParticleParameterKind::Vector3, .ComponentLabels = kParticleVectorLabels, .Visible = UsesSphere},
    {.Name = "SphereRadius", .Label = "Sphere Radius", .Tooltip = "Size of the sphere, in units", .Kind = ParticleParameterKind::Float, .Minimum = 0.0f, .Visible = UsesSphere},
    {.Name = "Radius", .Label = "Radius", .Tooltip = "Contact radius as a multiple of particle size", .Kind = ParticleParameterKind::Float, .Minimum = 0.0f},
    {.Name = "Bounce", .Label = "Bounce", .Tooltip = "Fraction of the approach speed kept after contact", .Kind = ParticleParameterKind::Float, .Minimum = 0.0f, .Maximum = 1.0f},
    {.Name = "Damping", .Label = "Damping", .Tooltip = "Fraction of the velocity lost at contact; with no bounce, 1 settles the particle", .Kind = ParticleParameterKind::Float, .Minimum = 0.0f, .Maximum = 1.0f},
    {.Name = "KillOnContact", .Label = "Kill on Contact", .Tooltip = "Kill the particle at its first contact", .Kind = ParticleParameterKind::Bool},
    {.Name = "LayerMask", .Label = "Layer Mask", .Tooltip = "Physics layers the particles collide with", .Kind = ParticleParameterKind::UInt, .Visible = UsesPhysics},
};

void Validate(const ParticleValidationContext& context)
{
    const auto& parameters = *static_cast<const Parameters*>(context.Parameters);
    if (parameters.Source == ParticleCollisionSource::Plane && parameters.PlaneNormal.Length() < kMinimumNormalLength)
        context.Error("The collision plane needs a normal");
}

uint32 TargetSlots(const void* parameters)
{
    return UsesSphere(parameters) ? AnchorTargetSlots(static_cast<const Parameters*>(parameters)->Anchor) : 0u;
}

// Where a particle meets a ball and where the tick leaves it, as directions from the center of the ball.
struct BallContact
{
    Vector3 Normal{};
    Vector3 End{};
};

// The contact of a particle that moves from `start` to `end` with a ball of radius `reach`, both places from the ball's
// center where it is at that time. The contact stops the inward part of the rest of the step and keeps `keep` of what
// goes along the ball. A particle that was `touching` starts on the surface, also when it has grown since. Nothing for
// a particle that passes beside the ball or leaves it.
std::optional<BallContact> TouchBall(float reach, const Vector3& start, const Vector3& end, float keep, bool touching)
{
    const Vector3 up{0.0f, 1.0f, 0.0f};
    const Vector3 step = end - start;
    const Vector3 direction = step.NormalizeOrZero();
    const float distance = start.Length();
    // How far along the step the particle enters the ball; from the surface itself it enters at once.
    float along = 0.0f;
    bool enters = (touching || distance > reach - kSurfaceSlack) && Vector3::Dot(start, direction) < 0.0f;
    if (enters && distance > reach)
        enters = Mathematics::IntersectRaySphere({start, direction}, {}, reach, along) && along <= step.Length();
    if (enters)
    {
        const Vector3 entry = start + direction * along;
        const Vector3 normal = entry.NormalizeOr(up);
        const Vector3 rest = end - entry;
        const Vector3 slide = rest - normal * std::min(Vector3::Dot(rest, normal), 0.0f);
        return BallContact{normal, (entry + slide * keep).NormalizeOr(normal)};
    }
    if (end.LengthSquared() > reach * reach)
        return std::nullopt;
    const Vector3 normal = end.NormalizeOr(up);
    return BallContact{normal, normal};
}

void Execute(ParticleProcessorContext& context)
{
    const auto& parameters = context.Params<Parameters>();
    if (parameters.Source == ParticleCollisionSource::Physics && (!context.Collision || !context.Collision->Sweep))
        return;
    const auto& frame = context.Emitter;
    auto contacts = context.Channels.Get<uint64>(ParticleChannel::Contacts);
    const uint64 contactBit = uint64{1} << context.ProcessorOrdinal;
    // The sphere's center where the tick began and where it ends, in simulation space.
    Vector3 ballBefore{};
    Vector3 ball{};
    if (parameters.Source == ParticleCollisionSource::Sphere)
    {
        const auto place = PlaceOfAnchor(frame, parameters.Anchor, parameters.Center);
        if (!place)
        {
            // A sphere that is away touches nothing: when it comes back, its contact is a new one.
            for (const uint32 i : context.Particles)
                contacts[i] &= ~contactBit;
            return;
        }
        ball = place->Point;
        const auto before = context.EmitterBefore ? PlaceOfAnchor(*context.EmitterBefore, parameters.Anchor, parameters.Center) : place;
        ballBefore = before.value_or(*place).Point;
    }
    auto positions = context.Channels.Positions();
    auto velocities = context.Channels.Velocities();
    const auto previous = context.Channels.Get<Vector3>(ParticleChannel::PreviousPosition);
    const auto sizes = context.Channels.Sizes();
    auto settled = context.Channels.Get<uint32>(ParticleChannel::Settled);
    const Vector3 planeNormal = parameters.PlaneNormal.Length() < kMinimumNormalLength ? Vector3{0, 1, 0} : parameters.PlaneNormal.Normalize();
    const float bounce = Math::Clamp01(parameters.Bounce);
    const float keep = 1.0f - Math::Clamp01(parameters.Damping);
    const bool settles = parameters.Damping >= 1.0f && bounce <= 0.0f;
    // The plane is in world space; the particles are relative to the simulation's origin.
    const Mathematics::WorldPosition& origin = frame.SimulationOrigin;
    const float planeOffset = static_cast<float>(
        static_cast<double>(parameters.PlaneOffset) -
        (planeNormal.x * origin.X + planeNormal.y * origin.Y + planeNormal.z * origin.Z));
    for (const uint32 i : context.Particles)
    {
        if (settled[i])
            continue;
        const bool touching = (contacts[i] & contactBit) != 0;
        const Vector3 from = frame.SimulationToWorldPoint(previous[i]);
        const Vector3 to = frame.SimulationToWorldPoint(positions[i]);
        const float radius = std::max(0.0f, parameters.Radius) * sizes[i];
        CollisionHit hit;
        bool contact = false;
        // Where a contact leaves the particle; the sphere alone lets it slide on from where it was hit.
        std::optional<Vector3> end;
        if (parameters.Source == ParticleCollisionSource::Physics)
            contact = context.Collision->Sweep(context.Collision->Context, from, to, radius, parameters.LayerMask, hit);
        else if (parameters.Source == ParticleCollisionSource::Sphere)
        {
            const float reach = parameters.SphereRadius + radius;
            const auto touch = TouchBall(reach, frame.SimulationToWorldVector(previous[i] - ballBefore),
                                         frame.SimulationToWorldVector(positions[i] - ball), keep, touching);
            contact = touch.has_value();
            if (touch)
            {
                const Vector3 center = frame.SimulationToWorldPoint(ball);
                hit.Normal = touch->Normal;
                hit.Position = center + touch->Normal * parameters.SphereRadius;
                end = center + touch->End * reach;
            }
        }
        else
        {
            const float distance = Vector3::Dot(to, planeNormal) - planeOffset;
            contact = distance <= radius;
            hit.Normal = planeNormal;
            hit.Position = to - planeNormal * distance;
        }
        if (!contact)
        {
            contacts[i] &= ~contactBit;
            continue;
        }
        contacts[i] |= contactBit;
        if (!touching && !context.Events->RaiseCollision(i, hit, parameters.KillOnContact))
            continue;
        if (parameters.KillOnContact)
        {
            context.Events->Kill(i, &hit);
            continue;
        }
        Vector3 velocity = frame.SimulationToWorldVector(velocities[i]) * keep;
        const float approach = Vector3::Dot(velocity, hit.Normal);
        if (approach < 0.0f)
            velocity = velocity - hit.Normal * ((1.0f + bounce) * approach);
        positions[i] = frame.WorldToSimulationPoint(end.value_or(hit.Position + hit.Normal * radius));
        velocities[i] = settles ? Vector3{} : frame.WorldToSimulationVector(velocity);
        if (settles)
            settled[i] = 1;
    }
}
} // namespace

ParticleProcessorDescriptor MakeCollisionProcessorDescriptor()
{
    ParticleProcessorDescriptor descriptor;
    descriptor.Id = "collision";
    descriptor.DisplayName = "Collision";
    descriptor.Description = "Bounces particles off a plane, the physics world or a sphere, or ends them there, and raises Collision events";
    descriptor.IconClass = "particle-choice-collision";
    descriptor.Category = "Forces";
    descriptor.Stages = StageBit(ParticleStage::Update);
    descriptor.DefaultStage = ParticleStage::Update;
    descriptor.Order = ParticleUpdateOrder::AfterIntegration;
    descriptor.Reads = ChannelBits(ParticleChannel::Position, ParticleChannel::PreviousPosition,
                                   ParticleChannel::Velocity, ParticleChannel::Size);
    descriptor.Writes = ChannelBits(ParticleChannel::Position, ParticleChannel::Velocity, ParticleChannel::Contacts,
                                    ParticleChannel::Settled);
    descriptor.TargetSlots = TargetSlots;
    descriptor.Validate = Validate;
    descriptor.Execute = Execute;
    BindParticleParameters<Parameters>(descriptor, kFields);
    return descriptor;
}

const ParticleProcessorDescriptor& ParticleCollisionProcessor()
{
    return FindBuiltInParticleProcessor("collision");
}

} // namespace GameEngine::Particles
