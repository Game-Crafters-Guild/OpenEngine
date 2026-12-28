#include "UndoRedo/History/HistoryFileStep.h"

#include "AssetCore/Asset.h"
#include "Assets/AssetPathKey.h"
#include "Assets/FollowedAssetPath.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "UndoRedo/History/HistoryReplayScope.h"

#include <cstddef>
#include <filesystem>
#include <format>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
// The position after the first line of `text` from `start` that begins with `mark`, or npos.
std::size_t FindLineAfterMark(std::string_view text, std::string_view mark, std::size_t start)
{
    for (std::size_t line = start; line != std::string_view::npos;)
    {
        const std::size_t end = text.find('\n', line);
        const std::size_t next = end == std::string_view::npos ? end : end + 1;
        if (text.substr(line).starts_with(mark))
            return next == std::string_view::npos ? text.size() : next;
        line = next;
    }
    return std::string_view::npos;
}

// Version control wrote both sides of a conflict into the text, and nobody chose yet.
bool HasMergeMarks(std::string_view text)
{
    const std::size_t ours = FindLineAfterMark(text, "<<<<<<< ", 0);
    return ours != std::string_view::npos && FindLineAfterMark(text, ">>>>>>> ", ours) != std::string_view::npos;
}
} // namespace

std::optional<ReplayResult> FindWhatStopsAFileReplay(const FileReplay& replay, std::optional<std::string>& outCurrent,
                                                     std::string& outSkipReason)
{
    outCurrent.reset();
    if (IsFileOutOfReach(replay.File, outSkipReason))
        return ReplayResult::PassedOver;
    const std::filesystem::path path = replay.File.Get();
    const std::string name = OnDiskFileName(path);
    if (std::string text; ReadFileTextShared(path, text))
        outCurrent = std::move(text);
    else if (ReadAssetFileContent(path) != kMissingAssetFile)
        return RefuseUnreadableFile(path);
    // A text that the step knows can be one that does not load. The replay then repairs the file.
    const bool isKnown = !outCurrent || outCurrent == replay.Expected || outCurrent == replay.Shown;
    if (!isKnown && HasMergeMarks(*outCurrent))
    {
        HistoryReplayScope::ExplainRefusal(std::format(
            "'{}' has the marks of a merge in it. Resolve the merge conflict in that file, then try again.", name));
        return ReplayResult::Refused;
    }
    if (!isKnown && replay.Loaded && (replay.Loaded->HasFailed() || replay.Loaded->KeptAfterRefusal()))
    {
        HistoryReplayScope::ExplainRefusal(
            std::format("'{}' changed since this step and does not load now. Repair the file, then try again.", name));
        return ReplayResult::Refused;
    }
    switch (HistoryReplayScope::Ask({.Step = replay.Step,
                                     .File = path,
                                     .Current = outCurrent,
                                     .Expected = replay.Expected,
                                     .Shown = replay.Shown}))
    {
    case TextReplayAnswer::Write:
        return std::nullopt;
    case TextReplayAnswer::Nothing:
        return ReplayResult::Written;
    case TextReplayAnswer::Refuse:
        break;
    }
    return ReplayResult::Refused;
}

bool IsFileOutOfReach(const FollowedAssetPath& file, std::string& outSkipReason)
{
    const std::filesystem::path path = file.Get();
    const std::string name = OnDiskFileName(path);
    if (file.IsTakenByAnotherFile())
    {
        outSkipReason =
            std::format("in {}: the file of this step was deleted, and another file has its name now", name);
        return true;
    }
    // A folder that the system cannot look at counts as there: the write then says why.
    std::error_code ec;
    if (std::filesystem::exists(FileSystem::ExtendedLengthPath(path.parent_path()), ec) || ec)
        return false;
    outSkipReason = std::format("in {}: the folder of the file is gone", name);
    return true;
}

ReplayResult RefuseUnreadableFile(const std::filesystem::path& file)
{
    HistoryReplayScope::ExplainRefusal(std::format(
        "'{}' cannot be read now. Close the program that has it open, then try again.", OnDiskFileName(file)));
    return ReplayResult::Refused;
}

bool TellStepSave(FollowedAssetPath file, const SaveResult& saved)
{
    if (saved == SaveAnswer::Saved)
    {
        file.MarkFileRestored();
        return true;
    }
    std::string report = DescribeFailedSave(file.Get(), saved, "try again");
    Logger::Log::Error("Undo History: {}", report);
    HistoryReplayScope::ExplainRefusal(std::move(report));
    return false;
}
} // namespace GameEngine::Editor
