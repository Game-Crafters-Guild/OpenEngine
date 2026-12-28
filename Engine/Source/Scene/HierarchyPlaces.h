#pragma once

// The places of a scene file: what a load gives each entity, what a change of a prefab gives the parts of its open
// instances, and which places a save writes. The order of the sections is the order of the Hierarchy, so a file holds a
// place line only where the two differ.

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{

// The place among its siblings that each entity gets in a saved file.
using SavedPlaces = FastHashMap<ECS::EntityHandle, std::int32_t, ECS::EntityHandleHash>;

// Where the Hierarchy of a world ends: what a scene that is added to the world goes behind.
struct HierarchyEnd
{
    std::int32_t HighestPlace = 0;
    std::vector<ECS::EntityHandle> RootsWithNoPlace; // made while the world ran, the lower handle first
};

HierarchyEnd FindHierarchyEnd(ECS::World& world);

// The entities that the load of a file made, in the order of the file. The ones from PartsBegin to PartsEnd are the
// parts of its prefab instances. This file has no section for them, and their prefab says how they follow each other.
struct LoadedEntities
{
    std::span<const ECS::EntityHandle> All;
    std::size_t PartsBegin = 0;
    std::size_t PartsEnd = 0;
};

// Gives each entity of a loaded file its place. An entity with no place in its file follows the sibling before it
// there, and a subscene with none goes last. A place in the file counts all siblings (NumberEntitiesForSave), so the
// parts of an instance take the rows between the objects that the file puts there. `addedBehind` is the end of the
// Hierarchy before the load of a scene that is added to a world, and null for a scene that has the world alone, for a
// subscene and for a prefab. The objects under an instance whose prefab did not load keep the places of the file, which
// count the parts that are not there.
void PlaceLoadedEntities(ECS::World& world, const LoadedEntities& loaded, const HierarchyEnd* addedBehind);

// An entity directly under a part of an instance whose prefab changed.
struct ChangedSibling
{
    ECS::EntityHandle Entity;
    std::optional<std::int32_t> PlaceInPrefab; // none for an object that the scene adds to the instance
    bool IsNewHere = false;                    // the change put this part under its parent
};

// Lists the parts under each parent as their prefab does now. An object of the scene stays behind the part that it stood
// behind, and one that stood behind all parts stays last. True when a row changed.
bool FollowPlacesOfPrefab(ECS::World& world, std::span<const ChangedSibling> siblings);

// The entities that a file has a section for, each group in the order of the file. The groups follow each other there.
struct SectionsInFile
{
    std::vector<ECS::EntityHandle> Entities;
    std::vector<ECS::EntityHandle> PrefabInstances;
    std::vector<ECS::EntityHandle> Subscenes;
};

// The places of `places` (NumberEntitiesForSave) that a save writes (SceneWriteContext::PlacesToWrite): those of the
// entities that a load of `file` would put into another place.
SavedPlaces FindPlacesToWrite(const ECS::World& world, const SavedPlaces& places, const SectionsInFile& file);

} // namespace GameEngine::Scene
