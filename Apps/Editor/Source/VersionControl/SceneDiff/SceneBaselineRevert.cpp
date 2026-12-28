#include "VersionControl/SceneDiff/SceneBaselineRevert.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneLostPrefab.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "EditorChangeNotifications.h"
#include "Logger/Logger.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Terrain/GroundFile.h"
#include "Types/StringUtils.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
// One component of an entity in the diff.
struct ComponentBaseline
{
    std::string Name;
    // The lines of the committed version that are not in the scene now.
    std::vector<std::pair<std::string, std::string>> Lines;
    bool IsInBaseline = false;
    bool IsInCurrent = false;
};

std::vector<ComponentBaseline> ComponentsOf(const SceneObjectDiff& object)
{
    std::vector<ComponentBaseline> components;
    for (const ScenePropertyDiff& property : object.Properties)
    {
        const std::string_view key = property.Key;
        const size_t dot = key.find('.');
        if (dot == std::string_view::npos)
            continue;
        auto component = std::ranges::find(components, key.substr(0, dot), &ComponentBaseline::Name);
        if (component == components.end())
            component = components.insert(component, ComponentBaseline{std::string(key.substr(0, dot))});
        component->IsInCurrent |= !property.CurrentValue.empty();
        if (property.OriginalValue.empty())
            continue;
        component->IsInBaseline = true;
        if (property.State != SceneDiffState::Unchanged)
            component->Lines.emplace_back(key.substr(dot + 1), property.OriginalValue);
    }
    return components;
}

// Why the component `name` of the committed version, which has no scene schema, cannot be written.
std::string MissingSchemaMessage(std::string_view name)
{
    const std::string unclear = Scene::SceneSchemaRegistry::DescribeUnclearName(name);
    return unclear.empty() ? "no scene schema for component '" + std::string(name) + "'"
                           : "the committed version names '" + std::string(name) + "', and " + unclear +
                                 ". Rename one component";
}

// Writes the lines of `component`. A line whose field the component does not have is left out with a warning, as a
// scene load leaves it out.
bool WriteLines(ECS::World& world, ECS::EntityHandle entity, const Scene::ISceneComponentSchema& schema,
                const ComponentBaseline& component, std::string& outError)
{
    std::vector<std::string> unknownFields;
    if (!Scene::ApplySceneLines(world, entity, schema, component.Name, component.Lines, unknownFields, outError))
        return false;
    for (const std::string& field : unknownFields)
        Logger::Log::Warning("Hierarchy scene diff: the revert skips a line of the committed version: {}",
                             Scene::UnknownFieldMessage(component.Name, field));
    return true;
}

bool WriteComponents(ECS::World& world, ECS::EntityHandle entity, const SceneObjectDiff& object, std::string& outError)
{
    for (const ComponentBaseline& component : ComponentsOf(object))
    {
        const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(component.Name);
        if (!schema)
        {
            outError = MissingSchemaMessage(component.Name);
            return false;
        }
        if (component.IsInBaseline)
        {
            if (!component.Lines.empty() && !WriteLines(world, entity, *schema, component, outError))
                return false;
        }
        else if (component.IsInCurrent && !schema->Remove(world, entity))
        {
            outError = "could not remove added component '" + component.Name + "'";
            return false;
        }
    }
    return true;
}

// True, with the reason in `outError`, when the revert of `property` would drop strokes of a planet that are not saved.
bool DropsUnsavedSculpt(const ECS::World& world, ECS::EntityHandle entity, const ScenePropertyDiff& property,
                        std::string& outError)
{
    // A revert leaves a line alone that the committed version does not have.
    if (property.State == SceneDiffState::Unchanged || property.OriginalValue.empty() ||
        !EqualsIgnoreCase(property.Key, "Terrain.heightLayer"))
        return false;
    outError = UnsavedSculptRefusal(world, entity);
    return !outError.empty();
}

// Puts `entity` below the entity with the scene id `parentId`, or at the root for an empty one. The file has the parent
// in the header of the entity and not in a component line.
bool WriteParent(ECS::World& world, ECS::EntityHandle entity, std::string_view parentId, std::string& outError)
{
    const ECS::EntityHandle parent = FindEntityBySceneId(world, parentId);
    if (!parentId.empty() && !parent.IsValid())
    {
        outError = "baseline parent '" + std::string(parentId) + "' is not in the scene. Restore it first";
        return false;
    }
    switch (Components::SetParent(world, entity, parent, /*keepWorldPose*/ false))
    {
    case Components::SetParentResult::Set:
        return true;
    case Components::SetParentResult::Cycle:
        outError = "baseline parent '" + std::string(parentId) + "' is below this entity now. Revert the parent first";
        return false;
    case Components::SetParentResult::TooDeep:
        outError = "the hierarchy above the baseline parent '" + std::string(parentId) + "' is too deep";
        return false;
    case Components::SetParentResult::EntityNotAlive:
    case Components::SetParentResult::ParentNotAlive:
        break;
    }
    outError = "the entity or its baseline parent is not in the scene";
    return false;
}

