#include "Assets/SourceAssetSaveFailure.h"

#include "AssetCore/Asset.h"
#include "AssetCore/AssetSave.h"
#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "Logger/Logger.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <format>
#include <string>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
// A file whose last save failed, and the reason in the notice that the user saw. A run of failures of one file ends
// when a save of it succeeds.
struct FailedRun
{
    std::filesystem::path File;
    std::string Reason;
};

std::vector<FailedRun>& FailedRuns()
{
    static std::vector<FailedRun> s_Runs;
    return s_Runs;
}

std::string DescribeSave(std::string_view kind, const std::filesystem::path& file, const SaveResult& result,
                         SourceAssetSave save)
{
    const bool isEdit = save == SourceAssetSave::Edit || save == SourceAssetSave::WindowApply;
    return std::format("{}: {}", kind, DescribeFailedSave(file, result, isEdit ? "make the edit again" : "save again"));
}

// One error line for each call. The notice shows too, but only for a new reason in a run of failed edits.
void TellNotSaved(std::string_view kind, const std::filesystem::path& file, const std::string& message,
                  SourceAssetSave save, std::string_view reason)
{
    Logger::Log::Error("{}", message);
    std::vector<FailedRun>& runs = FailedRuns();
    auto run = std::ranges::find(runs, file, &FailedRun::File);
    if (save == SourceAssetSave::Edit && run != runs.end() && run->Reason == reason)
        return;
    if (run == runs.end())
        run = runs.insert(run, {.File = file});
    run->Reason = reason;
    ShowSceneViewNoticeOrDialog(std::format("{} not saved", kind), message);
}
} // namespace

std::string DescribeSourceAssetNotSaved(std::string_view kind, const std::filesystem::path& file, SourceAssetSave save,
                                        std::string_view reason)
{
    if (save == SourceAssetSave::NewFile)
        return std::format("{}: cannot write the new file '{}': {}. The work is only in the editor. Make the folder "
                           "writable and free space on its drive, then save again.",
                           kind, PathToUtf8(file), reason);
    if (save == SourceAssetSave::NameTaken)
        return std::format("{}: '{}' was not saved, because its file was deleted and another file has the name now. The "
                           "work is only in the editor. Rename that file, then save again.",
                           kind, PathToUtf8(file));
    if (save == SourceAssetSave::Unreadable)
        return std::format("{}: '{}' was not saved, because the file cannot be read now and the save could replace a "
                           "change in it. The work is only in the editor. Close the program that has the file open, "
                           "then save again.",
                           kind, PathToUtf8(file));
    return DescribeSave(kind, file, {SaveAnswer::WriteFailed, std::string(reason)}, save);
}

std::string DescribeEditsBesideChangedFile(std::string_view kind, const std::filesystem::path& file,
                                           const std::filesystem::path& newFile, bool isWritten,
                                           std::string_view reason)
{
    const std::string change = std::format("{}: '{}' changed on disk.", kind, PathToUtf8(file));
    return isWritten ? std::format("{} Your edits are in the new file '{}'.", change, PathToUtf8(newFile))
                     : change + " " + DescribeSourceAssetNotSaved(kind, newFile, SourceAssetSave::NewFile, reason);
}

void ReportSourceAssetNotSaved(std::string_view kind, const std::filesystem::path& file, SourceAssetSave save,
                               std::string_view reason)
{
    TellNotSaved(kind, file, DescribeSourceAssetNotSaved(kind, file, save, reason), save, reason);
}

bool TellSourceAssetSave(std::string_view kind, const std::filesystem::path& file, const SaveResult& result,
                         SourceAssetSave save)
{
    if (result == SaveAnswer::Saved)
    {
        NoteSourceAssetSaved(file);
        return true;
    }
    const std::string message = DescribeSave(kind, file, result, save);
    // The inspector shows a file that changed as soon as it is loaded, and says so when it does not load.
    const bool isInTheInspector = result == SaveAnswer::FileChanged || result == SaveAnswer::NotLoaded;
    if (isInTheInspector && save == SourceAssetSave::Edit)
        Logger::Log::Error("{}", message);
    else
        TellNotSaved(kind, file, message, save, result.Reason);
    return false;
}

bool MayEditSourceAsset(std::string_view kind, const Asset& asset)
{
    const SaveResult checked = CheckAssetSave(asset);
    return checked == SaveAnswer::Saved || TellSourceAssetSave(kind, asset.GetPath(), checked, SourceAssetSave::Edit);
}

void NoteSourceAssetSaved(const std::filesystem::path& file)
{
    std::erase_if(FailedRuns(), [&file](const FailedRun& run) { return run.File == file; });
}

Asset* FindAssetToEdit(Asset& asset)
{
    const AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    const SharedPtr<Asset> held = assets ? assets->GetAsset(asset.GetGUID()) : nullptr;
    Asset& current = held ? *held : asset;
    if (current.IsLoaded())
        return &current;
    Logger::Log::Warning("The edit of '{}' is not saved, because the file is not loaded. If the file is broken or "
                         "gone, restore it. Then select it in the Assets panel and make the edit again.",
                         PathToUtf8(asset.GetPath()));
    return nullptr;
}

} // namespace GameEngine::Editor
