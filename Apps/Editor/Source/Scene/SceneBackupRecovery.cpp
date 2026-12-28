#include "Scene/SceneBackupRecovery.h"

#include "AssetCore/PathNormalization.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "Editor/EditorPaths.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/FileTime.h"
#include "FileSystem/RenameWithRetry.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Scene/SceneIO.h"
#include "Serialization/JsonRead.h"
#include "TerrainECS/Scene/TerrainSceneSchemas.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>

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
// The manifest entry of RecordSceneBackupAge: true, or not there.
constexpr const char* kOlderThanLastChangesKey = "olderThanLastChanges";
// The manifest entry of SceneRecoveryScan::AnotherSceneAtPath: true or false. It is missing when it is not known.
constexpr const char* kAnotherSceneAtPathKey = "anotherSceneAtPath";
// The manifest entry of RecordSavedLayers: the document that wrote it and an array of GUIDs. It is missing when the
// layers are not known.
constexpr const char* kSavedLayersKey = "savedLayersNotInBackup";
constexpr const char* kSavedLayersDocumentKey = "document";
constexpr const char* kSavedLayersGuidsKey = "layers";
// The manifest entry of SceneRecoveryScan::SceneFile. It is missing when it is not known.
constexpr const char* kSceneFileKey = "sceneFile";
constexpr const char* kSceneFileSizeKey = "size";
constexpr const char* kSceneFileHashKey = "hash";
// KeepSceneBackup: no writer or sweeper builds a folder name with this suffix.
constexpr const char* kKeptSuffix = ".kept";
// The write time that RemoveOrMarkSuperseded gives a backup file that it cannot remove; compared exactly.
// Its 7 us part (a multiple of the 100 ns NTFS tick) keeps it apart from the whole seconds that tools write. A file
// system that drops that part loses the mark, and the scan then offers the copy.
constexpr std::filesystem::file_time_type kSupersededStagedTime =
    std::filesystem::file_time_type{} + std::chrono::seconds(1) + std::chrono::microseconds(7);

// Every file call on a backup path or a scene path takes FileSystem::SystemPathOf or ExtendedLengthPath, so recovery
// works in a project whose paths pass the 260 characters of a plain Windows path.
void RemoveQuiet(const std::filesystem::path& path)
{
    std::filesystem::path extended;
    std::error_code ec;
    std::filesystem::remove(FileSystem::SystemPathOf(path, extended), ec);
}

// True when a file or folder is at `path`, through any link, and also when the system cannot tell. For a write that
// must replace nothing. Before a delete that needs the file to be there, ask FileSystem::ReadFileFacts.
bool MayBeOnDisk(const std::filesystem::path& path)
{
    std::filesystem::path extended;
    std::error_code ec;
    return std::filesystem::status(FileSystem::SystemPathOf(path, extended), ec).type() !=
           std::filesystem::file_type::not_found;
}

// True when a save or a discard marked `backup`, a staged payload or a backup scene (RemoveOrMarkSuperseded).
bool IsMarkedSuperseded(const std::filesystem::path& backup)
{
    return WriteTimeOf(backup) == kSupersededStagedTime;
}

std::error_code MarkSuperseded(const std::filesystem::path& backup)
{
    std::filesystem::path extended;
    std::error_code error;
    std::filesystem::last_write_time(FileSystem::SystemPathOf(backup, extended), kSupersededStagedTime, error);
    return error;
}

// What RemoveOrMarkSuperseded did with a file.
struct SupersededFile
{
    std::error_code RemoveError; // set when the file stays on disk
    std::error_code MarkError;   // set when a file that stays has no mark either
};

// Removes `backup`, whose work a good save wrote to the live file, or which was discarded. A file that stays gets the
// mark. Share modes do not limit a change of the write time, so a file that a program holds open takes the mark too. The
// mark, not a comparison with the live file's time, keeps the file from the scan: another program or a clock change can
// give the live file a newer time, and then the backup can be the only one of the user's work.
SupersededFile RemoveOrMarkSuperseded(const std::filesystem::path& backup)
{
    std::filesystem::path extended;
    SupersededFile result;
    if (std::filesystem::remove(FileSystem::SystemPathOf(backup, extended), result.RemoveError) || !result.RemoveError)
        return result;
    result.MarkError = MarkSuperseded(backup);
    return result;
}

