#include "Editor/Hierarchy/HierarchyReparent.h"

#include "Editor/Hierarchy/HierarchyOrdering.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"

#include <algorithm>
#include <iterator>

namespace GameEngine::Editor
{

namespace
{

bool Contains(std::span<const ECS::EntityHandle> entities, ECS::EntityHandle entity)
{
    return std::any_of(entities.begin(), entities.end(), [entity](const ECS::EntityHandle& e) { return e == entity; });
}

// The entity's Parent, HierarchyOrder and Transform as a hierarchy move's undo restores them.
HierarchyEntityState CaptureReparentState(ECS::World& world, ECS::EntityHandle entity)
{
    HierarchyEntityState s{};
    s.entity = entity;
    if (const auto* p = world.GetComponent<Components::Parent>(entity))
    {
        s.hadParent = p->Entity.IsValid() && world.IsValid(p->Entity);
        s.parent = *p;
    }
    if (const auto* o = world.GetComponent<Components::HierarchyOrder>(entity))
    {
        s.hadOrder = true;
        s.order = *o;
    }
    if (const auto* t = world.GetComponent<Components::Transform>(entity))
    {
        s.hadTransform = true;
        s.transform = *t;
    }
    return s;
}

std::vector<HierarchyEntityState> CaptureStates(ECS::World& world,
                                                                       std::span<const ECS::EntityHandle> entities)
{
    std::vector<HierarchyEntityState> states;
    states.reserve(entities.size());
    for (const ECS::EntityHandle e : entities)
        states.push_back(CaptureReparentState(world, e));
    return states;
}

} // namespace

ECS::EntityHandle GetEffectiveParent(ECS::World& world, ECS::EntityHandle entity)
{
    return Components::LiveParentOf(world, entity);
}

bool IsDescendantOf(ECS::World& world, ECS::EntityHandle node, ECS::EntityHandle possibleAncestor)
{
    if (!node.IsValid() || !possibleAncestor.IsValid())
        return false;
    if (!world.IsValid(node) || !world.IsValid(possibleAncestor))
        return false;

    ECS::EntityHandle cur = node;
    while (cur.IsValid() && world.IsValid(cur))
    {
        if (cur == possibleAncestor)
            return true;
        cur = GetEffectiveParent(world, cur);
    }
    return false;
}

std::size_t InsertIndexBesideSibling(ECS::World& world, ECS::EntityHandle destParent, ECS::EntityHandle target,
                                     bool afterTarget, std::span<const ECS::EntityHandle> moved)
{
    std::size_t staying = 0;
    for (const ECS::EntityHandle sibling : ChildrenInHierarchyOrder(world, destParent))
    {
        if (sibling == target)
            return afterTarget && !Contains(moved, target) ? staying + 1 : staying;
        if (!Contains(moved, sibling))
            ++staying;
    }
    return kInsertAtEnd;
}

HierarchyMoveStates MoveEntitiesKeepingWorldPose(ECS::World& world,
                                                 std::span<const ECS::EntityHandle> moved,
                                                 ECS::EntityHandle destParent,
                                                 std::size_t insertIndex)
{
    // The states below go into an undo step.
    GivePlacesToNewRows(world);
    std::vector<ECS::EntityHandle> siblings = ChildrenInHierarchyOrder(world, destParent);
    std::erase_if(siblings, [moved](const ECS::EntityHandle& e) { return Contains(moved, e); });
    insertIndex = std::min(insertIndex, siblings.size());
    siblings.insert(siblings.begin() + static_cast<std::ptrdiff_t>(insertIndex), moved.begin(), moved.end());

    // The renumbered siblings include every moved entity.
    std::vector<ECS::EntityHandle> affected = siblings;
    std::sort(affected.begin(), affected.end());
    affected.erase(std::unique(affected.begin(), affected.end()),
                   affected.end());

    std::vector<ECS::EntityHandle> reparented;
    std::copy_if(moved.begin(), moved.end(), std::back_inserter(reparented), [&world, destParent](ECS::EntityHandle e)
                 { return GetEffectiveParent(world, e) != destParent; });

    HierarchyMoveStates states;
    states.Before = CaptureStates(world, affected);
    states.PartsBefore = Scene::CapturePartPlaces(world, reparented);
    for (const ECS::EntityHandle e : moved)
        Components::ReparentKeepingWorldPose(world, e, destParent);
    WriteSiblingOrder(world, siblings);
    states.After = CaptureStates(world, affected);
    return states;
}

} // namespace GameEngine::Editor
