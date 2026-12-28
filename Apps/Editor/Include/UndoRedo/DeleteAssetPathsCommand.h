#pragma once

#include "UndoRedo/IEditorCommand.h"

#include "AssetCore/AssetFileContent.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetDeletePathGuard.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetPathPlacement.h"
#include "Assets/FollowedAssetPath.h"
#include "Assets/PathNotice.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Platform/Trash.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "UndoRedo/History/HistoryFileStep.h"
#include "UndoRedo/History/HistoryReplayScope.h"
#include "UndoRedo/NotInTrashNotice.h"
#include "UndoRedo/UndoTrash/UndoTrash.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <functional>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{

// Undoable delete of asset files, folders or links, none of them inside another. A link is deleted and restored as a
// link, and what it points at stays. Do and Redo copy each path to a staging
// folder, then move the originals to the system trash. Where there is none, the original takes the place of its copy,
// or is removed for good when the copy is on another drive. A notice names a path that stays. Undo brings every path
// back or none, and announces each restored file as this command's own write. A redo finds a file that the user moved
// since. The destructor removes staging, but not a copy that is still needed.
class DeleteAssetPathsCommand final : public IEditorCommand
{
public:
    /// `onReplayed` gets the result of each delete and of each undo. After a refused one, what is at the paths can be
    /// the files of another program.
    /// `history` gets the step; the notice about files that are not in the trash undoes it there. Null: no button.
    /// `createName` names the create step whose undo is this delete, made when the file is written
    /// (CreateAssetFileCommand): the messages name that step and its replays. Empty for a delete step.
    DeleteAssetPathsCommand(std::vector<std::filesystem::path> paths,
                            AssetManager* assets,
                            std::filesystem::path stagingRoot,
                            std::function<void(ReplayResult)> onReplayed,
                            UndoRedoService* history = nullptr,
                            std::string createName = {})
        : m_Assets(assets)
        , m_StagingRoot(std::move(stagingRoot))
        , m_SweepMark(UndoTrash::SweepMarkOf(m_StagingRoot))
        , m_OnReplayed(std::move(onReplayed))
        , m_History(history)
        , m_IsUndoOfCreate(!createName.empty())
        , m_Name(std::move(createName))
    {
        if (!m_IsUndoOfCreate)
            m_Name = NameOfDelete(paths);
        m_Entries.reserve(paths.size());
        for (const std::filesystem::path& path : paths)
        {
            const std::string number = std::to_string(m_Entries.size());
            std::filesystem::path stagedName = number + "_";
            stagedName += path.filename();
            std::filesystem::path spareName = number + "-"; // of the same length: a longer one can be too long
            spareName += path.filename();
            m_Entries.push_back({path, m_StagingRoot / stagedName, m_StagingRoot / spareName,
                                 FollowedAssetPath(path, m_Assets)});
            if (m_IsUndoOfCreate)
                m_Entries.back().Left = ReadAssetFileContent(m_Entries.back().Original);
        }
    }

    ~DeleteAssetPathsCommand() override { LeaveHistory(); }

    const char* GetName() const override { return m_Name.c_str(); }
    const char* GetTypeName() const override { return "DeleteAssetPathsCommand"; }
    bool HoldsFileContent() const override { return true; }

    void Do() override { (void)ApplyDelete(); }
    void Undo() override { (void)TryUndo(); }
    void Redo() override { (void)TryRedo(); }
    /// Refused when a path cannot come back, and a notice says what to do. The others are deleted again then, but a
    /// folder of which a failed delete left a part stays whole. PassedOver when no path has a copy to bring back.
    ReplayResult TryUndo() override
    {
        m_SkipReason.clear();
        const ReplayResult result = ApplyRestore();
        if (m_OnReplayed)
            m_OnReplayed(result);
        return result;
    }
    /// Refused when no path could be deleted. The undo of a create is also Refused when one of its files stays, and
    /// when one changed since, until the user agrees (HistoryReplayScope::MayTakeAway). PassedOver when nothing is at
    /// the paths, and when only other files have the names of the created ones.
    ReplayResult TryRedo() override { return ApplyDelete(); }
    std::string GetSkipReason() const override { return m_SkipReason; }
    /// True after a delete that deleted nothing, so there is nothing to bring back.
    bool IsNoOp() const override
    {
        return std::ranges::all_of(m_Entries, [](const Entry& entry) { return entry.Copy == StagedCopy::None; });
    }

private:
    enum class StagedCopy : std::uint8_t
    {
        None,    // the path is not deleted
        ForUndo, // the undo brings it back; it goes with the command
        Needed,  // it can be the only whole one, so it stays also when the command goes
    };

