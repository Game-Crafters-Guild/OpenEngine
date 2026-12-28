#include "Ocean/Systems/OceanBuoyancySystem.h"
#include "Ocean/OceanCollisionProvider.h"
#include "Ocean/OceanRenderFeature.h"

#include "Components/Rendering/Ocean.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsWorldService.h"

#include "ECS/ECS.h"
#include "ECS/Components.h"
#include "ECS/Query.h"

#include <algorithm>
#include <vector>

namespace GameEngine::Ocean
{

namespace
{
constexpr uint32 kProbeCount = 4u;
// The share of the lift and drag that one probe carries.
constexpr float32 kProbeShare = 1.0f / kProbeCount;
// Four probes at the corners of a square footprint around the body origin, in units of ProbeRadius.
const Mathematics::Vector2 kProbeCorners[kProbeCount] = {{1.0f, 1.0f}, {1.0f, -1.0f}, {-1.0f, 1.0f}, {-1.0f, -1.0f}};

void ComputeBodyProbes(const Physics::PhysicsWorld& physics, const Components::PhysicsBody& body,
                       float32 probeRadius, Mathematics::WorldPosition (&outProbes)[kProbeCount])
{
    // The pose of the body that the coming step starts from. The WorldTransform holds the
    // pose of the last writeback, which is older than the steps that this frame already ran.
    const Physics::Transform pose = physics.GetBodyTransform(body.body);
    // Unit axes, so ProbeRadius is a world-space footprint (meters) at any transform scale,
    // as Draft and WaterLineOffset are.
    const Mathematics::Vector3 axisX = pose.rotation.Rotate(Mathematics::Vector3(1.0f, 0.0f, 0.0f));
    const Mathematics::Vector3 axisZ = pose.rotation.Rotate(Mathematics::Vector3(0.0f, 0.0f, 1.0f));
    // Each probe is an offset from the body's exact position, added in double, so the force
    // points keep their arms about the center of mass at any distance from the world origin.
    for (uint32 i = 0u; i < kProbeCount; ++i)
    {
        const Mathematics::Vector3 offset =
            axisX * (kProbeCorners[i].x * probeRadius) + axisZ * (kProbeCorners[i].y * probeRadius);
        outProbes[i] = pose.position + offset;
    }
}
} // namespace

OceanBuoyancySystem::OceanBuoyancySystem(Engine::Renderer::RenderServices* renderServices,
                                         OceanRenderFeature* headlessFeature)
    : m_RenderServices(renderServices),
      m_HeadlessFeature(headlessFeature)
{
}

void OceanBuoyancySystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    ++m_Step;
    OceanRenderFeature* feature = m_RenderServices != nullptr
                                      ? m_RenderServices->GetFeature<OceanRenderFeature>()
                                      : m_HeadlessFeature;
    if (m_TrackedWorldId != world.GetWorldId() ||
        m_TrackedResetGeneration != world.GetLifecycleResetGeneration())
    {
        if (feature != nullptr)
        {
            IOceanCollisionProvider& previousCollision = feature->GetCollisionProvider();
            for (const auto& [entity, state] : m_Queries)
            {
                if (state.Handle != 0u)
                    previousCollision.Cancel(state.Handle);
            }
        }
        m_TrackedWorldId = world.GetWorldId();
        m_TrackedResetGeneration = world.GetLifecycleResetGeneration();
        m_Queries.Clear();
    }
    if (!feature || !feature->HasOcean())
        return;
    auto* physics = PhysicsECS::PhysicsWorldService::TryGet();
    if (!physics)
        return;
    IOceanCollisionProvider& collision = feature->GetCollisionProvider();

    if (feature->IsDeterministicCpuOnly())
    {
        UpdateDeterministicCpu(world, *feature, collision, *physics);
        return;
    }

    world.Query<ECS::Read<Components::OceanBuoyancy>, ECS::Read<Components::PhysicsBody>>().Each(
        [this, feature, &collision, physics](ECS::EntityHandle entity,
                                             const Components::OceanBuoyancy& buoyancy,
                                             const Components::PhysicsBody& body)
        { ApplyBuoyancy(entity, buoyancy, body, *feature, collision, *physics); });
    CancelUnseenQueries(collision);
}

