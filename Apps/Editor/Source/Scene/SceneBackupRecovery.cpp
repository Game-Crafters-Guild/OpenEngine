#include "Scene/SceneBackupRecovery.h"

#include "AssetCore/PathNormalization.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "Editor/EditorPaths.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/RenameWithRetry.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Scene/SceneIO.h"
#include "Serialization/JsonRead.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <system_error>

namespace GameEngine::Editor
{
namespace
{

constexpr const char* kSceneExtension = ".scene";
constexpr const char* kStagedSuffix = ".backup";
constexpr const char* kBackupsFolder = "Backups";
constexpr const char* kPathKeyedFolder = "Paths";
constexpr const char* kBackupSceneName = "Scene.backup.scene";
constexpr const char* kManifestName = "Manifest.json";
constexpr const char* kOrphanExtension = ".orphan";

void RemoveQuiet(const std::filesystem::path& path)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

// Writes a copy of `from` as `to` through a temporary sibling, so a failed write leaves no partial file at `to`.
bool PublishCopy(const std::filesystem::path& from, const std::filesystem::path& to)
{
    const std::filesystem::path copy = FileSystem::MakeTemporarySiblingPath(to);
    if (FileSystem::CopyFileContents(from, copy) && FileSystem::PublishFile(copy, to))
        return true;
    RemoveQuiet(copy);
    return false;
}

// The first free name in the folder of `scenePath`: "<stem> (Recovered).scene", then "<stem> (Recovered 2).scene".
std::filesystem::path FreeRecoveredScenePath(const std::filesystem::path& scenePath)
{
    const std::string stem = PathToUtf8(scenePath.stem());
    for (int number = 1;; ++number)
    {
        const std::string suffix = number == 1 ? std::string{} : " " + std::to_string(number);
        const std::filesystem::path candidate =
            scenePath.parent_path() / PathFromUtf8(stem + " (Recovered" + suffix + ")" + kSceneExtension);
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::symlink_status(candidate, ec)))
            return candidate;
    }
}

std::filesystem::path BackupsRoot()
{
    return GetCurrentEditorProjectPaths().projectEditorRoot / kBackupsFolder;
}

// The path that recovery keys a file by: its path under the asset root, else its path with every link resolved,
// so a file outside the asset root has one key however it is reached.
std::filesystem::path BackupKeyPath(const std::filesystem::path& path)
{
    std::string underAssetRoot;
    if (AssetPaths::TryMakeCanonicalRelativePath(EngineCore::GetInstance().GetResolvedAssetRoot(), path,
                                                 underAssetRoot))
        return path;
    return FileSystem::PathAsOnDisk(path);
}

AssetRegistry& Registry()
{
    return EngineCore::GetInstance().GetAssetManager().GetRegistry();
}

// The text a manifest keeps for `path`: UTF-8 with '/', relative to the asset root when the path is under it.
std::string RecordedPathText(const std::filesystem::path& spelledPath)
{
    const std::filesystem::path path = BackupKeyPath(spelledPath);
    std::string underAssetRoot;
    if (AssetPaths::TryMakeCanonicalRelativePath(EngineCore::GetInstance().GetResolvedAssetRoot(), path,
                                                 underAssetRoot))
        return underAssetRoot;
    return PathToUtf8(path);
}

// The folder of a scene that has no GUID: in the Paths folder, named by a hash of its recorded path in lower case.
// Outside the asset root the recorded path keeps its root name. The folder name has a fixed length.
std::filesystem::path BackupFolderPathFor(const std::filesystem::path& spelledPath)
{
    const std::uint64_t key = Hashing::Fnv1a64(ToLowerAscii(RecordedPathText(spelledPath)));
    return BackupsRoot() / kPathKeyedFolder / std::format("{:016x}", key);
}