    // What the user does when files could not be put back into a folder.
    static constexpr const char* kFixPutBack =
        "Make sure that the disk has free space and that you can write to the folder";

    struct Entry
    {
        std::filesystem::path Original; // at the last delete
        std::filesystem::path Staged;
        std::filesystem::path Spare; // where RemoveWithoutTrash puts the original
        FollowedAssetPath Place;              // of what is not deleted
        FollowedAssetPath::DeletedPaths Held; // while it is deleted: what is at the path then is another file
        StagedCopy Copy = StagedCopy::None;
        bool IsInTrash = false; // the system trash has the original too
        // Of a create: what the create or its last redo left in the file. The browser gives no write time that shows
        // the save of a second tab.
        AssetFileContent Left;
        bool HasOtherWork = false; // of a create: an undo took another content than Left away
        std::vector<std::filesystem::path> Gone; // the original, or the files that a failed delete took from it
    };

    // Why an original stays at its path.
    struct Stayed
    {
        std::string Cause;
        // The system refused a rename, which takes all or nothing. Every other removal can have stopped in the middle of
        // a folder, and a trash does not say whether it did.
        bool IsUntouched = false;
    };

    static std::string NameOfDelete(const std::vector<std::filesystem::path>& paths)
    {
        if (paths.size() != 1)
            return "Delete " + std::to_string(paths.size()) + " Assets";
        if (FileSystem::IsLink(paths.front()))
            return "Delete Link";
        std::error_code ec;
        return std::filesystem::is_directory(paths.front(), ec) ? "Delete Folder" : "Delete Asset";
    }

    // Removes staging, but not a copy that is still needed. When the memory ends, the folder stays, for the next sweep
    // if it is left for that.
    void LeaveHistory() noexcept
    {
        const bool isAnyNeeded =
            std::ranges::any_of(m_Entries, [this](const Entry& entry) { return IsCopyNeeded(entry); });
        // First, because it needs no memory. Also when a copy is not found: a network drive that does not answer gives
        // that too. A second time, because it can have failed when the copy became a needed one.
        if (isAnyNeeded)
            (void)UndoTrash::KeepFromSweep(m_SweepMark);
        try
        {
            NotInTrashNotice::OnStepGone(*this, KeepsCopies());
            LogCopiesWithoutStep();
            if (!isAnyNeeded && !m_StagingRoot.empty())
                (void)FileSystem::RemoveTree(m_StagingRoot);
        }
        catch (...)
        {
            // A destructor calls this, so an exception would end the program.
        }
    }

    // The notice sends the user to the Log for the place of a copy that stays.
    void LogCopiesWithoutStep() const
    {
        for (const Entry& entry : m_Entries)
            if (entry.Copy == StagedCopy::ForUndo && IsCopyNeeded(entry))
                Logger::Log::Error("'{}' was deleted, but the step is not in the Undo History. The full copy is '{}'.",
                                   PathToNativeUtf8(entry.Original), PathToNativeUtf8(entry.Staged));
    }

    // Also when an exception came between the delete and the moment when the history has the step: no undo brings the
    // file back then, so its copy can be the only one.
    bool IsCopyNeeded(const Entry& entry) const
    {
        return entry.Copy == StagedCopy::Needed ||
               (entry.Copy == StagedCopy::ForUndo && (m_IsDeleting || std::uncaught_exceptions() > 0));
    }

    // True when staging has a copy that is still needed. The question can need memory: without it the answer is yes,
    // because the copy stays.
    bool KeepsCopies() const noexcept
    {
        try
        {
            return std::ranges::any_of(m_Entries, [this](const Entry& entry)
                                       { return IsCopyNeeded(entry) && !IsFree(entry.Staged); });
        }
        catch (...)
        {
            return true;
        }
    }

    // The status of the path itself, not of the target of a link.
    static std::filesystem::file_status StatusOf(const std::filesystem::path& path, std::error_code& ec)
    {
        std::filesystem::path extended;
        return std::filesystem::symlink_status(FileSystem::SystemPathOf(path, extended), ec);
    }

    // False also when the system does not say what is at `path`.
    static bool IsFree(const std::filesystem::path& path) { return !FileSystem::IsNameTaken(path); }

