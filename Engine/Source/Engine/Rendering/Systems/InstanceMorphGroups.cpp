#include "ECSModules/Rendering/Systems/InstanceMorphGroups.h"

#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"

#include <algorithm>

namespace GameEngine::Engine::Renderer
{

using Components::MorphTargetWeights;
using Components::Parent;
using Components::SkeletonRef;

namespace
{

// The runtime of the nearest ancestor of `part` that holds a SkeletonRef; 0 when no ancestor holds one.
uint32 RuntimeAbove(const ECS::World& world, ECS::EntityHandle part)
{
    ECS::EntityHandle current = part;
    for (size_t depth = 0; depth < Components::kMaxHierarchyDepth; ++depth)
    {
        const auto* parent = world.GetComponent<Parent>(current);
        if (!parent || !parent->Entity.IsValid())
            return 0;
        current = parent->Entity;
        if (const auto* skeletonRef = world.GetComponent<SkeletonRef>(current))
            return skeletonRef->runtimeId;
    }
    return 0;
}

} // namespace

void InstanceMorphGroups::Refresh(ECS::World& world)
{
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    const size_t morphPartCount = world.Query<ECS::Read<MorphTargetWeights>>().Count();
    if (morphPartCount == 0)
    {
        m_RuntimeIds.clear();
        m_Parts.clear();
        m_Valid = false;
        return;
    }

    const size_t parentCount = world.Query<ECS::Read<Parent>>().IncludeDisabled().Count();
    const size_t skeletonRefCount = world.Query<ECS::Read<SkeletonRef>>().IncludeDisabled().Count();
    const uint64 epoch = SkeletonStore::Instance().GetRuntimeCreateEpoch();
    const bool sameWorld = m_WorldId == world.GetWorldId() && m_ResetGeneration == world.GetLifecycleResetGeneration();
    const bool unchanged =
        m_Valid && sameWorld && morphPartCount == m_MorphPartCount &&
        parentCount == m_ParentCount && skeletonRefCount == m_SkeletonRefCount && epoch == m_RuntimeCreateEpoch &&
        !world.Query<ECS::Read<Parent>>().IncludeDisabled().ColumnChangedSince<Parent>(m_ParentGate) &&
        !world.Query<ECS::Read<SkeletonRef>>().IncludeDisabled().ColumnChangedSince<SkeletonRef>(m_SkeletonRefGate);

    m_ParentGate.LastRunVersion = entryVersion;
    m_SkeletonRefGate.LastRunVersion = entryVersion;
    m_WorldId = world.GetWorldId();
    m_ResetGeneration = world.GetLifecycleResetGeneration();
    m_MorphPartCount = morphPartCount;
    m_ParentCount = parentCount;
    m_SkeletonRefCount = skeletonRefCount;
    m_RuntimeCreateEpoch = epoch;
    m_Valid = true;
    if (!unchanged)
        Rebuild(world);
}

void InstanceMorphGroups::Rebuild(ECS::World& world)
{
    m_Scratch.clear();
    world.Query<ECS::Read<MorphTargetWeights>>().Each(
        [this, &world](ECS::EntityHandle part, const MorphTargetWeights&) {
            if (world.GetComponent<SkeletonRef>(part))
                return;
            if (const uint32 runtimeId = RuntimeAbove(world, part); runtimeId != 0)
                m_Scratch.emplace_back(runtimeId, part);
        });
    std::stable_sort(m_Scratch.begin(), m_Scratch.end(),
                     [](const auto& left, const auto& right) { return left.first < right.first; });
    m_RuntimeIds.clear();
    m_Parts.clear();
    for (const auto& [runtimeId, part] : m_Scratch)
    {
        m_RuntimeIds.push_back(runtimeId);
        m_Parts.push_back(part);
    }
}

std::span<const ECS::EntityHandle> InstanceMorphGroups::PartsOf(uint32 runtimeId) const
{
    const auto [first, last] = std::equal_range(m_RuntimeIds.begin(), m_RuntimeIds.end(), runtimeId);
    const size_t begin = static_cast<size_t>(first - m_RuntimeIds.begin());
    return {m_Parts.data() + begin, static_cast<size_t>(last - first)};
}

} // namespace GameEngine::Engine::Renderer