// Empty for a relative path that leaves the asset root, and for a path with a root that is not absolute on this
// platform ("/x" on Windows), so recovery reads and writes nothing there.
std::filesystem::path PathFromRecordedText(const std::string& text)
{
    const std::filesystem::path path = PathFromUtf8(text).lexically_normal();
    if (path.is_absolute())
        return path;
    if (path.empty() || path.has_root_path() || *path.begin() == "..")
        return {};
    return EngineCore::GetInstance().GetResolvedAssetRoot() / path;
}

GUID SceneGuidFor(const std::filesystem::path& scenePath)
{
    return Registry().GetAssetGUID(BackupKeyPath(scenePath));
}

// A read of the manifest of a folder.
struct ManifestRead
{
    // An empty object when the folder has no manifest. Empty when the manifest does not read: it does not open or
    // read now, it does not parse, it is not a JSON object, or its owner document is not text.
    std::optional<nlohmann::json> Manifest;
    // The manifest is there but did not open or read, for example while another program holds it. A later read can
    // succeed, so what it holds is not known.
    bool NotReadNow = false;
};

ManifestRead ReadManifest(const std::filesystem::path& folder)
{
    const std::filesystem::path file = folder / kManifestName;
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::symlink_status(file, ec)))
        return {nlohmann::json::object()};
    String text;
    if (!ReadFileTextShared(file, text))
    {
        Logger::Log::Warning("Scene backup: the manifest {} did not open or read now", PathToUtf8(file));
        return {std::nullopt, true};
    }
    nlohmann::json manifest;
    std::string parseError;
    if (!Serialization::ParseJson(text, manifest, parseError) || !manifest.is_object()
        || (manifest.contains("document") && !manifest["document"].is_string()))
    {
        Logger::Log::Warning("Scene backup: the manifest {} does not read ({})", PathToUtf8(file), parseError);
        return {};
    }
    return {std::move(manifest)};
}

// The document that writes the folder; empty when no document is recorded.
std::string ManifestOwner(const nlohmann::json& manifest)
{
    const auto owner = manifest.find("document");
    return owner != manifest.end() && owner->is_string() ? owner->get<std::string>() : std::string{};
}

// A folder that ClaimSceneBackupFolder moved aside. Its name is not a GUID and not a scene's folder.
bool IsMovedAsideFolder(const std::filesystem::path& folder)
{
    return folder.parent_path() == BackupsRoot() && folder.extension() == kOrphanExtension;
}

// The text of `key` in `object`; empty when the field is missing or holds another type.
std::string TextField(const nlohmann::json& object, const char* key)
{
    const auto value = object.find(key);
    return value != object.end() && value->is_string() ? value->get<std::string>() : std::string{};
}

std::string ManifestText(const nlohmann::json& manifest, const char* section, const char* key)
{
    const auto entry = manifest.find(section);
    return entry != manifest.end() && entry->is_object() ? TextField(*entry, key) : std::string{};
}

// The scene that a backup folder keeps: its identity (SceneBackupIdentityFor), GUID and recorded path.
struct SceneRecord
{
    std::string Id;
    GUID Guid;
    std::string Path;
};

// The scene record of the manifest in `folder`. When the manifest does not read, the record of the backup scene:
// its identity is the scene's GUID, whose registry path is the recorded path, or else the recorded path itself.
SceneRecord SceneRecordOf(const std::filesystem::path& folder)
{
    if (const std::optional<nlohmann::json> manifest = ReadManifest(folder).Manifest)
        return {ManifestText(*manifest, "scene", "id"), GUID(ManifestText(*manifest, "scene", "guid")),
                ManifestText(*manifest, "scene", "path")};
    SceneRecord record;
    record.Id = Scene::ReadSceneBackupOf(folder / kBackupSceneName);
    record.Guid = GUID(record.Id);
    AssetMetadata meta{};
    if (record.Guid.IsNull())
        record.Path = record.Id;
    else if (Registry().TryGetAssetMetadata(record.Guid, meta) && !meta.Path.empty())
    {
        // The registry folds the letter case of a path on a case-insensitive file system.
        record.Path = RecordedPathText(FileSystem::PathAsOnDisk(meta.Path));
    }
    return record;
}

