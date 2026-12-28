#pragma once

#include "UndoRedo/DeleteAssetPathsCommand.h"
#include "UndoRedo/IEditorCommand.h"

#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{

/// The create of an asset file, or of files that belong together, as an undo step. The creator writes the files, then
/// commits the step as already applied. Undo deletes each file, also where the user moved it, as a delete in the Assets
/// panel does. When one does not hold what this step left there, because it was saved since or a new file has its
/// name, the undo is Refused until the user agrees. Redo brings back what the undo deleted; PassedOver when that found
/// no file.
class CreateAssetFileCommand final : public IEditorCommand
{
  public:
    /// Make it when the files are written: the undo compares with that content. `onReplayed` gets the result of each
    /// undo and each redo.
    CreateAssetFileCommand(std::string name, std::vector<std::filesystem::path> files, AssetManager* assets,
                           std::function<void(ReplayResult)> onReplayed = {})
        : m_Delete(std::move(files), assets, UndoTrash::NewStepFolder(assets ? assets->GetAssetRoot() : ""),
                   std::move(onReplayed), /*history=*/nullptr, std::move(name))
    {
    }
    CreateAssetFileCommand(std::string name, std::filesystem::path file, AssetManager* assets,
                           std::function<void(ReplayResult)> onReplayed = {})
        : CreateAssetFileCommand(std::move(name), std::vector{std::move(file)}, assets, std::move(onReplayed))
    {
    }

    const char* GetName() const override { return m_Delete.GetName(); }
    const char* GetTypeName() const override { return "CreateAssetFileCommand"; }
    bool HoldsFileContent() const override { return true; }

    void Do() override {} // the creator wrote the file, and Play Mode's Apply runs the step again
    void Undo() override { (void)TryUndo(); }
    void Redo() override { (void)TryRedo(); }
    ReplayResult TryUndo() override { return m_Delete.TryRedo(); }
    ReplayResult TryRedo() override { return m_Delete.TryUndo(); }
    std::string GetSkipReason() const override { return m_Delete.GetSkipReason(); }

  private:
    DeleteAssetPathsCommand m_Delete;
};

} // namespace GameEngine::Editor
