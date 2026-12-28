#include "Prefabs/PrefabInstanceDescriptions.h"

#include "Editor/Entities/EntityDisplayName.h"
#include "EditorChangeNotifications.h"
#include "InspectorRegistry.h"
#include "Prefabs/ApplyRevert/ApplyPrefabOverrideCommand.h"
#include "Prefabs/PrefabHierarchyRows.h"
#include "Prefabs/PrefabOverrideRecordsCommand.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Terrain/GroundFile.h"
#include "UI/EditorIcons.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/UndoRedoService.h"

#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <functional>
#include <format>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

constexpr const char* kRevertFieldLabel = "Revert to prefab value";
// Apply and Revert add no record.
constexpr std::span<const Scene::PrefabOverrideTarget> kNoTargets;

// The overrides of the target's entity that its row or header shows: the field's lines for a row, the
// component's addition or removal for a header.
std::vector<Scene::PrefabOverride> FindTargetOverrides(const OverrideMenuTarget& target)
{
    std::vector<Scene::PrefabOverride> found;
    const Scene::PrefabInstanceEntity* described =
        PrefabInstanceDescriptions::Get().FindEntity(*target.World, target.Entity);
    const std::string_view token = Scene::SceneSchemaRegistry::SchemaTokenForComponentType(target.Component);
    if (!described || token.empty())
        return found;
    for (const Scene::PrefabOverride& entry : described->Overrides)
    {
        if (entry.Component != token)
            continue;
        const bool headerEntry = entry.Kind == Scene::PrefabOverrideKind::AddedComponent ||
                                 entry.Kind == Scene::PrefabOverrideKind::RemovedComponent;
        const bool fieldEntry = entry.Kind == Scene::PrefabOverrideKind::Field &&
                                InspectorFieldForSceneKey(target.Component, entry.Field) == target.Field;
        if (target.Field.empty() ? headerEntry : fieldEntry)
            found.push_back(entry);
    }
    return found;
}

// What the undo step names: the row's label, else the field's words, else the component's for a header.
std::string DescribeTarget(const OverrideMenuTarget& target)
{
    if (!target.Label.empty())
        return target.Label;
    if (!target.Field.empty())
        return IdentifierToWords(target.Field);
    return ComponentNameInFileAsWords(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(target.Component));
}

// The component of the first override of `entity` among `targets`; 0 when no loaded module registers it.
ECS::ComponentTypeId ComponentTypeOfTargets(std::span<const Scene::PrefabOverrideTarget> targets,
                                            ECS::EntityHandle entity)
{
    for (const Scene::PrefabOverrideTarget& target : targets)
    {
        if (target.Entity != entity)
            continue;
        if (const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(target.Override.Component))
            return schema->GetOwnedComponentType();
    }
    return 0;
}

std::vector<Scene::PrefabOverrideTarget> TargetsOf(const OverrideMenuTarget& target,
                                                  const std::vector<Scene::PrefabOverride>& overrides)
{
    std::vector<Scene::PrefabOverrideTarget> targets;
    for (const Scene::PrefabOverride& prefabOverride : overrides)
        targets.push_back({target.Entity, prefabOverride});
    return targets;
}

void ApplyOverrides(const OverrideMenuTarget& target, const std::vector<Scene::PrefabOverride>& overrides,
                    const std::string& prefabName)
{
    if (!target.World || !target.World->IsValid(target.Entity))
        return;
    ApplyPrefabOverridesAsOneStep(*target.World, TargetsOf(target, overrides), target.Undo, target.Notifications,
                                  std::format("Apply {} to prefab '{}'", DescribeTarget(target), prefabName));
}

void RevertOverrides(const OverrideMenuTarget& target, const std::vector<Scene::PrefabOverride>& overrides)
{
    if (!target.World || !target.World->IsValid(target.Entity))
        return;
    RevertPrefabOverridesAsOneStep(*target.World, TargetsOf(target, overrides), target.Undo, target.Notifications,
                                   "Revert " + DescribeTarget(target));
}

bool IsOfTerrain(const Scene::PrefabOverrideTarget& target)
{
    return EqualsIgnoreCase(target.Override.Component, "Terrain");
}