// Writes the scene's entry and keeps the payload entries. A payload entry is written before its payload.
bool WriteManifest(const std::filesystem::path& scenePath, nlohmann::json manifest)
{
    const std::filesystem::path folder = SceneBackupFolderFor(scenePath);
    const GUID sceneGuid = SceneGuidFor(scenePath);
    manifest["scene"] = {{"id", SceneBackupIdentityFor(scenePath)},
                         {"guid", sceneGuid.IsNull() ? std::string{} : sceneGuid.ToString()},
                         {"path", RecordedPathText(scenePath)}};
    if (!manifest.contains("payloads") || !manifest["payloads"].is_object())
        manifest["payloads"] = nlohmann::json::object();
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (FileSystem::ReplaceFileContents(folder / kManifestName, manifest.dump(2)))
        return true;
    Logger::Log::Warning("Scene backup: the manifest in {} was not written", PathToUtf8(folder));
    return false;
}

// The file that the registry lists for `guid`; empty when it lists none.
std::filesystem::path ListedFileOf(const GUID& guid)
{
    AssetMetadata meta{};
    if (!guid.IsNull() && Registry().TryGetAssetMetadata(guid, meta))
        return meta.Path;
    return {};
}

bool IsOutsideAssetRoot(const std::filesystem::path& path)
{
    return PathFromUtf8(RecordedPathText(path)).is_absolute();
}

// The kinds of live file that a staged payload restores: a terrain zone and a planet's height layer.
bool IsPayloadFile(const std::filesystem::path& path)
{
    const std::string extension = LowerCaseExtension(path);
    return extension == ".tzone" || extension == ".gepage";
}

// The file name of a staged payload in its backup folder: "<payload GUID><live extension>.backup".
std::filesystem::path StagedPayloadName(const GUID& payloadGuid, const std::filesystem::path& livePayloadPath)
{
    std::filesystem::path name = PathFromUtf8(payloadGuid.ToString());
    name += livePayloadPath.extension();
    name += kStagedSuffix;
    return name;
}

// The staged payloads of a folder whose manifest does not read, placed by their names "<GUID><extension>.backup"
// where the registry lists a payload file of that extension for the GUID. The other staged files are unplaced.
void PlaceStagedPayloadsByName(const std::filesystem::path& folder, SceneRecoveryScan& scan)
{
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(folder, ec); !ec && it != std::filesystem::directory_iterator();
         it.increment(ec))
    {
        const std::filesystem::path& staged = it->path();
        std::error_code typeError;
        if (staged.extension() != kStagedSuffix || !it->is_regular_file(typeError))
            continue;
        const GUID payloadGuid(PathToUtf8(staged.stem().stem()));
        const std::filesystem::path live = ListedFileOf(payloadGuid);
        if (live.empty() || !IsPayloadFile(live)
            || !EqualsIgnoreCase(PathToUtf8(staged.filename()), PathToUtf8(StagedPayloadName(payloadGuid, live))))
        {
            scan.UnplacedPayloads.push_back(staged);
            continue;
        }
        scan.StagedPayloads.push_back(staged);
        scan.LivePayloads.push_back(live);
        // No manifest entry records this file, so the prompt names it.
        scan.UnmatchedLivePayloads.push_back(live);
    }
}