    // Refuses an item that is at `to`, also one that comes during the copy, and leaves nothing of a copy that failed.
    // `reason` (when not null) gets the cause.
    static bool CopyPath(const std::filesystem::path& from, const std::filesystem::path& to,
                         std::string* reason = nullptr)
    {
        // Streamed, not std::filesystem::copy: OPFS (wasm) rejects copy_file
        // with EPERM because it has no POSIX permission bits to preserve, and a
        // failed staging copy here silently costs the delete its undo.
        if (FileSystem::CopyTree(from, to, FileSystem::ExistingFiles::Refuse, FileSystem::Links::Keep, reason))
            return true;
        Logger::Log::Warning("DeleteAssetPathsCommand: failed to copy '{}' to '{}'", PathToUtf8(from), PathToUtf8(to));
        return false;
    }

    // Brings `from` to `to`, but not when something is there. When the system does not rename it, `to` is a copy and
    // `from` stays.
    static bool RenameOrCopy(const std::filesystem::path& from, const std::filesystem::path& to)
    {
        std::error_code ec;
        std::filesystem::create_directories(FileSystem::ExtendedLengthPath(to.parent_path()), ec);
        if (!IsFree(to))
            return false;
        return !FileSystem::RenameOnSameDrive(from, to) || CopyPath(from, to);
    }

    // The replay that brings the paths back, and what the user does to try a delete again. A redo of a delete that
    // deleted one path of several is done, so another redo is none.
    const char* RestoreReplay() const { return m_IsUndoOfCreate ? "redo" : "undo"; }
    const char* DeleteStep() const { return m_IsUndoOfCreate ? "undo" : "delete it"; }

    static std::vector<std::filesystem::path> OriginalsOf(std::span<Entry* const> entries)
    {
        std::vector<std::filesystem::path> originals;
        originals.reserve(entries.size());
        for (const Entry* entry : entries)
            originals.push_back(entry->Original);
        return originals;
    }

    // Moves the original of each entry to the trash, or deletes it for good where there is none: the copy for the undo
    // is staged already, or the user asked to delete without one. One answer for each entry: why it stayed, or nothing.
    std::vector<std::optional<Stayed>> RemoveOriginals(std::span<Entry* const> entries) const
    {
        const std::vector<Platform::TrashResult> results = Platform::MoveToTrash(OriginalsOf(entries));

        std::vector<std::optional<Stayed>> answers(entries.size());
        for (std::size_t index = 0; index < entries.size(); ++index)
        {
            Entry& entry = *entries[index];
            entry.IsInTrash = results[index] == Platform::TrashResult::Moved;
            if (results[index] == Platform::TrashResult::Failed)
                answers[index] = Stayed{std::format("because {} did not take it", Platform::kTrashName)};
            else if (results[index] == Platform::TrashResult::NoTrash)
                answers[index] = RemoveWithoutTrash(entry);
            // Another program can delete or rename it after the copy. The copy must be there: a drive that does not
            // answer gives "not found" too.
            if (answers[index] && IsFree(entry.Original) && !IsFree(entry.Staged))
                answers[index].reset();
            if (!entry.IsInTrash && !answers[index])
                LogNotInTrash(entry);
        }
        return answers;
    }

    // Takes the original away where there is no trash. Gives why it stayed, or nothing. When its copy is on the same
    // drive, the original takes the place of that copy, so the undo also has what another program wrote since the copy.
    // A removal would lose that, so an original that the system does not move stays as it is.
    std::optional<Stayed> RemoveWithoutTrash(Entry& entry) const
    {
        if (entry.Copy != StagedCopy::None)
        {
            const std::error_code ec = FileSystem::RenameOnSameDrive(entry.Original, entry.Spare);
            if (!ec)
            {
                std::swap(entry.Staged, entry.Spare); // first, because the removal can throw
                (void)FileSystem::RemoveTree(entry.Spare);
                return std::nullopt;
            }
            if (ec != std::errc::cross_device_link)
                return Stayed{std::format("because the system does not move it to the copies for the {} ({})",
                                          RestoreReplay(), FileSystem::SystemReason(ec)),
                              /*IsUntouched=*/true};
        }
        if (const auto stopped = FileSystem::RemoveTree(entry.Original))
            return Stayed{CauseOf(entry, *stopped)};
        return std::nullopt;
    }

    void LogNotInTrash(const Entry& entry) const
    {
        Logger::Log::Warning("'{}' was deleted, and {} does not have it. {}", PathToNativeUtf8(entry.Original),
                             Platform::kTrashName,
                             m_StagingRoot.empty()
                                 ? std::string("No undo brings it back.")
                                 : std::format("The {} can bring it back until the step leaves the history.",
                                               RestoreReplay()));
    }