// The refusals of a revert as one notice. Each names its row; after three, the notice gives the number of the others.
std::string DescribeRefusedReverts(const std::vector<std::string>& refusals, bool isAnyReverted)
{
    constexpr std::size_t kNamedRefusals = 3;
    const std::size_t named = std::min(refusals.size(), kNamedRefusals);
    std::string text = Join(std::span(refusals).first(named), " ");
    if (refusals.size() > named)
        text += std::format(" {} more did not go back.", refusals.size() - named);
    if (isAnyReverted)
        text += " The other overrides went back to the prefab.";
    return text;
}

// Announces the revert of `entity`'s fields while the edit is the step being recorded.
void AnnounceRevert(ECS::World& world, ECS::EntityHandle entity, std::span<const Scene::PrefabOverrideTarget> targets,
                    EditorChangeNotifications* notifications)
{
    // The description from before the revert would give the reverted fields their records back.
    PrefabInstanceDescriptions::Get().Forget(world, entity);
    if (notifications)
        notifications->NotifyComponentChanged({&world, entity, ComponentTypeOfTargets(targets, entity),
                                               EditorChangeNotifications::ChangeKind::Commit});
}

} // namespace

std::vector<OverrideMenuEntry> QueryPrefabOverrideMenu(const OverrideMenuTarget& target)
{
    std::vector<OverrideMenuEntry> entries;
    if (!target.World || !target.World->IsValid(target.Entity))
        return entries;
    std::vector<Scene::PrefabOverride> overrides = FindTargetOverrides(target);
    if (overrides.empty())
        return entries;
    const std::string name = PrefabNameOf(*target.World, FindInstanceRoot(*target.World, target.Entity));
    const std::string prefabName = name.empty() ? std::string("Prefab") : name;
    const Scene::PrefabOverrideKind kind = overrides.front().Kind;
    OverrideMenuEntry apply{std::format("Apply to prefab '{}'", prefabName), EditorIcons::kCube,
                            [target, overrides, prefabName]() { ApplyOverrides(target, overrides, prefabName); }};
    const std::string revertLabel =
        kind == Scene::PrefabOverrideKind::AddedComponent     ? std::format("Remove {} from instance", DescribeTarget(target))
        : kind == Scene::PrefabOverrideKind::RemovedComponent ? std::format("Restore {}", DescribeTarget(target))
                                                              : std::string(kRevertFieldLabel);
    OverrideMenuEntry revert{revertLabel, EditorIcons::kRevert,
                             [target, overrides = std::move(overrides)]() { RevertOverrides(target, overrides); }};
    // A removed component's header offers its restore first: the ghost reads as something to bring back.
    if (kind == Scene::PrefabOverrideKind::RemovedComponent)
    {
        entries.push_back(std::move(revert));
        entries.push_back(std::move(apply));
        return entries;
    }
    entries.push_back(std::move(apply));
    entries.push_back(std::move(revert));
    return entries;
}

void ApplyPrefabOverridesAsOneStep(ECS::World& world, std::span<const Scene::PrefabOverrideTarget> targets,
                                   UndoRedoService* undo, EditorChangeNotifications* notifications,
                                   const std::string& undoName)
{
    if (undo)
        undo->CommitPendingEdit();
    if (targets.empty())
        return;
    std::string error;
    // An applied field keeps no record; the undo gives back the records the fields held, and the records of the other
    // fields of a whole form that the apply wrote.
    std::vector<Scene::PrefabOverrideTarget> dropped = Scene::ForgetPrefabOverrides(world, targets);
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::unique_ptr<ApplyPrefabOverrideCommand> command =
        ApplyPrefabOverrideCommand::Create(world, notifications, targets, undoName, forgotten, error);
    dropped.insert(dropped.end(), forgotten.begin(), forgotten.end());
    if (!command)
        Scene::RecordPrefabOverrides(world, dropped);
    else if (undo)
    {
        undo->BeginCompound(undoName);
        undo->CommitAlreadyApplied(std::move(command), Editor::WorldStructureNotifier(notifications, &world));
        if (!dropped.empty())
            undo->CommitAlreadyApplied(
                std::make_unique<PrefabOverrideRecordsCommand>(world, notifications, kNoTargets, dropped, undoName));
        undo->EndCompound();
    }
    else
    {
        NotifyWorldStructure(notifications, &world);
    }
    if (!error.empty())
        ShowSceneViewNotice(std::move(error));
}