// The staged payloads that the manifest records and that are in `folder`.
void AddManifestPayloads(const nlohmann::json& manifest, const std::filesystem::path& folder, SceneRecoveryScan& scan)
{
    const auto payloads = manifest.find("payloads");
    if (payloads == manifest.end() || !payloads->is_object())
        return;
    std::error_code ec;
    for (const auto& [stagedName, entry] : payloads->items())
    {
        if (!entry.is_object())
            continue;
        const GUID payloadGuid(TextField(entry, "guid"));
        const std::filesystem::path listed = ListedFileOf(payloadGuid);
        const std::filesystem::path live = listed.empty() ? PathFromRecordedText(TextField(entry, "path")) : listed;
        if (payloadGuid.IsNull() || live.empty())
            continue;
        // The key is the name that the writer makes from the entry. So it names no other file of the folder
        // (its manifest, its backup scene) and no file outside it, and a discard deletes only staged payloads.
        if (!EqualsIgnoreCase(stagedName, PathToUtf8(StagedPayloadName(payloadGuid, live))))
            continue;
        const std::filesystem::path staged = folder / PathFromUtf8(stagedName);
        if (!std::filesystem::is_regular_file(staged, ec))
            continue;
        if (!IsPayloadFile(live))
        {
            Logger::Log::Warning("Scene recovery: {} is not a terrain payload file, so {} does not restore it",
                                 PathToUtf8(live), PathToUtf8(staged));
            continue;
        }
        scan.StagedPayloads.push_back(staged);
        scan.LivePayloads.push_back(live);
        // The registry can fold the letter case of a path, so the recorded path is compared without case.
        if (listed.empty() || !EqualsIgnoreCase(RecordedPathText(listed), TextField(entry, "path")))
            scan.UnmatchedLivePayloads.push_back(live);
    }
}

// What the folder holds for the scene whose identity is `sceneIdentity`. The scene file can be missing.
SceneRecoveryScan ScanBackupFolder(const std::filesystem::path& folder, const std::filesystem::path& scenePath,
                                   const std::string& sceneIdentity)
{
    SceneRecoveryScan scan;
    scan.ScenePath = scenePath;
    scan.Folder = folder;
    if (const std::filesystem::path backup = folder / kBackupSceneName;
        EqualsIgnoreCase(Scene::ReadSceneBackupOf(backup), sceneIdentity))
        scan.BackupScenePath = backup;

    std::error_code ec;
    if (!scan.BackupScenePath.empty())
    {
        const auto backupTime = std::filesystem::last_write_time(scan.BackupScenePath, ec);
        if (!ec)
        {
            std::error_code sceneError;
            const auto sceneTime = std::filesystem::last_write_time(scenePath, sceneError);
            scan.BackupSceneUsable = sceneError || backupTime > sceneTime;
        }
    }

    if (const std::optional<nlohmann::json> manifest = ReadManifest(folder).Manifest)
        AddManifestPayloads(*manifest, folder, scan);
    else
        PlaceStagedPayloadsByName(folder, scan);
    for (const std::filesystem::path& live : scan.UnmatchedLivePayloads)
    {
        if (std::filesystem::exists(std::filesystem::symlink_status(live, ec)))
            scan.NamedLivePayloads.push_back(live);
    }
    return scan;
}

// Adds `text` in quotes to the list `names`.
void AppendQuotedName(std::string& names, const std::string& text)
{
    names += names.empty() ? "\"" : ", \"";
    names += text + "\"";
}

// The sentences that name each live file outside the asset root that a restore writes, and each file in the assets
// that a restore replaces and that no manifest entry matches to the registry's record. Empty when there is none.
std::string LiveFilesNamedText(const SceneRecoveryScan& scan)
{
    std::string outside;
    for (const auto& live : scan.LivePayloads)
    {
        if (IsOutsideAssetRoot(live))
            AppendQuotedName(outside, PathToUtf8(live));
    }
    std::string replaced;
    for (const auto& live : scan.NamedLivePayloads)
    {
        if (IsOutsideAssetRoot(live))
            continue;
        // The registry can fold the letter case of a path.
        AppendQuotedName(replaced, RecordedPathText(FileSystem::PathAsOnDisk(live)));
    }
    std::string text;
    if (!outside.empty())
        text += "\nRestore also writes these files outside the project's assets: " + outside + ".";
    if (!replaced.empty())
        text += "\nRestore also replaces these files in the project's assets: " + replaced + ".";
    return text;
}

