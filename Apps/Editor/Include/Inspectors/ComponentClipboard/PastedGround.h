#pragma once

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "ECS/ECS.h"

#include <string>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{
class SceneDocumentManager;
class UndoRedoService;

/// The sculpted and painted ground that the values of one paste name. The values are written without it
/// (WriteComponentSettings), so a paste never makes two objects name one ground.
class PastedGround
{
public:
    /// Records that the pasted values of component `typeId` name `file`, which the component did not take. Another file
    /// than a ground does not count. `isAdded`: the entity did not have the component before the paste.
    void AddLeftOut(ECS::ComponentTypeId typeId, const GUID& file, AssetType type, bool isAdded);

    /// Gives each component that the paste added to `entity` its ground. That is the ground itself when no component
    /// of `world` names it and it has no file yet or a file of the open scene (`document`), so a move by Copy, Remove
    /// Component and Paste keeps it. Else a modifier gets a copy, and a planet gets no ground. A prefab that names the
    /// ground does not count here: the first stroke on a modifier, and the save of a planet, make a copy then.
    void Place(ECS::World& world, ECS::EntityHandle entity, const SceneDocumentManager* document);

    /// Commits a command to the open compound of `undo`, after the command of the components: an undo of the paste
    /// marks each copy, and each ground that an undo had left before the paste, as left by an undo
    /// (TerrainService::MarkZonePayloadLeftByUndo). So no close asks about them.
    void CommitUndoMark(ECS::World& world, ECS::EntityHandle entity, UndoRedoService& undo) const;

    /// For the user: what the paste left out, and how to get it. Empty when it left nothing out.
    std::string Notice() const;

private:
    std::vector<std::pair<ECS::ComponentTypeId, GUID>> m_ToPlace;
    std::vector<ECS::ComponentTypeId> m_LeftByUndo; // the modifiers whose ground holds no stroke after an undo
    bool m_IsLeftOut = false;
    bool m_IsMissing = false; // no file of the project has it, and the editor does not hold it
};

} // namespace GameEngine::Editor