// Writes a copy of `from` as `to` through a temporary sibling, so a failed write leaves no partial file at `to`. A copy
// of a read-only file is writable, so the next save can replace it.
bool PublishCopy(const std::filesystem::path& from, const std::filesystem::path& to)
{
    const std::filesystem::path copy = FileSystem::MakeTemporarySiblingPath(to);
    if (FileSystem::CopyFileContents(from, copy))
    {
        std::filesystem::path extended;
        std::error_code ignored;
        std::filesystem::permissions(FileSystem::SystemPathOf(copy, extended), std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::add, ignored);
        return FileSystem::PublishFile(copy, to);
    }
    RemoveQuiet(copy);
    return false;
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

// True when both paths name one scene file, in any spelling (BackupFolderPathFor).
bool IsSameScene(const std::filesystem::path& left, const std::filesystem::path& right)
{
    return EqualsIgnoreCase(RecordedPathText(left), RecordedPathText(right));
}

// The folder of a scene that has no GUID: in the Paths folder, named by a hash of its recorded path in lower case.
// Outside the asset root the recorded path keeps its root name. The folder name has a fixed length.
std::filesystem::path BackupFolderPathFor(const std::filesystem::path& spelledPath)
{
    const std::uint64_t key = Hashing::Fnv1a64(ToLowerAscii(RecordedPathText(spelledPath)));
    return BackupsRoot() / kPathKeyedFolder / std::format("{:016x}", key);
}

// Empty for a relative path that leaves the asset root, for a path with a root that is not absolute on this platform
// ("/x" on Windows) and for a text of a damaged file that is not UTF-8, so recovery reads and writes nothing there.
std::filesystem::path PathFromRecordedText(const std::string& text)
{
    const std::filesystem::path path =
        PathFromUtf8IfValid(text).value_or(std::filesystem::path{}).lexically_normal();
    if (path.is_absolute())
        return path;
    if (path.empty() || path.has_root_path() || *path.begin() == "..")
        return {};
    return EngineCore::GetInstance().GetResolvedAssetRoot() / path;
}

// Null for a file outside every asset source, also when the registry lists it: the next start of the editor does not
// know that GUID, so it would not find the backup.
GUID SceneGuidFor(const std::filesystem::path& scenePath)
{
    const GUID guid = Registry().GetAssetGUID(BackupKeyPath(scenePath));
    AssetMetadata listed{};
    std::string source;
    std::string pathInSource;
    const bool isInSource = Registry().TryGetAssetMetadata(guid, listed)
                            && Registry().TryFindSourceOf(listed.Path, source, pathInSource);
    return isInSource ? guid : GUID::Null();
}

// The folder that a writer uses for the scene. A renamed scene gets another GUID at the next start, so its backup from
// before that start is in a folder with another name (SceneBackupFolderFor).
std::filesystem::path OwnBackupFolderFor(const std::filesystem::path& scenePath)
{
    const GUID guid = SceneGuidFor(scenePath);
    return guid.IsNull() ? BackupFolderPathFor(scenePath) : BackupsRoot() / guid.ToString();
}

// True when `recorded`, the identity in a backup scene, names the scene whose identity is `identity`: it is the same
// text, or an earlier GUID that the registry leads to the scene.
bool NamesScene(const std::string& recorded, const std::string& identity)
{
    if (EqualsIgnoreCase(recorded, identity))
        return true;
    const GUID earlier(recorded);
    const GUID scene(identity);
    AssetMetadata meta{};
    return !earlier.IsNull() && !scene.IsNull() && Registry().TryGetAssetMetadata(earlier, meta) && meta.Guid == scene;
}

// A read of the manifest of a folder.
struct ManifestRead
{
    // Empty when the folder has no manifest, and when the manifest does not read: it does not open or read now, it does
    // not parse, it is not a JSON object with a value, or its owner document is not text. Nothing says then whose the
    // files in the folder are.
    std::optional<nlohmann::json> Manifest;
    bool IsMissing = false; // the folder has no manifest
    // The manifest is there but did not open or read, for example while another program holds it. A later read can
    // succeed, so what it holds is not known.
    bool NotReadNow = false;
};

ManifestRead ReadManifest(const std::filesystem::path& folder)
{
    const std::filesystem::path file = folder / kManifestName;
    String text;
    const OptionalFileRead read = ReadOptionalFileText(file, text);
    if (read == OptionalFileRead::Absent)
        return {.IsMissing = true};
    if (read == OptionalFileRead::Unreadable)
    {
        Logger::Log::Warning("Scene backup: the manifest {} did not open or read now", PathToUtf8(file));
        return {.NotReadNow = true};
    }
    nlohmann::json manifest;
    std::string parseError;
    if (!Serialization::ParseJson(text, manifest, parseError) || !manifest.is_object() || manifest.empty()
        || (manifest.contains("document") && !manifest["document"].is_string()))
    {
        Logger::Log::Warning("Scene backup: the manifest {} does not read ({})", PathToUtf8(file), parseError);
        return {};
    }
    return {.Manifest = std::move(manifest)};
}

// The manifest of `folder` for a writer: an empty object when the folder has none. Empty when it does not read, because
// no writer writes over it.
std::optional<nlohmann::json> ManifestToWrite(const std::filesystem::path& folder)
{
    ManifestRead read = ReadManifest(folder);
    if (read.IsMissing)
        read.Manifest = nlohmann::json::object();
    return std::move(read.Manifest);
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

// True when RecordSceneBackupAge marked the backup of `manifest`.
bool IsOlderThanLastChanges(const nlohmann::json& manifest)
{
    const auto older = manifest.find(kOlderThanLastChangesKey);
    return older != manifest.end() && older->is_boolean() && older->get<bool>();
}

// The list of RecordSavedLayers in `manifest`. Empty when it is missing, when one entry is not a GUID, or when another
// document than the owner of the manifest wrote it: the list is then not about the backup scene of the owner.
std::optional<std::vector<GUID>> SavedLayersOf(const nlohmann::json& manifest)
{
    const auto list = manifest.find(kSavedLayersKey);
    if (list == manifest.end() || !list->is_object()
        || TextField(*list, kSavedLayersDocumentKey) != ManifestOwner(manifest))
        return std::nullopt;
    const auto entries = list->find(kSavedLayersGuidsKey);
    if (entries == list->end() || !entries->is_array())
        return std::nullopt;
    std::vector<GUID> layers;
    for (const nlohmann::json& entry : *entries)
    {
        const GUID layer(entry.is_string() ? entry.get<std::string>() : std::string{});
        if (layer.IsNull())
            return std::nullopt;
        layers.push_back(layer);
    }
    return layers;
}

void SetSavedLayers(nlohmann::json& manifest, const std::string& documentId,
                    const std::optional<std::vector<GUID>>& layers)
{
    manifest.erase(kSavedLayersKey);
    if (!layers)
        return;
    nlohmann::json entries = nlohmann::json::array();
    for (const GUID& layer : *layers)
        entries.push_back(layer.ToString());
    manifest[kSavedLayersKey] = {{kSavedLayersDocumentKey, documentId}, {kSavedLayersGuidsKey, std::move(entries)}};
}

// SceneRecoveryScan::AnotherSceneAtPath.
std::optional<bool> AnotherSceneAtPathOf(const nlohmann::json& manifest)
{
    const auto entry = manifest.find(kAnotherSceneAtPathKey);
    return entry != manifest.end() && entry->is_boolean() ? std::optional(entry->get<bool>()) : std::nullopt;
}

std::optional<AssetFileContent> SceneFileOf(const nlohmann::json& manifest)
{
    const auto entry = manifest.find(kSceneFileKey);
    if (entry == manifest.end() || !entry->is_object())
        return std::nullopt;
    const auto size = entry->find(kSceneFileSizeKey);
    const auto hash = entry->find(kSceneFileHashKey);
    if (size == entry->end() || hash == entry->end() || !size->is_number_unsigned() || !hash->is_number_unsigned())
        return std::nullopt;
    return AssetFileContent{.Size = size->get<uint64>(), .Hash = hash->get<uint64>()};
}

void SetSceneFile(nlohmann::json& manifest, const std::optional<AssetFileContent>& sceneFile)
{
    manifest.erase(kSceneFileKey);
    if (sceneFile)
        manifest[kSceneFileKey] = {{kSceneFileSizeKey, sceneFile->Size}, {kSceneFileHashKey, sceneFile->Hash}};
}

// The scene that a backup folder keeps: its identity (SceneBackupIdentityFor) and its recorded path.
struct SceneRecord
{
    std::string Id;
    std::string Path;
};

// The scene record of the manifest in `folder`. The backup scene has the identity that the manifest does not say. When
// no manifest reads, it also gives the path: its identity is the scene's GUID, whose registry path is the recorded
// path, or else the recorded path itself.
SceneRecord SceneRecordOf(const std::filesystem::path& folder)
{
    const std::optional<nlohmann::json> manifest = ReadManifest(folder).Manifest;
    SceneRecord record;
    if (manifest)
        record = {ManifestText(*manifest, "scene", "id"), ManifestText(*manifest, "scene", "path")};
    if (record.Id.empty())
        record.Id = Scene::ReadSceneBackupOf(folder / kBackupSceneName).value_or(std::string{});
    if (manifest)
        return record;
    const GUID guid(record.Id);
    AssetMetadata meta{};
    if (guid.IsNull())
        record.Path = record.Id;
    else if (Registry().TryGetAssetMetadata(guid, meta) && !meta.Path.empty())
        record.Path = RecordedPathText(meta.Path);
    return record;
}

// The scene that the backup in `folder` is of: the scene at the recorded path, which RecordMovedScenes writes at each
// move. The GUID in the folder's name does not tell: a new file at the old name of a renamed scene gets that GUID, and
// after a delete the registry can lead it to a scene that had the name before. Empty when the folder names no scene.
std::filesystem::path SceneOfBackup(const std::filesystem::path& folder)
{
    return PathFromRecordedText(SceneRecordOf(folder).Path);
}

// True when the backup in `folder` is of the scene. A folder that names no scene is of the one with its folder name.
bool IsBackupOf(const std::filesystem::path& folder, const std::filesystem::path& scenePath)
{
    const std::filesystem::path scene = SceneOfBackup(folder);
    return scene.empty() ? folder.stem() == OwnBackupFolderFor(scenePath).stem() : IsSameScene(scene, scenePath);
}

// True when a backup scene with the mark `backupOf`, in a backup folder with `manifest` of the scene whose identity is
// `sceneIdentity`, is one that the editor wrote there. After a rename the mark and the manifest hold the earlier
// identity.
bool IsBackupMarkOf(const std::string& backupOf, const std::string& sceneIdentity,
                    const std::optional<nlohmann::json>& manifest)
{
    return NamesScene(backupOf, sceneIdentity)
           || (!backupOf.empty() && manifest && EqualsIgnoreCase(backupOf, ManifestText(*manifest, "scene", "id")));
}

// The write time and the size of a scene file, which a rename keeps. Empty when the file is not there.
std::string SceneFileStamp(const std::filesystem::path& scenePath)
{
    std::filesystem::path extended;
    std::error_code timeError;
    std::error_code sizeError;
    const std::filesystem::path& file = FileSystem::SystemPathOf(scenePath, extended);
    const std::filesystem::file_time_type time = std::filesystem::last_write_time(file, timeError);
    const std::uintmax_t size = std::filesystem::file_size(file, sizeError);
    if (timeError || sizeError)
        return {};
    return std::format("{}-{}", static_cast<int64>(time.time_since_epoch().count()), size);
}

// Writes the manifest of `folder`, a backup folder of the scene: the GUID, the path and the file that the scene has
// now, and the payload entries. An "id" that is there stays, because the backup scene has it
// (RecordWrittenBackupScene). A payload entry is written before its payload.
bool WriteManifest(const std::filesystem::path& folder, const std::filesystem::path& scenePath, nlohmann::json manifest)
{
    const GUID sceneGuid = SceneGuidFor(scenePath);
    const std::string id = ManifestText(manifest, "scene", "id");
    manifest["scene"] = {{"id", id.empty() ? SceneBackupIdentityFor(scenePath) : id},
                         {"guid", sceneGuid.IsNull() ? std::string{} : sceneGuid.ToString()},
                         {"path", RecordedPathText(scenePath)},
                         {"file", SceneFileStamp(scenePath)}};
    if (!manifest.contains("payloads") || !manifest["payloads"].is_object())
        manifest["payloads"] = nlohmann::json::object();
    std::error_code ec;
    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(folder), ec);
    if (FileSystem::ReplaceFileContents(folder / kManifestName, manifest.dump(2)))
        return true;
    Logger::Log::Warning("Scene backup: the manifest in {} was not written", PathToUtf8(folder));
    return false;
}

// Removes the manifest entry of the staged payload named `stagedName` in the scene's backup folder. A manifest that
// reads is the only record that the scan offers a staged payload by (AddManifestPayloads). True when the manifest
// reads and holds no such entry after the call.
bool RemoveStagedPayloadEntry(const std::filesystem::path& scenePath, const std::filesystem::path& stagedName)
{
    const std::filesystem::path folder = SceneBackupFolderFor(scenePath);
    std::optional<nlohmann::json> manifest = ReadManifest(folder).Manifest;
    if (!manifest)
        return false;
    const auto payloads = manifest->find("payloads");
    if (payloads == manifest->end() || !payloads->is_object())
        return true;
    const std::string name = PathToUtf8(stagedName);
    std::vector<std::string> entries;
    for (const auto& [key, entry] : payloads->items())
    {
        if (EqualsIgnoreCase(key, name))
            entries.push_back(key);
    }
    if (entries.empty())
        return true;
    for (const std::string& key : entries)
        payloads->erase(key);
    return WriteManifest(folder, scenePath, std::move(*manifest));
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

// The payload GUID in the name of a staged payload (StagedPayloadName).
GUID PayloadGuidOf(const std::filesystem::path& staged)
{
    return GUID(PathToUtf8(staged.stem().stem()));
}

// The staged payloads of a folder without a manifest that reads, placed by their names "<GUID><extension>.backup"
// where the registry lists a payload file of that extension for the GUID. The other staged files are unplaced.
void PlaceStagedPayloadsByName(const std::filesystem::path& folder, SceneRecoveryScan& scan)
{
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(FileSystem::ExtendedLengthPath(folder), ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
    {
        const std::filesystem::path staged = folder / it->path().filename();
        std::error_code typeError;
        if (staged.extension() != kStagedSuffix || !it->is_regular_file(typeError))
            continue;
        if (IsMarkedSuperseded(staged))
        {
            scan.SupersededPayloads.push_back(staged);
            continue;
        }
        const GUID payloadGuid = PayloadGuidOf(staged);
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
        // Only the write times tell of a save that the staged changes do not have.
        if (WriteTimeOf(live) > WriteTimeOf(staged))
            scan.ChangedLivePayloads.push_back(live);
    }
}

// The marked staged payloads directly in `folder` that the manifest pass did not list: the save that marked one also
// removed its manifest entry when the manifest read. Only regular files count, so a link is never followed.
void AddUnlistedSupersededPayloads(const std::filesystem::path& folder, SceneRecoveryScan& scan)
{
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(FileSystem::ExtendedLengthPath(folder), ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
    {
        const std::filesystem::path staged = folder / it->path().filename();
        std::error_code typeError;
        if (staged.extension() != kStagedSuffix
            || it->symlink_status(typeError).type() != std::filesystem::file_type::regular || !IsMarkedSuperseded(staged))
            continue;
        const std::string name = PathToUtf8(staged.filename());
        const auto listed = [&name](const std::filesystem::path& superseded)
        { return EqualsIgnoreCase(PathToUtf8(superseded.filename()), name); };
        if (std::ranges::none_of(scan.SupersededPayloads, listed))
            scan.SupersededPayloads.push_back(staged);
    }
}

// The entry of StagedZonePayload::LiveWriteTime in a payload of the manifest, in ticks. Missing when it is not known.
constexpr const char* kLiveWriteTimeKey = "liveWriteTime";
// The entry of StagedZonePayload::IsNew: true, or not there.
constexpr const char* kNewPayloadKey = "new";

// Adds `live` to ChangedLivePayloads or DeletedLivePayloads when it is not the file that the payload entry says.
void AddLaterWork(const nlohmann::json& entry, const std::filesystem::path& live, SceneRecoveryScan& scan)
{
    const auto recorded = entry.find(kLiveWriteTimeKey);
    if (recorded == entry.end() || !recorded->is_number_integer())
        return;
    if (!FileSystem::IsNameTaken(live))
    {
        scan.DeletedLivePayloads.push_back(live);
        return;
    }
    const std::optional<std::filesystem::file_time_type> now = WriteTimeOf(live);
    if (now && static_cast<int64>(now->time_since_epoch().count()) != recorded->get<int64>())
        scan.ChangedLivePayloads.push_back(live);
}

// The staged payloads that the manifest records and that are in `folder`.
void AddManifestPayloads(const nlohmann::json& manifest, const std::filesystem::path& folder, SceneRecoveryScan& scan)
{
    const auto payloads = manifest.find("payloads");
    if (payloads == manifest.end() || !payloads->is_object())
        return;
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
        if (!FileSystem::IsNameTaken(staged))
            continue;
        if (IsMarkedSuperseded(staged))
        {
            scan.SupersededPayloads.push_back(staged);
            continue;
        }
        if (!IsPayloadFile(live))
        {
            Logger::Log::Warning("Scene recovery: {} is not a terrain payload file, so {} does not restore it",
                                 PathToUtf8(live), PathToUtf8(staged));
            continue;
        }
        scan.StagedPayloads.push_back(staged);
        scan.LivePayloads.push_back(live);
        AddLaterWork(entry, live, scan);
        // A rename can change the letter case alone, so the recorded path is compared without case.
        if (entry.contains(kNewPayloadKey))
            scan.NewLivePayloads.push_back(live);
        else if (listed.empty() || !EqualsIgnoreCase(RecordedPathText(listed), TextField(entry, "path")))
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
    const ManifestRead manifestRead = ReadManifest(folder);
    const std::filesystem::path backup = folder / kBackupSceneName;
    const std::optional<std::string> backupOf = Scene::ReadSceneBackupOf(backup);
    if (!backupOf || IsBackupMarkOf(*backupOf, sceneIdentity, manifestRead.Manifest))
        scan.BackupScenePath = backup;

    scan.SceneTime = WriteTimeOf(scenePath);
    scan.BackupSceneUsable = !scan.BackupScenePath.empty() && !IsMarkedSuperseded(scan.BackupScenePath);
    if (scan.BackupSceneUsable)
    {
        scan.BackupTime = WriteTimeOf(scan.BackupScenePath);
        if (scan.BackupTime && scan.SceneTime > scan.BackupTime)
            scan.NewerSceneTime = scan.SceneTime;
    }

    scan.NotReadNow = manifestRead.NotReadNow || (!backupOf && scan.BackupSceneUsable);
    scan.PlacedByName = !manifestRead.Manifest;
    if (const std::optional<nlohmann::json>& manifest = manifestRead.Manifest)
    {
        scan.OlderThanLastChanges = IsOlderThanLastChanges(*manifest);
        scan.DocumentId = ManifestOwner(*manifest);
        scan.AnotherSceneAtPath = AnotherSceneAtPathOf(*manifest);
        scan.SceneFile = SceneFileOf(*manifest);
        AddManifestPayloads(*manifest, folder, scan);
        AddUnlistedSupersededPayloads(folder, scan);
    }
    else
        PlaceStagedPayloadsByName(folder, scan);
    for (const std::filesystem::path& live : scan.UnmatchedLivePayloads)
    {
        if (FileSystem::IsNameTaken(live))
            scan.NamedLivePayloads.push_back(live);
    }
    for (const std::filesystem::path& staged : scan.StagedPayloads)
        scan.BackupTime = std::max(scan.BackupTime, WriteTimeOf(staged)); // an empty time is the smallest
    std::vector<std::filesystem::path> work = scan.StagedPayloads;
    work.insert(work.end(), scan.UnplacedPayloads.begin(), scan.UnplacedPayloads.end());
    if (scan.BackupSceneUsable)
        work.push_back(scan.BackupScenePath);
    for (const std::filesystem::path& file : work)
        scan.WorkFiles.emplace_back(file.filename(), WriteTimeOf(file));
    std::ranges::sort(scan.WorkFiles);
    return scan;
}

// Deletes a file of a backup that a discard or a clean close ends. A file that stays gets the mark, so the next open does
// not offer it. In the folder of the scene the next discard or clean close finds it again; in a kept folder or one that
// moved aside nothing does. False when the file stays.
bool DeleteBackupFile(const std::filesystem::path& backup)
{
    const auto [removeError, markError] = RemoveOrMarkSuperseded(backup);
    if (!removeError)
        return true;
    if (!markError)
        Logger::Log::Warning("Scene recovery: {} was not deleted ({}). The next open does not offer it. Delete it when no "
                             "program holds it open.",
                             PathToUtf8(backup), FileSystem::SystemReason(removeError));
    else
        Logger::Log::Warning("Scene recovery: {} was not deleted ({}), and it was not marked as discarded ({}), so the next "
                             "open offers it again. Close the program that holds it, then answer Discard.",
                             PathToUtf8(backup), FileSystem::SystemReason(removeError), FileSystem::SystemReason(markError));
    return false;
}

// Removes the staged payload `staged` of `scenePath` after the save of `savedFile`, or marks it superseded when a program
// holds it (RemoveSupersededStagedPayload).
void RemoveSupersededCopy(const std::filesystem::path& scenePath, const std::filesystem::path& staged,
                          const std::filesystem::path& savedFile)
{
    const auto [removeError, markError] = RemoveOrMarkSuperseded(staged);
    if (!removeError)
        return;
    RemoveStagedPayloadEntry(scenePath, staged.filename());
    if (!markError)
        Logger::Log::Warning("Scene backup: {} stays after the save of {} ({}). The next open does not offer it. "
                             "Delete it when no program holds it open.",
                             PathToUtf8(staged), PathToUtf8(savedFile), FileSystem::SystemReason(removeError));
    else
        Logger::Log::Warning("Scene backup: {} stays after the save of {} ({}), and it was not marked as older than "
                             "the saved file ({}). If the next open offers autosaved changes, answer Discard to keep "
                             "the saved file.",
                             PathToUtf8(staged), PathToUtf8(savedFile), FileSystem::SystemReason(removeError),
                             FileSystem::SystemReason(markError));
}

// Adds `text` in quotes to the list `names`.
void AppendQuotedName(std::string& names, const std::string& text)
{
    names += names.empty() ? "\"" : ", \"";
    names += text + "\"";
}

// The sentence of SceneBackupMissesSculptText for the planets and terrain modifiers `names`, with a space after it.
std::string SculptBackupGapText(SculptBackupGap gap, const std::string& names)
{
    switch (gap)
    {
    case SculptBackupGap::FileOfAnotherPlanet:
        return std::format("Another planet can use the sculpt file of {}, and a restore would replace the sculpt of that "
                           "planet too. ",
                           names);
    case SculptBackupGap::SavedFilesNotKnown:
        return std::format("The restored backup does not say if another planet uses the sculpt file of {}. ", names);
    case SculptBackupGap::FileOfSubscene:
        return std::format("A save of this scene does not keep the strokes of {}, which came with a subscene: open the "
                           "scene of the subscene and make them there. ",
                           names);
    }
    return {};
}

bool IsIn(const std::vector<std::filesystem::path>& files, const std::filesystem::path& file)
{
    return std::ranges::find(files, file) != files.end();
}

// What a restore does with one staged payload.
enum class RestoreTarget : std::uint8_t
{
    LiveFile, // writes the live file, which is as it was when the changes began, or is gone
    NewFile,  // makes a terrain file that only the restored scene names
    // Nothing: the payload stays in the backup.
    StaysForChangedFile, // the live file was saved after the changes began
    StaysWithoutScene,   // no save wrote the live file, and no scene names it: nothing can bring these strokes back
};

struct RestorePlan
{
    std::string SceneText; // the text of the backup scene; empty when that scene is not usable
    bool NotReadNow = false; // SceneRecoveryScan::NotReadNow, or the backup scene does not read since then
    bool SceneFileChanged = false; // IsAnotherSceneFile
    // The backup becomes a scene of its own (RestoresAsNewScene).
    bool AsNewScene = false;
    std::vector<RestoreTarget> Targets; // of SceneRecoveryScan::StagedPayloads
};

// The form in which a scene file names an asset.
std::string QuotedGuid(const GUID& guid)
{
    return "\"" + guid.ToString() + "\"";
}

bool SceneNamesPayload(const RestorePlan& plan, const std::filesystem::path& staged)
{
    const GUID payload = PayloadGuidOf(staged);
    return !payload.IsNull() && plan.SceneText.find(QuotedGuid(payload)) != std::string::npos;
}

// True for one of UnplacedPayloads that the backup scene names: only a new scene can show its strokes.
bool IsUnplacedTerrainOfScene(const RestorePlan& plan, const std::filesystem::path& unplaced)
{
    return IsPayloadFile(unplaced.stem()) && SceneNamesPayload(plan, unplaced);
}

// True when the scene file is on the disk and is not the one that the document of the backup had read or written last.
bool IsAnotherSceneFile(const SceneRecoveryScan& scan)
{
    if (!MayBeOnDisk(scan.ScenePath))
        return false;
    if (scan.AnotherSceneAtPath.value_or(false))
        return true;
    // A backup that does not name its scene file has only the write time to compare.
    return scan.SceneFile ? ReadAssetFileContent(scan.ScenePath) != scan.SceneFile : scan.NewerSceneTime.has_value();
}

// The one place that decides which file a restore may write.
RestoreTarget FindRestoreTarget(const SceneRecoveryScan& scan, size_t index, const RestorePlan& plan)
{
    const std::filesystem::path& live = scan.LivePayloads[index];
    const bool isNamed = SceneNamesPayload(plan, scan.StagedPayloads[index]);
    if (IsIn(scan.NewLivePayloads, live))
        return isNamed ? RestoreTarget::NewFile : RestoreTarget::StaysWithoutScene;
    if (plan.AsNewScene && isNamed)
        return RestoreTarget::NewFile;
    if (IsIn(scan.ChangedLivePayloads, live))
        return RestoreTarget::StaysForChangedFile;
    return RestoreTarget::LiveFile;
}

RestorePlan PlanRestore(const SceneRecoveryScan& scan)
{
    RestorePlan plan;
    plan.NotReadNow = scan.NotReadNow;
    if (scan.BackupSceneUsable && !ReadFileTextShared(scan.BackupScenePath, plan.SceneText))
        plan.NotReadNow = true;
    bool terrainChanged = false;
    for (size_t i = 0; i < scan.StagedPayloads.size(); ++i)
        terrainChanged |= IsIn(scan.ChangedLivePayloads, scan.LivePayloads[i])
                          && SceneNamesPayload(plan, scan.StagedPayloads[i]);
    plan.SceneFileChanged = !plan.SceneText.empty() && IsAnotherSceneFile(scan);
    plan.AsNewScene = plan.SceneFileChanged || terrainChanged
                      || std::ranges::any_of(scan.UnplacedPayloads, [&plan](const std::filesystem::path& unplaced)
                                             { return IsUnplacedTerrainOfScene(plan, unplaced); });
    for (size_t i = 0; i < scan.StagedPayloads.size(); ++i)
        plan.Targets.push_back(FindRestoreTarget(scan, i, plan));
    return plan;
}

// The files of `files` (all when it is null) that `plan` gives `target`, as a list of quoted names.
std::string FilesWithTarget(const SceneRecoveryScan& scan, const RestorePlan& plan, RestoreTarget target,
                            const std::vector<std::filesystem::path>* files = nullptr)
{
    std::string names;
    for (size_t i = 0; i < plan.Targets.size(); ++i)
    {
        const std::filesystem::path& live = scan.LivePayloads[i];
        if (plan.Targets[i] == target && (!files || IsIn(*files, live)))
            AppendQuotedName(names, RecordedPathText(live));
    }
    return names;
}

// The sentences that name each live file outside the asset root that a restore writes, each file in the assets that a
// restore replaces and that no manifest entry matches to the registry's record, and each file that was saved after the
// staged changes to it began. Empty when there is none.
std::string LiveFilesNamedText(const SceneRecoveryScan& scan, const RestorePlan& plan)
{
    std::string outside;
    std::string replaced;
    for (size_t i = 0; i < plan.Targets.size(); ++i)
    {
        const std::filesystem::path& live = scan.LivePayloads[i];
        const bool makesLiveFile = plan.Targets[i] == RestoreTarget::NewFile && !plan.AsNewScene;
        if (plan.Targets[i] != RestoreTarget::LiveFile && !makesLiveFile)
            continue;
        if (IsOutsideAssetRoot(live))
            AppendQuotedName(outside, PathToUtf8(live));
        else if (IsIn(scan.NamedLivePayloads, live))
            AppendQuotedName(replaced, RecordedPathText(live));
    }
    std::string text;
    if (!outside.empty())
        text += "\nRestore also writes these files outside the project's assets: " + outside + ".";
    if (!replaced.empty())
        text += "\nRestore also replaces these files in the project's assets: " + replaced + ".";
    const std::string changed = FilesWithTarget(scan, plan, RestoreTarget::StaysForChangedFile);
    if (!changed.empty())
        text += std::format("\nThese files were saved after the autosaved changes to them began, so Restore does not "
                            "write over them: {}. The autosaved changes to them stay in the folder \"{}\" until you "
                            "choose Discard, which deletes them.",
                            changed, PathToUtf8(scan.Folder));
    return text;
}

// The sentence that names each file that was deleted after the staged changes to it began. Empty when there is none.
// The question about an orphan does not have it: the scene is gone too, and Restore writes the whole scene again.
std::string DeletedFilesText(const SceneRecoveryScan& scan, const RestorePlan& plan)
{
    const std::string deleted = FilesWithTarget(scan, plan, RestoreTarget::LiveFile, &scan.DeletedLivePayloads);
    if (deleted.empty())
        return {};
    return "\nThese files were deleted after the autosaved changes to them began, and Restore writes them again: "
           + deleted + ".";
}

// The folders in `root`, spelled under `root`, not in the extended-length form that the listing takes. The read lists
// one level, so it is safe on the UI thread on every platform.
std::vector<std::filesystem::path> ListFoldersIn(const std::filesystem::path& root)
{
    std::filesystem::path extended;
    std::error_code ec;
    if (!std::filesystem::is_directory(FileSystem::SystemPathOf(root, extended), ec))
        return {};
    std::vector<std::filesystem::path> folders;
    for (const std::filesystem::path& folder : FileSystem::ListDirectories(FileSystem::ExtendedLengthPath(root)))
        folders.push_back(root / folder.filename());
    return folders;
}

// Moves the backup folder `folder` to `target`. The manifest names the scene of the backup, so the move changes no
// file in the folder.
bool MoveBackupFolder(const std::filesystem::path& folder, const std::filesystem::path& target, std::error_code& ec)
{
    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(target.parent_path()), ec);
    std::filesystem::path extendedFolder;
    std::filesystem::path extendedTarget;
    return FileSystem::RenameWithRetry(FileSystem::SystemPathOf(folder, extendedFolder),
                                       FileSystem::SystemPathOf(target, extendedTarget), {}, ec);
}

// Moves `folder`, which SceneBackupFolderFor found for the scene, to the scene's own folder name, so that a new scene
// at the old name does not get it. True when the folder has that name after the call. The log names a failed move.
bool MoveToOwnBackupFolder(const std::filesystem::path& folder, const std::filesystem::path& scenePath)
{
    const std::filesystem::path own = OwnBackupFolderFor(scenePath);
    std::error_code ec;
    if (folder == own || MoveBackupFolder(folder, own, ec))
        return true;
    Logger::Log::Warning("Scene backup: the backup of the renamed scene {} in {} was not moved to {} ({}), so autosave "
                         "does not write there. Close programs that use the folder; the next autosave tries again.",
                         PathToUtf8(scenePath), PathToUtf8(folder), PathToUtf8(own), FileSystem::SystemReason(ec));
    return false;
}

// Moves `folder` out of the way of autosave. ScanForOrphanSceneBackups offers its backup. The log names a failed move.
bool MoveAside(const std::filesystem::path& folder)
{
    std::filesystem::path aside = BackupsRoot() / GUID::Generate().ToString();
    aside += kOrphanExtension;
    std::filesystem::path extendedFolder;
    std::filesystem::path extendedAside;
    std::error_code ec;
    if (FileSystem::RenameWithRetry(FileSystem::SystemPathOf(folder, extendedFolder),
                                    FileSystem::SystemPathOf(aside, extendedAside), {}, ec))
        return true;
    Logger::Log::Warning("Scene backup: the backup of another scene in {} was not moved to {} ({}), so {}",
                         PathToUtf8(folder), PathToUtf8(aside), ec.message(),
                         IsKeptBackupFolder(folder) ? "the next open of the scene at its path tries it again"
                                                    : "autosave does not write there");
    return false;
}

// MoveAside for the backup of the scene that had the path of `scenePath` before. When the folder stays, its manifest
// says that another scene has the path, so no question offers the backup for that scene.
void MoveReplacedSceneAside(const std::filesystem::path& folder, const std::filesystem::path& scenePath)
{
    if (MoveAside(folder))
    {
        Logger::Log::Info("Scene backup: {} is another scene now. The autosaved changes of the scene that had this "
                          "path before are offered when a scene opens.",
                          PathToUtf8(scenePath));
        return;
    }
    std::optional<nlohmann::json> manifest = ReadManifest(folder).Manifest;
    if (!manifest || AnotherSceneAtPathOf(*manifest).value_or(false))
        return;
    (*manifest)[kAnotherSceneAtPathKey] = true;
    if (!FileSystem::ReplaceFileContents(folder / kManifestName, manifest->dump(2)))
        Logger::Log::Warning("Scene backup: {} was not written, so the next open of {} offers the changes of the scene "
                             "that had this path before",
                             PathToUtf8(folder / kManifestName), PathToUtf8(scenePath));
}

// Moves the backup of another scene out of the scene's own folder name. It gets a name that no scene has, and its
// manifest leads the open of its scene there: that scene's own name can be taken, for example after two scenes swapped
// their names. Without a manifest the folder is of the scene with its name: a file at the backup name that is not that
// scene's stays, and the autosave refuses. False when a backup of another scene stays, and when the manifest does not
// open now: `manifestDoesNotOpen` (when not null) then gets true.
bool FreeOwnBackupFolder(const std::filesystem::path& scenePath, bool* manifestDoesNotOpen = nullptr)
{
    const std::filesystem::path own = OwnBackupFolderFor(scenePath);
    const ManifestRead read = ReadManifest(own);
    if (read.NotReadNow)
    {
        if (manifestDoesNotOpen)
            *manifestDoesNotOpen = true;
        return false;
    }
    if (read.IsMissing || IsBackupOf(own, scenePath))
        return true;
    std::error_code ec;
    return MoveBackupFolder(own, BackupsRoot() / GUID::Generate().ToString(), ec) || MoveAside(own);
}

// The backup folders: Backups/<GUID>, the folders a claim moved aside beside them, and Backups/Paths/<hash>. A folder
// that does not open hides no other folder.
std::vector<std::filesystem::path> ListBackupFolders()
{
    std::vector<std::filesystem::path> folders = ListFoldersIn(BackupsRoot());
    for (std::filesystem::path& folder : ListFoldersIn(BackupsRoot() / kPathKeyedFolder))
        folders.push_back(std::move(folder));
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
    const std::filesystem::path own = OwnBackupFolderFor(scenePath);
    if (FileSystem::IsNameTaken(own) && IsBackupOf(own, scenePath))
        return own;
    for (const std::filesystem::path& folder : ListBackupFolders())
    {
        // An extension marks a kept folder and a folder that was moved aside.
        if (!folder.has_extension() && IsBackupOf(folder, scenePath))
            return folder;
    }
    return own;
}

std::filesystem::path SceneBackupPathFor(const std::filesystem::path& scenePath)
{
    return SceneBackupFolderFor(scenePath) / kBackupSceneName;
}

SceneBackupFile ReadSceneBackupFile(const std::filesystem::path& scenePath)
{
    const std::filesystem::path file = SceneBackupPathFor(scenePath);
    if (!FileSystem::IsNameTaken(file))
        return SceneBackupFile::None;
    const std::optional<std::string> backupOf = Scene::ReadSceneBackupOf(file);
    if (!backupOf)
        return SceneBackupFile::DoesNotOpenNow;
    const std::optional<nlohmann::json> manifest = ReadManifest(file.parent_path()).Manifest;
    return IsBackupMarkOf(*backupOf, SceneBackupIdentityFor(scenePath), manifest) ? SceneBackupFile::Backup
                                                                                  : SceneBackupFile::AnotherFile;
}

std::string SceneBackupNameTakenText(const std::filesystem::path& scenePath)
{
    return "\"" + PathToUtf8(SceneBackupPathFor(scenePath)) + "\" is not the autosave backup of \""
           + PathToUtf8(scenePath.filename()) + "\", so autosave cannot back up this scene. "
           "Move or delete that file, and autosave resumes.";
}

std::string SceneBackupDoesNotOpenText(const std::filesystem::path& scenePath)
{
    return std::format("Autosave could not write the last changes of \"{}\", because its backup \"{}\" does not open "
                       "now. Another program can be using that file. Do not delete it: it can have unsaved changes. "
                       "Save the scene to keep all changes. Autosave tries again at each interval. If the file still "
                       "does not open later, move it to another folder, and autosave starts again.",
                       PathToUtf8(scenePath.filename()), PathToUtf8(SceneBackupPathFor(scenePath)));
}

std::string SceneBackupLosesLinesText(const std::filesystem::path& scenePath)
{
    return std::format("\"{}\" has lines that did not apply and that a save does not keep. A backup would lose them too, "
                       "so autosave writes none, and the unsaved changes of this scene have no backup now. Save the "
                       "scene, or save it under a new name, and autosave starts again. The Log panel lists each line "
                       "and how to fix it.",
                       PathToUtf8(scenePath.filename()));
}

std::string SceneBackupWriteFailedText(const std::filesystem::path& scenePath, std::string_view reason)
{
    const std::string failure = "Autosave could not write the backup of \"" + PathToUtf8(scenePath.filename())
                                + "\", so its unsaved changes have no backup now. ";
    if (reason.empty())
        return failure + "Save the scene to keep them. The Log holds the reason. Autosave tries again at each "
                         "interval, but it backs up no change while the reason lasts.";
    return failure + "Reason: " + std::string(reason)
           + ". If that reason also stops a save, repair it first. Then save the scene. The Log holds more. Autosave "
             "tries again at each interval, but it backs up no change while the reason lasts.";
}

std::string SceneBackupMissesTerrainText(const std::filesystem::path& scenePath,
                                         const std::filesystem::path& terrainFile)
{
    const std::string terrain = FileSystem::IsNameTaken(terrainFile)
                                    ? std::format("the terrain file \"{}\"", PathToUtf8(terrainFile.filename()))
                                    : "terrain that has no file";
    return std::format("Autosave could not write its copy of {}, so the last terrain changes of \"{}\" have no backup "
                       "now. Save the scene to keep them. The Log holds the reason. Autosave tries again at each "
                       "interval.",
                       terrain, PathToUtf8(scenePath.filename()));
}

std::string SceneBackupMissesSculptText(const std::filesystem::path& scenePath,
                                        std::span<const NamedSculptBackupGap> terrains)
{
    std::string all;
    std::string savable;
    for (const NamedSculptBackupGap& terrain : terrains)
    {
        AppendQuotedName(all, terrain.Name);
        if (terrain.Gap != SculptBackupGap::FileOfSubscene)
            AppendQuotedName(savable, terrain.Name);
    }
    std::string reasons;
    for (const SculptBackupGap gap : {SculptBackupGap::FileOfAnotherPlanet, SculptBackupGap::SavedFilesNotKnown,
                                      SculptBackupGap::FileOfSubscene})
    {
        std::string names;
        for (const NamedSculptBackupGap& terrain : terrains)
            if (terrain.Gap == gap)
                AppendQuotedName(names, terrain.Name);
        if (!names.empty())
            reasons += SculptBackupGapText(gap, names);
    }
    if (!savable.empty())
        reasons += std::format("Save the scene to keep the strokes on {0}. Until then, a crash can lose all strokes on "
                               "{0} since your last save. ",
                               savable);
    return std::format("The backup of \"{}\" does not have the last terrain strokes of {}. {}Autosave still backs up "
                       "the other objects of the scene.",
                       PathToUtf8(scenePath.filename()), all, reasons);
}

std::optional<std::filesystem::file_time_type> WriteTimeOf(const std::filesystem::path& file)
{
    const std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(file);
    if (!facts)
        return std::nullopt;
    return std::filesystem::file_time_type(std::filesystem::file_time_type::duration(facts->WriteTime));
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
    return OwnBackupFolderFor(scenePath) / StagedPayloadName(payloadGuid, livePayloadPath);
}

void RemoveSupersededStagedPayload(const std::filesystem::path& scenePath, const GUID& payloadGuid,
                                   const std::filesystem::path& livePayloadPath)
{
    // A claim that could not move the folder leaves the copy in the folder with an earlier GUID of the scene.
    const std::filesystem::path folder = SceneBackupFolderFor(scenePath);
    const std::filesystem::path staged = folder / StagedPayloadName(payloadGuid, livePayloadPath);
    if (!FileSystem::IsNameTaken(staged) || !IsBackupOf(folder, scenePath))
        return;
    RemoveSupersededCopy(scenePath, staged, livePayloadPath);
}

void RemoveSupersededStagedPayloads(const std::filesystem::path& scenePath,
                                    std::span<const std::filesystem::path> kept)
{
    for (const std::filesystem::path& staged : ScanForSceneRecovery(scenePath).StagedPayloads)
        if (std::ranges::find(kept, staged) == kept.end())
            RemoveSupersededCopy(scenePath, staged, scenePath);
}

static void LogUnreadBackupStays(const SceneRecoveryScan& scan)
{
    Logger::Log::Warning("Scene backup: the backup in {} does not open or read now, so it stays. The next open of {} "
                         "offers it.",
                         PathToUtf8(scan.Folder), PathToUtf8(scan.ScenePath));
}

// True when the backup of `scan`, which does not read now, is still the file `written`. Else it stays, and the log says
// so. No open offers a backup that has the mark already.
static bool IsUnreadBackupOfDocument(const SceneRecoveryScan& scan, const std::optional<WrittenSceneBackup>& written)
{
    if (written && FileSystem::ReadFileFacts(scan.BackupScenePath) == written->Facts)
        return true;
    if (!IsMarkedSuperseded(scan.BackupScenePath))
        LogUnreadBackupStays(scan);
    return false;
}

static void MarkUnreadBackupScene(const SceneRecoveryScan& scan)
{
    if (const std::error_code markError = MarkSuperseded(scan.BackupScenePath))
        Logger::Log::Warning("Scene backup: {} does not open or read now, and it was not marked as discarded ({}), so "
                             "the next open offers it again. Then answer Discard.",
                             PathToUtf8(scan.BackupScenePath), FileSystem::SystemReason(markError));
}

std::optional<WrittenSceneBackup> FindWrittenSceneBackup(const std::filesystem::path& file, std::size_t size)
{
    std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(file);
    if (!facts || std::cmp_not_equal(facts->Size, size))
        return std::nullopt;
    const std::filesystem::file_time_type::duration time(facts->WriteTime);
    if (time == std::chrono::floor<std::chrono::milliseconds>(time))
        return std::nullopt;
    return WrittenSceneBackup{.File = file, .Facts = std::move(*facts)};
}

void MarkWrittenSceneBackup(const WrittenSceneBackup& written)
{
    const std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(written.File);
    if (facts != written.Facts)
    {
        if (facts && !IsMarkedSuperseded(written.File))
            Logger::Log::Warning("Scene backup: {} is not the file that this editor wrote last, so it stays. The next "
                                 "open of its scene offers it.",
                                 PathToUtf8(written.File));
        return;
    }
    if (const std::error_code markError = MarkSuperseded(written.File))
        Logger::Log::Warning("Scene backup: all changes in {} are in the saved scene, but the file was not marked "
                             "({}). If the next open offers it, answer Discard.",
                             PathToUtf8(written.File), FileSystem::SystemReason(markError));
}

void RemoveSupersededSceneBackup(const std::filesystem::path& scenePath,
                                 const std::optional<WrittenSceneBackup>& written)
{
    const SceneRecoveryScan scan = ScanForSceneRecovery(scenePath);
    const std::filesystem::path& backup = scan.BackupScenePath;
    if (backup.empty())
        return;
    if (scan.NotReadNow)
    {
        if (IsUnreadBackupOfDocument(scan, written))
            MarkUnreadBackupScene(scan);
        return;
    }
    if (const SupersededFile left = RemoveOrMarkSuperseded(backup); left.MarkError)
        Logger::Log::Warning("Scene backup: {} stays after the save of {} ({}), and it was not marked as older than "
                             "the saved file ({}). If the next open offers autosaved changes, answer Discard to keep the "
                             "saved file.",
                             PathToUtf8(backup), PathToUtf8(scenePath), FileSystem::SystemReason(left.RemoveError),
                             FileSystem::SystemReason(left.MarkError));
}

bool RecordSceneInBackupManifest(const std::filesystem::path& scenePath, const std::string& documentId,
                                 const std::optional<std::vector<GUID>>& savedLayers, bool anotherSceneAtPath,
                                 const std::optional<AssetFileContent>& sceneFile)
{
    // A manifest that does not read is not written over: ClaimSceneBackupFolder moves its folder aside, or keeps it
    // when the manifest did not open now.
    const std::filesystem::path folder = SceneBackupFolderFor(scenePath);
    std::optional<nlohmann::json> manifest = ManifestToWrite(folder);
    if (!manifest)
        return false;
    std::optional<std::vector<GUID>> joined = SavedLayersOf(*manifest);
    // An owner that did not say it leaves it not known: this document knows only what it saw itself.
    if (anotherSceneAtPath || ManifestOwner(*manifest).empty() || manifest->contains(kAnotherSceneAtPathKey))
        (*manifest)[kAnotherSceneAtPathKey] = anotherSceneAtPath;
    (*manifest)["document"] = documentId;
    if (!savedLayers)
        joined.reset();
    if (joined)
        for (const GUID& layer : *savedLayers)
            if (std::ranges::find(*joined, layer) == joined->end())
                joined->push_back(layer);
    SetSavedLayers(*manifest, documentId, joined);
    if (!manifest->contains(kSceneFileKey))
        SetSceneFile(*manifest, sceneFile);
    return WriteManifest(folder, scenePath, std::move(*manifest));
}

void RecordMovedScenes(std::span<const std::vector<AssetRename>> reports)
{
    if (std::ranges::all_of(reports, &std::vector<AssetRename>::empty))
        return;
    for (const std::filesystem::path& folder : ListBackupFolders())
    {
        if (IsMovedAsideFolder(folder))
            continue;
        std::optional<nlohmann::json> manifest = ReadManifest(folder).Manifest;
        const std::filesystem::path recorded =
            manifest ? PathFromRecordedText(ManifestText(*manifest, "scene", "path")) : std::filesystem::path{};
        if (recorded.empty())
            continue;
        if (AnotherSceneAtPathOf(*manifest).value_or(false))
            continue;
        // Another editor can have recorded a move before this one. A rename keeps the write time of the file. An update
        // by version control makes a new file, and there the GUID says which scene is at the path.
        const std::string recordedFile = ManifestText(*manifest, "scene", "file");
        const bool isFileAtRecordedPath = !recordedFile.empty() && recordedFile == SceneFileStamp(recorded);
        const std::string sceneId = ManifestText(*manifest, "scene", "id");
        std::filesystem::path scene = recorded;
        bool isReplaced = false;
        for (const std::vector<AssetRename>& report : reports)
        {
            const auto leaves = std::ranges::find_if(report, [&scene](const AssetRename& file)
                                                     { return IsSameScene(scene, file.OldPath); });
            const auto lands = std::ranges::find_if(report, [&scene](const AssetRename& file)
                                                    { return IsSameScene(scene, file.NewPath); });
            if (lands != report.end() && lands->IsFromDatabase && EqualsIgnoreCase(sceneId, lands->Guid.ToString()))
                continue;
            if (leaves != report.end())
            {
                if (leaves->IsFromDatabase || scene != recorded || !isFileAtRecordedPath)
                    scene = leaves->NewPath;
                continue;
            }
            isReplaced = lands != report.end() && (lands->IsFromDatabase || !isFileAtRecordedPath);
            if (isReplaced)
                break;
        }
        if (isReplaced)
            MoveReplacedSceneAside(folder, recorded);
        else if (scene != recorded)
            WriteManifest(folder, scene, std::move(*manifest));
    }
}

bool RecordWrittenBackupScene(const std::filesystem::path& scenePath, const std::string& identity,
                              const std::optional<AssetFileContent>& sceneFile)
{
    const std::filesystem::path folder = SceneBackupFolderFor(scenePath);
    std::optional<nlohmann::json> manifest = ManifestToWrite(folder);
    if (!manifest)
        return false;
    if (EqualsIgnoreCase(ManifestText(*manifest, "scene", "id"), identity) && SceneFileOf(*manifest) == sceneFile)
        return true;
    (*manifest)["scene"] = {{"id", identity}};
    SetSceneFile(*manifest, sceneFile);
    return WriteManifest(folder, scenePath, std::move(*manifest));
}

bool RecordSavedLayers(const std::filesystem::path& scenePath, const std::string& documentId,
                       const std::optional<std::vector<GUID>>& savedLayers)
{
    const std::filesystem::path folder = SceneBackupFolderFor(scenePath);
    std::optional<nlohmann::json> manifest = ReadManifest(folder).Manifest;
    if (!manifest || ManifestOwner(*manifest) != documentId)
        return false;
    if (SavedLayersOf(*manifest) == savedLayers)
        return true;
    SetSavedLayers(*manifest, documentId, savedLayers);
    return WriteManifest(folder, scenePath, std::move(*manifest));
}

std::optional<std::vector<GUID>> ReadSavedLayers(const std::filesystem::path& backupFolder,
                                                 const std::filesystem::path& scenePath)
{
    const std::optional<nlohmann::json> manifest = ReadManifest(backupFolder).Manifest;
    std::optional<std::vector<GUID>> layers;
    if (manifest)
        layers = SavedLayersOf(*manifest);
    if (!layers)
        Logger::Log::Warning("Scene recovery: the backup of '{}' does not say which planet sculpts the saved scene has. "
                             "Until the next save, autosave does not back up a changed sculpt of a planet that came "
                             "with a subscene, and that save writes the changed sculpt of each other planet to a new "
                             "file.",
                             PathToUtf8(scenePath));
    return layers;
}

bool RecordSceneBackupAge(const std::filesystem::path& scenePath, const std::string& documentId, bool older)
{
    const std::filesystem::path folder = SceneBackupFolderFor(scenePath);
    ManifestRead read = ReadManifest(folder);
    if (!read.Manifest)
        return !read.NotReadNow;
    nlohmann::json& manifest = *read.Manifest;
    if (ManifestOwner(manifest) != documentId || IsOlderThanLastChanges(manifest) == older)
        return true;
    if (older)
        manifest[kOlderThanLastChangesKey] = true;
    else
        manifest.erase(kOlderThanLastChangesKey);
    return WriteManifest(folder, scenePath, std::move(manifest));
}

bool ClaimSceneBackupFolder(const std::filesystem::path& scenePath, const std::string& documentId, bool openedFromDisk,
                            bool* manifestDoesNotOpen)
{
    if (!FreeOwnBackupFolder(scenePath, manifestDoesNotOpen))
        return false;
    const std::filesystem::path folder = SceneBackupFolderFor(scenePath);
    const ManifestRead read = ReadManifest(folder);
    // A manifest that did not open now can be this document's: the folder stays, and the next claim reads again.
    if (read.NotReadNow)
    {
        if (manifestDoesNotOpen)
            *manifestDoesNotOpen = true;
        return false;
    }
    // Work without a manifest can be another document's. The open of a scene asked about the work in its folder, and
    // its save deletes what is there.
    if (read.IsMissing && openedFromDisk)
        return MoveToOwnBackupFolder(folder, scenePath);
    if (read.IsMissing)
    {
        const SceneRecoveryScan scan = ScanForSceneRecovery(scenePath);
        // A file at the backup name that does not open now can be no backup at all, so nothing moves it. A move waits
        // for a held file, and the next write would then find an empty place.
        if (scan.NotReadNow)
            return false;
        if (scan.WorkFiles.empty())
            return MoveToOwnBackupFolder(folder, scenePath);
    }
    // A manifest that does not read can be another document's, also of a scene that this document opened.
    if (read.Manifest)
    {
        const std::string owner = ManifestOwner(*read.Manifest);
        const bool opened = openedFromDisk && !AnotherSceneAtPathOf(*read.Manifest).value_or(false);
        if (owner.empty() || owner == documentId || opened)
            return MoveToOwnBackupFolder(folder, scenePath);
    }
    // A new scene at a deleted scene's path gets that scene's GUID, so its folder too.
    if (!MoveAside(folder))
        return false;
    Logger::Log::Info("Scene backup: the autosaved changes in {} are of another document, or do not say of which one. "
                      "The folder moved aside in {}, and the next open of a scene offers what it can restore.",
                      PathToUtf8(folder), PathToUtf8(BackupsRoot()));
    return true;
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
    const std::filesystem::path folder = SceneBackupFolderFor(scenePath);
    std::optional<nlohmann::json> manifest = ManifestToWrite(folder);
    if (!manifest)
        return false;
    if (!manifest->contains("payloads") || !(*manifest)["payloads"].is_object())
        (*manifest)["payloads"] = nlohmann::json::object();
    for (const StagedZonePayload& payload : payloads)
    {
        nlohmann::json entry = {{"guid", payload.Guid.ToString()}, {"path", RecordedPathText(payload.LivePath)}};
        if (payload.LiveWriteTime)
            entry[kLiveWriteTimeKey] = static_cast<int64>(payload.LiveWriteTime->time_since_epoch().count());
        if (payload.IsNew)
            entry[kNewPayloadKey] = true;
        (*manifest)["payloads"][PathToUtf8(StagedPayloadName(payload.Guid, payload.LivePath))] = std::move(entry);
    }
    return WriteManifest(folder, scenePath, std::move(*manifest));
}

SceneRecoveryScan ScanForSceneRecovery(const std::filesystem::path& scenePath)
{
    const std::filesystem::path folder = SceneBackupFolderFor(scenePath);
    if (FileSystem::IsNameTaken(folder) && !IsBackupOf(folder, scenePath))
        return {.ScenePath = scenePath};
    return ScanBackupFolder(folder, scenePath, SceneBackupIdentityFor(scenePath));
}

// What `folder` holds for the scene of `record` that had `scenePath` before. A file that is there now is another scene.
static SceneRecoveryScan ScanOrphanFolder(const std::filesystem::path& folder, const std::filesystem::path& scenePath,
                                          const SceneRecord& record)
{
    SceneRecoveryScan scan = ScanBackupFolder(folder, scenePath, record.Id);
    if (MayBeOnDisk(scenePath))
        scan.AnotherSceneAtPath = true;
    return scan;
}

std::vector<OrphanSceneBackup> ScanForOrphanSceneBackups()
{
    std::vector<OrphanSceneBackup> orphans;
    for (const std::filesystem::path& folder : ListBackupFolders())
    {
        const SceneRecord record = SceneRecordOf(folder);
        // A restore writes a scene file only.
        const std::filesystem::path scenePath = PathFromRecordedText(record.Path);
        if (scenePath.empty() || !IsSceneFilePath(scenePath))
            continue;
        const bool pathTaken = MayBeOnDisk(scenePath);
        // The open of a scene that is on disk offers its backup.
        if (!IsMovedAsideFolder(folder) && pathTaken)
            continue;
        OrphanSceneBackup orphan;
        orphan.RecordedScenePath = record.Path;
        orphan.PathTaken = pathTaken;
        orphan.Scan = ScanOrphanFolder(folder, scenePath, record);
        if (orphan.Scan.RecoveryPending())
            orphans.push_back(std::move(orphan));
    }
    return orphans;
}

namespace
{
// Copies `source` to `wanted`, or to a free name in its folder when that name is taken, so it replaces no file. Returns
// the new file; empty when the copy fails.
std::filesystem::path MakeTerrainFile(const std::filesystem::path& source, const std::filesystem::path& wanted)
{
    std::filesystem::path file = wanted;
    if (FileSystem::IsNameTaken(wanted))
        file.replace_filename(PathFromUtf8(GUID::Generate().ToString() + PathToUtf8(wanted.extension())));
    return PublishCopy(source, file) ? file : std::filesystem::path{};
}

void ListRestoredFile(const std::filesystem::path& file)
{
    if (!Registry().RegisterAssetByPath(file).IsOk())
        Logger::Log::Warning("Scene recovery: the project does not list {}, so a scene does not show it",
                             PathToUtf8(file));
}

// Makes the file of `staged`, a payload that no save wrote: `live`, or a free name beside it. The backup scene names
// the file after the call. False, and no new file, when a write fails.
bool PromoteNewPayload(const SceneRecoveryScan& scan, const std::filesystem::path& staged,
                       const std::filesystem::path& live)
{
    // A payload before this one can have changed the text of the backup scene.
    String scene;
    if (!ReadFileTextShared(scan.BackupScenePath, scene))
        return false;
    const std::filesystem::path file = MakeTerrainFile(staged, live);
    if (file.empty())
        return false;
    const GUID named = PayloadGuidOf(staged);
    const GUID made = Registry().GetOrCreateAssetGUID(file);
    if (made != named
        && !FileSystem::ReplaceFileContents(scan.BackupScenePath,
                                            ReplaceAll(std::move(scene), QuotedGuid(named), QuotedGuid(made))))
    {
        RemoveQuiet(file);
        return false;
    }
    ListRestoredFile(file);
    return true;
}

// Why `target` leaves a staged payload in the backup; empty for a target that writes a file.
std::string_view StayReason(RestoreTarget target)
{
    switch (target)
    {
    case RestoreTarget::StaysForChangedFile:
        return "that file was saved after the autosaved changes to it began";
    case RestoreTarget::StaysWithoutScene:
        return "no save wrote that file, and only the backup scene names it, which the restore does not have";
    case RestoreTarget::LiveFile:
    case RestoreTarget::NewFile:
        break;
    }
    return {};
}

// Logs each staged payload that `plan` leaves in the backup and returns them.
std::vector<std::filesystem::path> PayloadsThatStay(const SceneRecoveryScan& scan, const RestorePlan& plan)
{
    std::vector<std::filesystem::path> stay;
    for (size_t i = 0; i < plan.Targets.size(); ++i)
    {
        const std::string_view reason = StayReason(plan.Targets[i]);
        if (reason.empty())
            continue;
        Logger::Log::Warning("Scene recovery: {} was not restored to {}: {}", PathToUtf8(scan.StagedPayloads[i]),
                             PathToUtf8(scan.LivePayloads[i]), reason);
        stay.push_back(scan.StagedPayloads[i]);
    }
    return stay;
}

// Writes the staged payloads that `plan` gives a file, each through a copy, and removes those from the backup. The
// files of a new scene are not among them: WriteAsNewScene makes those. Returns the payloads that `plan` leaves and
// those whose write failed: they stay in the backup.
std::vector<std::filesystem::path> PromoteStagedPayloads(const SceneRecoveryScan& scan, const RestorePlan& plan)
{
    std::vector<std::filesystem::path> unpromoted = PayloadsThatStay(scan, plan);
    for (size_t i = 0; i < plan.Targets.size(); ++i)
    {
        const std::filesystem::path& staged = scan.StagedPayloads[i];
        const std::filesystem::path& live = scan.LivePayloads[i];
        const bool isNew = plan.Targets[i] == RestoreTarget::NewFile;
        if (isNew ? plan.AsNewScene : plan.Targets[i] != RestoreTarget::LiveFile)
            continue;
        if (!(isNew ? PromoteNewPayload(scan, staged, live) : PublishCopy(staged, live)))
        {
            Logger::Log::Warning("Scene recovery: promote {} -> {} failed", PathToUtf8(staged), PathToUtf8(live));
            unpromoted.push_back(staged);
            continue;
        }
        std::filesystem::path extendedStaged;
        std::error_code removeError;
        if (!std::filesystem::remove(FileSystem::SystemPathOf(staged, extendedStaged), removeError) && removeError)
            Logger::Log::Warning("Scene recovery: could not remove {} after its payload was restored ({})",
                                 PathToUtf8(staged), removeError.message());
    }
    return unpromoted;
}

// The file that has the terrain `payload` for a restore of `scan`: its staged payload, also one without a known live
// file, else the file that the project lists. Empty for an asset that is no terrain file, and for a file that is gone.
std::filesystem::path TerrainFileFor(const SceneRecoveryScan& scan, const GUID& payload, std::filesystem::path& outName)
{
    for (size_t i = 0; i < scan.StagedPayloads.size(); ++i)
    {
        if (PayloadGuidOf(scan.StagedPayloads[i]) != payload)
            continue;
        outName = scan.LivePayloads[i].filename();
        return scan.StagedPayloads[i];
    }
    for (const std::filesystem::path& staged : scan.UnplacedPayloads)
    {
        outName = staged.stem();
        if (PayloadGuidOf(staged) == payload && IsPayloadFile(outName))
            return staged;
    }
    const std::filesystem::path listed = ListedFileOf(payload);
    outName = listed.filename();
    return IsPayloadFile(listed) && MayBeOnDisk(listed) ? listed : std::filesystem::path{};
}

struct TerrainCopy
{
    std::filesystem::path Source;
    std::filesystem::path File;
};

struct NewSceneTerrain
{
    std::vector<TerrainCopy> Copies;
    bool MissesFile = false; // the scene names a terrain file that is not on the disk
};

// The extension of the terrain file that a line of `sceneText` names, where `quote` is the start of its value. Empty
// when the line names no terrain file.
std::string_view TerrainExtensionAt(std::string_view sceneText, size_t quote)
{
    const size_t lineStart = sceneText.rfind('\n', quote) + 1; // 0 in the first line
    std::string_view field = TrimWhitespaceView(sceneText.substr(lineStart, quote - lineStart));
    if (!field.ends_with('='))
        return {};
    field.remove_suffix(1);
    return Scene::TerrainFileExtensionOfSceneField(TrimWhitespaceView(field));
}

// Copies each terrain file that `sceneText` names into `folder`, with its staged changes, and puts the GUIDs of the
// copies into the text. `made` gets the copies. In a scene beside the one of `scan`, a file that is gone gets a GUID
// of its own too: it can come back, and a save must not write into it then. False when one copy fails.
bool GiveSceneItsOwnTerrain(const SceneRecoveryScan& scan, const std::filesystem::path& folder, std::string& sceneText,
                            NewSceneTerrain& made)
{
    const size_t guidLength = GUID::Null().ToString().size();
    const bool isBesideScene = folder != SceneZonesFolderFor(scan.ScenePath);
    // By the GUID in the text.
    FlatMap<GUID, GUID> copies;
    for (size_t quote = sceneText.find('"'); quote != std::string::npos; quote = sceneText.find('"', quote + 1))
    {
        const size_t end = quote + 1 + guidLength;
        if (end >= sceneText.size() || sceneText[end] != '"')
            continue;
        const std::string_view extension = TerrainExtensionAt(sceneText, quote);
        const GUID named(sceneText.substr(quote + 1, guidLength));
        if (extension.empty() || named.IsNull())
            continue;
        if (!copies.Find(named))
        {
            std::filesystem::path name;
            const std::filesystem::path source = TerrainFileFor(scan, named, name);
            GUID copy = named;
            if (!source.empty())
            {
                const std::filesystem::path file = MakeTerrainFile(source, folder / name);
                if (file.empty())
                {
                    Logger::Log::Warning("Scene recovery: {} was not copied into {}", PathToUtf8(source),
                                         PathToUtf8(folder));
                    return false;
                }
                made.Copies.push_back({source, file});
                copy = Registry().GetOrCreateAssetGUID(file);
            }
            else
            {
                made.MissesFile = true;
                if (isBesideScene)
                    copy = Registry().GetOrCreateAssetGUID(
                        folder / PathFromUtf8(std::format("{}{}", named.ToString(), extension)));
            }
            copies.InsertOrAssign(named, copy);
        }
        sceneText.replace(quote + 1, guidLength, copies.Find(named)->ToString());
    }
    return true;
}

// Writes the backup of `scan` as a scene of its own: at the path of the scene when no file is there, else at a free
// name beside it. Its terrain files are its own too, so a later save of it changes no file of another scene; `made`
// gets them. Empty, and no new file, when a write fails.
std::filesystem::path WriteAsNewScene(const SceneRecoveryScan& scan, const RestorePlan& plan,
                                      NewSceneTerrain& made)
{
    const std::filesystem::path scenePath =
        MayBeOnDisk(scan.ScenePath) ? FreeRecoveredPath(scan.ScenePath) : scan.ScenePath;
    const std::filesystem::path terrainFolder = SceneZonesFolderFor(scenePath);
    const bool makesFolder = !FileSystem::IsNameTaken(terrainFolder);
    std::string text = plan.SceneText;
    if (!GiveSceneItsOwnTerrain(scan, terrainFolder, text, made) || !FileSystem::ReplaceFileContents(scenePath, text))
    {
        Logger::Log::Warning("Scene recovery: the scene {} was not written", PathToUtf8(scenePath));
        for (const TerrainCopy& copy : made.Copies)
            RemoveQuiet(copy.File);
        if (makesFolder)
            RemoveQuiet(terrainFolder);
        return {};
    }
    for (const TerrainCopy& copy : made.Copies)
        ListRestoredFile(copy.File);
    ListRestoredFile(scenePath);
    return scenePath;
}

// The first free name of a kept folder for the scene (KeepSceneBackup), and one with a GUID when none is free.
std::filesystem::path FreeKeptFolderFor(const std::filesystem::path& scenePath)
{
    constexpr int kLastNumber = 999;
    std::filesystem::path kept;
    for (int number = 1; number <= kLastNumber; ++number)
    {
        kept = OwnBackupFolderFor(scenePath);
        kept += number == 1 ? std::string(kKeptSuffix) : std::format("{}-{}", kKeptSuffix, number);
        if (!FileSystem::IsNameTaken(kept))
            return kept;
    }
    kept = OwnBackupFolderFor(scenePath);
    kept += std::format("{}-{}", kKeptSuffix, GUID::Generate().ToString());
    return kept;
}

// True when `left` has a payload for a new terrain file, which only the backup scene names.
bool MissesNewFile(const SceneRecoveryScan& scan, const RestorePlan& plan,
                   const std::vector<std::filesystem::path>& left)
{
    for (size_t i = 0; i < plan.Targets.size(); ++i)
        if (plan.Targets[i] == RestoreTarget::NewFile && IsIn(left, scan.StagedPayloads[i]))
            return true;
    return false;
}

// Moves the staged payloads of `left` that a later restore can still bring back to a kept folder of their own: the open
// gives the folder of `scan` to autosave. A payload that no save wrote takes a copy of the backup scene with it,
// because only that scene names it. Returns the folders that have the payloads now: also the one of `scan` when a
// payload did not move; that one is the last. The log says why.
std::vector<std::filesystem::path> KeepUnrestoredPayloads(const SceneRecoveryScan& scan, const RestorePlan& plan,
                                                          const std::vector<std::filesystem::path>& left)
{
    const std::filesystem::path kept = FreeKeptFolderFor(scan.ScenePath);
    std::optional<nlohmann::json> manifest = ReadManifest(scan.Folder).Manifest;
    if (!manifest || !WriteManifest(kept, scan.ScenePath, std::move(*manifest))
        || (MissesNewFile(scan, plan, left) && !PublishCopy(scan.BackupScenePath, kept / kBackupSceneName)))
    {
        RemoveQuiet(kept / kManifestName);
        RemoveQuiet(kept);
        Logger::Log::Warning("Scene recovery: the folder {} was not written, so what was not restored stays in {}",
                             PathToUtf8(kept), PathToUtf8(scan.Folder));
        return {scan.Folder};
    }
    bool isMoved = false;
    bool stays = false;
    for (size_t i = 0; i < plan.Targets.size(); ++i)
    {
        const std::filesystem::path& staged = scan.StagedPayloads[i];
        if (!IsIn(left, staged) || plan.Targets[i] == RestoreTarget::StaysWithoutScene)
            continue;
        const std::filesystem::path target = kept / staged.filename();
        std::filesystem::path extendedFrom;
        std::filesystem::path extendedTo;
        std::error_code ec;
        if (FileSystem::RenameWithRetry(FileSystem::SystemPathOf(staged, extendedFrom),
                                        FileSystem::SystemPathOf(target, extendedTo), {}, ec))
        {
            isMoved = true;
            continue;
        }
        stays = true;
        Logger::Log::Warning("Scene recovery: {} was not moved to {} ({})", PathToUtf8(staged), PathToUtf8(kept),
                             FileSystem::SystemReason(ec));
    }
    std::vector<std::filesystem::path> folders;
    if (isMoved)
        folders.push_back(kept);
    if (stays)
        folders.push_back(scan.Folder);
    return folders;
}

// True when a payload of `left` has another target than StaysWithoutScene.
bool CanRestoreLater(const SceneRecoveryScan& scan, const RestorePlan& plan,
                     const std::vector<std::filesystem::path>& left)
{
    for (size_t i = 0; i < plan.Targets.size(); ++i)
        if (plan.Targets[i] != RestoreTarget::StaysWithoutScene && IsIn(left, scan.StagedPayloads[i]))
            return true;
    return false;
}

// True when a second restore of a backup without a scene can bring back a payload of `left`, or when no payload of it
// waits for its changed file: then only a discard helps, and the prompt says so (StrokesNotRestorableText).
bool AsksAboutStrokesAgain(const SceneRecoveryScan& scan, const RestorePlan& plan,
                           const std::vector<std::filesystem::path>& left)
{
    bool waitsForChangedFile = false;
    for (size_t i = 0; i < plan.Targets.size(); ++i)
    {
        if (!IsIn(left, scan.StagedPayloads[i]))
            continue;
        if (plan.Targets[i] == RestoreTarget::StaysForChangedFile)
            waitsForChangedFile = true;
        else if (plan.Targets[i] != RestoreTarget::StaysWithoutScene)
            return true;
    }
    return !waitsForChangedFile;
}

// Moves a backup folder of `scenePath` to the first free kept name. Returns the kept folder, or an empty path with a
// line in the log when it did not move.
std::filesystem::path MoveToKeptFolder(const std::filesystem::path& folder, const std::filesystem::path& scenePath)
{
    const std::filesystem::path kept = FreeKeptFolderFor(scenePath);
    std::error_code ec;
    if (MoveBackupFolder(folder, kept, ec))
        return kept;
    Logger::Log::Warning("Scene backup: the backup in {} was not moved to {} ({}), so it is not kept",
                         PathToUtf8(folder), PathToUtf8(kept), FileSystem::SystemReason(ec));
    return {};
}

// The folder of what a restore left in the backup of `scan`: a kept folder, or the folder of the scan when that is the
// scene's own one and did not move.
std::filesystem::path KeepRestOfBackup(const SceneRecoveryScan& scan)
{
    if (IsKeptBackupFolder(scan.Folder))
        return scan.Folder;
    const std::filesystem::path kept = MoveToKeptFolder(scan.Folder, scan.ScenePath);
    return kept.empty() ? scan.Folder : kept;
}

// Deletes the backup of `scan` after a restore wrote it to other files, except the staged payloads `left` and the
// unplaced ones that no new scene has. Without `left` those go to a kept folder: they wait for no question, and nothing
// deletes them there.
void EndRestoredBackup(const SceneRecoveryScan& scan, const RestorePlan& plan,
                       const std::vector<std::filesystem::path>& left)
{
    // Only its backup scene says for which scene such a folder is, so without it no question offers `left` again.
    if (!left.empty() && scan.PlacedByName && IsMovedAsideFolder(scan.Folder))
        return;
    std::string stay;
    for (const std::filesystem::path& unplaced : scan.UnplacedPayloads)
    {
        if (IsUnplacedTerrainOfScene(plan, unplaced))
            DeleteBackupFile(unplaced);
        else
            AppendQuotedName(stay, PathToUtf8(unplaced.filename()));
    }
    if (!left.empty())
    {
        for (const std::filesystem::path& staged : scan.StagedPayloads)
            if (!IsIn(left, staged))
                DeleteBackupFile(staged);
        DeleteBackupFile(scan.BackupScenePath);
        return;
    }
    SceneRecoveryScan ended = scan;
    ended.UnplacedPayloads.clear();
    DiscardSceneBackups(ended);
    if (!stay.empty())
        Logger::Log::Warning("Scene recovery: the project lists no terrain file for these staged files, and the backup "
                             "scene does not name them, so they were not restored. They stay in {}: {}",
                             PathToUtf8(KeepRestOfBackup(scan)), stay);
}

// The sentences about the staged payloads `left` that a restore did not bring back and that are in `folders` now. Empty
// when there are none.
std::string UnrestoredPayloadsText(const SceneRecoveryScan& scan, const RestorePlan& plan,
                                   const std::vector<std::filesystem::path>& left,
                                   const std::vector<std::filesystem::path>& folders)
{
    const std::string changed = FilesWithTarget(scan, plan, RestoreTarget::StaysForChangedFile);
    std::string failed;
    std::string text;
    for (size_t i = 0; i < plan.Targets.size(); ++i)
    {
        if (!IsIn(left, scan.StagedPayloads[i]))
            continue;
        if (plan.Targets[i] == RestoreTarget::StaysWithoutScene)
            text = "Some strokes on terrain that had no file yet did not come back: the backup scene does not have "
                   "this terrain. ";
        else if (plan.Targets[i] != RestoreTarget::StaysForChangedFile)
            AppendQuotedName(failed, RecordedPathText(scan.LivePayloads[i]));
    }
    if (!changed.empty())
        text += std::format("These terrain files were saved after the autosaved changes to them began, so the restore "
                            "did not write over them: {}. ",
                            changed);
    if (!failed.empty())
        text += std::format("The autosaved changes to these terrain files were not restored: {}. The Log holds the "
                            "reason. ",
                            failed);
    if (changed.empty() && failed.empty())
        return text;
    std::string names;
    for (const std::filesystem::path& folder : folders)
        AppendQuotedName(names, PathToUtf8(folder));
    return text
           + std::format("The autosaved changes to them are kept in the {} {}. The next open of \"{}\" offers them "
                         "again.",
                         folders.size() == 1 ? "folder" : "folders", names, PathToUtf8(scan.ScenePath.filename()));
}
} // namespace

void DiscardSceneBackups(const SceneRecoveryScan& scan)
{
    for (const auto& staged : scan.StagedPayloads)
        DeleteBackupFile(staged);
    std::string unplaced;
    for (const auto& staged : scan.UnplacedPayloads)
    {
        if (DeleteBackupFile(staged))
            AppendQuotedName(unplaced, PathToUtf8(staged.filename()));
    }
    for (const auto& superseded : scan.SupersededPayloads)
    {
        if (DeleteBackupFile(superseded))
            Logger::Log::Info("Scene recovery: deleted {}, an autosave copy that the open did not offer",
                              PathToUtf8(superseded.filename()));
    }
    if (!unplaced.empty())
        Logger::Log::Warning("Scene recovery: the manifest in {} does not read and the project lists no live file for "
                             "these staged files, so they are deleted: {}",
                             PathToUtf8(scan.Folder), unplaced);
    if (!scan.BackupScenePath.empty())
        DeleteBackupFile(scan.BackupScenePath);
    if (scan.Folder.empty())
        return;
    RemoveQuiet(scan.Folder / kManifestName);
    // Every writer in the folder writes through a temporary sibling (FileSystem::MakeTemporarySiblingPath).
    FileSystem::RemoveOrphanedTemporaryFiles(scan.Folder, {});
    // A file that is not this scene's backup keeps the folder.
    RemoveQuiet(scan.Folder);
}

void EndSceneBackup(const SceneRecoveryScan& scan)
{
    if (!scan.PlacedByName || scan.WorkFiles.empty())
    {
        DiscardSceneBackups(scan);
        return;
    }
    Logger::Log::Warning("Scene backup: no manifest says which document wrote the autosaved changes in {}, so they "
                         "stay. The next open of {} offers what it can restore.",
                         PathToUtf8(scan.Folder), PathToUtf8(scan.ScenePath));
}

void EndBackupAtCleanClose(const SceneRecoveryScan& scan, const std::string& documentId,
                           const std::optional<WrittenSceneBackup>& written)
{
    if (!scan.NotReadNow)
    {
        EndSceneBackup(scan);
        return;
    }
    // Another document can stage strokes beside the backup scene of this one, and then write no scene.
    if (!scan.StagedPayloads.empty() && scan.DocumentId != documentId)
    {
        LogUnreadBackupStays(scan);
        return;
    }
    if (!IsUnreadBackupOfDocument(scan, written))
        return;
    for (const std::filesystem::path& staged : scan.StagedPayloads)
        DeleteBackupFile(staged);
    MarkUnreadBackupScene(scan);
}

void DiscardBackupsOfDocument(const std::string& documentId, const std::filesystem::path& openedFolder)
{
    if (documentId.empty())
        return;
    for (const std::filesystem::path& folder : ListBackupFolders())
    {
        const std::optional<nlohmann::json> manifest = ReadManifest(folder).Manifest;
        if (folder == openedFolder || !manifest || ManifestOwner(*manifest) != documentId)
            continue;
        const SceneRecord scene = SceneRecordOf(folder);
        DiscardSceneBackups(ScanBackupFolder(folder, PathFromRecordedText(scene.Path), scene.Id));
    }
}

void DiscardLeftBackups(const std::filesystem::path& scenePath, const std::string& documentId)
{
    if (documentId.empty())
        return;
    const std::filesystem::path current = SceneBackupFolderFor(scenePath);
    for (const std::filesystem::path& folder : ListBackupFolders())
    {
        const std::optional<nlohmann::json> manifest = ReadManifest(folder).Manifest;
        if (!manifest || ManifestOwner(*manifest) != documentId)
            continue;
        // A left folder can still have the folder name of the scene.
        if (folder != current || !IsBackupOf(folder, scenePath) || AnotherSceneAtPathOf(*manifest).value_or(false))
            DiscardSceneBackups(ScanBackupFolder(folder, scenePath, SceneRecordOf(folder).Id));
    }
}

bool KeepSceneBackup(const SceneRecoveryScan& scan)
{
    return !MoveToKeptFolder(scan.Folder, scan.ScenePath).empty();
}

bool IsKeptBackupFolder(const std::filesystem::path& folder)
{
    const std::string suffix = PathToUtf8(folder.extension());
    return suffix == kKeptSuffix || suffix.starts_with(std::string(kKeptSuffix) + "-");
}

SceneRecoveryScan ScanSceneBackupFolder(const std::filesystem::path& folder, const std::filesystem::path& scenePath)
{
    if (FileSystem::IsNameTaken(folder) && IsBackupOf(folder, scenePath))
        return ScanBackupFolder(folder, scenePath, SceneBackupIdentityFor(scenePath));
    SceneRecoveryScan none;
    none.ScenePath = scenePath;
    return none;
}

bool HoldsStrokesForLater(const SceneRecoveryScan& scan)
{
    return CanRestoreLater(scan, PlanRestore(scan), scan.StagedPayloads);
}

std::vector<SceneRecoveryScan> ScanKeptSceneBackups(const std::filesystem::path& scenePath)
{
    const std::string identity = SceneBackupIdentityFor(scenePath);
    std::vector<std::pair<std::filesystem::file_time_type, SceneRecoveryScan>> kept;
    for (const std::filesystem::path& candidate : ListBackupFolders())
    {
        if (!IsKeptBackupFolder(candidate) || !IsBackupOf(candidate, scenePath))
            continue;
        SceneRecoveryScan scan = ScanBackupFolder(candidate, scenePath, identity);
        if (scan.RecoveryPending() && !scan.AnotherSceneAtPath.value_or(false))
            kept.emplace_back(scan.BackupTime.value_or(std::filesystem::file_time_type::min()), std::move(scan));
    }
    std::ranges::sort(kept, std::ranges::greater{}, &decltype(kept)::value_type::first);
    std::vector<SceneRecoveryScan> scans;
    for (auto& [time, scan] : kept)
        scans.push_back(std::move(scan));
    return scans;
}

void MoveReplacedSceneBackupsAside(const std::filesystem::path& scenePath)
{
    for (const std::filesystem::path& folder : ListBackupFolders())
    {
        if (IsMovedAsideFolder(folder) || !IsSameScene(SceneOfBackup(folder), scenePath))
            continue;
        const std::optional<nlohmann::json> manifest = ReadManifest(folder).Manifest;
        if (manifest && AnotherSceneAtPathOf(*manifest).value_or(false))
            MoveReplacedSceneAside(folder, scenePath);
    }
}

void MoveKeptSceneBackupsAside(const std::filesystem::path& scenePath)
{
    for (const std::filesystem::path& folder : ListBackupFolders())
    {
        // ScanForOrphanSceneBackups offers no folder that names no scene, so such a folder stays.
        if (IsKeptBackupFolder(folder) && IsSameScene(SceneOfBackup(folder), scenePath))
            MoveReplacedSceneAside(folder, scenePath);
    }
}

bool ReturnKeptSceneBackup(const SceneRecoveryScan& kept)
{
    if (!FreeOwnBackupFolder(kept.ScenePath))
        return false;
    // A save leaves the folder without work until the scene closes, and a crash can come before that. A backup scene that
    // does not open now is work too, so the disk says whether it is there.
    if (const std::filesystem::path backupScene = SceneBackupPathFor(kept.ScenePath);
        !FileSystem::IsNameTaken(backupScene) || IsMarkedSuperseded(backupScene))
    {
        const SceneRecoveryScan own = ScanForSceneRecovery(kept.ScenePath);
        if (own.StagedPayloads.empty() && own.UnplacedPayloads.empty())
            DiscardSceneBackups(own);
    }
    const std::filesystem::path folder = SceneBackupFolderFor(kept.ScenePath);
    if (FileSystem::IsNameTaken(folder))
    {
        Logger::Log::Warning("Scene backup: the restored backup stays in '{}', because the scene's backup folder '{}' "
                             "is on disk. The next open of the scene offers it again, also after a save.",
                             PathToNativeUtf8(kept.Folder), PathToNativeUtf8(folder));
        return false;
    }
    std::error_code ec;
    if (!MoveBackupFolder(kept.Folder, folder, ec))
    {
        Logger::Log::Warning("Scene backup: the restored backup stays in '{}', because the move to '{}' failed ({}). "
                             "The next open of the scene offers it again, also after a save.",
                             PathToNativeUtf8(kept.Folder), PathToNativeUtf8(folder), ec.message());
        return false;
    }
    return true;
}

namespace
{
// The notice after a restore that wrote the backup of `scan` as the scene `newScene` and left `left` in the backup. It
// says which scene has the later ground of a terrain file that was saved after the changes began, and which files of
// subscenes changed.
std::string NewSceneNotice(const SceneRecoveryScan& scan, const RestorePlan& plan,
                           const std::filesystem::path& newScene, const std::vector<std::filesystem::path>& left)
{
    const std::string scene = PathToUtf8(scan.ScenePath.filename());
    const std::string later = FilesWithTarget(scan, plan, RestoreTarget::NewFile, &scan.ChangedLivePayloads);
    std::string text;
    if (newScene == scan.ScenePath)
    {
        // The scene file went away, so the new scene is at its path, and no scene shows the later ground.
        text = std::format("The file of \"{}\" was gone. The autosaved changes are now the scene at that path, with "
                           "terrain files of its own.",
                           scene);
        if (!later.empty())
            text += std::format(" The ground that was saved later stays in {}.", later);
    }
    else
    {
        text = std::format("The autosaved changes are now the scene \"{}\", in the folder of \"{}\". \"{}\" and its "
                           "terrain files did not change.",
                           PathToUtf8(newScene.filename()), scene, scene);
        if (!later.empty())
            text += std::format(" To see the ground that was saved later in {}, open \"{}\".", later, scene);
    }
    std::vector<std::filesystem::path> written;
    for (size_t i = 0; i < plan.Targets.size(); ++i)
        if (!IsIn(left, scan.StagedPayloads[i]))
            written.push_back(scan.LivePayloads[i]);
    const std::string shared = FilesWithTarget(scan, plan, RestoreTarget::LiveFile, &written);
    if (!shared.empty())
        text += std::format(" The changes to the terrain of a subscene are in its files, so each scene with that "
                            "subscene shows them: {}.",
                            shared);
    return text;
}

void AppendSentence(std::string& text, const std::string& sentence)
{
    if (!text.empty() && !sentence.empty())
        text += ' ';
    text += sentence;
}

// The backup files that stay when a restore wrote nothing.
std::vector<std::filesystem::path> WholeBackup(const SceneRecoveryScan& scan)
{
    std::vector<std::filesystem::path> files = scan.StagedPayloads;
    files.push_back(scan.BackupScenePath);
    return files;
}

// True, with a line in the log, when the backup does not read now: then a restore changes nothing, because nobody knows
// which files were saved later, and the open would take a scene that `plan` did not see.
bool StopsForUnreadBackup(const SceneRecoveryScan& scan, const RestorePlan& plan)
{
    if (plan.NotReadNow)
        Logger::Log::Warning("Scene recovery: a file of the backup in {} does not open or read now, so nothing was "
                             "restored",
                             PathToUtf8(scan.Folder));
    return plan.NotReadNow;
}

// Restores all of `scan`: first the new scene with its terrain files, then the terrain files of subscenes, which no
// line of the new scene names. Returns the new scene, or an empty path when a write of it failed and the whole backup
// stays. `left` gets the backup files that stay.
std::filesystem::path MoveBackupToNewScene(const SceneRecoveryScan& scan, const RestorePlan& plan,
                                           std::vector<std::filesystem::path>& left)
{
    NewSceneTerrain made;
    const std::filesystem::path scenePath = WriteAsNewScene(scan, plan, made);
    if (scenePath.empty())
    {
        left = WholeBackup(scan);
        return {};
    }
    left = PromoteStagedPayloads(scan, plan);
    EndRestoredBackup(scan, plan, left);
    return scenePath;
}

SceneRecoveryResolution RestoreAsNewScene(const SceneRecoveryScan& scan, const RestorePlan& plan)
{
    SceneRecoveryResolution r;
    r.DocumentPath = MoveBackupToNewScene(scan, plan, r.UnpromotedPayloads);
    if (r.DocumentPath.empty())
    {
        r.DocumentPath = scan.ScenePath;
        r.AsksAgain = true;
    }
    else
    {
        r.Notice = NewSceneNotice(scan, plan, r.DocumentPath, r.UnpromotedPayloads);
        if (!r.UnpromotedPayloads.empty())
            AppendSentence(r.Notice,
                           UnrestoredPayloadsText(scan, plan, r.UnpromotedPayloads, {KeepRestOfBackup(scan)}));
    }
    r.ContentPathToOpen = r.DocumentPath;
    return r;
}

// The rest of a restore of a backup that has only strokes. The open takes the scene file.
void FinishRestoreOfStrokes(const SceneRecoveryScan& scan, const RestorePlan& plan, SceneRecoveryResolution& restore)
{
    const std::vector<std::filesystem::path>& left = restore.UnpromotedPayloads;
    if (left.empty())
    {
        // The next clean close ends the scene's own backup folder. Nothing else ends a kept one.
        if (IsKeptBackupFolder(scan.Folder))
            EndRestoredBackup(scan, plan, left);
        return;
    }
    restore.AsksAgain = AsksAboutStrokesAgain(scan, plan, left);
    if (restore.AsksAgain)
        return;
    const std::filesystem::path kept = KeepRestOfBackup(scan);
    // The clean close of the scene would delete its own folder.
    restore.AsksAgain = !IsKeptBackupFolder(kept);
    if (!restore.AsksAgain)
        restore.Notice = UnrestoredPayloadsText(scan, plan, left, {kept});
}

// The backup of the question `offered` as it is on the disk now. Each answer starts with it, because the backup and the
// files that it belongs to can change while the question waits. Empty, with a line in the log, when no work is left in
// it. Only its folder leads to the backup of an orphan.
std::optional<SceneRecoveryScan> ScanForAnswer(const SceneRecoveryScan& offered, bool isOrphan)
{
    SceneRecoveryScan now;
    if (isOrphan)
    {
        if (FileSystem::IsNameTaken(offered.Folder))
            now = ScanOrphanFolder(offered.Folder, offered.ScenePath, SceneRecordOf(offered.Folder));
    }
    else if (IsKeptBackupFolder(offered.Folder))
        now = ScanSceneBackupFolder(offered.Folder, offered.ScenePath);
    else
        // The autosave of the outgoing scene can have moved the scene's own backup to another folder.
        now = ScanForSceneRecovery(offered.ScenePath);
    if (!now.NotReadNow && !now.RecoveryPending())
    {
        Logger::Log::Info("Scene recovery: the answer about the backup of '{}' changes nothing: the backup in '{}' has "
                          "no work now.",
                          PathToUtf8(offered.ScenePath), PathToUtf8(offered.Folder));
        return std::nullopt;
    }
    return now;
}

// True when a question about `now` offers the same as the question about `offered`: the same files with work in the
// backup, the same words of its manifest, and the same saved files that are later than it. A person answers about what
// the question said, so any other answer changes nothing and asks again. A manifest that is gone or does not read has no
// words. A scene file that went away changes no offer: the backup is then the only copy. A save of another scene at the
// path changes none either: a restore makes a scene of its own beside it.
bool OffersTheSame(const SceneRecoveryScan& offered, const SceneRecoveryScan& now)
{
    const auto offerOf = [](const SceneRecoveryScan& scan)
    {
        return std::tie(scan.WorkFiles, scan.DocumentId, scan.SceneFile, scan.AnotherSceneAtPath,
                        scan.OlderThanLastChanges, scan.ChangedLivePayloads, scan.DeletedLivePayloads,
                        scan.NamedLivePayloads);
    };
    return offerOf(now) == offerOf(offered)
           && (!now.SceneTime || now.SceneTime == offered.SceneTime || now.AnotherSceneAtPath.value_or(false));
}

// Logs that the answer about `offered` changes nothing, because `now` is another offer (OffersTheSame). Returns what the
// person reads with the next question.
std::string RefuseAnswer(const SceneRecoveryScan& offered, const SceneRecoveryScan& now)
{
    std::string text = std::format("The autosaved changes of \"{}\", or a saved file that is later than them, changed "
                                   "while the question waited. So nothing was restored and nothing was deleted.",
                                   PathToUtf8(offered.ScenePath.filename()));
    if (offered.BackupSceneUsable && !now.BackupSceneUsable)
        text += " The backup has only changes to the terrain now.";
    Logger::Log::Warning("Scene recovery: {} The backup is in {}.", text, PathToUtf8(now.Folder));
    return text;
}
} // namespace

SceneRecoveryResolution ResolveRecoveryDecision(const SceneRecoveryScan& offered, SceneBackupChoice choice)
{
    SceneRecoveryResolution r;
    r.DocumentPath = offered.ScenePath;
    r.ContentPathToOpen = offered.ScenePath;
    const std::optional<SceneRecoveryScan> now = ScanForAnswer(offered, /*isOrphan*/ false);
    if (!now)
    {
        r.BackupIsGone = true;
        return r;
    }
    const SceneRecoveryScan& scan = *now;
    if (!OffersTheSame(offered, scan))
    {
        r.Notice = RefuseAnswer(offered, scan);
        r.AsksAgain = true;
        return r;
    }
    if (choice == SceneBackupChoice::Discard)
    {
        // The person chose the saved scene. When its file is gone, the backup is the only copy.
        if (FileSystem::ReadFileFacts(scan.ScenePath))
            DiscardSceneBackups(scan);
        else
            Logger::Log::Warning("Scene recovery: '{}' is not on disk or cannot be read, so its backup in '{}' was not "
                                 "discarded. The next open of a scene offers it.",
                                 PathToUtf8(scan.ScenePath), PathToUtf8(scan.Folder));
        return r;
    }
    const RestorePlan plan = PlanRestore(scan);
    if (StopsForUnreadBackup(scan, plan))
    {
        r.UnpromotedPayloads = WholeBackup(scan);
        r.AsksAgain = true;
        return r;
    }
    if (plan.AsNewScene)
        return RestoreAsNewScene(scan, plan);
    r.UnpromotedPayloads = PromoteStagedPayloads(scan, plan);
    if (!scan.BackupSceneUsable)
    {
        FinishRestoreOfStrokes(scan, plan, r);
        return r;
    }
    // The backup scene is the only copy of the recovered structure until a save, so it stays until the recovered
    // session saves or closes cleanly.
    std::filesystem::path folder = scan.Folder;
    std::vector<std::filesystem::path> folders{folder};
    if (CanRestoreLater(scan, plan, r.UnpromotedPayloads))
    {
        folders = KeepUnrestoredPayloads(scan, plan, r.UnpromotedPayloads);
        if (folders.back() == scan.Folder)
        {
            // A save deletes what stays in the scene's own folder, so the scene opens only after the backup left it.
            folders.back() = folder = KeepRestOfBackup(scan);
            r.AsksAgain = !IsKeptBackupFolder(folder);
            if (r.AsksAgain)
                return r;
        }
    }
    r.OpenedFromBackup = true;
    r.ContentPathToOpen = folder / kBackupSceneName;
    r.Notice = UnrestoredPayloadsText(scan, plan, r.UnpromotedPayloads, folders);
    return r;
}

OrphanSceneBackupRestore ResolveOrphanSceneBackup(const OrphanSceneBackup& orphan, SceneBackupChoice choice)
{
    OrphanSceneBackupRestore result;
    const std::optional<SceneRecoveryScan> now = ScanForAnswer(orphan.Scan, /*isOrphan*/ true);
    if (!now)
    {
        result.BackupIsGone = true;
        return result;
    }
    const SceneRecoveryScan& scan = *now;
    if (!OffersTheSame(orphan.Scan, scan))
    {
        result.AsksAgainNotice = RefuseAnswer(orphan.Scan, scan);
        return result;
    }
    if (choice == SceneBackupChoice::Discard)
    {
        DiscardSceneBackups(scan);
        return result;
    }
    const RestorePlan plan = PlanRestore(scan);
    if (StopsForUnreadBackup(scan, plan))
    {
        result.NotRestored = WholeBackup(scan);
        return result;
    }
    if (plan.AsNewScene)
    {
        result.ScenePath = MoveBackupToNewScene(scan, plan, result.NotRestored);
        return result;
    }
    result.NotRestored = PromoteStagedPayloads(scan, plan);
    if (scan.BackupSceneUsable)
    {
        // Without one of its new terrain files, the scene would take the path and leave those strokes with no scene.
        if (!MissesNewFile(scan, plan, result.NotRestored) && PublishCopy(scan.BackupScenePath, scan.ScenePath))
        {
            result.ScenePath = scan.ScenePath;
        }
        else
        {
            Logger::Log::Warning("Scene recovery: the scene {} was not written", PathToUtf8(scan.ScenePath));
            result.NotRestored.push_back(scan.BackupScenePath);
        }
    }
    if (!result.ScenePath.empty() || result.NotRestored.empty())
        EndRestoredBackup(scan, plan, result.NotRestored);
    return result;
}

bool RestoresAsNewScene(const SceneRecoveryScan& scan)
{
    return PlanRestore(scan).AsNewScene;
}

bool RestoreReplacesFiles(const SceneRecoveryScan& scan)
{
    const RestorePlan plan = PlanRestore(scan);
    for (size_t i = 0; i < plan.Targets.size(); ++i)
        if (plan.Targets[i] == RestoreTarget::LiveFile && FileSystem::IsNameTaken(scan.LivePayloads[i]))
            return true;
    return false;
}

bool SceneRestoreNamesLiveFiles(const SceneRecoveryScan& scan)
{
    const RestorePlan plan = PlanRestore(scan);
    return !LiveFilesNamedText(scan, plan).empty() || !DeletedFilesText(scan, plan).empty();
}

std::string OlderBackupText(const SceneRecoveryScan& scan)
{
    if (!scan.OlderThanLastChanges)
        return {};
    return "\nThey are older than your last changes. An object that you deleted and then brought back can be missing. "
           "The last sculpt strokes of a planet can be missing too.";
}

// The first sentence of StrokesNotRestorableText. Empty when `plan` leaves no such strokes.
static std::string LostStrokesText(const RestorePlan& plan)
{
    if (plan.NotReadNow
        || std::ranges::find(plan.Targets, RestoreTarget::StaysWithoutScene) == plan.Targets.end())
        return {};
    return "Restore cannot bring back the strokes on terrain that had no file yet: the backup is not complete.";
}

std::string StrokesNotRestorableText(const SceneRecoveryScan& scan)
{
    std::string text = LostStrokesText(PlanRestore(scan));
    if (!text.empty())
        text += scan.BackupSceneUsable ? " It brings back the other changes."
                                       : " Choose Discard Autosaved Changes to open the scene without these strokes.";
    return text;
}

// NewSceneText for a restore with `plan`.
static std::string NewSceneTextOf(const SceneRecoveryScan& scan, const RestorePlan& plan)
{
    if (!plan.AsNewScene)
        return {};
    std::string cause = "The project has no file for some of the changed terrain.";
    const std::string later = FilesWithTarget(scan, plan, RestoreTarget::NewFile, &scan.ChangedLivePayloads);
    if (plan.SceneFileChanged && scan.NewerSceneTime)
        cause = std::format("The scene file is newer ({}).", FileSystem::LocalFileTimeText(*scan.NewerSceneTime));
    else if (plan.SceneFileChanged)
        cause = "The scene file changed after these changes began.";
    else if (!later.empty())
        cause = std::format("These terrain files were saved after the autosaved changes to them began: {}.", later);
    const std::string scene = PathToUtf8(scan.ScenePath.filename());
    std::string text =
        MayBeOnDisk(scan.ScenePath)
            ? std::format("\n{} Restore writes the autosaved changes as a new scene beside \"{}\", at a free name such "
                          "as \"{}\", and opens that scene. \"{}\" and its terrain files do not change.",
                          cause, scene, PathToUtf8(FreeRecoveredPath(scan.ScenePath).filename()), scene)
            : std::format("\n{} The file of \"{}\" is gone. Restore writes the autosaved changes as the scene at that "
                          "path, with terrain files of its own.",
                          cause, scene);
    const std::string shared = FilesWithTarget(scan, plan, RestoreTarget::LiveFile);
    if (!shared.empty())
        text += std::format(" Restore writes the changes to the terrain of a subscene into its files, so each scene "
                            "with that subscene shows them: {}.",
                            shared);
    return text;
}

std::string NewSceneText(const SceneRecoveryScan& scan)
{
    return NewSceneTextOf(scan, PlanRestore(scan));
}

// The time of the backup for a prompt, as the editor shows a file's time. Empty when the scan has no file.
static std::string BackupTimeText(const SceneRecoveryScan& scan)
{
    const std::string text = scan.BackupTime ? FileSystem::LocalFileTimeText(*scan.BackupTime) : std::string();
    return text.empty() ? text : " (" + text + ")";
}

std::string SceneRecoveryPromptText(const SceneRecoveryScan& offered,
                                    const std::vector<std::filesystem::path>& unpromotedPayloads)
{
    const RestorePlan plan = PlanRestore(offered);
    std::string lost = StrokesNotRestorableText(offered);
    if (!lost.empty())
        lost.insert(0, "\n");
    const std::string files = LiveFilesNamedText(offered, plan) + DeletedFilesText(offered, plan);
    if (unpromotedPayloads.empty())
        return "\"" + PathToUtf8(offered.ScenePath.filename())
               + "\" has autosaved changes" + BackupTimeText(offered)
               + " from a session that did not close cleanly.\n"
                 "Restore them, or discard them and open the last saved version?"
               + NewSceneTextOf(offered, plan) + OlderBackupText(offered) + lost + files;

    if (IsIn(unpromotedPayloads, offered.BackupScenePath))
        return "The autosaved changes of \"" + PathToUtf8(offered.ScenePath.filename())
               + "\" could not be restored. The log has the reason.\nCorrect it, then choose Restore. Discard deletes "
                 "the autosaved changes."
               + files;

    // The payloads have GUID names, so the prompt names the scene's zones folder.
    const bool one = unpromotedPayloads.size() == 1;
    const bool canHelp = std::ranges::find(plan.Targets, RestoreTarget::LiveFile) != plan.Targets.end();
    return "The autosaved changes to " + FormatCount(unpromotedPayloads.size(), "file", "files") + " in \""
           + PathToUtf8(SceneZonesFolderFor(offered.ScenePath).filename()) + "\" could not be restored. The log has the "
           + (one ? "reason.\n" : "reasons.\n")
           + (!canHelp ? ""
              : one    ? "If the file is read-only, make it writable, then choose Restore. "
                       : "If the files are read-only, make them writable, then choose Restore. ")
           + std::format("What was not restored is in the folder \"{}\". Discard deletes it.", PathToUtf8(offered.Folder))
           + lost + files;
}

EarlierSceneCopy WriteEarlierSceneVersion(const std::filesystem::path& scenePath, const SceneFileVersion& earlier)
{
    SceneRecoveryScan scan;
    scan.ScenePath = scenePath;
    RestorePlan plan;
    plan.SceneText = earlier.Text;
    NewSceneTerrain made;
    EarlierSceneCopy written{WriteAsNewScene(scan, plan, made)};
    written.MissesTerrain = made.MissesFile;
    written.HasLaterTerrain = std::ranges::any_of(
        made.Copies,
        [&earlier](const TerrainCopy& copy)
        {
            std::error_code ec;
            std::filesystem::path extended;
            const auto time = std::filesystem::last_write_time(FileSystem::SystemPathOf(copy.Source, extended), ec);
            return !ec && time > earlier.Time;
        });
    return written;
}

std::string OrphanSceneBackupPromptText(const OrphanSceneBackup& orphan)
{
    const RestorePlan plan = PlanRestore(orphan.Scan);
    std::string files = LiveFilesNamedText(orphan.Scan, plan);
    if (const std::string lost = LostStrokesText(plan); !lost.empty())
        files += std::format("\n{} Only Discard removes them from the backup.", lost);
    if (orphan.PathTaken)
        return "\"" + orphan.RecordedScenePath
               + "\" is now a new scene, and the scene that had this path before has autosaved changes"
               + BackupTimeText(orphan.Scan)
               + " from a session that did not close cleanly.\nRestore writes them as a new scene in the same folder, "
                 "at a free name, and does not change the new scene. Discard deletes them."
               + OlderBackupText(orphan.Scan) + files;
    return "\"" + orphan.RecordedScenePath
           + "\" is no longer in the project, and it has autosaved changes" + BackupTimeText(orphan.Scan)
           + " from a session that did not close cleanly.\nRestore them as a new scene at that path, or discard them?"
           + OlderBackupText(orphan.Scan) + files;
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
    // When the restore wrote the scene, only the open of that scene offers the rest (ScanForOrphanSceneBackups).
    const std::filesystem::path& scene = orphan.Scan.ScenePath;
    const std::string offersIt = !IsMovedAsideFolder(orphan.Scan.Folder) && MayBeOnDisk(scene)
                                     ? "\"" + PathToUtf8(scene.filename()) + "\""
                                     : std::string("a scene");
    return "Not all autosaved changes for \"" + orphan.RecordedScenePath
           + "\" could be restored. The log has the reason. What was not restored is kept in the folder \""
           + PathToUtf8(orphan.Scan.Folder) + "\", and the editor offers it again when you next open " + offersIt + ".";
}

} // namespace GameEngine::Editor