// The backup folders: Backups/<GUID>, the folders a claim moved aside beside them, and Backups/Paths/<hash>. Each
// read lists one level, so it is safe on the UI thread on every platform, and a folder that does not open hides no
// other folder.
std::vector<std::filesystem::path> ListBackupFolders()
{
    std::vector<std::filesystem::path> folders;
    for (const std::filesystem::path& root : {BackupsRoot(), BackupsRoot() / kPathKeyedFolder})
    {
        std::error_code ec;
        if (!std::filesystem::is_directory(root, ec))
            continue;
        for (std::filesystem::path& folder : FileSystem::ListDirectories(root))
            folders.push_back(std::move(folder));
    }
    return folders;
}

} // namespace

// Every name here is built on std::filesystem::path. path::string() converts through the active
// code page on Windows and throws for a character that the code page does not hold.
bool IsSceneFilePath(const std::filesystem::path& path)
{
    return path.extension() == kSceneExtension;
}

std::string SceneFileNameRefusal(const std::filesystem::path& scenePath)
{
    return "\"" + PathToUtf8(scenePath.filename()) + "\" is not a scene file name: a scene file name ends in \""
           + kSceneExtension + "\", in lower case. Rename the file, or use a name that ends in \"" + kSceneExtension
           + "\".";
}

std::string SceneBackupIdentityFor(const std::filesystem::path& scenePath)
{
    const GUID guid = SceneGuidFor(scenePath);
    return guid.IsNull() ? RecordedPathText(scenePath) : guid.ToString();
}

std::filesystem::path SceneBackupFolderFor(const std::filesystem::path& scenePath)
{
    const GUID guid = SceneGuidFor(scenePath);
    return guid.IsNull() ? BackupFolderPathFor(scenePath) : BackupsRoot() / guid.ToString();
}

std::filesystem::path SceneBackupPathFor(const std::filesystem::path& scenePath)
{
    return SceneBackupFolderFor(scenePath) / kBackupSceneName;
}

bool IsSceneBackupOf(const std::filesystem::path& file, const std::filesystem::path& scenePath)
{
    return EqualsIgnoreCase(Scene::ReadSceneBackupOf(file), SceneBackupIdentityFor(scenePath));
}

std::string SceneBackupNameTakenText(const std::filesystem::path& scenePath)
{
    return "\"" + PathToUtf8(SceneBackupPathFor(scenePath)) + "\" is not the autosave backup of \""
           + PathToUtf8(scenePath.filename()) + "\", so autosave cannot back up this scene. "
           "Move or delete that file, and autosave resumes.";
}

std::string SceneBackupWriteFailedText(const std::filesystem::path& scenePath)
{
    return "Autosave could not write the backup of \"" + PathToUtf8(scenePath.filename())
           + "\", so its unsaved changes have no backup now. Save the scene to keep them. The log holds the "
           "reason, and autosave tries again at the next interval.";
}

std::filesystem::path SceneZonesFolderFor(const std::filesystem::path& scenePath)
{
    std::filesystem::path zonesFolderName = scenePath.stem();
    zonesFolderName += "_Zones";
    return scenePath.parent_path() / zonesFolderName;
}

std::filesystem::path StagedZonePayloadPathFor(const std::filesystem::path& scenePath, const GUID& payloadGuid,
                                               const std::filesystem::path& livePayloadPath)
{
    return SceneBackupFolderFor(scenePath) / StagedPayloadName(payloadGuid, livePayloadPath);
}

bool RecordSceneInBackupManifest(const std::filesystem::path& scenePath, const std::string& documentId)
{
    // A manifest that does not read is not written over: ClaimSceneBackupFolder moves its folder aside, or keeps it
    // when the manifest did not open now.
    std::optional<nlohmann::json> manifest = ReadManifest(SceneBackupFolderFor(scenePath)).Manifest;
    if (!manifest)
        return false;
    (*manifest)["document"] = documentId;
    return WriteManifest(scenePath, std::move(*manifest));
}

