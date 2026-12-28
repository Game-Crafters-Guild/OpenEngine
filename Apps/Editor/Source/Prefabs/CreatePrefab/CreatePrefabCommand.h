#pragma once

#include "UndoRedo/CreateAssetFileCommand.h"
#include "UndoRedo/IEditorCommand.h"

#include "AssetCore/GUID.h"
#include "Assets/FollowedAssetPath.h"
#include "ECS/ECS.h"
#include "Scene/PrefabAuthoring.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{
class EditorChangeNotifications;

/// The undo step of Create Prefab: the file written from a subtree, and the subtree made an instance in place. Undo
/// reverts the instance and deletes the file, keeps it when a scene saved since uses it, or writes back the file it
/// replaced. Redo brings the file back as the user left it, and with it the instance; PassedOver when there is no file
/// to bring back. An undo or a redo that the system refuses, or that would take a change from outside away, changes
/// nothing, so the step stays and the next try does it.
class CreatePrefabCommand final : public IEditorCommand
{
    // Only Create can name this type, so only Create constructs a command.
    struct ConstructionKey
    {
        explicit ConstructionKey() = default;
    };

  public:
    /// Creates the prefab of the subtree under `root` at `prefabFile`. A file at that path is
    /// replaced only when `replace` is true and no instance in `world` uses it; its text is kept for
    /// the undo. Null, with `outError` stating the cause and the fix, when nothing was created and all is as before.
    /// The caller publishes the initial change through CommitAlreadyApplied; the command publishes replay.
    static std::unique_ptr<CreatePrefabCommand> Create(ECS::World& world, EditorChangeNotifications* notifications,
                                                       ECS::EntityHandle root, const std::filesystem::path& prefabFile,
                                                       bool replace, std::string& outError);

    /// Why the file at `prefabFile` cannot be replaced: the instances in `world` that use it, with the
    /// fix. Empty when a Replace can overwrite it.
    static std::string DescribeReplaceRefusal(ECS::World& world, const std::filesystem::path& prefabFile);

    const char* GetName() const override { return m_Name.c_str(); }
    const char* GetTypeName() const override { return "CreatePrefabCommand"; }
    bool HoldsFileContent() const override { return true; }
    std::string GetSkipReason() const override { return m_File ? m_File->GetSkipReason() : m_SkipReason; }
    void Do() override {}
    void Undo() override { (void)TryUndo(); }
    void Redo() override { (void)TryRedo(); }
    ReplayResult TryUndo() override;
    ReplayResult TryRedo() override;

    const GUID& GetPrefab() const { return m_Prefab; }

    CreatePrefabCommand(ConstructionKey key, ECS::World& world, EditorChangeNotifications* notifications,
                        ECS::EntityHandle root, const std::filesystem::path& prefabFile);

  private:
    // Takes the file of the create away, or brings back the one that it replaced. False when the system refuses it; a
    // notice and the Log then say what to do.
    bool UndoFile();
    ReplayResult RedoFile();
    // Exchanges the text of the file: `text` goes in, and `kept`, which has what the step left there, takes what comes
    // out. Refused for a change from outside (FindWhatStopsAFileReplay), and when the system does not write; a notice
    // and the Log then name `replay`. PassedOver, with a reason to skip, when the step cannot reach its file any more.
    ReplayResult ExchangeText(std::string_view replay, const std::string& text, std::optional<std::string>& kept);

    std::string m_Name;
    ECS::World& m_World;
    EditorChangeNotifications* m_Notifications = nullptr;
    FollowedAssetPath m_PrefabFile;
    GUID m_Prefab;
    std::optional<CreateAssetFileCommand> m_File; // not for a Replace, which keeps the file and exchanges its text
    std::optional<std::string> m_ReplacedText;    // of a Replace: the prefab that it wrote over
    std::optional<std::string> m_WrittenText;     // of a Replace: what it wrote, or what the last undo wrote over
    std::vector<Scene::PrefabIdentityBefore> m_MembersBefore; // the create or the last redo
    std::vector<Scene::PrefabIdentityBefore> m_MembersDone;   // the last undo
    std::filesystem::file_time_type m_WrittenAt{}; // by the first create: each scene saved since can use the prefab
    std::string m_SkipReason; // of the last replay of a Replace
    // An undo did its part with the file, and no redo did since. A replay that got no memory goes on from there.
    bool m_IsFileUndone = false;
};

} // namespace GameEngine::Editor
