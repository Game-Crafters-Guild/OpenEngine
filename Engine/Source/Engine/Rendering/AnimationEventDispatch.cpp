#include "Engine/Rendering/AnimationEventDispatch.h"

#include "Animation/AnimationEventCollectorStore.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"

#include <cstddef>

namespace GameEngine::Engine::Renderer
{

namespace
{

// The nearest Animator wins even if it has no collector. Count the part itself in the depth limit
// when the query has already checked it and the walk starts at its parent.
uint64 FindEventCollector(const ECS::World& world, ECS::EntityHandle current, std::size_t depth)
{
    for (; depth < Components::kMaxHierarchyDepth && current.IsValid(); ++depth)
    {
        if (const auto* animator = world.GetComponent<Components::Animator>(current))
            return animator->eventCollectorId;
        const auto* parent = world.GetComponent<Components::Parent>(current);
        if (!parent)
            break;
        current = parent->Entity;
    }
    return 0;
}

Animation::AnimationEventCollector* ClaimCollector(uint64 id, ECS::EntityHandle entity, const Components::AnimatorRef& part)
{
    Animation::AnimationEventCollector* collector = Animation::AnimationEventCollectorStore::Instance().Get(id);
    if (!collector || !collector->TryClaimClipPlayback(entity.Bits(), part.ClipIndex, part.Speed))
        return nullptr;
    return collector;
}

} // namespace

std::span<const Animation::FiredEvent> GetFiredEvents(const Components::Animator& animator)
{
    const Animation::AnimationEventCollector* collector =
        Animation::AnimationEventCollectorStore::Instance().Get(animator.eventCollectorId);
    if (!collector)
        return {};
    return collector->GetEvents();
}

Animation::AnimationEventCollector* ClaimClipPlaybackEvents(const ECS::World& world, ECS::EntityHandle entity,
                                                           const Components::AnimatorRef& part)
{
    return ClaimCollector(FindEventCollector(world, entity, 0), entity, part);
}

Animation::AnimationEventCollector* ClipEventOwnerCache::Claim(const ECS::World& world, ECS::EntityHandle entity,
                                                              const Components::AnimatorRef& part,
                                                              const Components::Animator* animator,
                                                              const Components::Parent* parent)
{
    if (animator)
        return ClaimCollector(animator->eventCollectorId, entity, part);
    if (!parent || !parent->Entity.IsValid())
        return nullptr;
    if (m_Parent != parent->Entity.Bits())
    {
        m_Parent = parent->Entity.Bits();
        m_Collector = FindEventCollector(world, parent->Entity, 1);
    }
    return ClaimCollector(m_Collector, entity, part);
}

} // namespace GameEngine::Engine::Renderer