    // `at` as words for a message about `original`: "it", or the name of the file and " in it".
    static std::string NameIn(const std::filesystem::path& original, const std::filesystem::path& at)
    {
        return at == original ? "it" : std::format("\"{}\" in it", PathToUtf8(at.lexically_relative(original)));
    }

    // Why the system did not remove all of `entry`.
    static std::string CauseOf(const Entry& entry, const FileSystem::StoppedRemoval& stopped)
    {
        return std::format("because the system does not delete {} ({})", NameIn(entry.Original, stopped.At),
                           FileSystem::SystemReason(stopped.Reason));
    }

    std::string FixNotDeleted(const Entry& entry) const
    {
        std::error_code ec;
        return std::format("Make sure that no other program has {} open and that you can write to its folder, then {} "
                           "again.",
                           std::filesystem::is_directory(StatusOf(entry.Original, ec)) ? "a file in it" : "it",
                           DeleteStep());
    }

    // The files of the staged folder that are not at the original, or the original itself when it is no folder. No gate
    // for the web here: CopyTree walks this folder on this thread too.
    static std::vector<std::filesystem::path> FilesGoneFrom(const Entry& entry)
    {
        std::vector<std::filesystem::path> gone;
        std::error_code ec;
        if (!std::filesystem::is_directory(StatusOf(entry.Staged, ec)))
        {
            if (IsFree(entry.Original))
                gone.push_back(entry.Original);
            return gone;
        }
        const std::filesystem::path staged = FileSystem::ExtendedLengthPath(entry.Staged);
        for (const std::filesystem::path& file : FileSystem::ListFilesUnder(staged))
        {
            std::filesystem::path original = entry.Original / file.lexically_relative(staged);
            if (IsFree(original))
                gone.push_back(std::move(original));
        }
        return gone;
    }

    // Empty when the file does not read.
    static std::optional<uint64_t> HashOf(const std::filesystem::path& file)
    {
        std::string bytes;
        if (!ReadFileTextShared(file, bytes))
            return std::nullopt;
        return Hashing::Fnv1a64(bytes);
    }

    // Takes a path away again that the same restore brought back, so that only staging has it, as before the restore.
    void TakeBack(Entry& entry) const
    {
        if (m_Assets)
            m_Assets->UnregisterAssetPath(entry.Original);
        std::error_code ec;
        const bool isStaged =
            std::filesystem::exists(StatusOf(entry.Staged, ec)) || RenameOrCopy(entry.Original, entry.Staged);
        if (isStaged && !FileSystem::RemoveTree(entry.Original))
            return;
        if (!isStaged)
            MarkBack(entry); // its path has the only copy
        Logger::Log::Error("{}: '{}' came back, but it could not be deleted again, so it stays there.", m_Name,
                           PathToNativeUtf8(entry.Original));
        WriteAnnounced(m_Assets, entry.Original, [] { return true; });
    }

    // The original stays: gets back what its removal took from it, is announced again, and its copy goes. A file that
    // another program deleted or renamed since the copy comes back too: it looks the same as one that the removal took.
    // An untouched original gets nothing back, because only another program can have changed it. When files stay gone,
    // gives why; the staged copy is the only whole one then. Else gives nothing.
    std::optional<std::string> KeepOriginal(Entry& entry, bool isUntouched) const
    {
        const std::vector<std::filesystem::path> gone = FilesGoneFrom(entry);
        std::string reason = "another program took it since";
        const auto putBack = [&entry, isUntouched, &reason]
        {
            return isUntouched || FileSystem::CopyTree(entry.Staged, entry.Original, FileSystem::ExistingFiles::Keep,
                                                       FileSystem::Links::Keep, &reason);
        };
        if (!WriteAnnounced(m_Assets, entry.Original, putBack) || IsFree(entry.Original))
        {
            entry.Gone = FilesGoneFrom(entry);
            // Another program can take the name of a file during the put-back. The undo must not take that file for the
            // deleted one.
            for (const std::filesystem::path& file : gone)
            {
                if (!IsFree(file) && HashOf(file) != HashOf(entry.Staged / file.lexically_relative(entry.Original)))
                    entry.Gone.push_back(file);
            }
            return reason;
        }
        MarkBack(entry);
        (void)FileSystem::RemoveTree(entry.Staged);
        return std::nullopt;
    }

    // The path has its file or folder again.
    void MarkBack(Entry& entry) const
    {
        entry.Copy = StagedCopy::None;
        entry.Held.Release();
    }

