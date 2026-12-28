#include "UndoRedo/MoveAssetPathsCommand.h"

#include "FileSystem/FileSystem.h"
#include "UndoRedo/RenameAssetCommand.h"

#include <format>
#include <memory>
#include <string>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

std::string NameOfMove(const std::vector<AssetRenamePlan>& moves)
{
    if (moves.size() != 1)
        return std::format("Move {} Assets", moves.size());
    if (FileSystem::IsLink(moves.front().From))
        return "Move Link";
    std::error_code ec;
    return std::filesystem::is_directory(moves.front().From, ec) ? "Move Folder" : "Move Asset";
}

} // namespace

MoveAssetPathsCommand::MoveAssetPathsCommand(std::vector<AssetRenamePlan> moves, AssetManager* assets,
                                             std::function<void(std::span<const std::filesystem::path>)> onMoved)
    : m_Moves(NameOfMove(moves)), m_OnMoved(std::move(onMoved))
{
    m_From.reserve(moves.size());
    m_To.reserve(moves.size());
    for (AssetRenamePlan& move : moves)
    {
        m_From.push_back(move.From);
        m_To.push_back(move.To);
        m_Moves.Add(std::make_unique<RenameAssetCommand>(std::move(move), assets, nullptr));
    }
}

void MoveAssetPathsCommand::Undo()
{
    (void)TryUndo();
    NotifyReplay();
}

void MoveAssetPathsCommand::Redo()
{
    (void)TryRedo();
    NotifyReplay();
}

ReplayResult MoveAssetPathsCommand::TryUndo()
{
    const ReplayResult result = m_Moves.TryUndo();
    if (result == ReplayResult::Written)
        m_Unreported = &m_From;
    return result;
}

ReplayResult MoveAssetPathsCommand::TryRedo()
{
    const ReplayResult result = m_Moves.TryRedo();
    if (result == ReplayResult::Written)
        m_Unreported = &m_To;
    return result;
}

void MoveAssetPathsCommand::NotifyReplay()
{
    const std::vector<std::filesystem::path>* paths = std::exchange(m_Unreported, nullptr);
    if (paths && m_OnMoved)
        m_OnMoved(*paths);
}

} // namespace GameEngine::Editor