// A committed place counts the rows of its file, and the open scene has its own count. So the place says at which row
// among its siblings `entity` stands. An entity whose lines give no place stays a new row. Behind the rows of another
// file, and under an instance that lost its prefab, the open scene keeps the places of the file, so the place is right.
void MoveToCommittedRow(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* place = world.GetComponent<Components::HierarchyOrder>(entity);
    if (!place || place->order >= Components::kFirstPlaceBehindAnotherFile)
        return;
    const ECS::EntityHandle parent = Components::LiveParentOf(world, entity);
    if (parent.IsValid() && world.HasComponent<Components::SceneLostPrefab>(parent))
        return;
    const auto row = static_cast<std::size_t>(std::max(place->order, 0) / Components::kHierarchyOrderStep);
    std::vector<ECS::EntityHandle> rows = ChildrenInHierarchyOrder(world, parent);
    std::erase(rows, entity);
    rows.insert(rows.begin() + static_cast<std::ptrdiff_t>(std::min(row, rows.size())), entity);
    WriteSiblingOrder(world, rows);
}
} // namespace

ECS::EntityHandle FindEntityBySceneId(const ECS::World& world, std::string_view sceneId)
{
    if (sceneId.empty())
        return {};
    std::vector<ECS::EntityHandle> alive;
    world.GetAliveEntitiesSnapshot(alive);
    for (const ECS::EntityHandle candidate : alive)
    {
        const auto* tag = world.GetComponent<Components::SceneEntityTag>(candidate);
        if (tag && sceneId == tag->View())
            return candidate;
    }
    return {};
}

bool RevertEntityToBaseline(ECS::World& world, ECS::EntityHandle entity, const SceneObjectDiff& object,
                            UndoRedoService* undo, EditorChangeNotifications* notifications, std::string& outError)
{
    const std::string label = "Revert Entity to VCS Baseline";
    if (undo)
        undo->CommitPendingEdit();
    if (object.State == SceneDiffState::Added)
    {
        auto remove = std::make_unique<DeleteEntitiesCommand>(label, &world, notifications,
                                                              DeleteEntitiesCommand::CollectSubtree(world, entity));
        if (undo)
            undo->Execute(std::move(remove));
        else
            remove->Do();
        return true;
    }
    for (const ScenePropertyDiff& property : object.Properties)
        if (DropsUnsavedSculpt(world, entity, property, outError))
            return false;
    const auto revert = [&]
    {
        const bool isWritten =
            WriteComponents(world, entity, object, outError) &&
            (!object.WasReparented() || WriteParent(world, entity, object.OriginalParent, outError));
        world.ProcessCommands();
        return isWritten;
    };
    return CommitEntityComponentsEdit(world, entity, undo, notifications, label, revert,
                                      WorldStructureNotifier(notifications, &world));
}

bool RevertPropertyToBaseline(ECS::World& world, ECS::EntityHandle entity, const ScenePropertyDiff& property,
                              UndoRedoService* undo, EditorChangeNotifications* notifications, std::string& outError)
{
    if (undo)
        undo->CommitPendingEdit();
    const std::string_view key = property.Key;
    const size_t dot = std::min(key.find('.'), key.size());
    const std::string component(key.substr(0, dot));
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(component);
    if (!schema || dot == key.size())
    {
        outError = MissingSchemaMessage(component);
        return false;
    }
    if (DropsUnsavedSculpt(world, entity, property, outError))
        return false;
    const std::pair<std::string, std::string> line(key.substr(dot + 1), property.OriginalValue);
    const auto revert = [&]
    {
        std::vector<std::string> unknownFields;
        const bool isWritten =
            Scene::ApplySceneLines(world, entity, *schema, component, {&line, 1}, unknownFields, outError);
        world.ProcessCommands();
        if (!unknownFields.empty())
            outError = Scene::UnknownFieldMessage(component, line.first);
        return isWritten && unknownFields.empty();
    };
    return CommitEntityComponentsEdit(world, entity, undo, notifications, "Revert " + property.Key + " to VCS baseline",
                                      revert, WorldStructureNotifier(notifications, &world));
}

bool CreateEntityOfBaseline(ECS::World& world, const SceneObjectDiff& object, ECS::EntityHandle& outEntity,
                            std::string& outError)
{
    outEntity = world.CreateEntity();
    if (!outEntity.IsValid())
    {
        outError = "could not create the entity";
        return false;
    }
    // Without its scene id the entity would read as a new one.
    world.AddComponentImmediate(outEntity, Components::MakeSceneEntityTag(std::string(SceneIdOfKey(object.StableKey))));
    if (!WriteComponents(world, outEntity, object, outError) ||
        (!object.OriginalParent.empty() && !WriteParent(world, outEntity, object.OriginalParent, outError)))
        return false;
    MoveToCommittedRow(world, outEntity);
    return true;
}

} // namespace GameEngine::Editor
