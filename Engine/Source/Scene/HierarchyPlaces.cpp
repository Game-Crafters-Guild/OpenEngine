#include "Scene/HierarchyPlaces.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/PrefabInstance.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneLostPrefab.h"
#include "Components/SceneSubsceneInstance.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Types/Types.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace GameEngine::Components
{

std::vector<ECS::EntityHandle> EntitiesWithNoPlace(ECS::World& world)
{
    std::vector<ECS::EntityHandle> found;
    world.Query<ECS::Optional<Parent>>().Without<HierarchyOrder, RuntimeOnlyEntity>().IncludeDisabled().Each(
        [&world, &found](ECS::EntityHandle entity, const Parent* parent)
        {
            if (!parent || !world.IsValid(parent->Entity) || !world.HasComponent<SceneLostPrefab>(parent->Entity))
                found.push_back(entity);
        });
    // An entity with no component is in no archetype: only the count of the live entities shows it.
    if (world.Query<ECS::Optional<Parent>>().IncludeDisabled().Count() != world.GetEntityCount())
    {
        std::ranges::copy_if(world.GetAliveEntitiesSnapshot(), std::back_inserter(found),
                             [&world](ECS::EntityHandle entity) { return !world.GetEntityArchetype(entity); });
    }
    std::ranges::sort(found);
    return found;
}

} // namespace GameEngine::Components

