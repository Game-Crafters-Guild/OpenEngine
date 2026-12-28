#pragma once

#include "ECS/ECS.h"

#include <string>

namespace GameEngine::Editor
{

// set_component's Parent: puts `entity` under `parent`, or at the top of the scene for an invalid handle, and keeps its
// local Transform. The instances of a prefab part that leaves its instance keep their prefabs loaded, as after a move in
// the Hierarchy. Returns an empty string, or a refusal that leaves the world as it was.
std::string WriteParent(ECS::World& world, ECS::EntityHandle entity, ECS::EntityHandle parent);

} // namespace GameEngine::Editor