    ReplayResult ApplyDelete()
    {
        m_IsDeleting = true;
        m_SkipReason.clear();
        const std::optional<ReplayResult> stop = m_IsUndoOfCreate ? FindWhatStopsTheUndoOfACreate() : std::nullopt;
        ReplayResult result = stop ? *stop : DeleteOriginals();
        const auto stays = [this](const Entry& entry)
        { return entry.Copy == StagedCopy::None && !HasNothingToDelete(entry); };
        // A create is undone whole or not at all.
        if (m_IsUndoOfCreate && result == ReplayResult::Written && std::ranges::any_of(m_Entries, stays))
        {
            (void)ApplyRestore();
            result = ReplayResult::Refused;
        }
        if (m_OnReplayed)
            m_OnReplayed(result);
        m_IsDeleting = false;
        return result;
    }

    // After a replay: a step without a copy needs no folder. A copy that is only for the undo can go with the session,
    // also when that ends without a quit. After the undo of a create it stays then, when somebody wrote into the file
    // since: the user agreed to a step that a redo takes back, not to the loss of that work. The trash is no second
    // copy: a drive can be without one.
    void SettleStaging() const
    {
        if (std::ranges::all_of(m_Entries, [](const Entry& entry) { return entry.Copy == StagedCopy::None; }))
            (void)FileSystem::RemoveTree(m_StagingRoot);
        else if (std::ranges::all_of(m_Entries, [this](const Entry& entry) { return CanGoAfterSession(entry); }))
            UndoTrash::LeaveForSweep(m_StagingRoot);
    }

    static bool IsOnlyInCopy(const Entry& entry) { return entry.Copy == StagedCopy::ForUndo && !entry.IsInTrash; }

    bool CanGoAfterSession(const Entry& entry) const
    {
        return entry.Copy == StagedCopy::None ||
               (entry.Copy == StagedCopy::ForUndo && (!m_IsUndoOfCreate || !entry.HasOtherWork));
    }

    // True when nothing is at the path. For the undo of a create also when another file has the name: the created file
    // is gone then, and nobody asked to delete the other one.
    bool HasNothingToDelete(const Entry& entry) const
    {
        return IsFree(entry.Original) || (m_IsUndoOfCreate && entry.Place.IsTakenByAnotherFile());
    }

    // Nobody asked to delete what another program wrote into a created file, or a new file with its name. So the undo
    // of the create asks for each file before it deletes the first. Nothing when it can go on.
    std::optional<ReplayResult> FindWhatStopsTheUndoOfACreate()
    {
        bool mayGoOn = true;
        for (const Entry& entry : m_Entries)
        {
            if (entry.Copy != StagedCopy::None && !IsFree(entry.Staged))
                continue; // the file is deleted already, and what has its name now stays
            if (entry.Place.IsTakenByAnotherFile())
            {
                (void)IsFileOutOfReach(entry.Place, m_SkipReason); // it has the words for this
                continue;
            }
            const std::filesystem::path file = entry.Place.Get();
            const AssetFileContent content = ReadAssetFileContent(file);
            if (content == kUnreadableAssetFile)
                return RefuseUnreadableFile(file);
            if (content != entry.Left && content != kMissingAssetFile)
                mayGoOn = HistoryReplayScope::MayTakeAway({.File = file, .Content = content, .IsDeleted = true}) &&
                          mayGoOn;
        }
        return mayGoOn ? std::nullopt : std::optional(ReplayResult::Refused);
    }