void OceanBuoyancySystem::QueueDeterministicBody(ECS::EntityHandle entity,
                                                 const Components::OceanBuoyancy& buoyancy,
                                                 const Components::PhysicsBody& body,
                                                 IOceanCollisionProvider& collision,
                                                 const Physics::PhysicsWorld& physics)
{
    if (!body.body.IsValid())
        return;
    PendingDeterministicBody item{};
    item.Entity = entity;
    item.Buoyancy = buoyancy;
    item.Body = body;
    ComputeBodyProbes(physics, body, buoyancy.ProbeRadius, item.Probes);

    OceanCollisionQueryDesc query{};
    query.Owner = entity.Bits() + 1u;
    query.MinimumSpatialLength = std::max(buoyancy.ProbeRadius * 0.5f, 0.0f);
    query.Points = item.Probes;
    query.Count = kProbeCount;
    query.Fields = OceanQueryField::All;
    item.Handle = collision.Submit(query);

    QueryState& queryState = m_Queries.GetOrInsert(entity);
    queryState.LastSeenStep = m_Step;
    queryState.Handle = item.Handle;
    m_PendingDeterministicBodies.push_back(item);
}

void OceanBuoyancySystem::UpdateDeterministicCpu(ECS::World& world, OceanRenderFeature& feature,
                                                 IOceanCollisionProvider& collision,
                                                 Physics::PhysicsWorld& physics)
{
    const ECS::SimulationClock& simulationClock = world.GetSimulationClock();
    if (simulationClock.GetTick() > 0u)
    {
        const float32 simulationSeconds = static_cast<float32>(
            static_cast<float64>(simulationClock.GetTick()) * simulationClock.GetFixedDeltaSeconds());
        const OceanRenderFeature::OceanDeterministicTimeConfig timeConfig =
            feature.GetDeterministicTimeConfig();
        const float32 stepOceanTime = timeConfig.UseFixedTime
                                          ? timeConfig.FixedTime
                                          : (simulationSeconds * timeConfig.Scale + timeConfig.Offset);
        feature.SetParamsTime(stepOceanTime);
    }

    m_PendingDeterministicBodies.clear();
    world.Query<ECS::Read<Components::OceanBuoyancy>, ECS::Read<Components::PhysicsBody>>().Each(
        [this, &physics, &collision](ECS::EntityHandle entity,
                                     const Components::OceanBuoyancy& buoyancy,
                                     const Components::PhysicsBody& body)
        { QueueDeterministicBody(entity, buoyancy, body, collision, physics); });

    if (!m_PendingDeterministicBodies.empty())
    {
        // Evaluate all submitted CPU queries synchronously at this exact fixed tick so
        // multi-step frames get step-count-independent forces within the same build.
        collision.Update();
        for (const PendingDeterministicBody& item : m_PendingDeterministicBodies)
        {
            OceanSurfaceSample water[kProbeCount]{};
            OceanCurrentSample current[kProbeCount]{};
            uint32 resultCount = 0u;
            const bool haveProviderResult =
                item.Handle != 0u &&
                collision.CopyResults(item.Handle, water, current, kProbeCount, &resultCount) &&
                resultCount == kProbeCount;
            if (!haveProviderResult)
            {
                feature.SampleSurfaces(item.Probes, kProbeCount, water);
                for (uint32 probe = 0u; probe < kProbeCount; ++probe)
                    current[probe] = feature.SampleFlow(item.Probes[probe]);
            }
            ApplyBuoyancyForces(item.Buoyancy, item.Body, item.Probes, water, current, physics);
        }
    }
    CancelUnseenQueries(collision);
}

void OceanBuoyancySystem::CancelUnseenQueries(IOceanCollisionProvider& collision)
{
    m_Queries.EraseIf(
        [this, &collision](ECS::EntityHandle /*entity*/, const QueryState& state)
        {
            if (state.LastSeenStep == m_Step)
                return false;
            if (state.Handle != 0u)
                collision.Cancel(state.Handle);
            return true;
        });
}

