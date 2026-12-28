#include "KinematicParentPoses.h"

#include "PhysicsPoseWriteback.h"

#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/KinematicBody.h"
#include "PhysicsECS/Components/PhysicsBody.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"

namespace GameEngine::PhysicsECS
{
namespace
{
bool HasParentedKinematicBody(ECS::World& world)
{
    return world.Query<ECS::Read<Components::Parent>>().With<Components::KinematicBody>().Count() > 0u;
}
} // namespace

void KinematicParentPoses::Reset()
{
    *this = {};
}

KinematicParentPose KinematicParentPoses::Find(ECS::EntityHandle parent) const
{
    const uint32 entry = m_Poses.FindEntry(parent);
    if (entry == OrdinaryAncestorPoses::kNone || !m_Poses.HasTransform(entry))
        return {nullptr, false, m_Rebuilt};
    return {&m_Poses.PoseOf(entry), m_Ancestors[entry].IsSimulated, m_Rebuilt || m_Poses.HasMoved(entry)};
}

void KinematicParentPoses::Refresh(ECS::World& world, const Physics::PhysicsWorld& physics)
{
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    const std::size_t structuralVersion = world.GetStructuralChangeVersion();
    m_ComparedCount = 0u;
    m_Rebuilt = false;
    m_AnyMoved = false;

    if (!AreChainsCurrent(world, structuralVersion != m_StructuralVersion))
    {
        Rebuild(world, physics);
    }
    else if (m_HasBodies)
    {
        // The compare below finds each move of an ancestor with a physics component; the others open this gate.
        const bool transformsChanged =
            world.Query<ECS::Read<Components::Transform>>()
                .IncludeDisabled()
                .Without<Components::PhysicsBody, Components::CharacterController>()
                .ColumnChangedSince<Components::Transform>(m_TransformGate);
        if (transformsChanged || !m_PhysicsEntries.empty())
        {
            if (PlacePhysicsAncestors(world, physics))
            {
                m_AnyMoved = m_Poses.Refresh() > 0u;
                m_ComparedCount = static_cast<uint32>(m_Ancestors.size());
            }
            else
            {
                Rebuild(world, physics);
            }
        }
    }

    m_StructuralVersion = structuralVersion;
    m_ParentGate.LastRunVersion = entryVersion;
    m_TransformGate.LastRunVersion = entryVersion;
}

// The chains stay current while each parented kinematic body and each ancestor keeps its parent and its components.
bool KinematicParentPoses::AreChainsCurrent(ECS::World& world, bool structureChanged)
{
    // A body that is new, or that got a Parent or the KinematicBody tag, is in a stamped chunk.
    if (world.Query<ECS::Read<Components::Parent>>()
            .With<Components::KinematicBody>()
            .ColumnChangedSince<Components::Parent>(m_ParentGate))
    {
        return false;
    }
    if (!m_HasBodies)
        return true;
    if (structureChanged && !HasParentedKinematicBody(world))
        return false;
    const bool chainsCanDiffer = structureChanged || world.Query<ECS::Read<Components::Parent>>()
                                                         .IncludeDisabled()
                                                         .ColumnChangedSince<Components::Parent>(m_ParentGate);
    return !chainsCanDiffer || m_Poses.DropChangedChains(world);
}

void KinematicParentPoses::Rebuild(ECS::World& world, const Physics::PhysicsWorld& physics)
{
    m_Poses.Clear();
    m_Ancestors.clear();
    m_PhysicsEntries.clear();
    m_HasBodies = false;
    world.Query<ECS::Read<Components::Parent>>().With<Components::KinematicBody>().Each(
        [this, &world, &physics](ECS::EntityHandle /*entity*/, const Components::Parent& parent)
        {
            m_HasBodies = true;
            AddChain(world, physics, parent.Entity);
        });
    m_Rebuilt = true;
    m_ComparedCount = static_cast<uint32>(m_Ancestors.size());
}

// Adds `parent` and the ancestors that give it its pose, up to the first known one. The hierarchy takes the child of an
// entity with no Transform as a root, so such an entity ends the chain; its row shows when it gets a Transform.
void KinematicParentPoses::AddChain(ECS::World& world, const Physics::PhysicsWorld& physics, ECS::EntityHandle parent)
{
    m_ChainScratch.clear();
    uint32 above = OrdinaryAncestorPoses::kNone;
    ECS::EntityHandle cursor = parent;
    while (cursor.IsValid() && m_ChainScratch.size() < Components::kMaxHierarchyDepth)
    {
        above = m_Poses.FindEntry(cursor);
        if (above != OrdinaryAncestorPoses::kNone)
            break;
        ChainLink& link = m_ChainScratch.emplace_back();
        link.Row.Entity = cursor;
        link.Row.PlacedBy = FindPlacement(world, physics, link.Row, link.Pose);
        if (link.Row.PlacedBy != Placement::ByTransform || world.GetComponent<Components::Transform>(cursor) == nullptr)
            break;
        const auto* cursorParent = world.GetComponent<Components::Parent>(cursor);
        cursor = cursorParent ? cursorParent->Entity : ECS::EntityHandle{};
    }
    for (std::size_t index = m_ChainScratch.size(); index > 0u; --index)
        above = AddAncestor(world, m_ChainScratch[index - 1u], above);
}

// Adds one ancestor under the entry `above` and returns its entry.
uint32 KinematicParentPoses::AddAncestor(const ECS::World& world, const ChainLink& link, uint32 above)
{
    const ECS::EntityHandle entity = link.Row.Entity;
    const AncestorComponents components{world.GetComponent<Components::Transform>(entity),
                                        world.GetComponent<Components::WorldTransform>(entity),
                                        world.GetComponent<Components::PhysicsBody>(entity),
                                        world.GetComponent<Components::CharacterController>(entity)};
    const bool isPlaced = link.Row.PlacedBy != Placement::ByTransform;
    const uint32 entry = m_Poses.Add(entity, components, above, isPlaced ? &link.Pose : nullptr);
    // A loop in the Parent links brings an entity that has an entry.
    if (entry != m_Ancestors.size())
        return entry;

    Ancestor& added = m_Ancestors.emplace_back(link.Row);
    added.IsSimulated =
        link.Row.PlacedBy == Placement::ByPhysics ||
        (above != OrdinaryAncestorPoses::kNone && m_Poses.HasTransform(above) && m_Ancestors[above].IsSimulated);
    if (components.PhysicsBody != nullptr || components.CharacterController != nullptr)
        m_PhysicsEntries.push_back(entry);
    return entry;
}

// Gives each ancestor that its Transform does not place its current pose. Returns false when a body was built or
// released, so that something else places its entity now.
bool KinematicParentPoses::PlacePhysicsAncestors(ECS::World& world, const Physics::PhysicsWorld& physics)
{
    for (const uint32 entry : m_PhysicsEntries)
    {
        Components::WorldTransform pose{};
        const Ancestor& ancestor = m_Ancestors[entry];
        if (FindPlacement(world, physics, ancestor, pose) != ancestor.PlacedBy)
            return false;
        if (ancestor.PlacedBy != Placement::ByTransform)
            m_Poses.Place(entry, pose);
    }
    return true;
}

KinematicParentPoses::Placement KinematicParentPoses::FindPlacement(ECS::World& world,
                                                                    const Physics::PhysicsWorld& physics,
                                                                    const Ancestor& ancestor,
                                                                    Components::WorldTransform& outPose)
{
    if (ReadSimulatedPose(world, physics, ancestor.Entity, outPose))
        return Placement::ByPhysics;
    if (const auto* worldTransform = FindSyncedKinematicRootPose(world, ancestor.Entity))
    {
        outPose = *worldTransform;
        return Placement::ByWorldTransform;
    }
    return Placement::ByTransform;
}
} // namespace GameEngine::PhysicsECS