    ReplayResult DeleteOriginals()
    {
        PathNotice notDeleted;
        std::vector<std::filesystem::path> withoutCopy;
        const std::error_code ec = UndoTrash::MakeStepFolder(m_StagingRoot);
        if (ec) // no copy is made then, and each path stays
            Logger::Log::Warning("DeleteAssetPathsCommand: failed to create staging '{}': {}",
                                 PathToUtf8(m_StagingRoot), ec.message());

        std::vector<Entry*> staged;
        for (Entry& entry : m_Entries)
        {
            // Play Mode's Apply does a delete a second time, and the history redoes one whose undo was refused. The
            // path is deleted already then, and what is there now is another file.
            if (entry.Copy != StagedCopy::None && !IsFree(entry.Staged))
                continue;
            if (entry.Copy == StagedCopy::None)
                entry.Original = entry.Place.Get();
            if (HasNothingToDelete(entry))
                continue;

            // What an earlier replay could not clear. A copy onto the rest of it would write through a link in it, and
            // would keep a file that is no longer in the folder. The copy of a path that is deleted already is not such
            // a rest: a drive that does not answer gives "not found" too, and nothing else has the file.
            std::optional<FileSystem::StoppedRemoval> rest;
            if (entry.Copy == StagedCopy::None)
                rest = FileSystem::RemoveTree(entry.Staged);
            (void)FileSystem::RemoveTree(entry.Spare);
            // Stage a copy first so Undo still works after the original goes to trash.
            std::string reason;
            if (ec)
                reason = FileSystem::SystemReason(ec);
            else if (rest)
                reason = std::format("an older copy of \"{}\" is still there: {}", PathToUtf8(rest->At.filename()),
                                     FileSystem::SystemReason(rest->Reason));
            else if (!IsFree(entry.Staged))
                reason = "an older copy of it is still there";
            if (!reason.empty() || !CopyPath(entry.Original, entry.Staged, &reason))
            {
                notDeleted.Add(LogNotDeleted(
                    entry, std::format("because its copy for the {} could not be made ({}). Correct that, then {} "
                                       "again.",
                                       RestoreReplay(), reason, DeleteStep())),
                    NoticeWeight::WithoutCopy);
                withoutCopy.push_back(entry.Original);
                continue;
            }
            entry.Copy = StagedCopy::Needed;
            entry.Gone = {entry.Original};
            entry.Held.Hold(m_Assets, entry.Original);
            if (m_Assets)
                m_Assets->UnregisterAssetPath(entry.Original);
            staged.push_back(&entry);
        }

        const std::vector<LinkAndTarget> links = LinksAmong(OriginalsOf(staged));
        const std::vector<std::optional<Stayed>> stayed = RemoveOriginals(staged);
        for (std::size_t index = 0; index < staged.size(); ++index)
        {
            Entry& entry = *staged[index];
            if (!stayed[index])
            {
                entry.Copy = StagedCopy::ForUndo;
                if (m_IsUndoOfCreate)
                {
                    const AssetFileContent taken = ReadAssetFileContent(entry.Staged);
                    entry.HasOtherWork =
                        entry.HasOtherWork || taken != entry.Left || taken == kUnreadableAssetFile;
                    entry.Left = taken; // the redo puts it back
                }
                continue;
            }
            const std::string& cause = stayed[index]->Cause;
            if (const std::optional<std::string> notBack = KeepOriginal(entry, stayed[index]->IsUntouched))
                notDeleted.Add(LogNotDeleted(entry, std::format("{}, and some of its files could not be put back ({}). "
                                                                "{}, then {}.",
                                                                cause, *notBack, kFixPutBack, RestoreReplay())),
                               NoticeWeight::Changed);
            else
                notDeleted.Add(LogNotDeleted(entry, std::format("{}. {}", cause, FixNotDeleted(entry))));
        }

        if (notDeleted.Count > 0)
            ShowNotDeleted(notDeleted, std::move(withoutCopy));
        const bool isAnyOnlyInCopy = !m_IsUndoOfCreate && ShowOnlyInCopy();
        // The least important news: it takes the place of no other notice.
        if (std::string deletedLinks = DescribeDeletedLinks(links);
            notDeleted.Count == 0 && !isAnyOnlyInCopy && !deletedLinks.empty())
            ShowSceneViewNotice(std::move(deletedLinks));
        SettleStaging();
        if (std::ranges::any_of(m_Entries, [](const Entry& entry) { return entry.Copy != StagedCopy::None; }))
            return ReplayResult::Written;
        return std::ranges::all_of(m_Entries, [this](const Entry& entry) { return HasNothingToDelete(entry); })
                   ? ReplayResult::PassedOver
                   : ReplayResult::Refused;
    }

    // Tells the user which files only the undo brings back. False when there are none.
    bool ShowOnlyInCopy() const
    {
        std::vector<std::filesystem::path> files;
        for (const Entry& entry : m_Entries)
            if (IsOnlyInCopy(entry))
                files.push_back(entry.Original);
        if (files.empty())
            return false;
        NotInTrashNotice::Add(*this, std::move(files), m_History);
        return true;
    }

