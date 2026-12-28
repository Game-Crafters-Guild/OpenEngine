#pragma once

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/ECS.h"

#include <span>
#include <string_view>
#include <vector>

namespace GameEngine {
namespace Editor {

// Makes an entity of the open scene, as the last row under `parent` ({} = the scene root). An empty `name` gives no
// Name. Each tool and menu that makes an object for the user starts here. Invalid when the world has no room.
ECS::EntityHandle MakeSceneEntity(ECS::World& world, std::string_view name, const Components::Transform& transform,
                                  ECS::EntityHandle parent = {});

// Gives each entity that has no HierarchyOrder the next one (Components::EntitiesWithNoPlace), so it keeps its row when
// a row beside it goes and comes back. It writes down what the Hierarchy shows, so it is no edit and no step of the
// undo history. SceneEditorController calls it once per frame outside Play, and StepCapture before a step copies an
// object, so who makes one object calls nothing. Who makes more than one together names them in `last`: they come behind
// all others, in that order. The Hierarchy lists objects with no place by handle, which is not the order of their
// creation.
void GivePlacesToNewRows(ECS::World& world, std::span<const ECS::EntityHandle> last = {});

// Sorts `entities` into the order the Hierarchy lists siblings in
// (Components::PrecedesAmongSiblings).
void SortByHierarchyOrder(ECS::World& world, std::vector<ECS::EntityHandle>& entities);

// The children of `parent` ({} = the scene roots) in Hierarchy sibling order.
// A Parent naming a dead entity counts as a root. Scans the whole world.
std::vector<ECS::EntityHandle> ChildrenInHierarchyOrder(ECS::World& world, ECS::EntityHandle parent);

// Writes HierarchyOrder 0, 10, 20, ... onto `siblings` in the given order.
void WriteSiblingOrder(ECS::World& world, std::span<const ECS::EntityHandle> siblings);

} // namespace Editor
} // namespace GameEngine
