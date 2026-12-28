#include "Scene/SavedEntityOrder.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneLostPrefab.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/PrefabOverrideWriter.h"
#include "Scene/SavedSections.h"
#include "Types/Types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <tuple>

namespace GameEngine::Scene
{
namespace
{

using EntitySet = FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash>;

// A part of the sorted siblings: [Begin, End).
struct SiblingRange
{
    std::size_t Begin = 0;
    std::size_t End = 0;
};

// True for an object of the file of a subscene. The root of the subscene is an object of the scene.
bool ComesWithSubscene(const SavedSubscenes& subscenes, ECS::EntityHandle entity)
{
    const auto root = subscenes.RootByObject.find(entity);
    return root != subscenes.RootByObject.end() && root->second != entity;
}

// Every entity of `entities` with its place, sorted by group, then as the Hierarchy panel sorts siblings. An entity
// whose parent is not in `entities` is a root. The scene's own objects under one subscene are in the group of its root,
// whatever object of it is above them. So when such an object is gone from the subscene, the values and the sections of
// the others stay as they are. The objects under an instance whose prefab did not load are in the order of the load, which
// is the one of the file.
std::vector<SavedSibling> SortSiblings(const ECS::World& world, const SavedSubscenes& subscenes,
                                       const std::vector<ECS::EntityHandle>& entities,
                                       const std::vector<bool>& isInSave)
{
    std::vector<SavedSibling> siblings;
    siblings.reserve(entities.size());
    for (const ECS::EntityHandle entity : entities)
    {
        SavedSibling& sibling = siblings.emplace_back();
        sibling.Entity = entity;
        const auto* parent = world.GetComponent<Components::Parent>(entity);
        if (parent && parent->Entity.IsValid() && world.IsValid(parent->Entity) &&
            parent->Entity.Index < isInSave.size() && isInSave[parent->Entity.Index])
        {
            sibling.Group = parent->Entity.Index + 1;
            sibling.KeepsPlace = world.HasComponent<Components::SceneLostPrefab>(parent->Entity);
            const auto subscene = subscenes.RootByObject.find(parent->Entity);
            if (subscene != subscenes.RootByObject.end() && !ComesWithSubscene(subscenes, entity))
            {
                sibling.Group = subscene->second.Index + 1;
                sibling.IsOwnInSubscene = true;
                sibling.KeepsPlace = false;
            }
        }
        sibling.Place = Components::PlaceAmongSiblings(world.GetComponent<Components::HierarchyOrder>(entity));
    }
    std::sort(siblings.begin(), siblings.end(), [](const SavedSibling& a, const SavedSibling& b)
              {
                  const std::int64_t rowOfA = a.KeepsPlace ? 0 : a.Place;
                  const std::int64_t rowOfB = b.KeepsPlace ? 0 : b.Place;
                  return std::tie(a.Group, a.IsOwnInSubscene, rowOfA, a.Entity) <
                         std::tie(b.Group, b.IsOwnInSubscene, rowOfB, b.Entity);
              });
    return siblings;
}

// The entities of the prefab instances that a save writes. The file has a section for each root and none for a part.
struct InstanceEntities
{
    EntitySet Roots;
    EntitySet Parts;
};

InstanceEntities CollectInstanceEntities(std::span<const SavedPrefabInstance> instances)
{
    InstanceEntities entities;
    for (const SavedPrefabInstance& instance : instances)
    {
        entities.Roots.insert(instance.h);
        for (const auto& [address, member] : instance.members)
        {
            if (member != instance.h)
                entities.Parts.insert(member);
        }
    }
    return entities;
}

// The first of `siblings` that stands behind all rows of another file: the objects of a subscene, or the parts of a
// prefab instance. The end when they are under no row of another file.
std::size_t FindFirstBehindAnotherFile(const ECS::World& world, const InstanceEntities& instances,
                                       std::span<const SavedSibling> siblings)
{
    const auto ownInSubscene = std::ranges::find(siblings, true, &SavedSibling::IsOwnInSubscene);
    std::size_t behind = static_cast<std::size_t>(ownInSubscene - siblings.begin());
    const ECS::EntityHandle parent = Components::LiveParentOf(world, siblings.front().Entity);
    if (!instances.Roots.contains(parent) && !instances.Parts.contains(parent))
        return behind;
    while (behind > 0 && !instances.Parts.contains(siblings[behind - 1].Entity))
        --behind;
    return behind;
}

// Sorts `subscenes` as their roots stand in `entities`.
void SortSubscenesAs(const std::vector<ECS::EntityHandle>& entities, SavedSubscenes& subscenes)
{
    if (subscenes.All.size() < 2)
        return;
    FastHashMap<ECS::EntityHandle, std::size_t, ECS::EntityHandleHash> rowByRoot;
    rowByRoot.reserve(subscenes.All.size());
    for (const SavedSubscene& subscene : subscenes.All)
        rowByRoot.emplace(subscene.h, entities.size());
    for (std::size_t row = 0; row < entities.size(); ++row)
    {
        if (const auto root = rowByRoot.find(entities[row]); root != rowByRoot.end())
            root->second = row;
    }
    std::sort(subscenes.All.begin(), subscenes.All.end(), [&rowByRoot](const SavedSubscene& a, const SavedSubscene& b)
              { return rowByRoot.at(a.h) < rowByRoot.at(b.h); });
}

} // namespace

std::vector<SavedSibling> OrderEntitiesForSave(const ECS::World& world, SavedSubscenes& subscenes,
                                               std::vector<ECS::EntityHandle>& entities)
{
    ECS::EntityIndex highestIndex = 0;
    for (const ECS::EntityHandle entity : entities)
        highestIndex = std::max(highestIndex, entity.Index);
    std::vector<bool> isWaiting(static_cast<std::size_t>(highestIndex) + 1);
    for (const ECS::EntityHandle entity : entities)
        isWaiting[entity.Index] = true;

    std::vector<SavedSibling> siblings = SortSiblings(world, subscenes, entities, isWaiting);
    std::vector<SiblingRange> rangeByGroup(static_cast<std::size_t>(highestIndex) + 2);
    for (std::size_t begin = 0; begin < siblings.size();)
    {
        std::size_t end = begin;
        while (end < siblings.size() && siblings[end].Group == siblings[begin].Group)
            ++end;
        rangeByGroup[siblings[begin].Group] = SiblingRange{begin, end};
        begin = end;
    }

    entities.clear();
    std::vector<SiblingRange> open{rangeByGroup[0]}; // the siblings left at each depth
    while (!open.empty())
    {
        SiblingRange& left = open.back();
        if (left.Begin == left.End)
        {
            open.pop_back();
            continue;
        }
        const ECS::EntityHandle entity = siblings[left.Begin++].Entity;
        entities.push_back(entity);
        isWaiting[entity.Index] = false;
        open.push_back(rangeByGroup[static_cast<std::size_t>(entity.Index) + 1]);
    }

    // No root leads to the entities of a parent cycle: they follow in the order of their handles.
    const std::size_t reached = entities.size();
    for (const SavedSibling& sibling : siblings)
    {
        if (isWaiting[sibling.Entity.Index])
            entities.push_back(sibling.Entity);
    }
    std::sort(entities.begin() + static_cast<std::ptrdiff_t>(reached), entities.end());
    SortSubscenesAs(entities, subscenes);
    return siblings;
}

SavedPlaces NumberEntitiesForSave(const ECS::World& world, const SavedSubscenes& subscenes,
                                  std::span<const SavedPrefabInstance> instances,
                                  std::span<const SavedSibling> siblings)
{
    const InstanceEntities instanceEntities = CollectInstanceEntities(instances);
    SavedPlaces places;
    places.reserve(siblings.size());
    while (!siblings.empty())
    {
        const auto nextGroup = std::ranges::find_if(siblings, [group = siblings.front().Group](const SavedSibling& sibling)
                                                    { return sibling.Group != group; });
        const std::span<const SavedSibling> group(siblings.begin(), nextGroup);
        siblings = std::span<const SavedSibling>(nextGroup, siblings.end());
        const std::size_t behind = FindFirstBehindAnotherFile(world, instanceEntities, group);
        std::int32_t place = 0;
        for (std::size_t index = 0; index < group.size(); ++index)
        {
            if (index == behind)
                place = std::max(place, Components::kFirstPlaceBehindAnotherFile);
            const SavedSibling& sibling = group[index];
            // How many pieces a generator makes must not change the places of the objects beside them. The file has no
            // place of an object of a subscene, so with a step for each one the next save would write other places.
            if (world.HasComponent<Components::RuntimeOnlyEntity>(sibling.Entity) ||
                ComesWithSubscene(subscenes, sibling.Entity))
                continue;
            if (sibling.KeepsPlace)
            {
                if (const auto* own = world.GetComponent<Components::HierarchyOrder>(sibling.Entity))
                    places.emplace(sibling.Entity, own->order);
                continue;
            }
            places.emplace(sibling.Entity, place);
            place += Components::kHierarchyOrderStep;
        }
    }
    return places;
}

} // namespace GameEngine::Scene
