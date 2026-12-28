#include "DebugServer/Components/ParentWrite.h"

#include "Components/HierarchyQueries.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/PrefabAuthoring.h"

#include <span>
#include <vector>

namespace GameEngine::Editor
{

std::string WriteParent(ECS::World& world, ECS::EntityHandle entity, ECS::EntityHandle parent)
{
    const std::vector<Scene::PrefabPartPlace> parts = Scene::CapturePartPlaces(world, std::span(&entity, 1));
    switch (Components::SetParent(world, entity, parent, /*keepWorldPose=*/false))
    {
    case Components::SetParentResult::Set:
        Scene::HoldPrefabsOf(world, parts);
        return {};
    case Components::SetParentResult::EntityNotAlive:
        return "Invalid entity";
    case Components::SetParentResult::ParentNotAlive:
        return "Invalid parent entity";
    case Components::SetParentResult::Cycle:
        return "Cannot parent an entity to itself or to an entity under it";
    case Components::SetParentResult::TooDeep:
        return "Cannot parent the entity: the hierarchy above the parent is too deep";
    }
    return {};
}

} // namespace GameEngine::Editor
