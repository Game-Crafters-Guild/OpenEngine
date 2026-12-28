#pragma once

// The ids that the last game save or autosave of a world gave to its entities. The world itself does not get them: a
// game finds its scene objects by the ids that they have there. Private to the scene IO sources. Main thread.

#include "Scene/SavedSections.h"

namespace GameEngine::Scene
{

// Puts the ids of the last save of `world` into `ids`, which holds the ids in the world. An entity that got another
// id in the world since then keeps that one, and so does an entity that the save wrote as a part of a prefab instance.
// Sorts `entities` by their right to an id that two of them have: the one that a file knows by its id in the world,
// then the ones that no file knows, then the ones whose id is only in a file.
void StartFromSavedEntityIds(const ECS::World& world, std::vector<ECS::EntityHandle>& entities, SceneTagMap& ids);

// Keeps `ids`, the ids of a file, for the next save of `world`, in place of those of the last one.
void KeepSavedEntityIds(const ECS::World& world, const SceneTagMap& ids);

} // namespace GameEngine::Scene
