#pragma once

#include "ECS/ECS.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Editor
{

/// The entity's name as editor text shows it: its Name component; when it has none or the
/// name is empty, the UntitledName a component of it registers (EditorComponentTraits), else
/// its id label (EntityIdLabel).
std::string EntityDisplayName(const ECS::World& world, ECS::EntityHandle entity);

/// The entities in `entities` that have no ancestor in `entities`, in their order: the roots of the
/// subtrees the set covers. A parent that is not alive ends the walk up.
std::vector<ECS::EntityHandle> EntitySubtreeRoots(const ECS::World& world, std::span<const ECS::EntityHandle> entities);

/// The display names of EntitySubtreeRoots: the objects a step on a set of entities and their
/// children names.
std::vector<std::string> EntityRootDisplayNames(const ECS::World& world, std::span<const ECS::EntityHandle> entities);

/// The text of EntityIdLabel before the handle text.
inline constexpr std::string_view kEntityIdLabelPrefix = "Entity ";

/// The entity as editor text shows it: kEntityIdLabelPrefix and the handle text, for example "Entity 5123:1".
std::string EntityIdLabel(ECS::EntityHandle entity);

/// The name of a component in a scene file as editor text shows it, read as words by IdentifierToWords. A component
/// that shares its short name has its full name in the file: "HealthPool" reads "Health Pool", and
/// "Combat::HealthPool" reads "Health Pool (Combat)".
std::string ComponentNameInFileAsWords(std::string_view nameInFile);

/// The component as editor text shows it when no title names its type: its type name as words, and its namespace too
/// when it shares the short name, as ComponentNameInFileAsWords does. A type whose module is not loaded keeps the name
/// of its last registration. Empty for a type that was never registered. Main thread only.
std::string ComponentTypeAsWords(ECS::ComponentTypeId typeId);

} // namespace GameEngine::Editor
