#include "ECSModules/Rendering/Systems/AnimatedRowSubset.h"

#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/Transform.h"
#include "ECS/World.h"
#include "Engine/Rendering/Systems/WorldInstanceRow.h"

#include <algorithm>

namespace GameEngine::Engine::Renderer
{
namespace
{
// The row inputs that each column gives a member's read: the skeleton, the runtime, and whether something poses it.
bool SkeletonDiffers(const AnimatedRowSubset::Member& kept, const Components::SkinnedMeshRenderer& skinned)
{
    return kept.SkeletonId != skinned.skeletonId;
}

bool RuntimeDiffers(const AnimatedRowSubset::Member& kept, const Components::SkeletonRef& skeletonRef)
{
    return kept.RuntimeId != skeletonRef.runtimeId;
}

bool PoseStateDiffers(const AnimatedRowSubset::Member& kept, const Components::AnimatorRef& animator)
{
    return kept.HasComputedPose != animator.HasComputedPose();
}
} // namespace

void AnimatedRowSubset::Add(ECS::EntityHandle entity)
{
    if (Contains(entity))
        return;
    // The table grows to the highest member index by the vector's geometric rule, so a request comes only when a
    // member index passes its capacity.
    if (entity.Index >= m_Slots.size())
        m_Slots.resize(std::size_t{entity.Index} + 1u);
    Slot& slot = m_Slots[entity.Index];
    if (slot.Entity == ECS::EntityHandle{})
    {
        slot.Position = static_cast<uint32>(m_Members.size());
        m_Members.push_back(entity);
        m_Kept.push_back(Member{});
        m_Animated.push_back(0u);
        m_Marked.push_back(VisitKind::Pose);
        m_MarkedForNextRun.push_back(0u);
    }
    else
    {
        // An index has one live entity, so the member that had it is destroyed.
        Keep(slot.Position, nullptr);
        m_Members[slot.Position] = entity;
    }
    slot.Entity = entity;
    MarkForNextRun(entity);
}

void AnimatedRowSubset::Rebuild(ECS::World& world, uint64 entryVersion)
{
    // Animation controllers and skeleton-only entities have no row: the queries require a renderer. Membership changes
    // are component adds, removes and Disabled-tag flips, all structural (E4): the delta lane adds a carrier that comes.
    // A member that stops being a carrier stays until the next rebuild or until a carrier takes its entity index.
    for (const ECS::EntityHandle e : m_Members)
        m_Slots[e.Index] = Slot{};
    m_Members.clear();
    m_Kept.clear();
    m_Animated.clear();
    m_AnimatedPositions.clear();
    m_Marked.clear();
    m_MarkedForNextRun.clear();
    m_Reads.clear();
    m_NextReads.clear();
    // The next run reads each member: that read keeps what the runs after it pose the member from.
    ForEachRefreshedEachFrameComponent(
        [this, &world]<typename C>()
        {
            world.Query<ECS::Read<C>>()
                .template With<Components::WorldTransform, Components::MeshRenderer, Components::MeshGPUData>()
                .Each([this](ECS::EntityHandle e, const C&) { Add(e); });
        });
    const std::size_t count = m_Members.size();
    m_AnimatedPositions.reserve(count);
    m_Visits.reserve(count);
    m_Reads.reserve(count);
    m_SkinnedGate.LastRunVersion = entryVersion;
    m_SkeletonGate.LastRunVersion = entryVersion;
    m_AnimatorGate.LastRunVersion = entryVersion;
    m_StructuralVersion = world.GetStructuralChangeVersion();
}

void AnimatedRowSubset::Mark(uint32 position, VisitKind kind)
{
    if (m_Marked[position] == VisitKind::Pose)
        m_Reads.push_back(position);
    if (m_Marked[position] != VisitKind::Read)
        m_Marked[position] = kind;
}

bool AnimatedRowSubset::MarkForRead(ECS::EntityHandle entity, VisitKind kind)
{
    if (!Contains(entity))
        return false;
    const uint32 position = m_Slots[entity.Index].Position;
    Mark(position, kind == VisitKind::Motion && m_Animated[position] ? VisitKind::Motion : VisitKind::Read);
    return true;
}

void AnimatedRowSubset::MarkForNextRun(ECS::EntityHandle entity)
{
    if (!Contains(entity))
        return;
    const uint32 position = m_Slots[entity.Index].Position;
    if (m_MarkedForNextRun[position] != 0u)
        return;
    m_MarkedForNextRun[position] = 1u;
    m_NextReads.push_back(position);
}

template <typename C>
void AnimatedRowSubset::MarkChangedMembers(ECS::World& world, const ECS::ChangeGate& gate,
                                           bool (*keptDiffers)(const Member&, const C&))
{
    // A write grant stamps a whole chunk, and a play, seek or stop writes AnimatorRef. The compare with the kept input
    // reads only the members whose input changed.
    world.Query<ECS::Read<C>>()
        .template With<Components::WorldTransform, Components::MeshRenderer, Components::MeshGPUData>()
        .template Changed<C>(gate)
        .Each(
            [this, keptDiffers](ECS::EntityHandle e, const C& component)
            {
                if (!Contains(e))
                    return;
                const uint32 position = m_Slots[e.Index].Position;
                if (keptDiffers(m_Kept[position], component))
                    Mark(position);
            });
}

void AnimatedRowSubset::MarkLostAnimated(ECS::World& world)
{
    // The read of a destroyed member finds no components and ends the runs that pose it.
    for (const uint32 position : m_AnimatedPositions)
        if (!world.IsValid(m_Members[position]))
            Mark(position);
}

std::span<AnimatedRowSubset::Visit> AnimatedRowSubset::CollectVisits(ECS::World& world, uint64 entryVersion)
{
    m_Visits.clear();
    if (m_Members.empty())
        return m_Visits;
    for (const uint32 position : m_NextReads)
    {
        m_MarkedForNextRun[position] = 0u;
        Mark(position);
    }
    m_NextReads.clear();
    MarkChangedMembers<Components::SkinnedMeshRenderer>(world, m_SkinnedGate, &SkeletonDiffers);
    MarkChangedMembers<Components::SkeletonRef>(world, m_SkeletonGate, &RuntimeDiffers);
    MarkChangedMembers<Components::AnimatorRef>(world, m_AnimatorGate, &PoseStateDiffers);
    m_SkinnedGate.LastRunVersion = entryVersion;
    m_SkeletonGate.LastRunVersion = entryVersion;
    m_AnimatorGate.LastRunVersion = entryVersion;
    const std::size_t structuralVersion = world.GetStructuralChangeVersion();
    if (structuralVersion != m_StructuralVersion)
    {
        m_StructuralVersion = structuralVersion;
        MarkLostAnimated(world);
    }

    // The reads and the poses merged in member order: the order of the rows' writes and of the frame's movers.
    std::sort(m_Reads.begin(), m_Reads.end());
    std::size_t read = 0;
    std::size_t animated = 0;
    while (read < m_Reads.size() || animated < m_AnimatedPositions.size())
    {
        const uint32 nextRead = read < m_Reads.size() ? m_Reads[read] : UINT32_MAX;
        const uint32 nextAnimated = animated < m_AnimatedPositions.size() ? m_AnimatedPositions[animated] : UINT32_MAX;
        if (nextRead <= nextAnimated)
        {
            m_Visits.push_back(Visit{nextRead, m_Marked[nextRead]});
            m_Marked[nextRead] = VisitKind::Pose;
            ++read;
            if (nextRead == nextAnimated)
                ++animated;
        }
        else
        {
            m_Visits.push_back(Visit{nextAnimated, VisitKind::Pose});
            ++animated;
        }
    }
    m_Reads.clear();
    return m_Visits;
}

void AnimatedRowSubset::Keep(uint32 position, const Member* kept)
{
    const bool animated = kept != nullptr && kept->SkeletonId != 0u && kept->HasComputedPose && kept->RuntimeId != 0u;
    m_Kept[position] = kept ? *kept : Member{};
    if ((m_Animated[position] != 0u) == animated)
        return;
    m_Animated[position] = animated ? 1u : 0u;
    const auto at = std::lower_bound(m_AnimatedPositions.begin(), m_AnimatedPositions.end(), position);
    if (animated)
        m_AnimatedPositions.insert(at, position);
    else
        m_AnimatedPositions.erase(at);
}

} // namespace GameEngine::Engine::Renderer
