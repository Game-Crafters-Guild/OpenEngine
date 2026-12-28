#pragma once

#include "UndoRedo/IEditorCommand.h"

#include "Assets/AssetRename.h"
#include "Assets/SourceFileChange.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string_view>

namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::Editor
{

// Undoable rename of one asset file or folder plus, for a surface shader, its paired
// material: the pair keeps one stem and the material's `surfaceShader` path is
// rewritten so it still resolves. A material's `materialName` follows the stem
// it was created with. The registry rename keeps each GUID, so scene and
// material references to either file stay valid; a rewritten material is
// re-registered from disk in the same call so no new compile is enqueued
// against the shader's old name, and shader-error entries keyed to the old
// path are purged. An undo gives a rewritten material its bytes back
// (SourceFileChange). A folder's rename moves the registration of every file under
// it to the file's new path, keeping each GUID. A link is renamed itself, and nothing is written through it. A plan
// whose paths are in two folders is a move, and the notices say so.
class RenameAssetCommand final : public IEditorCommand
{
  public:
    RenameAssetCommand(AssetRenamePlan plan,
                       AssetManager* assets,
                       std::function<void(const std::filesystem::path& renamedTo)> onRenamed);

    const char* GetName() const override { return m_Name; }

    void Do() override { (void)TryRedo(); }
    void Undo() override { (void)TryUndo(); }
    void Redo() override { (void)TryRedo(); }
    /// Refused, with a notice that says what to do, when another file has the name or the system does not rename the
    /// file. PassedOver when the step has renamed no file, or when that file is gone.
    ReplayResult TryUndo() override;
    ReplayResult TryRedo() override;
    bool IsNoOp() const override { return !m_IsRenamed; }
    std::size_t EstimateMemoryBytes() const override
    {
        return m_MaterialChange.MemoryBytes() + m_CompanionChange.MemoryBytes();
    }
    bool HoldsFileContent() const override { return EstimateMemoryBytes() != 0u; }

  private:
    enum class Direction
    {
        Forward,
        Back,
    };
    // `again` is what the user does to try again, as in "then undo again".
    ReplayResult Apply(const std::filesystem::path& from,
                       const std::filesystem::path& to,
                       const std::filesystem::path& companionFrom,
                       const std::filesystem::path& companionTo,
                       Direction direction,
                       std::string_view again);
    // Forward, `rewrite` changes the names in `material`, and `change` records it. Back gives the material its bytes of
    // before, or only its names when it holds something else. False when nothing changed, as for a link.
    static bool RewriteMaterial(const std::filesystem::path& material, SourceFileChange& change, Direction direction,
                                const std::function<bool()>& rewrite);
    bool RenameOne(const std::filesystem::path& from, const std::filesystem::path& to, std::string_view again);
    void ReloadMaterial(const std::filesystem::path& materialPath);
    void PurgeShaderErrors(const std::filesystem::path& oldPath);

    AssetRenamePlan m_Plan;
    SourceFileChange m_MaterialChange;
    SourceFileChange m_CompanionChange;
    const char* m_Name = "Rename Asset"; // "Rename Folder" for a folder, "Rename Link" for a link
    AssetManager* m_Assets = nullptr;
    std::function<void(const std::filesystem::path&)> m_OnRenamed;
    bool m_IsRenamed = false; // the file has the name m_Plan.To through this step
    bool m_HasRun = false;    // the next run is a redo
};

} // namespace GameEngine::Editor
