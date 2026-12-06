#include "Ground/GroundPoints.h"

#include "Components/Terrain/GroundStreamingSource.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "TerrainECS/TerrainPages.h"

#include <algorithm>
#include <span>

// A game adds the source from its own module. See ECS/ECSTemplates.h (GE_INSTANTIATE_ENGINE_COMPONENT).
namespace GameEngine::ECS
{
    GE_INSTANTIATE_ENGINE_COMPONENT(Components::GroundStreamingSource);
} // namespace GameEngine::ECS

namespace GameEngine::TerrainECS
{

namespace
{
// The largest GroundStreamingSource::Radius the terrain uses, in meters (design ground-collision-streaming 4.5).
constexpr float32 kMostSourceRadius = 256.0f;

// `radius` inside [0, kMostSourceRadius]; a value that is not a number counts as 0.
float32 UsedSourceRadius(float32 radius)
{
    return radius > 0.0f ? std::min(radius, kMostSourceRadius) : 0.0f;
}
} // namespace

void GroundPoints::Gather(ECS::World& world)
{
    m_Positions.clear();
    m_Velocities.clear();
    m_SourceRadii.clear();
    m_Bodies.clear();
    std::size_t outOfRange = 0;
    world.Query<ECS::Read<Components::GroundStreamingSource>, ECS::Read<Components::WorldTransform>>().Each(
        [this, &outOfRange](const Components::GroundStreamingSource& source, const Components::WorldTransform& transform) {
            m_Positions.push_back(transform.GetPosition());
            m_SourceRadii.push_back(UsedSourceRadius(source.Radius));
            outOfRange += m_SourceRadii.back() == source.Radius ? 0u : 1u;
        });
    m_SourceCount = m_Positions.size();
    ReportSourceRadiiOutOfRange(outOfRange);
    // A body with a source is served as a source.
    world.Query<ECS::Read<Components::PhysicsBody>, ECS::Read<Components::WorldTransform>>()
        .Without<Components::GroundStreamingSource>()
        .Each([this](const Components::PhysicsBody& body, const Components::WorldTransform& transform) {
            if (body.motionType != Physics::MotionType::Dynamic)
                return;
            m_Positions.push_back(transform.GetPosition());
            m_Bodies.push_back(body.body);
        });
    // The bodies' velocities in one batched read; a body not built yet reads zero.
    m_Velocities.resize(m_Positions.size());
    if (const Physics::PhysicsWorld* physics = PhysicsECS::PhysicsWorldService::TryGet())
        physics->GetLinearVelocities(m_Bodies, std::span(m_Velocities).subspan(m_SourceCount));
    // A character of either motor collides with static ground, so both are points.
    world.Query<ECS::Read<Components::CharacterController>, ECS::Read<Components::WorldTransform>>()
        .Without<Components::GroundStreamingSource>()
        .Each([this](const Components::CharacterController&, const Components::WorldTransform& transform) {
            m_Positions.push_back(transform.GetPosition());
            m_Velocities.emplace_back();
        });
}

GroundPointList GroundPoints::List() const
{
    return GroundPointList{m_Positions, m_Velocities, m_SourceRadii, m_SourceCount};
}

void GroundPoints::ReportSourceRadiiOutOfRange(std::size_t outOfRange)
{
    // One line each time the count leaves zero.
    if (outOfRange != 0 && !m_RadiiOutOfRangeLogged)
        Logger::Log::Warning("Ground streaming sources: {} have a Radius outside 0 to {} m and use the nearest value in "
                             "that range. Set Radius from 0 to {} m.",
                             outOfRange, kMostSourceRadius, kMostSourceRadius);
    m_RadiiOutOfRangeLogged = outOfRange != 0;
}

} // namespace GameEngine::TerrainECS
