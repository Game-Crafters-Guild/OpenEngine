#include "Assets/AssetPathPlacement.h"

#include "Assets/AssetCreation.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Assets/AssetsDropDestination.h"
#include "Assets/PathNotice.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Platform/Capabilities.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Types/PathUtils.h"
#include "UndoRedo/MoveAssetPathsCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

using FileSystem::ExistingFiles;

constexpr std::string_view kNoFreeName = "every name for it is taken, or the folder cannot be searched. Make the "
                                         "folder readable, or choose another one, then try again";

// The path of `source` in `folder`. A path in `reserved` counts as taken. Empty when `source` has no name, or when each
// number is taken.
std::filesystem::path PathInFolder(const std::filesystem::path& folder, const std::filesystem::path& source,
                                   std::span<const std::filesystem::path> reserved)
{
    return source.has_filename() ? MakeNumberedFilePath(folder, source.filename(), reserved) : std::filesystem::path();
}

// The drive or the share of `path` as a key; the same for each path where the system has no drives.
std::string DriveKey(const std::filesystem::path& path)
{
    std::error_code ec;
    return AssetPathKey(std::filesystem::absolute(path, ec).root_path());
}

// Whether a rename can bring `source` into `folder`. Windows renames no folder and no link to another drive (it copies
// a file), POSIX renames nothing to another device, and the storage of a browser renames no folder.
bool CanRenameInto(const std::filesystem::path& source, const std::filesystem::path& folder)
{
    std::error_code ec;
    if ((FileSystem::IsLink(source) || std::filesystem::is_directory(source, ec)) &&
        (Platform::ProjectStorageIsSandboxed() || DriveKey(source) != DriveKey(folder)))
        return false;
    // The folder of `source`, because a link gives the identity of its target. Windows gives none for a folder.
    const FileIdentity from = ReadFileIdentity(source.parent_path());
    const FileIdentity to = ReadFileIdentity(folder);
    return !from.Valid || !to.Valid || from.Volume == to.Volume;
}

// Logs that `from` did not come to `to`, and adds it to the notice of the drop.
void AddFailed(const std::filesystem::path& from, const std::filesystem::path& to, bool isMove,
               std::string_view reason, PathNotice& failed, NoticeWeight weight = NoticeWeight::Unchanged)
{
    const char* what = isMove ? "moved" : "copied";
    Logger::Log::Warning("Assets: '{}' was not {} to '{}': {}.", PathToNativeUtf8(from), what, PathToNativeUtf8(to),
                         reason);
    failed.Add(std::format("\"{}\" was not {}: {}.", PathToUtf8(from.filename()), what, reason), weight);
}

void ShowFailed(const PathNotice& failed, bool isMove)
{
    if (failed.Count > 0)
        ShowSceneViewNoticeOrDialog(isMove ? "Not moved" : "Not copied",
                                    failed.Text(isMove ? "were not moved" : "were not copied"));
}

