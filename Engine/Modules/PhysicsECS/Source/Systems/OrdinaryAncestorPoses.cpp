#include "OrdinaryAncestorPoses.h"

#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"

#include "Components/Hierarchy.h"
#include "ECS/ECSTemplates.h"

#include <cstring>
#include <span>
#include <utility>

namespace GameEngine::PhysicsECS
{
namespace
{
// The component whose first kTransformPoseBytes place an ancestor; null for a dead entity.
const void* PlacingComponent(const AncestorComponents& components)
{
    return components.Transform != nullptr ? static_cast<const void*>(components.Transform) : components.WorldTransform;
}
} // namespace

bool AncestorComponents::HasSameComponents(const AncestorComponents& other) const
{
    return (Transform != nullptr) == (other.Transform != nullptr) &&
           (WorldTransform != nullptr) == (other.WorldTransform != nullptr) &&
           (PhysicsBody != nullptr) == (other.PhysicsBody != nullptr) &&
           (CharacterController != nullptr) == (other.CharacterController != nullptr);
}

Components::WorldTransform ComposeOrdinaryPose(const Components::WorldTransform* parentPose,
                                               const Components::Transform* transform,
                                               const Components::WorldTransform* worldTransform)
{
    if (transform == nullptr)
        return worldTransform != nullptr ? *worldTransform : Components::WorldTransform{};
    if (parentPose == nullptr)
        return Components::WorldTransform{transform->Position, transform->Basis};
    Components::WorldTransform pose{};
    Components::ComposeWorldPose(*parentPose, *transform, pose);
    return pose;
}

void OrdinaryAncestorPoses::Clear()
{
    m_Entities.clear();
    m_Sources.clear();
    m_Poses.clear();
    m_EntryOfEntity.clear();
    m_DroppedCount = 0u;
}

uint32 OrdinaryAncestorPoses::Add(ECS::EntityHandle entity,
                                  const AncestorComponents& components,
                                  uint32 parent,
                                  const Components::WorldTransform* placedPose)
{
    const uint32 entry = static_cast<uint32>(m_Entities.size());
    const auto [known, added] = m_EntryOfEntity.try_emplace(entity.Bits(), entry);
    if (!added)
        return known->second;
    m_Entities.push_back(entity);
    Source source{};
    source.Pointers = components;
    source.Parent = parent;
    source.Carrier = parent != kNone && HasTransform(parent) ? parent : kNone;
    source.IsPlaced = placedPose != nullptr;
    m_Sources.push_back(source);
    m_Poses.push_back(placedPose != nullptr ? *placedPose : Components::WorldTransform{});
    if (placedPose == nullptr)
        Compose(entry);
    return entry;
}

uint32 OrdinaryAncestorPoses::FindEntry(ECS::EntityHandle entity) const
{
    const auto found = m_EntryOfEntity.find(entity.Bits());
    return found != m_EntryOfEntity.end() ? found->second : kNone;
}

void OrdinaryAncestorPoses::Place(uint32 entry, const Components::WorldTransform& pose)
{
    if (std::memcmp(&m_Poses[entry], &pose, Components::kTransformPoseBytes) == 0)
        return;
    m_Poses[entry] = pose;
    m_Sources[entry].HasNewPlace = true;
}

uint32 OrdinaryAncestorPoses::Refresh()
{
    uint32 composed = 0u;
    const uint32 count = static_cast<uint32>(m_Sources.size());
    for (uint32 entry = 0u; entry < count; ++entry)
    {
        Source& source = m_Sources[entry];
        if (source.IsPlaced)
        {
            source.Moved = std::exchange(source.HasNewPlace, false);
            composed += source.Moved ? 1u : 0u;
            continue;
        }
        const void* placedBy = PlacingComponent(source.Pointers);
        const bool carrierMoved = source.Carrier != kNone && m_Sources[source.Carrier].Moved;
        source.Moved = carrierMoved || (placedBy != nullptr &&
                                        std::memcmp(placedBy, source.PlacedBy.data(), source.PlacedBy.size()) != 0);
        if (!source.Moved)
            continue;
        Compose(entry);
        ++composed;
    }
    return composed;
}

bool OrdinaryAncestorPoses::DropChangedChains(const ECS::World& world)
{
    const std::size_t count = m_Entities.size();
    m_BatchScratch.resize(count);
    world.GetComponentsBatch<Components::Transform,
                             Components::WorldTransform,
                             Components::PhysicsBody,
                             Components::CharacterController,
                             Components::Parent>(
        std::span<const ECS::EntityHandle>(m_Entities.data(), count),
        std::span(m_BatchScratch.data(), count));

    const std::size_t droppedBefore = m_DroppedCount;
    for (std::size_t index = 0u; index < count; ++index)
    {
        const auto& [transform, worldTransform, physicsBody, characterController, parent] = m_BatchScratch[index];
        const AncestorComponents current{transform, worldTransform, physicsBody, characterController};
        Source& source = m_Sources[index];
        if (!current.HasSameComponents(source.Pointers) || !HasSameParent(source, parent))
            Drop(static_cast<uint32>(index));
        else
            source.Pointers = current;
    }
    return m_DroppedCount == droppedBefore;
}

void OrdinaryAncestorPoses::DropMoved()
{
    for (uint32 entry = 0u; entry < m_Sources.size(); ++entry)
    {
        if (m_Sources[entry].Moved)
            Drop(entry);
    }
}

// A dead end of a chain has no component that could change, and an ancestor at rest does not move, so only this pass
// finds that no body needs them. Each row keeps its place among the others, so a parent stays before its children.
void OrdinaryAncestorPoses::CloseGaps(std::span<uint32> keptEntries)
{
    const uint32 count = static_cast<uint32>(m_Entities.size());
    if (m_DroppedCount * 2u <= count)
        return;
    // First a mark at each needed row. The children of a row have higher entries, so they mark it before its turn.
    m_NewEntries.assign(count, kNone);
    for (const uint32 entry : keptEntries)
    {
        if (entry < count)
            m_NewEntries[entry] = entry;
    }
    for (uint32 entry = count; entry-- > 0u;)
    {
        const bool isNeeded = m_NewEntries[entry] != kNone;
        const uint32 parent = m_Sources[entry].Parent;
        if (!m_Entities[entry].IsValid())
            m_NewEntries[entry] = kNone;
        else if (!isNeeded)
            Drop(entry);
        else if (parent != kNone)
            m_NewEntries[parent] = parent;
    }

    const auto newEntryOf = [this, count](uint32 entry) { return entry < count ? m_NewEntries[entry] : kNone; };
    uint32 kept = 0u;
    for (uint32 entry = 0u; entry < count; ++entry)
    {
        if (!m_Entities[entry].IsValid())
            continue;
        m_NewEntries[entry] = kept;
        m_EntryOfEntity.find(m_Entities[entry].Bits())->second = kept;
        m_Entities[kept] = m_Entities[entry];
        m_Poses[kept] = m_Poses[entry];
        Source& source = m_Sources[kept];
        source = m_Sources[entry];
        source.Parent = newEntryOf(source.Parent);
        source.Carrier = newEntryOf(source.Carrier);
        ++kept;
    }
    m_Entities.resize(kept);
    m_Sources.resize(kept);
    m_Poses.resize(kept);
    m_DroppedCount = 0u;
    for (uint32& entry : keptEntries)
        entry = newEntryOf(entry);
}

// The parent of an ancestor that its Transform does not place has no effect on its pose. An empty row counts as another
// parent, so the ancestors under a dropped one go with it.
bool OrdinaryAncestorPoses::HasSameParent(const Source& source, const Components::Parent* parent) const
{
    if (source.IsPlaced || source.Pointers.Transform == nullptr)
        return true;
    const bool hasParent = parent != nullptr && parent->Entity.IsValid();
    if (source.Parent == kNone)
        return !hasParent;
    return hasParent && m_Entities[source.Parent] == parent->Entity;
}

void OrdinaryAncestorPoses::Drop(uint32 entry)
{
    m_EntryOfEntity.erase(m_Entities[entry].Bits());
    m_Entities[entry] = {};
    m_Sources[entry] = {};
    ++m_DroppedCount;
}

void OrdinaryAncestorPoses::Compose(uint32 entry)
{
    Source& source = m_Sources[entry];
    const Components::WorldTransform* parentPose = source.Carrier != kNone ? &m_Poses[source.Carrier] : nullptr;
    m_Poses[entry] = ComposeOrdinaryPose(parentPose, source.Pointers.Transform, source.Pointers.WorldTransform);
    if (const void* placedBy = PlacingComponent(source.Pointers))
        std::memcpy(source.PlacedBy.data(), placedBy, source.PlacedBy.size());
}
} // namespace GameEngine::PhysicsECS
