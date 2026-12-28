#pragma once

#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/IEditorCommand.h"

#include "Assets/FollowedAssetPath.h"
#include "ECS/ECS.h"
#include "Scene/PrefabAuthoring.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{
class EditorChangeNotifications;

/// The undo step of an Apply to prefab: overrides of prefab entities written into the prefab files that author
/// the entities, and the change given to every instance of the world. Undo writes each file's text from before
/// and gives each applying entity its components from before; Redo writes the text from after and drops the
/// records of the applied fields. Both find a prefab file also where the user moved it. A file that changed since or is
/// gone stops the replay before the first write, until the user agrees (FindWhatStopsAFileReplay).
class ApplyPrefabOverrideCommand final : public IEditorCommand
{
    // Only Create can name this type, so only Create constructs a command.
    struct ConstructionKey
    {
        explicit ConstructionKey() = default;
    };

  public:
    /// Applies `targets` with one write per prefab file and names the step `name`. Null, with `outError` stating
    /// the cause, when nothing was written. A command with `outError` set covers the files written before the
    /// write that failed. `outForgottenRecords` gets the records that the apply drops beyond `targets`
    /// (Scene::ApplyPrefabOverrides).
    /// The caller announces the first write; the command announces its undo and redo.
    static std::unique_ptr<ApplyPrefabOverrideCommand> Create(ECS::World& world, EditorChangeNotifications* notifications,
                                                              std::span<const Scene::PrefabOverrideTarget> targets,
                                                              std::string name,
                                                              std::vector<Scene::PrefabOverrideTarget>& outForgottenRecords,
                                                              std::string& outError);

    const char* GetName() const override { return m_Name.c_str(); }
    const char* GetTypeName() const override { return "ApplyPrefabOverrideCommand"; }
    bool HoldsFileContent() const override { return true; }
    std::string GetSkipReason() const override { return m_SkipReason; }
    void Do() override {}
    void Undo() override { (void)TryUndo(); }
    void Redo() override { (void)TryRedo(); }
    ReplayResult TryUndo() override;
    ReplayResult TryRedo() override;

    ApplyPrefabOverrideCommand(ConstructionKey key, ECS::World& world, EditorChangeNotifications* notifications,
                               std::string name);

  private:
    // An entity whose overrides the step applies, with the component of each override and its components from before.
    struct Applier
    {
        ECS::EntityHandle Entity;
        std::vector<ECS::ComponentTypeId> Components;
        EntityComponentBytes Before;
    };

    // One of the two texts of an edit.
    using EditText = std::string Scene::PrefabFileEdit::*;

    // A file that the replay reaches: the index of its edit, and the text that the write replaces; none for no file.
    struct FileWrite
    {
        std::size_t Edit = 0;
        std::optional<std::string> Replaced;
        bool HasText = false; // nothing is to write, so only the prefab is built again
    };

    // The file of m_Edits[edit].
    FollowedAssetPath FileOf(std::size_t edit) const;
    // Asks for each file whether the replay may put `shown` in the place of `expected`, before the first write. Empty
    // when it may: `outWrites` has each file that the step still reaches.
    std::optional<ReplayResult> FindWhatStopsAReplay(EditText expected, EditText shown,
                                                     std::vector<FileWrite>& outWrites);
    // Gives each file of `writes` its text `shown`, and keeps the replaced text as `expected` for the way back. All
    // files or none (Scene::WritePrefabFileTexts): false when one is refused, and the log and the notice say why. The
    // instances show the new texts.
    bool WriteTexts(std::vector<FileWrite>& writes, EditText expected, EditText shown);

    std::string m_Name;
    ECS::World& m_World;
    EditorChangeNotifications* m_Notifications = nullptr;
    std::vector<Scene::PrefabFileEdit> m_Edits;
    std::vector<FollowedAssetPath> m_Files; // of m_Edits, by index; fewer when memory failed after the write
    std::vector<Scene::PrefabOverrideTarget> m_Targets;
    std::vector<Applier> m_Appliers;
    std::string m_SkipReason; // of the last replay
};

} // namespace GameEngine::Editor
