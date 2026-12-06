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

/// A registered component type name as editor text shows it when no label names the type: the
/// name after its last "::" or "." qualifier, read as words by IdentifierToWords.
/// "GameEngine::Components::AnimatedSprite2D" reads "Animated Sprite 2D" and a script
/// component's "MyGame.Combat.HealthPool" reads "Health Pool".
std::string ComponentTypeNameAsWords(std::string_view registeredTypeName);

} // namespace GameEngine::Editor