bool ClaimSceneBackupFolder(const std::filesystem::path& scenePath, const std::string& documentId,
                            bool openedFromDisk)
{
    const std::filesystem::path folder = SceneBackupFolderFor(scenePath);
    const ManifestRead read = ReadManifest(folder);
    // A manifest that did not open now can be this document's: the folder stays, and the next claim reads again.
    if (read.NotReadNow)
        return false;
    // A manifest that does not read can be another document's, also of a scene that this document opened.
    if (read.Manifest)
    {
        const std::string owner = ManifestOwner(*read.Manifest);
        if (owner.empty() || owner == documentId || openedFromDisk)
            return true;
    }
    // A new scene at a deleted scene's path gets that scene's GUID, so its folder too.
    std::filesystem::path aside = BackupsRoot() / GUID::Generate().ToString();
    aside += kOrphanExtension;
    std::error_code ec;
    if (FileSystem::RenameWithRetry(folder, aside, {}, ec))
        return true;
    Logger::Log::Warning("Scene backup: the backup of another scene in {} was not moved to {} ({}), so autosave "
                         "does not write there",
                         PathToUtf8(folder), PathToUtf8(aside), ec.message());
    return false;
}

bool RecordStagedZonePayloads(const std::filesystem::path& scenePath, std::span<const StagedZonePayload> payloads)
{
    for (const StagedZonePayload& payload : payloads)
    {
        if (!payload.Guid.IsNull())
            continue;
        Logger::Log::Warning("Scene backup: the payload {} has no GUID, so it is not backed up",
                             PathToUtf8(payload.LivePath));
        return false;
    }
    std::optional<nlohmann::json> manifest = ReadManifest(SceneBackupFolderFor(scenePath)).Manifest;
    if (!manifest)
        return false;
    if (!manifest->contains("payloads") || !(*manifest)["payloads"].is_object())
        (*manifest)["payloads"] = nlohmann::json::object();
    for (const StagedZonePayload& payload : payloads)
        (*manifest)["payloads"][PathToUtf8(StagedPayloadName(payload.Guid, payload.LivePath))] = {
            {"guid", payload.Guid.ToString()},
            {"path", RecordedPathText(payload.LivePath)}};
    return WriteManifest(scenePath, std::move(*manifest));
}

SceneRecoveryScan ScanForSceneRecovery(const std::filesystem::path& scenePath)
{
    SceneRecoveryScan scan = ScanBackupFolder(SceneBackupFolderFor(scenePath), scenePath,
                                              SceneBackupIdentityFor(scenePath));
    // Only a scene on disk has unsaved work that its backup scene can be newer than.
    std::error_code ec;
    if (!std::filesystem::exists(scenePath, ec))
        scan.BackupSceneUsable = false;
    return scan;
}

std::vector<OrphanSceneBackup> ScanForOrphanSceneBackups()
{
    std::vector<OrphanSceneBackup> orphans;
    for (const std::filesystem::path& folder : ListBackupFolders())
    {
        std::error_code manifestError;
        if (!std::filesystem::is_regular_file(folder / kManifestName, manifestError))
            continue;
        const SceneRecord record = SceneRecordOf(folder);
        // A restore writes a scene file only.
        const std::filesystem::path scenePath = PathFromRecordedText(record.Path);
        if (scenePath.empty() || !IsSceneFilePath(scenePath))
            continue;
        std::error_code existsError;
        const bool pathTaken = std::filesystem::exists(scenePath, existsError);
        // A scene renamed or moved in the project keeps its GUID and its folder, and its open offers the backup. The
        // registry keeps the record of a deleted file, so only a record with a file on disk is such a scene.
        const std::filesystem::path listedScene = ListedFileOf(record.Guid);
        if (!IsMovedAsideFolder(folder)
            && (pathTaken || (!listedScene.empty() && std::filesystem::exists(listedScene, existsError))))
            continue;
        OrphanSceneBackup orphan;
        orphan.RecordedScenePath = record.Path;
        orphan.PathTaken = pathTaken;
        orphan.Scan = ScanBackupFolder(folder, scenePath, record.Id);
        // The file at the recorded path is another scene, so its time says nothing about this backup.
        orphan.Scan.BackupSceneUsable = !orphan.Scan.BackupScenePath.empty();
        if (orphan.Scan.RecoveryPending())
            orphans.push_back(std::move(orphan));
    }
    return orphans;
}

