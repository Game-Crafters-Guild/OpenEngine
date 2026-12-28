#include "UndoRedo/History/HistoryAssetFile.h"

#include "AssetCore/Asset.h"
#include "AssetCore/AssetFileContent.h"
#include "AssetCore/AssetSave.h"
#include "Assets/FollowedAsset.h"
#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "FileSystem/SharedFileRead.h"
#include "UndoRedo/History/HistoryFileStep.h"
#include "VCSIntegration/IVCSIntegration.h"

#include <filesystem>
#include <optional>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
using Snapshot = HistorySnapshotTarget::Snapshot;

struct AssetFile
{
    FollowedAsset Source; // the functions of Step take an asset of its type only
    AssetFileStep Step;
};

std::string_view TextOf(const Snapshot& snapshot)
{
    return {reinterpret_cast<const char*>(snapshot.data()), snapshot.size()};
}

bool Capture(const AssetFile& file, Snapshot& outSnapshot)
{
    String text;
    if (!ReadFileTextShared(file.Source.File().Get(), text))
        return false;
    outSnapshot.assign(text.begin(), text.end());
    return true;
}

// Gives the file the text `entered`, unless that takes a change from outside away. Written when the file has that text
// already.
std::optional<ReplayResult> WriteFile(const AssetFile& file, const FileReplay& replay, Snapshot& left,
                                      std::string& skipReason)
{
    std::optional<std::string> current;
    if (const std::optional<ReplayResult> stop = FindWhatStopsAFileReplay(replay, current, skipReason))
        return stop;
    const std::filesystem::path path = file.Source.File().Get();
    std::optional<AssetFileContent> opened = current ? AssetFileContentOf(*current) : kMissingAssetFile;
    if (!TellStepSave(file.Source.File(), SaveOver(path, opened, replay.Shown)))
        return ReplayResult::Refused;
    if (current)
        left.assign(current->begin(), current->end());
    if (auto* vcs = EditorVcsProviderRegistry::Get().ActiveIntegration())
        vcs->RefreshStatus();
    return std::nullopt;
}

ReplayResult Replace(const AssetFile& file, const void* step, Snapshot& left, const Snapshot& entered,
                     std::string& skipReason)
{
    const SharedPtr<Asset> asset = file.Source.Loaded();
    const FileReplay replay{.File = file.Source.File(),
                            .Step = step,
                            .Expected = TextOf(left),
                            .Shown = TextOf(entered),
                            .Loaded = asset.get()};
    if (step)
        if (const std::optional<ReplayResult> stop = WriteFile(file, replay, left, skipReason);
            stop && *stop != ReplayResult::Written)
            return *stop;
    // The asset takes what the file holds. After the cancel of an edit, that is a text from before the edit or of
    // another program, and a file that needed no write can have a text that the asset did not read yet. A text that
    // does not load is no fault of the step: the loader tells why.
    if (asset && file.Step.Reload)
        file.Step.Reload(*asset);
    else if (asset)
        (void)asset->Reload();
    return ReplayResult::Written;
}

void Notify(const AssetFile& file, EditChangeKind kind)
{
    if (kind != EditChangeKind::UndoRedo || !file.Step.ShowReplay)
        return;
    if (const SharedPtr<Asset> asset = file.Source.Loaded())
        file.Step.ShowReplay(*asset);
}

std::string Describe(const AssetFile& file, const Snapshot& before, const Snapshot& after)
{
    const SharedPtr<Asset> asset = file.Step.Describe ? file.Source.Loaded() : nullptr;
    return asset ? file.Step.Describe(*asset, before, after) : std::string{};
}

std::string Title(const AssetFile& file, const Snapshot& before, const Snapshot& after)
{
    const SharedPtr<Asset> asset = file.Step.Title ? file.Source.Loaded() : nullptr;
    return asset ? file.Step.Title(*asset, file.Step.RowTitle, before, after) : std::string{};
}
} // namespace

HistorySnapshotTarget MakeAssetFileTarget(Asset& asset, AssetManager* assets, AssetFileStep step)
{
    AssetFile file{.Source = FollowedAsset(asset, assets), .Step = std::move(step)};
    return HistorySnapshotTarget(std::move(file), &Capture, &Replace, &Notify, &Describe, nullptr, &Title);
}
} // namespace GameEngine::Editor