void OceanBuoyancySystem::ApplyBuoyancy(ECS::EntityHandle entity, const Components::OceanBuoyancy& buoyancy,
                                        const Components::PhysicsBody& body, OceanRenderFeature& feature,
                                        IOceanCollisionProvider& collision, Physics::PhysicsWorld& physics)
{
    if (!body.body.IsValid())
        return;

    const float32 probeRadius = buoyancy.ProbeRadius;
    Mathematics::WorldPosition probes[kProbeCount]{};
    ComputeBodyProbes(physics, body, probeRadius, probes);

    // No insert or erase in m_Queries happens before the last use of this reference.
    QueryState& queryState = m_Queries.GetOrInsert(entity);
    queryState.LastSeenStep = m_Step;
    OceanSurfaceSample water[kProbeCount]{};
    OceanCurrentSample current[kProbeCount]{};
    uint32 resultCount = 0u;
    // The provider completes a query once per frame, and each step of the frame reads that result.
    const bool haveProviderResult = queryState.Handle != 0u &&
                                    collision.CopyResults(queryState.Handle, water, current, kProbeCount,
                                                          &resultCount) &&
                                    resultCount == kProbeCount;
    if (!haveProviderResult)
    {
        // In Auto mode, only the steps of the first frame of a query come here. The sample uses the Gerstner waves
        // or a readback that is ready, and it has no water velocity. It never waits for GPU work and never
        // reports flat water as valid.
        feature.SampleSurfaces(probes, kProbeCount, water);
        for (uint32 i = 0u; i < kProbeCount; ++i)
            current[i] = feature.SampleFlow(probes[i]);
    }

    OceanCollisionQueryDesc query{};
    query.Owner = entity.Bits() + 1u;
    query.MinimumSpatialLength = std::max(probeRadius * 0.5f, 0.0f);
    query.Points = probes;
    query.Count = kProbeCount;
    query.Fields = OceanQueryField::All;
    queryState.Handle = collision.Submit(query);

    ApplyBuoyancyForces(buoyancy, body, probes, water, current, physics);
}

void OceanBuoyancySystem::ApplyBuoyancyForces(const Components::OceanBuoyancy& buoyancy,
                                              const Components::PhysicsBody& body,
                                              const Mathematics::WorldPosition (&probes)[4],
                                              const OceanSurfaceSample (&water)[4],
                                              const OceanCurrentSample (&current)[4],
                                              Physics::PhysicsWorld& physics)
{
    int32 submerged = 0;
    Mathematics::Vector3 waterVelocity;
    for (uint32 i = 0u; i < kProbeCount; ++i)
    {
        if (!water[i].Valid)
            continue;
        const float32 probeBelowWater = static_cast<float32>(static_cast<float64>(water[i].Height) - probes[i].Y);
        // The submergence is measured at the draft depth (the underside), so the body floats above the
        // water line. A cap at twice the draft (fully under water) limits the lift when the body plunges.
        float32 submergence = probeBelowWater + buoyancy.Draft + buoyancy.WaterLineOffset;
        submergence = std::min(submergence, 2.0f * buoyancy.Draft);
        if (submergence > 0.0f)
        {
            ++submerged;
            waterVelocity[0] += water[i].VelocityWS[0] + current[i].FlowX;
            waterVelocity[1] += water[i].VelocityWS[1];
            waterVelocity[2] += water[i].VelocityWS[2] + current[i].FlowZ;
            const float32 liftForce = body.mass * buoyancy.BuoyancyStrength * submergence * kProbeShare;
            physics.AddForceAtPosition(body.body, Physics::Vector3(0.0f, liftForce, 0.0f), probes[i]);
        }
    }

    if (submerged == 0)
        return;

    const float32 submergedFraction = static_cast<float32>(submerged) * kProbeShare;
    const Physics::Vector3 linearVelocity = physics.GetLinearVelocity(body.body);
    const Physics::Vector3 angularVelocity = physics.GetAngularVelocity(body.body);
    const float32 linearDrag = body.mass * buoyancy.LinearDrag * submergedFraction;
    const float32 angularDrag = body.mass * buoyancy.AngularDrag * submergedFraction;
    const float32 inverseSubmerged = 1.0f / static_cast<float32>(submerged);
    physics.AddForce(body.body,
                     Physics::Vector3(-linearDrag * (linearVelocity.x - waterVelocity[0] * inverseSubmerged),
                                      -linearDrag * (linearVelocity.y - waterVelocity[1] * inverseSubmerged),
                                      -linearDrag * (linearVelocity.z - waterVelocity[2] * inverseSubmerged)));
    physics.AddTorque(body.body, angularVelocity * -angularDrag);
}

} // namespace GameEngine::Ocean
