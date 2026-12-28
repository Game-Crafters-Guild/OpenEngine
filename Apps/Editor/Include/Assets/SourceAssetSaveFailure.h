#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace GameEngine
{
class Asset;
struct SaveResult;
}

namespace GameEngine::Editor
{

/// What the inspector of an asset says when its file did not load, so that ReplaceAssetFile refuses each edit.
inline constexpr const char* kFileDoesNotLoadNotice =
    "The file does not load, so edits here are not saved. Repair the file, and the inspector shows it again.";

/// What made the save that failed: an edit in the inspector, which shows the file, the Apply of a window that closes
/// with it, such as the color window, the user's Save command, a save of work that has no file or that its own file
/// cannot take, a save of work whose deleted file has its name taken by another file, or a save over a file that does
/// not read now, so that nobody knows if it changed.
enum class SourceAssetSave
{
    Edit,
    WindowApply,
    SaveCommand,
    NewFile,
    NameTaken,
    Unreadable,
};

/// Why the write of `file`, the source file of a `kind` asset ("Particle Stack"), failed: the file, `reason`, which
/// also says what the file holds now (FileSystem::ReplaceFileContents), and the fix. NameTaken and Unreadable have
/// their own reason.
std::string DescribeSourceAssetNotSaved(std::string_view kind, const std::filesystem::path& file, SourceAssetSave save,
                                        std::string_view reason);

/// For a save without a screen, when another program changed `file`, the source file of a `kind` asset: the edits went
/// into `newFile`, or the write of it failed for `reason` (FileSystem::ReplaceFileContents).
std::string DescribeEditsBesideChangedFile(std::string_view kind, const std::filesystem::path& file,
                                           const std::filesystem::path& newFile, bool isWritten,
                                           std::string_view reason);

/// Tells the user that a write failed (DescribeSourceAssetNotSaved): one error line in the log for each call, and a
/// notice (ShowSceneViewNoticeOrDialog, titled "<kind> not saved"). Each failed Save command and Apply shows it. A run
/// of failed edits of one file shows it only for a new reason; NoteSourceAssetSaved(file) ends the run. Main thread
/// only.
void ReportSourceAssetNotSaved(std::string_view kind, const std::filesystem::path& file, SourceAssetSave save,
                               std::string_view reason);

/// True for a save of `file` that worked (NoteSourceAssetSaved). Otherwise false, and the user is told as by
/// ReportSourceAssetNotSaved, with what `result` says and its fix; FileChanged and NotLoaded of an Edit give the line
/// in the log only. Main thread only.
[[nodiscard]] bool TellSourceAssetSave(std::string_view kind, const std::filesystem::path& file,
                                       const SaveResult& result, SourceAssetSave save);

/// Ask this before an edit changes `asset`, a `kind` asset, in memory. True when nothing is in the way of its save
/// (CheckAssetSave). Otherwise false, and the user is told as for a save of the edit. Main thread only.
[[nodiscard]] bool MayEditSourceAsset(std::string_view kind, const Asset& asset);

/// A save of `file` succeeded: the next failed edit shows a notice again. Main thread only.
void NoteSourceAssetSaved(const std::filesystem::path& file);

/// The object that an edit of `asset` changes and saves, for a window that can outlive an unload of the asset: the one
/// that the asset manager holds for its GUID now, else `asset` itself. Null, with a warning in the log, when that
/// object is not loaded: a save would write an empty asset over the file after an unload, and older content over a file
/// that failed to load. Main thread only.
Asset* FindAssetToEdit(Asset& asset);

} // namespace GameEngine::Editor
