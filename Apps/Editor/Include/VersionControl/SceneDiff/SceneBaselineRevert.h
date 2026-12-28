#pragma once

// Writes the values of the committed version of a scene into the open scene: "Revert Entity to Baseline" and the
// restore of a removed entity in the Hierarchy, and "Revert Property to Baseline" in the Inspector.

#include "ECS/ECS.h"
#include "VersionControl/SceneDiff/SceneDiff.h"

#include <string>
#include <string_view>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{
class EditorChangeNotifications;
class UndoRedoService;

/// The live entity with the scene id `sceneId`, or an invalid handle.
ECS::EntityHandle FindEntityBySceneId(const ECS::World& world, std::string_view sceneId);

/// Gives `entity` the values and the parent that `object` has in the committed version, as one undo step. Deletes an
/// entity that the committed version does not have, with its children. False when a part cannot be written: `outError`
/// has the reason, and the components, the points of a spline and the parent are as before. The step does not hold the
/// notes of a mark-up or the plan and the records of an AI group, so they can keep the values of the committed version.
bool RevertEntityToBaseline(ECS::World& world, ECS::EntityHandle entity, const SceneObjectDiff& object,
                            UndoRedoService* undo, EditorChangeNotifications* notifications, std::string& outError);

/// The same for one property of a component that the committed version has.
bool RevertPropertyToBaseline(ECS::World& world, ECS::EntityHandle entity, const ScenePropertyDiff& property,
                              UndoRedoService* undo, EditorChangeNotifications* notifications, std::string& outError);

/// Creates the removed entity `object` of the committed version, with its scene id, its components, its parent and,
/// when the file has a line for its place, its row among its siblings.
/// Records no undo step. False when a part cannot be written: the world then has an unfinished entity, and `outError`
/// has the reason.
bool CreateEntityOfBaseline(ECS::World& world, const SceneObjectDiff& object, ECS::EntityHandle& outEntity,
                            std::string& outError);

} // namespace GameEngine::Editor
