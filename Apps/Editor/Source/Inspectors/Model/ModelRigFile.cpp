#include "Inspectors/Model/ModelRigFile.h"

#include "Animation/Humanoid/HumanoidRig.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAssetSettings.h"
#include "Logger/Logger.h"
#include "Scene/SceneValue.h"
#include "Types/PathUtils.h"
#include "UndoRedo/SetAssetMetaValueCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include <memory>
#include <span>
#include <string>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

// The file that the key names, or empty when the project does not hold it.
std::filesystem::path EditedRigFile(AssetManager& assets, const ModelAssetSettings& settings)
{
    AssetMetadata record;
    if (settings.EditedHumanoidRig.IsNull() ||
        !assets.GetRegistry().TryGetAssetMetadata(settings.EditedHumanoidRig, record))
        return {};
    std::filesystem::path file = assets.ResolveAssetPath(record.Path);
    std::error_code ec;
    return std::filesystem::is_regular_file(file, ec) ? file : std::filesystem::path{};
}

// Removes a rig file that Edit rig wrote and then took back. Returns the end of the error line. The file is told
// as gone only when its status read succeeds; otherwise the user is told to delete it.
std::string RemoveTakenBackRigFile(const std::filesystem::path& file)
{
    std::error_code ec;
    std::filesystem::remove(file, ec);
    if (!std::filesystem::exists(file, ec) && !ec)
        return "No rig file was left.";
    return "The rig file stays at '" + PathToUtf8(file) + "': delete it.";
}

// Writes or clears the key, then calls `written`. An empty value clears it: a command's undo gives an empty
// value for a key that was not set. False when the key cannot be written.
bool WriteHumanoidRigKey(AssetManager& assets, const ModelRigFile::KeyWritten& written,
                         const std::filesystem::path& modelPath, const std::string& value)
{
    AssetRegistry& registry = assets.GetRegistry();
    const bool keyWritten = value.empty()
                                ? registry.RemoveMetaValue(modelPath, ModelAssetSettings::kHumanoidRigKey)
                                : registry.SetMetaValue(modelPath, ModelAssetSettings::kHumanoidRigKey, value);
    if (!keyWritten)
        Logger::Log::Error("Model '{}': its settings cannot be written, so its rig stays as it was.",
                           PathToUtf8(modelPath));
    if (written)
        written(modelPath);
    return keyWritten;
}

// The undo step of a key write. Its undo and redo write through WriteHumanoidRigKey.
std::unique_ptr<SetAssetMetaValueCommand> MakeHumanoidRigKeyCommand(AssetManager& assets,
                                                                    const std::filesystem::path& modelPath,
                                                                    std::string value, ModelRigFile::KeyWritten written)
{
    return std::make_unique<SetAssetMetaValueCommand>(
        modelPath, ModelAssetSettings::kHumanoidRigKey, std::move(value),
        [&assets, written = std::move(written)](const std::filesystem::path& path, const std::string& v)
        { WriteHumanoidRigKey(assets, written, path, v); },
        nullptr);
}

// The key write as one step of `undo`, or at once when `undo` is null.
void CommitHumanoidRigKey(UndoRedoService* undo, AssetManager& assets, const std::filesystem::path& modelPath,
                          std::string value, ModelRigFile::KeyWritten written)
{
    if (!undo)
    {
        WriteHumanoidRigKey(assets, written, modelPath, value);
        return;
    }
    undo->Execute(MakeHumanoidRigKeyCommand(assets, modelPath, std::move(value), std::move(written)));
}

} // namespace

ModelRigFile::State ModelRigFile::Describe(AssetManager& assets, const std::filesystem::path& modelPath)
{
    const ModelAssetSettings settings = ModelAssetSettings::Load(assets.GetRegistry(), modelPath);
    if (settings.EditedHumanoidRig.IsNull())
        return State::Automatic;
    return EditedRigFile(assets, settings).empty() ? State::EditedFileMissing : State::Edited;
}

std::filesystem::path ModelRigFile::StartEditing(UndoRedoService* undo, AssetManager& assets,
                                                 const std::filesystem::path& modelPath,
                                                 const Animation::HumanoidRig* currentRig,
                                                 const std::filesystem::path& newFile, KeyWritten written)
{
    const ModelAssetSettings settings = ModelAssetSettings::Load(assets.GetRegistry(), modelPath);
    if (!settings.EditedHumanoidRig.IsNull())
    {
        std::filesystem::path file = EditedRigFile(assets, settings);
        if (file.empty())
            Logger::Log::Error("Model '{}': its rig file '{}' is missing. Restore the file, or click Use automatic "
                               "rig on the Rig tab.",
                               PathToUtf8(modelPath), settings.EditedHumanoidRigPath);
        return file;
    }
    if (!currentRig)
    {
        Logger::Log::Error("Model '{}' has no humanoid rig to edit. Set Kind to Auto or Humanoid on the Rig tab.",
                           PathToUtf8(modelPath));
        return {};
    }

    const std::filesystem::path& file = newFile;
    std::error_code ec;
    Vector<uint8> data;
    Animation::HumanoidRig copy(GUID::Generate(), file);
    if (file.empty() || std::filesystem::exists(file, ec) || !currentRig->SaveToData(data) ||
        !copy.LoadFromData(std::span<const uint8>(data.data(), data.size())))
    {
        Logger::Log::Error("Model '{}': its rig cannot be copied to a file in '{}'.", PathToUtf8(modelPath),
                           PathToUtf8(modelPath.parent_path()));
        return {};
    }
    copy.SetAutoGenerated(false);
    const GUID fileGuid = copy.SaveToPath(file) ? assets.ResolveAssetGuid(file) : GUID::Null();
    if (fileGuid.IsNull())
    {
        // No record holds the file: the write or the registration failed.
        Logger::Log::Error("Model '{}': the rig file '{}' cannot be written or registered: the folder is "
                           "read-only, the path is too long, another program holds the file, or the folder is part "
                           "of a package. {}",
                           PathToUtf8(modelPath), PathToUtf8(file), RemoveTakenBackRigFile(file));
        return {};
    }
    // The key is written before the undo step is recorded. When it cannot be written, the rig file's record and
    // the file are removed and no step is recorded. The key had no value, so the undo clears it.
    std::string key = Scene::FormatAssetRef(PathToUtf8(file.filename()), fileGuid.ToString());
    if (!assets.GetRegistry().SetMetaValue(modelPath, ModelAssetSettings::kHumanoidRigKey, key))
    {
        assets.UnregisterAssetPath(file);
        Logger::Log::Error("Model '{}': its settings cannot be written. {}", PathToUtf8(modelPath),
                           RemoveTakenBackRigFile(file));
        return {};
    }
    if (written)
        written(modelPath);
    if (undo)
        undo->CommitAlreadyApplied(MakeHumanoidRigKeyCommand(assets, modelPath, std::move(key), std::move(written)));
    return file;
}

void ModelRigFile::UseAutomaticRig(UndoRedoService* undo, AssetManager& assets,
                                   const std::filesystem::path& modelPath, KeyWritten written)
{
    CommitHumanoidRigKey(undo, assets, modelPath, std::string(), std::move(written));
}

} // namespace GameEngine::Editor