namespace GameEngine::Scene
{

using Components::HierarchyOrder;

namespace
{

// The siblings under one parent: the ones that the file has a section for, and the parts of a prefab instance.
struct SiblingGroup
{
    std::vector<ECS::EntityHandle> Own;
    std::vector<ECS::EntityHandle> Parts;
};

// The siblings of each parent, and the roots under an invalid handle.
using SiblingGroups = FastHashMap<ECS::EntityHandle, SiblingGroup, ECS::EntityHandleHash>;

constexpr std::int64_t kPlaceStep = Components::kHierarchyOrderStep;

SiblingGroups GroupSiblings(const ECS::World& world, const LoadedEntities& loaded)
{
    SiblingGroups groups;
    for (std::size_t index = 0; index < loaded.All.size(); ++index)
    {
        const ECS::EntityHandle entity = loaded.All[index];
        if (!world.IsValid(entity))
            continue;
        SiblingGroup& group = groups[Components::LiveParentOf(world, entity)];
        const bool isPart = index >= loaded.PartsBegin && index < loaded.PartsEnd;
        (isPart ? group.Parts : group.Own).push_back(entity);
    }
    return groups;
}

// Numbers `siblings` in their order and returns the next free place. A save counts the scene's objects under a whole
// subscene in one row, so each of them keeps its place: a place for each parent would give them other lines.
std::int64_t NumberSiblings(ECS::World& world, std::span<const ECS::EntityHandle> siblings, std::int64_t firstPlace)
{
    std::int64_t place = firstPlace;
    for (const ECS::EntityHandle entity : siblings)
    {
        const HierarchyOrder* const held = world.GetComponent<HierarchyOrder>(entity);
        if (held && held->order >= Components::kFirstPlaceBehindAnotherFile)
            place = std::max<std::int64_t>(place, held->order);
        const std::int64_t stored = std::min<std::int64_t>(place, std::numeric_limits<std::int32_t>::max());
        if (!held || held->order != stored)
            world.AddComponentImmediate(entity, HierarchyOrder{static_cast<std::int32_t>(stored)});
        place += kPlaceStep;
    }
    return place;
}

// True for the root of a prefab instance or a subscene. Its section comes after all [entity] sections of the file.
bool HasSectionAfterTheEntities(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.HasComponent<Components::PrefabInstance>(entity) ||
           world.HasComponent<Components::SceneSubsceneInstance>(entity);
}

using PlacedSibling = std::pair<std::int64_t, ECS::EntityHandle>;

// Sorts `siblings` by their places. The ones with the same place keep their order.
void SortByPlace(std::vector<PlacedSibling>& siblings)
{
    std::ranges::stable_sort(siblings, {}, &PlacedSibling::first);
}

// The siblings of `group` as the Hierarchy lists them. One of the file with no place goes behind the one before it there,
// and a subscene with none goes last. A place in the file counts the siblings before it, the parts too. The place of a
// part counts only parts, so the parts keep their order and fill the rows that the file leaves free.
std::vector<ECS::EntityHandle> OrderLoadedSiblings(const ECS::World& world, SiblingGroup& group)
{
    std::stable_partition(group.Own.begin(), group.Own.end(),
                          [&world](ECS::EntityHandle entity) { return !HasSectionAfterTheEntities(world, entity); });
    std::vector<PlacedSibling> placed;
    placed.reserve(group.Own.size());
    std::int64_t place = std::numeric_limits<std::int64_t>::min();
    for (const ECS::EntityHandle entity : group.Own)
    {
        if (const HierarchyOrder* const authored = world.GetComponent<HierarchyOrder>(entity))
            place = authored->order;
        else if (world.HasComponent<Components::SceneSubsceneInstance>(entity))
            place = std::numeric_limits<std::int64_t>::max();
        placed.emplace_back(place, entity);
    }
    SortByPlace(placed);
    std::sort(group.Parts.begin(), group.Parts.end(), [&world](ECS::EntityHandle a, ECS::EntityHandle b)
              { return Components::PrecedesAmongSiblings(world, a, b); });

    std::vector<ECS::EntityHandle> siblings;
    siblings.reserve(group.Own.size() + group.Parts.size());
    auto part = group.Parts.begin();
    for (const auto& [placeInFile, entity] : placed)
    {
        while (part != group.Parts.end() && static_cast<std::int64_t>(siblings.size()) * kPlaceStep < placeInFile)
            siblings.push_back(*part++);
        siblings.push_back(entity);
    }
    siblings.insert(siblings.end(), part, group.Parts.end());
    return siblings;
}

} // namespace

HierarchyEnd FindHierarchyEnd(ECS::World& world)
{
    HierarchyEnd end{.HighestPlace = Components::HighestHierarchyOrder(world),
                     .RootsWithNoPlace = Components::EntitiesWithNoPlace(world)};
    std::erase_if(end.RootsWithNoPlace, [&world](ECS::EntityHandle entity)
                  { return Components::LiveParentOf(world, entity).IsValid(); });
    return end;
}

void PlaceLoadedEntities(ECS::World& world, const LoadedEntities& loaded, const HierarchyEnd* addedBehind)
{
    std::int64_t firstRootPlace = 0;
    if (addedBehind)
        firstRootPlace = NumberSiblings(world, addedBehind->RootsWithNoPlace, addedBehind->HighestPlace + kPlaceStep);
    for (auto& [parent, group] : GroupSiblings(world, loaded))
    {
        if (!parent.IsValid() || !world.HasComponent<Components::SceneLostPrefab>(parent))
            NumberSiblings(world, OrderLoadedSiblings(world, group), parent.IsValid() ? 0 : firstRootPlace);
    }
}

bool FollowPlacesOfPrefab(ECS::World& world, std::span<const ChangedSibling> siblings)
{
    FastHashMap<ECS::EntityHandle, std::vector<ChangedSibling>, ECS::EntityHandleHash> groups;
    for (const ChangedSibling& sibling : siblings)
        groups[Components::LiveParentOf(world, sibling.Entity)].push_back(sibling);

    bool changed = false;
    for (auto& [parent, group] : groups)
    {
        std::ranges::sort(group, [&world](ECS::EntityHandle a, ECS::EntityHandle b)
                          { return Components::PrecedesAmongSiblings(world, a, b); }, &ChangedSibling::Entity);
        std::vector<ECS::EntityHandle> shown;
        shown.reserve(group.size());
        for (const ChangedSibling& sibling : group)
            shown.push_back(sibling.Entity);

        // Nothing stood behind a part that is new here, so these come last and no object follows them.
        const auto newHere = std::ranges::stable_partition(group, [](const ChangedSibling& sibling)
                                                           { return !sibling.IsNewHere; });
        const auto isOldPart = [](const ChangedSibling& sibling) { return sibling.PlaceInPrefab && !sibling.IsNewHere; };
        const auto behindOldParts = std::find_if(group.rbegin(), group.rend(), isOldPart).base();
        std::vector<PlacedSibling> placed;
        placed.reserve(group.size());
        std::int64_t place = std::numeric_limits<std::int64_t>::min();
        for (auto sibling = group.begin(); sibling != group.end(); ++sibling)
        {
            if (sibling->PlaceInPrefab)
                place = *sibling->PlaceInPrefab;
            else if (sibling >= behindOldParts)
                place = std::numeric_limits<std::int64_t>::max();
            placed.emplace_back(place, sibling->Entity);
        }
        SortByPlace(placed);
        // A new part has the place of its prefab, so the places that it is beside count again.
        if (newHere.empty() && std::ranges::equal(placed, shown, {}, &PlacedSibling::second))
            continue;
        std::ranges::transform(placed, shown.begin(), &PlacedSibling::second);
        NumberSiblings(world, shown, 0);
        changed = true;
    }
    return changed;
}

SavedPlaces FindPlacesToWrite(const ECS::World& world, const SavedPlaces& places, const SectionsInFile& file)
{
    struct SiblingPlaces
    {
        std::int64_t BeforeInFile = -kPlaceStep;
        std::int64_t Highest = -kPlaceStep;
    };
    // The parts of an instance and the objects of a subscene are siblings that this file has no section for, so only the
    // children of an [entity] section and the roots, under an invalid handle, can go without a place.
    FastHashMap<ECS::EntityHandle, SiblingPlaces, ECS::EntityHandleHash> placesByParent;
    placesByParent.reserve(file.Entities.size() + 1);
    placesByParent.emplace(ECS::EntityHandle{}, SiblingPlaces{});
    for (const ECS::EntityHandle entity : file.Entities)
        placesByParent.emplace(entity, SiblingPlaces{});

    SavedPlaces toWrite;
    for (const std::vector<ECS::EntityHandle>* const sections : {&file.Entities, &file.PrefabInstances})
    {
        for (const ECS::EntityHandle entity : *sections)
        {
            const auto siblings = placesByParent.find(Components::LiveParentOf(world, entity));
            const auto placed = places.find(entity);
            if (placed == places.end())
                continue;
            const std::int32_t place = placed->second;
            if (siblings == placesByParent.end() || place != siblings->second.BeforeInFile + kPlaceStep)
                toWrite.emplace(entity, place);
            if (siblings == placesByParent.end())
                continue;
            siblings->second.BeforeInFile = place;
            siblings->second.Highest = std::max<std::int64_t>(siblings->second.Highest, place);
        }
    }
    // A load puts a subscene with no place behind all of these.
    for (const ECS::EntityHandle subscene : file.Subscenes)
    {
        const auto siblings = placesByParent.find(Components::LiveParentOf(world, subscene));
        const auto placed = places.find(subscene);
        if (placed != places.end() &&
            (siblings == placesByParent.end() || placed->second < siblings->second.Highest))
            toWrite.insert(*placed);
    }
    return toWrite;
}

} // namespace GameEngine::Scene
