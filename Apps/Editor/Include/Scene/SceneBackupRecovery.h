#pragma once

#include "AssetCore/GUID.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::Editor
{

// Crash-recovery staging for scene autosave. Autosave writes nothing beside the files an explicit Save owns.
// Each scene has one backup folder in `<project>/.Editor/Backups`: its backup scene, its staged payloads and a
// manifest that names the scene and the live file of each payload. A clean close deletes the folder.

// True when `path` ends in the exact scene extension ".scene", in lower case. The backup name and the
// zones folder are built from the stem, so only one name per stem is a scene: the open and save funnels
// refuse every other name.
bool IsSceneFilePath(const std::filesystem::path& path);

// The refusal for a scene path that IsSceneFilePath rejects. It states the fix.
std::string SceneFileNameRefusal(const std::filesystem::path& scenePath);

// The scene's identity in its backups: its asset GUID, or its path when the project has no GUID for it.
// A rename or a move in the project keeps the GUID, so the backups stay the scene's.
std::string SceneBackupIdentityFor(const std::filesystem::path& scenePath);

// The scene's backup folder: `Backups/<GUID>`, or `Backups/Paths/<hash of its recorded path>` when it has no GUID.
std::filesystem::path SceneBackupFolderFor(const std::filesystem::path& scenePath);

// The backup scene in SceneBackupFolderFor (SceneDocumentManager::SaveBackupCopy).
std::filesystem::path SceneBackupPathFor(const std::filesystem::path& scenePath);

// True when `file` is the autosave backup of `scenePath`: its [scene] header holds the scene's
// SceneBackupIdentityFor (Scene::SceneWriteOptions::backupOf). Recovery deletes, opens or writes over no other file.
bool IsSceneBackupOf(const std::filesystem::path& file, const std::filesystem::path& scenePath);

// What one autosave tick did with the scene's backup (SceneDocumentManager::SaveBackupCopy).
enum class SceneBackupWrite : std::uint8_t
{
    Written,          // the backup holds the scene's unsaved work
    Skipped,          // nothing to back up, no scene path, or a backup that would drop data
    Failed,           // the write failed; the log holds the reason
    RefusedNameTaken, // a file that is not the scene's backup has the backup name; it is kept
};

// The notice for SceneBackupWrite::RefusedNameTaken: the cause, true for every file at the backup
// name that is not the scene's backup, and the fix.
std::string SceneBackupNameTakenText(const std::filesystem::path& scenePath);

// The notice for SceneBackupWrite::Failed: what happened and that a save keeps the changes.
std::string SceneBackupWriteFailedText(const std::filesystem::path& scenePath);

// The scene's companion payload folder `<stem>_Zones` (matches TerrainZonePayloadSaver).
std::filesystem::path SceneZonesFolderFor(const std::filesystem::path& scenePath);

// The staged autosave copy of the live .tzone or .gepage payload `livePayloadPath` of `scenePath`:
// `<payload GUID><extension>.backup` in SceneBackupFolderFor. The live file can be in any folder.
std::filesystem::path StagedZonePayloadPathFor(const std::filesystem::path& scenePath, const GUID& payloadGuid,
                                               const std::filesystem::path& livePayloadPath);

// Writes the scene's GUID, project-relative path and owner document to its backup manifest. False when the
// write fails or the manifest does not read.
bool RecordSceneInBackupManifest(const std::filesystem::path& scenePath, const std::string& documentId);

// Makes the scene's backup folder free for `documentId`. A folder of another document is moved aside as an
// orphan, unless this document opened the scene from disk. A folder whose manifest does not read is moved aside
// in every case, but a manifest that did not open now (another program can hold it) keeps its folder. False when
// the manifest did not open now or the move fails: then write nothing.
bool ClaimSceneBackupFolder(const std::filesystem::path& scenePath, const std::string& documentId,
                            bool openedFromDisk);

// A staged payload's GUID and its live file.
struct StagedZonePayload
{
    GUID Guid;
    std::filesystem::path LivePath;
};

// Writes the live file of each staged payload (its GUID and project-relative path) to the scene's backup manifest,
// in one write. Call it before the staged payloads are written. False, and nothing written, when the write fails,
// the manifest does not read or one GUID is null.
bool RecordStagedZonePayloads(const std::filesystem::path& scenePath, std::span<const StagedZonePayload> payloads);

// What a relaunch (or scene open) found on disk for `scenePath`.
struct SceneRecoveryScan
{
    std::filesystem::path ScenePath;
    // The backup folder that the scan read.
    std::filesystem::path Folder;
    // The scene's autosave backup (IsSceneBackupOf). Empty when the file at SceneBackupPathFor is
    // missing or is not this scene's backup.
    std::filesystem::path BackupScenePath;

    // The backup scene is newer than the scene file, so it holds work that the saved scene does not.
    bool BackupSceneUsable = false;

    // The staged payloads that the manifest names, or that their names place when it does not read, and that are
    // on disk. A clean close deletes them, so a staged payload that is left means a crash or a quit that did not
    // resolve the unsaved work (SceneEditorController::ShutdownForQuit). LivePayloads[i] is the
    // live file of StagedPayloads[i].
    std::vector<std::filesystem::path> StagedPayloads;
    std::vector<std::filesystem::path> LivePayloads;
    // The files of LivePayloads that no manifest entry matches to the registry's record: the registry does not list
    // the payload's GUID, the entry records another path than the registry lists for it, or the manifest does not
    // read and the staged file's name gives the GUID.
    std::vector<std::filesystem::path> UnmatchedLivePayloads;
    // The files of UnmatchedLivePayloads that were on disk at the scan. The prompt names each of them, and a restore
    // replaces no other file of UnmatchedLivePayloads.
    std::vector<std::filesystem::path> NamedLivePayloads;
    // The staged files of a folder whose manifest does not read that the registry gives no live file for. A discard
    // deletes them.
    std::vector<std::filesystem::path> UnplacedPayloads;

    bool RecoveryPending() const { return BackupSceneUsable || !StagedPayloads.empty(); }
};

// Detect leftover autosave staging for `scenePath`. Pure read — changes nothing.
SceneRecoveryScan ScanForSceneRecovery(const std::filesystem::path& scenePath);

// A backup whose scene is not in the project: its scene is gone, or a new scene took its path.
struct OrphanSceneBackup
{
    // The scene's project-relative path when the backup was written, '/' separators, UTF-8.
    std::string RecordedScenePath;
    // ScenePath is the recorded path; BackupSceneUsable is true when the folder holds the backup scene.
    SceneRecoveryScan Scan;
    // True when a file is at the recorded path: a new scene took it.
    bool PathTaken = false;
};

// Every orphan backup with work in it. Pure read — changes nothing.
std::vector<OrphanSceneBackup> ScanForOrphanSceneBackups();

// The user's answer to a prompt that offers a backup.
enum class SceneBackupChoice
{
    Restore,
    Discard,
};

// What a restore of an orphan backup wrote.
struct OrphanSceneBackupRestore
{
    // The scene file that the restore wrote. Empty when it wrote no scene.
    std::filesystem::path ScenePath;
    // The files that were not restored. Then the backup stays.
    std::vector<std::filesystem::path> NotRestored;
};

// Restore writes the backup scene as a new scene and restores the staged payloads; discard deletes the backup.
// The new scene is at the recorded path, or at a free name "<name> (Recovered).scene" in the same folder when a
// file is at the recorded path.
OrphanSceneBackupRestore ResolveOrphanSceneBackup(const OrphanSceneBackup& orphan, SceneBackupChoice choice);

// The body of the prompt for an orphan backup: it names the recorded path.
std::string OrphanSceneBackupPromptText(const OrphanSceneBackup& orphan);

// The notice after a restore that wrote the scene. It names the scene, at the recorded path or at a free name
// beside it.
std::string OrphanSceneBackupRestoredText(const OrphanSceneBackup& orphan, const std::filesystem::path& restoredScenePath);

// The notice after a restore of an orphan backup that wrote nothing or not all of it: the backup is kept.
std::string OrphanSceneBackupNotRestoredText(const OrphanSceneBackup& orphan);

// ACCEPT: atomically replace each live file (LivePayloads) with a copy of its staged payload, then remove
// the staged file. Returns the staged payloads that were not promoted, which stay on disk; promoted files
// stay promoted (per-file rename is the atomic unit). A file of UnmatchedLivePayloads that is on disk is replaced
// only when it is in NamedLivePayloads.
std::vector<std::filesystem::path> PromoteStagedZonePayloads(const SceneRecoveryScan& scan);

// DECLINE / clean close: delete the staged payloads, the unplaced staged files (named in one warning), the backup
// scene, any leftover atomic-write temps and the manifest. Live files are never touched.
void DiscardSceneBackups(const SceneRecoveryScan& scan);

// The user's answer to the "Restore unsaved changes?" prompt, resolved against
// the filesystem. Restore promotes the staged payloads and points the open at
// the backup scene content (when usable); decline discards all staging and
// points the open at the last saved state. Factored out of the modal so the
// decision path is drivable from tests.
struct SceneRecoveryResolution
{
    // File whose CONTENT the editor should load.
    std::filesystem::path ContentPathToOpen;
    // The document identity (always the real scene path).
    std::filesystem::path DocumentPath;
    // True when ContentPathToOpen is the backup scene (document must open dirty).
    bool OpenedFromBackup = false;
    // Restore only: the staged payloads that were not promoted. They stay on disk, so the next
    // scan finds them again.
    std::vector<std::filesystem::path> UnpromotedPayloads;
};
SceneRecoveryResolution ResolveRecoveryDecision(const SceneRecoveryScan& scan, SceneBackupChoice choice);

// The body of the "Restore unsaved changes?" prompt for `scenePath`. With no unpromoted payloads it
// asks the first time; otherwise it counts the files that were not restored, names their folder,
// states the fix and says what Discard deletes. It names each live file outside the asset root and each file of
// SceneRecoveryScan::NamedLivePayloads.
std::string SceneRecoveryPromptText(const std::filesystem::path& scenePath,
                                    const std::vector<std::filesystem::path>& unpromotedPayloads);

} // namespace GameEngine::Editor
