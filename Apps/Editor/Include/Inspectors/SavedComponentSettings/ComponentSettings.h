#pragma once

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "ECS/ECS.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{
class ISceneAssetResolver;
}

namespace GameEngine::Editor
{
class EditorChangeNotifications;
class UndoRedoService;

/// One saved set of values of a component, as the lines of a scene file: "Stats.Health = 100".
struct ComponentSettings
{
    std::string Name;
    std::vector<std::string> Lines;
};

/// Whether settings that were saved under `name` are of the component `typeId` now, by the rule of a scene file: a full
/// name ("Combat::Health") finds its own component, and a short one ("Health") finds the component of the engine, else
/// the only one of the game. The name that a file gives the component now is always one of its names.
bool IsNameOfComponent(std::string_view name, ECS::ComponentTypeId typeId);

/// The values of the component of `entity` as lines for ComponentSettings, without the links that are set to another
/// entity. Empty when settings cannot hold the component, with the reason for the user in `outReason`.
std::vector<std::string> ReadComponentSettings(const ECS::World& world, ECS::EntityHandle entity,
                                               ECS::ComponentTypeId typeId, std::string_view* outReason = nullptr);

/// Writes `settings` to the component of `entity`, as one undo step. Its lines can have each name of the component
/// (IsNameOfComponent). A field without a line keeps its value. A line whose field is gone, or whose value the field
/// cannot take, is left out, and one warning names all of them. When no line can be written, nothing changes, the
/// result is false and `outNotice` has the reason. After a restore, `outNotice` names each unread text that another
/// value replaced (UnreadTexts). `assets` finds the assets that the lines name. Without it, an asset keeps its saved
/// GUID, and a line that needs the type of its asset is left out.
bool RestoreComponentSettings(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                              const ComponentSettings& settings, Scene::ISceneAssetResolver* assets,
                              UndoRedoService* undo, EditorChangeNotifications* notifications, std::string& outNotice);

/// Writes `values`, the component's bytes in the layout that its type has now, to `entity`, and adds a component that is
/// not there. A field that settings with these values do not save keeps its value: a file that the editor wrote for this
/// entity, the spline of a spline component, or the library of a terrain when `values` have none. `outFilesLeftOut`
/// gets each file that `values` name and the entity does not take. False with the reason in `outError` when the
/// component does not take such a value again; the caller then gives the entity its components back
/// (CommitEntityComponentsEdit).
bool WriteComponentSettings(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                            const std::vector<std::uint8_t>& values, Scene::ISceneAssetResolver* assets,
                            std::string& outError,
                            std::vector<std::pair<GUID, AssetType>>* outFilesLeftOut = nullptr);

/// WriteComponentSettings for a component that `entity` has, as one undo step. It ends the unread text of each field that
/// it writes, also of one that has its value already, and `outNotice` names these texts (UnreadTexts). When it fails,
/// nothing changes, and `outNotice` has the reason.
bool ResetComponentValues(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                          std::vector<std::uint8_t> values, Scene::ISceneAssetResolver* assets, UndoRedoService* undo,
                          EditorChangeNotifications* notifications, std::string& outNotice);

} // namespace GameEngine::Editor