    // The undo of a create makes no offer: the user wrote the file, and only the redo could bring it back.
    void ShowNotDeleted(const PathNotice& notDeleted, std::vector<std::filesystem::path> withoutCopy) const
    {
        SceneViewNoticeAction offer;
        if (notDeleted.Weight == NoticeWeight::WithoutCopy && !m_IsUndoOfCreate)
            offer = {.Label = "Delete Without Undo",
                     .Tooltip = std::format("Deletes what no copy could be made of. An undo does not bring it back, "
                                            "and {} can be without it, for example on a network drive.",
                                            Platform::kTrashName),
                     .OnAction = [paths = std::move(withoutCopy), assets = m_Assets, onReplayed = m_OnReplayed]
                     { DeleteWithoutCopies(paths, assets, onReplayed); },
                     .DismissLabel = "Keep"};
        // The undo of a create puts back what it deleted then.
        const bool isAnyDeleted = !m_IsUndoOfCreate && std::ranges::any_of(m_Entries, &IsFree, &Entry::Original);
        ShowSceneViewNoticeOrDialog(isAnyDeleted ? "Not all files were deleted" : "Not deleted",
                                    notDeleted.Text("were not deleted"), std::move(offer));
    }

    // The user's answer, which can come after the step left the history.
    static void DeleteWithoutCopies(const std::vector<std::filesystem::path>& paths, AssetManager* assets,
                                    const std::function<void(ReplayResult)>& onReplayed)
    {
        DeleteAssetPathsCommand removal(paths, assets, /*stagingRoot=*/{}, /*onReplayed=*/{});
        std::vector<Entry*> entries;
        for (Entry& entry : removal.m_Entries)
        {
            if (IsFree(entry.Original))
                continue;
            if (assets)
                assets->UnregisterAssetPath(entry.Original);
            entries.push_back(&entry);
        }

        PathNotice notDeleted;
        std::vector<std::filesystem::path> goneForGood;
        const std::vector<std::optional<Stayed>> stayed = removal.RemoveOriginals(entries);
        for (std::size_t index = 0; index < entries.size(); ++index)
        {
            Entry& entry = *entries[index];
            if (!stayed[index])
            {
                entry.Held.Hold(assets, entry.Original); // for good: no undo releases it
                if (!entry.IsInTrash)
                    goneForGood.push_back(entry.Original);
                continue;
            }
            WriteAnnounced(assets, entry.Original, [] { return true; }); // what stays is in the project again
            std::error_code ec;
            const char* lost = std::filesystem::is_directory(StatusOf(entry.Original, ec))
                                   ? " Some of its files can be gone."
                                   : "";
            notDeleted.Add(removal.LogNotDeleted(
                entry, std::format("{}.{} {}", stayed[index]->Cause, lost, removal.FixNotDeleted(entry))));
        }
        if (notDeleted.Count > 0)
            removal.ShowNotDeleted(notDeleted, {});
        if (!goneForGood.empty())
            NotInTrashNotice::AddGoneForGood(std::move(goneForGood));
        if (onReplayed)
            onReplayed(ReplayResult::Written);
    }

    ReplayResult ApplyRestore()
    {
        // First, and also for an undo that is refused or passed over below: the user wants the copies back then, so
        // none becomes a needed one while a sweep can take it.
        const std::error_code notKept = UndoTrash::KeepFromSweep(m_SweepMark);
        std::vector<Entry*> deleted; // each has its copy; the last deleted is first
        std::vector<Entry*> inPart;  // the same, and a failed delete left a part of the folder at its path
        PathNotice taken;
        for (Entry& entry : m_Entries | std::views::reverse)
        {
            if (entry.Copy == StagedCopy::None)
                continue;
            entry.Copy = StagedCopy::Needed; // until the path is back
            if (IsFree(entry.Staged))
            {
                Logger::Log::Error("{}: the {} cannot put '{}' back, because its copy '{}' cannot be found. If the "
                                   "drive of the project has a trash, look for it there.",
                                   m_Name, RestoreReplay(), PathToNativeUtf8(entry.Original),
                                   PathToNativeUtf8(entry.Staged));
                continue;
            }
            AddTaken(entry, taken);
            (IsFree(entry.Original) ? deleted : inPart).push_back(&entry);
        }

        if (deleted.empty() && inPart.empty())
            return ReplayResult::PassedOver;
        if (notKept)
        {
            const Entry& entry = deleted.empty() ? *inPart.front() : *deleted.front();
            ShowNotRestored(LogNotBack(entry, entry.Original,
                                       std::format("because the folder of its copy cannot be changed ({}). Make sure "
                                                   "that no other program has a file of the project open",
                                                   FileSystem::SystemReason(notKept))));
            return ReplayResult::Refused;
        }

        if (taken.Count > 0)
        {
            ShowNotRestored(taken.Text("cannot come back"));
            return ReplayResult::Refused;
        }

        // First, because a folder that is whole again stays, also when another path cannot come back.
        for (Entry* entry : inPart)
        {
            const std::optional<std::string> notBack = KeepOriginal(*entry, /*isUntouched=*/false);
            if (!notBack)
                continue;
            const std::string reasonAndFix =
                std::format("because some of its files could not be put back ({}). {}", *notBack, kFixPutBack);
            ShowNotRestored(LogNotBack(*entry, entry->Original, reasonAndFix));
            return ReplayResult::Refused;
        }

        for (std::size_t index = 0; index < deleted.size(); ++index)
        {
            const Entry& entry = *deleted[index];
            if (WriteAnnounced(m_Assets, entry.Original,
                               [&entry] { return RenameOrCopy(entry.Staged, entry.Original); }))
                continue;
            while (index > 0)
                TakeBack(*deleted[--index]);
            AddTaken(entry, taken); // another program can write there while this undo runs
            ShowNotRestored(taken.Count > 0
                                ? taken.Shown
                                : LogNotBack(entry, entry.Original,
                                             "because its copy could not be moved there. Make sure that you can write "
                                             "to its folder, that the disk has free space and that no other program "
                                             "has the copy open"));
            return ReplayResult::Refused;
        }

        for (Entry* entry : deleted)
        {
            MarkBack(*entry);
            if (const std::optional<FileSystem::StoppedRemoval> stopped = FileSystem::RemoveTree(entry->Staged))
                Logger::Log::Warning("DeleteAssetPathsCommand: restored '{}' but failed to clear staging '{}': {}",
                                     PathToUtf8(entry->Original), PathToUtf8(stopped->At), stopped->Reason.message());
        }
        SettleStaging();
        NotInTrashNotice::Remove(*this);
        return ReplayResult::Written;
    }