// Moves to another drive by a copy and a delete. When the copy is not whole, or the system does not delete the
// original, the copy goes and the original stays whole.
bool MoveByCopy(const AssetRenamePlan& move, AssetManager* assets, PathNotice& failed)
{
    const auto notMoved = [&move, &failed](std::string_view reason, NoticeWeight weight = NoticeWeight::Unchanged)
    {
        AddFailed(move.From, move.To, /*isMove=*/true, reason, failed, weight);
        return false;
    };
    if (FileSystem::IsNameTaken(move.To))
        return notMoved("another item took its name in that folder. Move it again");

    const FileSystem::Links links = LinksInDrop(/*copy=*/false);
    std::string reason;
    std::vector<std::filesystem::path> made;
    if (!WriteAnnounced(assets, move.To, [&]
                        {
                            return FileSystem::CopyTree(move.From, move.To, ExistingFiles::Refuse, links, &reason,
                                                        &made);
                        }))
        return notMoved(reason);
    const auto removeCopy = [&move, &made, assets]
    {
        if (assets)
            assets->UnregisterAssetPath(move.To);
        // What another program put into the new folder stays, and is an asset again.
        const auto remove = [&made]
        {
            FileSystem::RemoveCopied(made);
            return true;
        };
        (void)WriteAnnounced(assets, move.To, remove);
    };
    if (const std::optional<std::filesystem::path> notCopied = FileSystem::FindNotCopied(move.From, move.To))
    {
        removeCopy();
        return notMoved(std::format("its copy had no whole \"{}\". Another program changed it during the move, or the "
                                    "drive did not keep it. Move it again",
                                    PathToUtf8(notCopied->filename())));
    }
    const std::optional<FileSystem::StoppedRemoval> stopped = FileSystem::RemoveTree(move.From);
    if (!stopped)
        return true;

    reason = std::format("the system does not delete \"{}\" in its old folder ({}). Make sure that no other program "
                         "has it open, then move it again",
                         PathToUtf8(stopped->At.filename()), FileSystem::SystemReason(stopped->Reason));
    // The delete can stop in the middle of a folder, so the original first gets back what is gone.
    std::string notBack;
    if (!WriteAnnounced(assets, move.From, [&]
                        { return FileSystem::CopyTree(move.To, move.From, ExistingFiles::Keep, links, &notBack); }))
        return notMoved(std::format("{}. The new folder has all of its files, because some could not go back ({})",
                                    reason, notBack),
                        NoticeWeight::Changed);
    removeCopy();
    return notMoved(reason);
}

} // namespace

std::vector<std::filesystem::path> CopyAssetPathsInto(std::span<const std::filesystem::path> paths,
                                                      const std::filesystem::path& folder, AssetManager* assets)
{
    std::vector<std::filesystem::path> copies;
    copies.reserve(paths.size());
    PathNotice failed;
    for (const std::filesystem::path& source : paths)
    {
        std::filesystem::path copy = PathInFolder(folder, source, {});
        if (copy.empty())
        {
            AddFailed(source, folder, /*isMove=*/false, kNoFreeName, failed);
            continue;
        }
        std::string reason;
        if (WriteAnnounced(assets, copy, [&] { return CopyAsNewAsset(source, copy, &reason); }))
            copies.push_back(std::move(copy));
        else
            AddFailed(source, copy, /*isMove=*/false, reason, failed);
    }
    ShowFailed(failed, /*isMove=*/false);
    return copies;
}

std::vector<AssetRenamePlan> PlanAssetMoves(std::span<const std::filesystem::path> paths,
                                            const std::filesystem::path& folder)
{
    std::vector<AssetRenamePlan> moves;
    std::vector<std::filesystem::path> reserved; // the new paths of `moves`
    PathNotice failed;
    for (const std::filesystem::path& source : paths)
    {
        std::filesystem::path moved = PathInFolder(folder, source, reserved);
        if (moved.empty())
        {
            AddFailed(source, folder, /*isMove=*/true, kNoFreeName, failed);
            continue;
        }
        reserved.push_back(moved);
        moves.push_back({source, std::move(moved), {}, {}});
    }
    ShowFailed(failed, /*isMove=*/true);
    return moves;
}

void RunAssetMoves(std::vector<AssetRenamePlan> moves, AssetManager* assets, UndoRedoService* undo,
                   std::function<void(std::span<const std::filesystem::path>)> onMoved)
{
    std::vector<AssetRenamePlan> renames;
    std::vector<std::filesystem::path> copies;
    PathNotice failed;
    for (AssetRenamePlan& move : moves)
    {
        if (CanRenameInto(move.From, move.To.parent_path()))
            renames.push_back(std::move(move));
        else if (MoveByCopy(move, assets, failed))
            copies.push_back(std::move(move.To));
    }
    ShowFailed(failed, /*isMove=*/true);

    if (!copies.empty() && onMoved)
        onMoved(copies);
    if (renames.empty())
        return;
    auto command = std::make_unique<MoveAssetPathsCommand>(std::move(renames), assets, std::move(onMoved));
    if (undo)
        undo->Execute(std::move(command));
    else
        command->Do();
}

} // namespace GameEngine::Editor
