#pragma once

#include "ECS/Entity.h"
#include "Scene/HierarchyPlaces.h"
#include "Scene/SavedSections.h"

#include <span>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{
struct SavedPrefabInstance;

// Sorts `entities` and `subscenes` into the order of a saved file: each entity after its parent, and siblings as the
// Hierarchy panel shows them. The scene's own objects under one subscene come behind the objects of it. Returns the
// entities as siblings, one group after the other, for NumberEntitiesForSave.
std::vector<SavedSibling> OrderEntitiesForSave(const ECS::World& world, SavedSubscenes& subscenes,
                                               std::vector<ECS::EntityHandle>& entities);
// Returns the place of each entity under its parent, also of one that has no HierarchyOrder: 0, 10, 20, ... The parts
// of `instances` count too. An object behind all rows of another file, such as the parts of its instance, starts at
// kFirstPlaceBehindAnotherFile. An entity that the engine made and an object that comes with a subscene have none. An
// object under an instance whose prefab did not load has the one of its HierarchyOrder, and none without it.
// `siblings` are from OrderEntitiesForSave, and nothing moved since.
// The world keeps its own places: an undo gives an object the one that it had among the places of its siblings.
SavedPlaces NumberEntitiesForSave(const ECS::World& world, const SavedSubscenes& subscenes,
                                  std::span<const SavedPrefabInstance> instances,
                                  std::span<const SavedSibling> siblings);

} // namespace GameEngine::Scene