    // Logs each path that `entry` needs free and that is not, and adds it to `taken`.
    void AddTaken(const Entry& entry, PathNotice& taken) const
    {
        for (const std::filesystem::path& path : entry.Gone)
        {
            std::error_code ec;
            const std::filesystem::file_status status = StatusOf(path, ec);
            if (status.type() == std::filesystem::file_type::not_found)
                continue;
            // Outside the editor: a rename or a move in the editor is a step of its own, and the next undo takes only
            // that back.
            const std::string reasonAndFix =
                std::filesystem::exists(status)
                    ? "because something else is at its path now. Use the file manager of your system to move that to "
                      "another folder"
                    : std::format("because the system does not say if its path is free ({}). Make sure that you can "
                                  "open its folder",
                                  FileSystem::SystemReason(ec));
            taken.Add(LogNotBack(entry, path, reasonAndFix));
        }
    }

    // Logs that `entry` stays, and where its copy is when that is needed. Gives the text for the notice.
    std::string LogNotDeleted(const Entry& entry, std::string_view reasonAndFix) const
    {
        const std::string copy = entry.Copy == StagedCopy::Needed
                                     ? std::format(" The full copy is '{}'.", PathToNativeUtf8(entry.Staged))
                                     : std::string();
        Logger::Log::Error("{}: '{}' was not deleted, {}{}", m_Name, PathToNativeUtf8(entry.Original), reasonAndFix,
                           copy);
        return std::format("\"{}\" was not deleted, {}", PathToUtf8(entry.Original.filename()), reasonAndFix);
    }

    // Logs that `path`, the path of `entry` or a file in it, stays deleted, and where the copy is. Gives the text for
    // the notice.
    std::string LogNotBack(const Entry& entry, const std::filesystem::path& path, std::string_view reasonAndFix) const
    {
        Logger::Log::Error("{}: the {} cannot put '{}' back, {}, then {} again. The full copy is '{}'.", m_Name,
                           RestoreReplay(), PathToNativeUtf8(path), reasonAndFix, RestoreReplay(),
                           PathToNativeUtf8(entry.Staged));
        return std::format("The {} cannot put \"{}\" back, {}, then {} again.", RestoreReplay(),
                           PathToUtf8(path.filename()), reasonAndFix, RestoreReplay());
    }

    void ShowNotRestored(std::string text) const
    {
        ShowSceneViewNoticeOrDialog(m_IsUndoOfCreate ? "Create not redone" : "Delete not undone", std::move(text));
    }

    std::vector<Entry> m_Entries;
    AssetManager* m_Assets = nullptr;
    std::filesystem::path m_StagingRoot;
    std::filesystem::path m_SweepMark;
    std::function<void(ReplayResult)> m_OnReplayed;
    UndoRedoService* m_History = nullptr;
    bool m_IsUndoOfCreate = false;
    bool m_IsDeleting = false; // stays true after a delete that an exception ended
    std::string m_Name;
    std::string m_SkipReason; // of the last replay
};

} // namespace GameEngine::Editor
