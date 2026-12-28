#pragma once

#include "AssetCore/AssetSave.h"
#include "UndoRedo/IEditorCommand.h"

#include <optional>
#include <string>
#include <string_view>

namespace GameEngine
{
class Asset;
}

namespace GameEngine::Editor
{
class FollowedAssetPath;

/// The replay of a step that puts a whole text into a file.
struct FileReplay
{
    const FollowedAssetPath& File;
    const void* Step = nullptr; // names the step, and the file of a step over more than one (TextReplay::Step)
    std::optional<std::string_view> Expected; // the text that the step left in the file, or found there; none for no file
    std::string_view Shown;                   // the text that the replay puts there
    const Asset* Loaded = nullptr;            // the asset that is loaded from the file; null for none
};

/// Asked before the write of `replay`, for each file of a step before the first write. Main thread only.
/// Empty when it may write: `outCurrent` is then the text that the write replaces, or none for a file that is gone.
/// After the write, the step calls FollowedAssetPath::MarkFileRestored, or TellStepSave, which does it.
/// Else the result of the step: a PassedOver has `outSkipReason`, and a Refused told HistoryReplayScope why.
/// Written means that nothing is to write. The editor may not have read the file yet, so the step loads the asset.
std::optional<ReplayResult> FindWhatStopsAFileReplay(const FileReplay& replay, std::optional<std::string>& outCurrent,
                                                     std::string& outSkipReason);

/// True when no replay can write the file of its step again: another file has the name now, or the folder is gone.
/// `outSkipReason` then says which. FindWhatStopsAFileReplay asks this first.
bool IsFileOutOfReach(const FollowedAssetPath& file, std::string& outSkipReason);

/// Refuses the replay of a step whose `file` gives no content now, for example because another program saves it. The
/// user hears the cause and the fix.
ReplayResult RefuseUnreadableFile(const std::filesystem::path& file);

/// For a step whose save of `file` gave `saved`. A saved file is the file of the step again, also when it was deleted.
/// False when nothing was saved: the log says why, and in a replay the user hears it too, as the reason of the refusal
/// (HistoryReplayScope::ExplainRefusal).
[[nodiscard]] bool TellStepSave(FollowedAssetPath file, const SaveResult& saved);
} // namespace GameEngine::Editor
