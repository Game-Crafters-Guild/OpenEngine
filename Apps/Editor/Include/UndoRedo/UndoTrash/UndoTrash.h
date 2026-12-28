#pragma once

#include <filesystem>
#include <system_error>

/// The copies on the disk that undo steps keep, in `.Editor/UndoTrash/<session>/<step>` of the project. A session is
/// one time that an editor has the project open. A step removes its folder when it leaves the history. The folders
/// that stay when the editor ends in another way go when the project opens again (UndoTrashSweep), but only those
/// that their step left for that. A session holds a lock from its first copy to its end, so a sweep does not touch
/// the folders of a session that lives. Main thread only.
namespace GameEngine::Editor::UndoTrash
{

/// The end of the name of a session's lock, after the name of its folder: a file beside the folder, and a Web Lock in
/// the browser, which makes no file.
inline constexpr const char* kLockExtension = ".lock";
/// The empty file in the folder of a step that says that a sweep can remove the folder.
inline constexpr const char* kLeftForSweepFile = "left-for-sweep";
/// The empty file in the folder of a step that keeps the folder also beside kLeftForSweepFile, when the system does not
/// remove that one.
inline constexpr const char* kNeededFile = "needed";

/// The folder that has one folder for each session with copies.
std::filesystem::path FolderIn(const std::filesystem::path& projectRoot);

/// Starts a session, and frees the lock of the one before it. Call when a project opens, after the history let go of
/// each step.
void StartSession(const std::filesystem::path& projectRoot);

/// The path of a new folder for the copies of one step of this session, in the project of `assetsRoot`, or in the
/// system's temporary folder when that is empty.
std::filesystem::path NewStepFolder(const std::filesystem::path& assetsRoot);

/// Makes the folder of a step that writes copies now, and takes LeaveForSweep back.
std::error_code MakeStepFolder(const std::filesystem::path& stepFolder);

/// The path of kLeftForSweepFile in the folder of a step, for KeepFromSweep.
std::filesystem::path SweepMarkOf(const std::filesystem::path& stepFolder);

/// Lets a sweep remove the folder after this session, because the copies are for the undo of this session only. No
/// effect without the lock of the session: a sweep could not see that the session lives.
void LeaveForSweep(const std::filesystem::path& stepFolder);

/// Takes LeaveForSweep back, before a step moves a copy, which can be the only one then. After an error, the caller
/// must leave the copies where they are. `sweepMark` is SweepMarkOf the folder, made before: the call needs memory only
/// when the system does not remove that file, for kNeededFile beside it.
std::error_code KeepFromSweep(const std::filesystem::path& sweepMark) noexcept;

/// The rule of the sweep: the folder of a step goes only when it has kLeftForSweepFile and not kNeededFile.
/// UndoTrashSweep_Web.cpp has the same rule for the storage of the browser.
bool IsLeftForSweep(const std::filesystem::path& stepFolder);

} // namespace GameEngine::Editor::UndoTrash