std::vector<std::filesystem::path> PromoteStagedZonePayloads(const SceneRecoveryScan& scan)
{
    std::vector<std::filesystem::path> unpromoted;
    for (size_t i = 0; i < scan.StagedPayloads.size(); ++i)
    {
        const std::filesystem::path& staged = scan.StagedPayloads[i];
        const std::filesystem::path& live = scan.LivePayloads[i];
        std::error_code liveError;
        if (std::ranges::find(scan.UnmatchedLivePayloads, live) != scan.UnmatchedLivePayloads.end()
            && std::ranges::find(scan.NamedLivePayloads, live) == scan.NamedLivePayloads.end()
            && std::filesystem::exists(std::filesystem::symlink_status(live, liveError)))
        {
            Logger::Log::Warning("Scene recovery: {} was not on disk when the restore was offered, so {} does not "
                                 "replace it",
                                 PathToUtf8(live), PathToUtf8(staged));
            unpromoted.push_back(staged);
            continue;
        }
        // Publish a copy: a refused promotion keeps the staged payload for a later restore.
        if (!PublishCopy(staged, live))
        {
            Logger::Log::Warning("Scene recovery: promote {} -> {} failed", PathToUtf8(staged), PathToUtf8(live));
            unpromoted.push_back(staged);
            continue;
        }
        std::error_code removeError;
        if (!std::filesystem::remove(staged, removeError) && removeError)
            Logger::Log::Warning("Scene recovery: could not remove {} after its payload was restored ({})",
                                 PathToUtf8(staged), removeError.message());
    }
    return unpromoted;
}

void DiscardSceneBackups(const SceneRecoveryScan& scan)
{
    for (const auto& staged : scan.StagedPayloads)
        RemoveQuiet(staged);
    std::string unplaced;
    for (const auto& staged : scan.UnplacedPayloads)
    {
        RemoveQuiet(staged);
        AppendQuotedName(unplaced, PathToUtf8(staged.filename()));
    }
    if (!unplaced.empty())
        Logger::Log::Warning("Scene recovery: the manifest in {} does not read and the project lists no live file for "
                             "these staged files, so they are deleted: {}",
                             PathToUtf8(scan.Folder), unplaced);
    if (!scan.BackupScenePath.empty())
        RemoveQuiet(scan.BackupScenePath);
    if (scan.Folder.empty())
        return;
    RemoveQuiet(scan.Folder / kManifestName);
    // Every writer in the folder writes through a temporary sibling (FileSystem::MakeTemporarySiblingPath).
    FileSystem::RemoveOrphanedTemporaryFiles(scan.Folder, {});
    // A file that is not this scene's backup keeps the folder.
    RemoveQuiet(scan.Folder);
}

SceneRecoveryResolution ResolveRecoveryDecision(const SceneRecoveryScan& scan, SceneBackupChoice choice)
{
    SceneRecoveryResolution r;
    r.DocumentPath = scan.ScenePath;
    if (choice == SceneBackupChoice::Restore)
    {
        r.UnpromotedPayloads = PromoteStagedZonePayloads(scan);
        if (!r.UnpromotedPayloads.empty())
            Logger::Log::Warning("Scene recovery: some staged payloads could not be promoted");
        r.OpenedFromBackup = scan.BackupSceneUsable;
        r.ContentPathToOpen = scan.BackupSceneUsable ? scan.BackupScenePath : scan.ScenePath;
        // The backup scene is the only copy of the recovered structure until a save, so it stays until the
        // recovered session closes cleanly. A refused payload stays too.
        return r;
    }
    DiscardSceneBackups(scan);
    r.OpenedFromBackup = false;
    r.ContentPathToOpen = scan.ScenePath;
    return r;
}

