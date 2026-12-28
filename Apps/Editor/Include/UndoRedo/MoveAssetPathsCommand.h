#pragma once

#include "UndoRedo/History/CompoundHistoryCommand.h"
#include "UndoRedo/IEditorCommand.h"

#include "Assets/AssetRename.h"

#include <filesystem>
#include <functional>
#include <span>
#include <vector>

namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::Editor
{

/// Undoable move of asset files and folders into another folder, as RenameAssetCommand moves each. Do, Undo and Redo
/// move all or none: when one cannot move, the others go back, and a notice says why.
class MoveAssetPathsCommand final : public IEditorCommand
{
  public:
    /// `onMoved` gets where the files and folders are after each move, undo and redo.
    MoveAssetPathsCommand(std::vector<AssetRenamePlan> moves, AssetManager* assets,
                          std::function<void(std::span<const std::filesystem::path>)> onMoved);

    const char* GetName() const override { return m_Moves.GetName(); }
    const char* GetTypeName() const override { return "MoveAssetPathsCommand"; }

    void Do() override { Redo(); }
    void Undo() override;
    void Redo() override;
    ReplayResult TryUndo() override;
    ReplayResult TryRedo() override;
    void NotifyReplay() override;
    bool IsNoOp() const override { return m_Moves.IsNoOp(); }

  private:
    CompoundHistoryCommand m_Moves;
    std::vector<std::filesystem::path> m_From;
    std::vector<std::filesystem::path> m_To;
    std::function<void(std::span<const std::filesystem::path>)> m_OnMoved;
    const std::vector<std::filesystem::path>* m_Unreported = nullptr; // where the last move put them
};

} // namespace GameEngine::Editor
