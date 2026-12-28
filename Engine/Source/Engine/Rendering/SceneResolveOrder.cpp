#include "SceneResolveOrder.h"

#include "Components/Animation/Animator.h"
#include "Components/HierarchyQueries.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::Engine::Renderer
{

namespace
{

constexpr float32 kSizeWithNoRecord = 200.0f * kVisibleUrgency;

Components::WorldTransform PoseOf(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* pose = world.GetComponent<Components::WorldTransform>(entity);
    if (pose && pose->HoldsPose(world.HasComponent<Components::Transform>(entity)))
        return *pose;
    return Components::ComputeWorldPose(world, entity);
}

} // namespace

bool AnimatedHierarchy::Holds(ECS::EntityHandle entity)
{
    if (m_World.HasComponent<Components::Animator>(entity))
        return true;
    const auto* parent = m_World.GetComponent<Components::Parent>(entity);
    if (!parent || !m_World.IsValid(parent->Entity))
        return false;
    // Known as "no" until the walk returns, so a chain of parents that is a cycle ends.
    const auto [known, isNew] = m_Parents.try_emplace(parent->Entity, false);
    if (!isNew)
        return known->second;
    const bool holds = Holds(parent->Entity);
    m_Parents[parent->Entity] = holds;
    return holds;
}

void PlaceWaitingEntity(ECS::World& world, std::span<const RecordedMeshBounds> meshes, WaitingEntity& waiting)
{
    const Components::WorldTransform pose = PoseOf(world, waiting.Entity);
    const auto* renderer = world.GetComponent<Components::MeshRenderer>(waiting.Entity);
    const Mathematics::BoundingBox* box = renderer ? FindMeshBounds(meshes, *renderer) : nullptr;
    if (!box)
    {
        waiting.Size = kSizeWithNoRecord;
        waiting.Center = pose.GetPosition();
        return;
    }
    const Mathematics::AABB offset = box->TransformToAABB(pose.ToMatrix4x4(Mathematics::Vector3{}).Data());
    const Mathematics::Vector3 size = offset.max - offset.min;
    waiting.Size = std::max({size.x, size.y, size.z});
    waiting.Center = pose.GetPosition() + (offset.min + offset.max) * 0.5f;
}

void ResolveViewPoints::Read(ECS::World& world, std::chrono::steady_clock::time_point now)
{
    m_NextRead = now + std::chrono::seconds(1);
    m_Points.clear();
    if (m_Only)
    {
        m_Points.push_back(*m_Only);
        return;
    }
    world.Query<ECS::Read<Components::Camera>>().Each(
        [this, &world](ECS::EntityHandle entity, const Components::Camera&)
        { m_Points.push_back(PoseOf(world, entity).GetPosition()); });
    m_Before.reserve(m_Points.size()); // so that HaveMoved allocates nothing
}

bool ResolveViewPoints::HaveMoved(ECS::World& world, std::chrono::steady_clock::time_point now)
{
    // Nearer than this, what is visible changes little, and a walk does not order again in each second.
    constexpr float32 kNewOrderMeters = 16.0f;
    if (now < m_NextRead)
        return false;
    m_Before.swap(m_Points);
    Read(world, now);
    const auto isFar = [this](const Mathematics::WorldPosition& point) {
        return std::ranges::none_of(m_Before, [&point](const Mathematics::WorldPosition& before)
                                    { return (point - before).Length() <= kNewOrderMeters; });
    };
    if (m_Points.size() != m_Before.size() || std::ranges::any_of(m_Points, isFar))
        return true;
    m_Points.swap(m_Before); // a slow walk adds up to a move
    return false;
}

float32 ResolveViewPoints::UrgencyOf(const WaitingEntity& waiting) const
{
    constexpr float32 kNearestMeters = 0.1f;
    float32 nearest = m_Points.empty() ? 1.0f : std::numeric_limits<float32>::max();
    for (const Mathematics::WorldPosition& point : m_Points)
        nearest = std::min(nearest, (waiting.Center - point).Length());
    const float32 urgency = waiting.Size / std::max(nearest, kNearestMeters);
    return urgency > 0.0f ? urgency : 0.0f; // a size that is not a number has no place in an order: it comes last
}

} // namespace GameEngine::Engine::Renderer
