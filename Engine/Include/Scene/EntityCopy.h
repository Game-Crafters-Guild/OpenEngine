#pragma once

#include "ECS/ECS.h"

#include <span>
#include <string>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{

/// Copies each entity of `roots` with everything below it into the same world. A copy is an object of its own:
/// - What the engine holds for an entity at run time (a physics body, a skeleton pose, the points of a spline, a terrain,
///   a playing animation) is not shared, so each one moves, plays and ends without the other.
/// - It has the values that the components have at the call. What runs starts again, as after a load: a body has the start
///   velocity of its Physics Body, an animation graph is at its first state, and an agent looks for its own path.
/// - A component of a copy that names an entity of the copied tree names the copy of it. A name of any other entity stays.
///   An EntityHandle in a std::array or in a nested struct of a component stays on the original too, because no field table
///   lists it.
/// - The scene data of a component that no loaded module has keeps its text. When a line of it holds the id of an entity of
///   the tree, a warning names the line, because the id can be a reference to the original.
/// - A copy of a placed instance of a prefab is one too, with its overrides. A copy of a spawned one is a spawned one. A
///   copy of a subscene is one more subscene of the same file, at the offset of the first one. To put it at another
///   place, write another `offset` in the scene file: a save does not keep a move of its objects.
/// - It has the parent of its original and stands behind it in the Hierarchy. It has the name of its original, or the
///   name that `rootNames` holds for it. An empty text in `rootNames` leaves the name of the original.
///
/// What a generator made below an entity (RuntimeOnlyEntity) is not copied: the generator of the copy makes it. No root is
/// twice in `roots` or below another one. Returns the copy of each root, in the same order, or nothing, with no copy left
/// in the world, when a root is not alive or the world has no room. Main thread only, outside a system or a job.
std::vector<ECS::EntityHandle> CopyEntitySubtrees(ECS::World& world, std::span<const ECS::EntityHandle> roots,
                                                  std::span<const std::string> rootNames = {});

} // namespace GameEngine::Scene