OrphanSceneBackupRestore ResolveOrphanSceneBackup(const OrphanSceneBackup& orphan, SceneBackupChoice choice)
{
    OrphanSceneBackupRestore result;
    if (choice == SceneBackupChoice::Discard)
    {
        DiscardSceneBackups(orphan.Scan);
        return result;
    }
    result.NotRestored = PromoteStagedZonePayloads(orphan.Scan);
    if (orphan.Scan.BackupSceneUsable)
    {
        // A file at the recorded path is another scene, so the backup becomes a new scene beside it.
        std::error_code existsError;
        const std::filesystem::path target = std::filesystem::exists(orphan.Scan.ScenePath, existsError)
                                                 ? FreeRecoveredScenePath(orphan.Scan.ScenePath)
                                                 : orphan.Scan.ScenePath;
        if (PublishCopy(orphan.Scan.BackupScenePath, target))
            result.ScenePath = target;
        else
        {
            Logger::Log::Warning("Scene recovery: the scene {} was not written", PathToUtf8(target));
            result.NotRestored.push_back(orphan.Scan.BackupScenePath);
        }
    }
    if (result.NotRestored.empty())
        DiscardSceneBackups(orphan.Scan);
    return result;
}

std::string SceneRecoveryPromptText(const std::filesystem::path& scenePath,
                                    const std::vector<std::filesystem::path>& unpromotedPayloads)
{
    if (unpromotedPayloads.empty())
        return "\"" + PathToUtf8(scenePath.filename())
               + "\" has autosaved changes from a session that did not close cleanly.\n"
                 "Restore them, or discard them and open the last saved version?"
               + LiveFilesNamedText(ScanForSceneRecovery(scenePath));

    // The payloads have GUID names, so the prompt names the scene's zones folder.
    const bool one = unpromotedPayloads.size() == 1;
    return "The autosaved changes to " + FormatCount(unpromotedPayloads.size(), "file", "files") + " in \""
           + PathToUtf8(SceneZonesFolderFor(scenePath).filename()) + "\" could not be restored. The log has the "
           + (one ? "reason.\nIf the file is read-only, make it writable" : "reasons.\nIf the files are read-only, make them writable")
           + ", then choose Restore. Discard deletes the autosaved changes that were not restored."
           + LiveFilesNamedText(ScanForSceneRecovery(scenePath));
}

std::string OrphanSceneBackupPromptText(const OrphanSceneBackup& orphan)
{
    if (orphan.PathTaken)
        return "\"" + orphan.RecordedScenePath
               + "\" is now a new scene, and the scene that had this path before has autosaved changes from a "
                 "session that did not close cleanly.\nRestore writes them as a new scene in the same folder, at a "
                 "free name, and does not change the new scene. Discard deletes them."
               + LiveFilesNamedText(orphan.Scan);
    return "\"" + orphan.RecordedScenePath
           + "\" is no longer in the project, and it has autosaved changes from a session that did not close "
             "cleanly.\nRestore them as a new scene at that path, or discard them?"
           + LiveFilesNamedText(orphan.Scan);
}

std::string OrphanSceneBackupRestoredText(const OrphanSceneBackup& orphan, const std::filesystem::path& restoredScenePath)
{
    if (restoredScenePath == orphan.Scan.ScenePath)
        return "The autosaved changes of the scene \"" + orphan.RecordedScenePath + "\" are now the scene \""
               + PathToUtf8(restoredScenePath.filename()) + "\" at that path.";
    return "The autosaved changes of the scene that had the path \"" + orphan.RecordedScenePath
           + "\" are now the scene \"" + PathToUtf8(restoredScenePath.filename())
           + "\" in the same folder. The scene at that path did not change.";
}

std::string OrphanSceneBackupNotRestoredText(const OrphanSceneBackup& orphan)
{
    return "Not all autosaved changes for \"" + orphan.RecordedScenePath
           + "\" could be restored. The log has the reason. What was not restored is kept, and the editor offers it "
             "again when you next open a scene.";
}

} // namespace GameEngine::Editor
