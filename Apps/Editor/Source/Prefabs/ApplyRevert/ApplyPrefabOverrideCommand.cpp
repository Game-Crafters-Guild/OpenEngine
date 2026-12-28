#include "Prefabs/ApplyRevert/ApplyPrefabOverrideCommand.h"

#include "EditorChangeNotifications.h"

#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Scene/SceneSchemaRegistry.h"
#include "UndoRedo/History/HistoryFileStep.h"
#include "UndoRedo/History/HistoryReplayScope.h"
#include "UndoRedo/SavedReferences.h"

#include <algorithm>
#include <iterator>
#include <new>
#include <utility>

namespace GameEngine::Editor
{

ApplyPrefabOverrideCommand::ApplyPrefabOverrideCommand(ConstructionKey, ECS::World& world,
                                                       EditorChangeNotifications* notifications, std::string name)
    : m_Name(std::move(name))
    , m_World(world)
    , m_Notifications(notifications)
{
}

std::unique_ptr<ApplyPrefabOverrideCommand> ApplyPrefabOverrideCommand::Create(
    ECS::World& world, EditorChangeNotifications* notifications, std::span<const Scene::PrefabOverrideTarget> targets,
    std::string name, std::vector<Scene::PrefabOverrideTarget>& outForgottenRecords, std::string& outError)
{
    auto command = std::make_unique<ApplyPrefabOverrideCommand>(ConstructionKey{}, world, notifications, std::move(name));
    // The undo writes the old text, which gives each applier the old prefab value: these components put its own back.
    const StepCapture step(world);
    for (const Scene::PrefabOverrideTarget& target : targets)
    {
        auto applier = std::find_if(command->m_Appliers.begin(), command->m_Appliers.end(),
                                    [&target](const Applier& a) { return a.Entity == target.Entity; });
        if (applier == command->m_Appliers.end())
        {
            command->m_Appliers.push_back({target.Entity, {}, step.Entity(target.Entity)});
            applier = std::prev(command->m_Appliers.end());
        }
        if (const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(target.Override.Component))
            applier->Components.push_back(schema->GetOwnedComponentType());
    }
    // Before the write: without memory here, no file changes. After it, the edits would go with the command.
    command->m_Targets.assign(targets.begin(), targets.end());
    Scene::ApplyPrefabOverrides(world, targets, command->m_Edits, outForgottenRecords, outError);
    if (command->m_Edits.empty())
        return nullptr;
    try
    {
        command->m_Files.reserve(command->m_Edits.size());
        for (const Scene::PrefabFileEdit& edit : command->m_Edits)
            command->m_Files.emplace_back(edit.File, &EngineCore::GetInstance().GetAssetManager());
    }
    catch (const std::bad_alloc&)
    {
        // The files are written, so the step must live. It writes to the first path of a file that it does not follow.
    }
    return command;
}

ReplayResult ApplyPrefabOverrideCommand::TryUndo()
{
    std::vector<FileWrite> writes;
    if (const std::optional<ReplayResult> stop =
            FindWhatStopsAReplay(&Scene::PrefabFileEdit::After, &Scene::PrefabFileEdit::Before, writes))
        return *stop;
    for (Applier& applier : m_Appliers)
    {
        for (auto& [typeId, state] : applier.Before.Components)
            TakeSavedReferences(m_World, applier.Entity, typeId, {}, state.Bytes);
        TakeKeptLines(m_World, applier.Entity, applier.Before);
    }
    if (!WriteTexts(writes, &Scene::PrefabFileEdit::After, &Scene::PrefabFileEdit::Before))
        return ReplayResult::Refused;
    // The applied values are the appliers' own again, also a value whose field a reload took away since.
    (void)Scene::RecordPrefabOverrides(m_World, m_Targets);
    ECS::StoredRestoreLog log;
    for (const Applier& applier : m_Appliers)
        if (m_World.IsValid(applier.Entity))
            RestoreEntityComponents(m_World, applier.Entity, applier.Before, m_Notifications, log);
    NotifyWorldStructure(m_Notifications, &m_World);
    return ReplayResult::Written;
}

ReplayResult ApplyPrefabOverrideCommand::TryRedo()
{
    std::vector<FileWrite> writes;
    if (const std::optional<ReplayResult> stop =
            FindWhatStopsAReplay(&Scene::PrefabFileEdit::Before, &Scene::PrefabFileEdit::After, writes))
        return *stop;
    if (!WriteTexts(writes, &Scene::PrefabFileEdit::Before, &Scene::PrefabFileEdit::After))
        return ReplayResult::Refused;
    // The new prefab holds the applied values, so the appliers keep no record of them.
    Scene::ForgetPrefabOverrides(m_World, m_Targets);
    NotifyWorldStructure(m_Notifications, &m_World);
    if (!m_Notifications)
        return ReplayResult::Written;
    for (const Applier& applier : m_Appliers)
        if (m_World.IsValid(applier.Entity))
            for (const ECS::ComponentTypeId component : applier.Components)
                m_Notifications->NotifyComponentChanged(
                    {&m_World, applier.Entity, component, EditorChangeNotifications::ChangeKind::UndoRedo});
    return ReplayResult::Written;
}

FollowedAssetPath ApplyPrefabOverrideCommand::FileOf(std::size_t edit) const
{
    return edit < m_Files.size() ? m_Files[edit] : FollowedAssetPath(m_Edits[edit].File, nullptr);
}

std::optional<ReplayResult> ApplyPrefabOverrideCommand::FindWhatStopsAReplay(EditText expected, EditText shown,
                                                                             std::vector<FileWrite>& outWrites)
{
    m_SkipReason.clear();
    bool isRefused = false;
    bool isAFileReached = false;
    for (std::size_t edit = 0; edit < m_Edits.size(); ++edit)
    {
        std::optional<std::string> current;
        const FollowedAssetPath file = FileOf(edit);
        const std::optional<ReplayResult> stop = FindWhatStopsAFileReplay({.File = file,
                                                                           .Step = &m_Edits[edit],
                                                                           .Expected = m_Edits[edit].*expected,
                                                                           .Shown = m_Edits[edit].*shown},
                                                                          current, m_SkipReason);
        isRefused |= stop == ReplayResult::Refused;
        isAFileReached |= stop != ReplayResult::PassedOver;
        if (!stop)
            outWrites.push_back({.Edit = edit, .Replaced = std::move(current)});
        else if (*stop == ReplayResult::Written)
            outWrites.push_back({.Edit = edit, .HasText = true});
    }
    if (isRefused)
    {
        // Of another file of the step: a step that is refused is not skipped.
        m_SkipReason.clear();
        return ReplayResult::Refused;
    }
    return isAFileReached ? std::nullopt : std::optional(ReplayResult::PassedOver);
}

bool ApplyPrefabOverrideCommand::WriteTexts(std::vector<FileWrite>& writes, EditText expected, EditText shown)
{
    std::vector<Scene::PrefabFileText> texts;
    texts.reserve(writes.size());
    for (const FileWrite& write : writes)
        if (!write.HasText)
            texts.push_back({FileOf(write.Edit).Get(), m_Edits[write.Edit].*shown});
    std::string error;
    const bool areWritten = Scene::WritePrefabFileTexts(texts, error);
    // No other file was at a path before the write. So a file there is the one of the step, also when a write failed
    // and could not delete it again.
    for (const FileWrite& write : writes)
        if (FollowedAssetPath file = FileOf(write.Edit); file.IsTakenByAnotherFile())
            file.MarkFileRestored();
    if (!areWritten)
    {
        Logger::Log::Error("Prefabs: {}: {}", m_Name, error);
        HistoryReplayScope::ExplainRefusal(std::move(error));
        return false;
    }
    // After the last write: a replay that wrote nothing still asks about a change that it found.
    for (FileWrite& write : writes)
        if (write.Replaced)
            m_Edits[write.Edit].*expected = std::move(*write.Replaced);
    // A pull or another program wrote these texts, and the editor may not have read them yet.
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    for (const FileWrite& write : writes)
        if (write.HasText)
            Scene::RebuildPrefab(assets.ResolveAssetGuid(FileOf(write.Edit).Get()));
    return true;
}

} // namespace GameEngine::Editor
