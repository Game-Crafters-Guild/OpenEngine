#pragma once

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"

#include <filesystem>

namespace GameEngine::Editor::SceneTools
{

/// True when a save of the open scene keeps a brush stroke on `entity`, a terrain or a hand zone, that changes only the
/// samples of `data`, the asset that `entity` names; a null `data` is a stroke that needs a new file. A save writes no
/// component of a subscene (Scene::IsEntityOfSubscene), but it writes the file of `data` in place. So for an object of
/// a subscene a new file, or a changed component such as the size of a hand zone, is not kept. Ask for the zone that
/// takes the stroke and not for its terrain: a zone of the open scene can be on the terrain of a subscene. A caller
/// whose save can give an existing `data` a new file, as for two objects that share one, asks that first.
bool SaveKeepsStroke(ECS::World& world, ECS::EntityHandle entity, const GUID& data);

/// ShowSubsceneChangeNotice for a stroke on `terrain` that SaveKeepsStroke refuses, also when `terrain` is the root of
/// the subscene.
void ShowStrokeNotKeptNotice(ECS::World& world, ECS::EntityHandle terrain);

/// The file that the project lists for `data`, when it is on the disk; empty when it is not. A file that the system
/// cannot look at counts as there. When its data did not load, a stroke must not start from flat ground: a save would
/// write that over the file.
std::filesystem::path FindFileOnDisk(const GUID& data);

/// Shows the Scene View notice for a stroke on the hand zone `zone` whose data file `file` does not read, and logs it.
void ShowUnreadFileNotice(const ECS::World& world, ECS::EntityHandle zone, const std::filesystem::path& file);

} // namespace GameEngine::Editor::SceneTools
