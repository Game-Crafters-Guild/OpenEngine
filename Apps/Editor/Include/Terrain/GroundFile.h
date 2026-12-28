#pragma once

// The data file of a terrain modifier or of a planet, and who names it. Two GUIDs can name one file
// (AssetRegistry::AddRedirect), so the files are compared.

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"

#include <filesystem>
#include <string>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{

/// The file that the project has for `ground`; empty when it has none.
std::filesystem::path GroundFileOf(const GUID& ground);

/// True when `reference` names the ground `ground`, whose file is `file` (empty: none).
bool NamesGround(const GUID& reference, const GUID& ground, const std::filesystem::path& file);

/// True when `file` lies in another asset source than the project, such as a package.
bool IsFileOfPackage(const std::filesystem::path& file);

/// True when a prefab of the project names `ground`: each instance of it shows that ground. Reads each prefab that the
/// registry has not read since its last change.
bool IsGroundOfPrefab(const GUID& ground, const std::filesystem::path& file);

/// Why `entity` must keep its height layer for now, as a sentence for the user; empty when it can take another one. The
/// sculpt of another layer takes the place of strokes that no save has written yet.
std::string UnsavedSculptRefusal(const ECS::World& world, ECS::EntityHandle entity);

} // namespace GameEngine::Editor