void RevertPrefabOverridesAsOneStep(ECS::World& world, std::span<const Scene::PrefabOverrideTarget> targets,
                                    UndoRedoService* undo, EditorChangeNotifications* notifications,
                                    const std::string& undoName)
{
    if (undo)
        undo->CommitPendingEdit();
    if (targets.empty())
        return;
    // A refused override stays as it is, and the others go back. Another height layer drops the strokes that are not
    // saved, so the whole terrain of such a planet stays.
    std::vector<std::string> refusals;
    std::vector<ECS::EntityHandle> unsavedSculpts;
    for (const Scene::PrefabOverrideTarget& target : targets)
    {
        if (!IsOfTerrain(target) || !EqualsIgnoreCase(target.Override.Field, "heightLayer"))
            continue;
        if (std::string refusal = UnsavedSculptRefusal(world, target.Entity); !refusal.empty())
        {
            refusals.push_back(std::move(refusal));
            unsavedSculpts.push_back(target.Entity);
        }
    }
    std::vector<Scene::PrefabOverrideTarget> allowed;
    std::ranges::remove_copy_if(targets, std::back_inserter(allowed),
                                [&unsavedSculpts](const Scene::PrefabOverrideTarget& target)
                                {
                                    return IsOfTerrain(target) &&
                                           std::ranges::find(unsavedSculpts, target.Entity) != unsavedSculpts.end();
                                });
    // One edit for each entity and the records the revert drops, in one compound step.
    std::vector<ECS::EntityHandle> entities;
    for (const Scene::PrefabOverrideTarget& target : allowed)
        if (std::find(entities.begin(), entities.end(), target.Entity) == entities.end())
            entities.push_back(target.Entity);
    if (undo)
        undo->BeginCompound(undoName);
    std::vector<Scene::PrefabOverrideTarget> reverted;
    std::vector<ECS::EntityHandle> unchanged;
    for (const ECS::EntityHandle entity : entities)
    {
        if (!world.IsValid(entity))
            continue;
        const auto revert = [&world, entity, &allowed, &reverted, &refusals]()
        {
            bool isAnyReverted = false;
            for (const Scene::PrefabOverrideTarget& target : allowed)
            {
                if (target.Entity != entity)
                    continue;
                // The records of the other fields of a whole form that the revert drops join the step too.
                std::string refusal;
                if (Scene::RevertPrefabOverride(world, entity, target.Override, reverted, refusal))
                {
                    reverted.push_back(target);
                    isAnyReverted = true;
                }
                else
                    refusals.push_back(std::move(refusal));
            }
            return isAnyReverted;
        };
        bool announced = false;
        const bool applied = CommitEntityComponentsEdit(world, entity, undo, notifications, undoName, revert,
                                   [&world, entity, &targets, notifications, &announced]()
                                   {
                                       AnnounceRevert(world, entity, targets, notifications);
                                       announced = true;
                                   });
        if (applied && !announced)
            unchanged.push_back(entity);
    }
    // An entity whose fields already held the prefab's values loses only its records: it is announced
    // with the records command.
    const auto announceUnchanged = [&world, &unchanged, &targets, notifications]()
    {
        for (const ECS::EntityHandle entity : unchanged)
            AnnounceRevert(world, entity, targets, notifications);
    };
    if (undo && !reverted.empty())
        undo->CommitAlreadyApplied(
            std::make_unique<PrefabOverrideRecordsCommand>(world, notifications, kNoTargets, reverted, undoName),
            announceUnchanged);
    else
        announceUnchanged();
    if (undo)
        undo->EndCompound();
    if (!refusals.empty())
        ShowSceneViewNotice(DescribeRefusedReverts(refusals, !reverted.empty()));
}

} // namespace GameEngine::Editor
