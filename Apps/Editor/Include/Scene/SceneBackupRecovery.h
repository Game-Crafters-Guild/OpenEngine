#pragma once

#include "AssetCore/AssetFileContent.h"
#include "AssetCore/GUID.h"
#include "FileSystem/FileFacts.h"
#include "Scene/SceneFileVersion.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{
struct AssetRename;
}

namespace GameEngine::Editor
{

// Crash-recovery staging for scene autosave. Autosave writes nothing beside the files an explicit Save owns.
// Each scene has one backup folder in `<project>/.Editor/Backups`: its backup scene, its staged payloads and a
// manifest that names the scene and the live file of each payload. A clean close deletes the folder. A start can keep a
// backup in a kept folder beside it (KeepSceneBackup) until the user answers about it.

// True when `path` ends in the exact scene extension ".scene", in lower case. The backup name and the
// zones folder are built from the stem, so only one name per stem is a scene: the open and save funnels
// refuse every other name.
bool IsSceneFilePath(const std::filesystem::path& path);

// The refusal for a scene path that IsSceneFilePath rejects. It states the fix.
std::string SceneFileNameRefusal(const std::filesystem::path& scenePath);

// The scene's identity in its backups: its asset GUID, or its path when the project has no GUID for it.
// A rename or a move in the project keeps the GUID until the editor ends. The next start gives the scene another GUID,
// and the registry leads the earlier one to it, so a backup that names the earlier GUID stays the scene's.
std::string SceneBackupIdentityFor(const std::filesystem::path& scenePath);

// The scene's backup folder: `Backups/<GUID>`, or `Backups/Paths/<hash of its recorded path>` when it has no GUID.
// When that folder is not on disk or holds the backup of another scene, the folder whose manifest names the scene, if
// there is one.
std::filesystem::path SceneBackupFolderFor(const std::filesystem::path& scenePath);

// The backup scene in SceneBackupFolderFor (SceneDocumentManager::SaveBackupCopy).
std::filesystem::path SceneBackupPathFor(const std::filesystem::path& scenePath);

enum class SceneBackupFile : std::uint8_t
{
    None,
    // The [scene] header holds the SceneBackupIdentityFor of the scene, an earlier GUID of the scene or the identity in
    // the manifest beside the file (Scene::SceneWriteOptions::backupOf).
    Backup,
    // A file is there that does not open or read now. It can be the only copy of the user's work, or another file.
    DoesNotOpenNow,
    // Recovery deletes, opens or writes over no such file.
    AnotherFile,
};

// What is at SceneBackupPathFor. One read of the header gives the answer, so take each decision about the file from one
// call: a program that holds the file can let go of it at each moment.
SceneBackupFile ReadSceneBackupFile(const std::filesystem::path& scenePath);

// What SceneDocumentManager::SaveBackupCopy does when the last backup still holds the scene.
enum class SceneBackupRequest : std::uint8_t
{
    Write,          // writes the backup again
    WriteIfChanged, // writes nothing while no signal of a change is seen (SceneDocumentManager::BackedUpState)
};

// What one autosave tick did with the scene's backup (SceneDocumentManager::SaveBackupCopy).
enum class SceneBackupWrite : std::uint8_t
{
    Written,           // the backup holds the scene's unsaved work
    UpToDate,          // nothing changed since the last backup, also not what it misses; nothing was written
    Skipped,           // nothing to back up, or no scene path
    MissesTerrain,     // the last strokes on a terrain file have no copy; the scene's own changes have their backup
    MissesSculpt,      // the strokes on a terrain of a subscene have no backup; the scene's other changes have theirs
    Failed,            // the write failed; the log holds the reason
    RefusedNameTaken,  // a file that is not the scene's backup has the backup name; it is kept
    RefusedLosesLines, // the scene has unsaved work and lines that a save loses, so the backup would lose them too
};

// The notice for SceneBackupWrite::RefusedNameTaken: the cause, true for every file at the backup
// name that is not the scene's backup, and the fix.
std::string SceneBackupNameTakenText(const std::filesystem::path& scenePath);

// The notice for SceneBackupWrite::Failed when the backup is there and does not open now, for example because another
// program uses it: which file it is, that it must stay, and how to keep the changes.
std::string SceneBackupDoesNotOpenText(const std::filesystem::path& scenePath);

// The notice for SceneBackupWrite::RefusedLosesLines: that the unsaved changes have no backup, the cause and the fix.
std::string SceneBackupLosesLinesText(const std::filesystem::path& scenePath);

// The notice for SceneBackupWrite::Failed: what happened, why, that a save keeps the changes, and that autosave backs
// up nothing until the reason is gone. An empty `reason` says that the Log holds it.
std::string SceneBackupWriteFailedText(const std::filesystem::path& scenePath, std::string_view reason);

// The notice for SceneBackupWrite::MissesTerrain: the terrain file whose last strokes have no backup, and the fix. It
// does not name a file that is not on the disk, because only a later save makes that file.
std::string SceneBackupMissesTerrainText(const std::filesystem::path& scenePath,
                                         const std::filesystem::path& terrainFile);

// Why autosave has no staged copy of the last strokes of a planet or a terrain modifier that came with a subscene.
// A save writes no new reference of such an entity, so a restore can write its strokes only to the file that it names.
enum class SculptBackupGap : std::uint8_t
{
    FileOfAnotherPlanet, // another planet, here or in the scene on the disk, names the file
    SavedFilesNotKnown,  // the scene came from a backup that does not say which files the scene on the disk names
    FileOfSubscene,      // it has no file, or shares it with another copy of the subscene: a save of the scene does not
                         // keep the strokes
};

struct NamedSculptBackupGap
{
    std::string Name; // of the planet or the modifier
    SculptBackupGap Gap;
};

// The notice for SceneBackupWrite::MissesSculpt: the planets and modifiers by name, the cause for each, and the fix.
std::string SceneBackupMissesSculptText(const std::filesystem::path& scenePath,
                                        std::span<const NamedSculptBackupGap> terrains);

// The write time of `file`. Empty when it gives none, for example because it is gone.
std::optional<std::filesystem::file_time_type> WriteTimeOf(const std::filesystem::path& file);

// The scene's companion payload folder `<stem>_Zones` (matches TerrainZonePayloadSaver).
std::filesystem::path SceneZonesFolderFor(const std::filesystem::path& scenePath);

// The staged autosave copy of the live .tzone or .gepage payload `livePayloadPath` of `scenePath`:
// `<payload GUID><extension>.backup` in the folder that ClaimSceneBackupFolder gives the scene. The live file can be in
// any folder.
std::filesystem::path StagedZonePayloadPathFor(const std::filesystem::path& scenePath, const GUID& payloadGuid,
                                               const std::filesystem::path& livePayloadPath);

// Removes the staged autosave copy (StagedZonePayloadPathFor) after a save wrote `livePayloadPath`. A copy that stays
// gets the superseded mark, which no scan offers. The log names it, and its manifest entry goes when the manifest reads.
void RemoveSupersededStagedPayload(const std::filesystem::path& scenePath, const GUID& payloadGuid,
                                   const std::filesystem::path& livePayloadPath);

// The backup scene that a document wrote last. The facts tell the writer of a file also when the file or the manifest
// does not open now. The manifest names the document that wrote to the folder last, also when that wrote no scene.
struct WrittenSceneBackup
{
    std::filesystem::path File;
    FileSystem::FileFacts Facts;
};

// The backup scene at `file`. Call it directly after the write of `size` bytes. Empty when the file has another size,
// because another editor wrote there already. Also empty when the write time is a whole millisecond: the disk can be
// one with a coarse clock (FAT has steps of two seconds), where the backup of another editor can have the same facts.
std::optional<WrittenSceneBackup> FindWrittenSceneBackup(const std::filesystem::path& file, std::size_t size);

// Removes the backup scene of `scenePath` after a save wrote the scene file. A backup scene that stays gets the
// superseded mark, which no scan offers. One that does not read now gets it only when it is `written`, the file that
// the saving document wrote last. Else it can be the work of another editor and stays as it is.
void RemoveSupersededSceneBackup(const std::filesystem::path& scenePath,
                                 const std::optional<WrittenSceneBackup>& written);

// Marks the backup scene `written` as superseded when it is still that file, and removes nothing. Call it after a save
// that holds all work and cannot take the backup folder. Each other file stays, and the next open offers it.
void MarkWrittenSceneBackup(const WrittenSceneBackup& written);

// Removes every staged autosave copy of `scenePath` but those of `kept` (StagedZonePayloadPathFor), as
// RemoveSupersededStagedPayload removes one. Call it after a save wrote the scene file: the save holds the last
// strokes, and a copy can be for a file that another planet names now.
void RemoveSupersededStagedPayloads(const std::filesystem::path& scenePath,
                                    std::span<const std::filesystem::path> kept);

// Writes the scene's GUID, project-relative path and owner document to its backup manifest, and adds `savedLayers`
// (PlanetLayerReferences::SavedLayersOutside) to the list there: the earlier backup scene stays until the new one is
// written. `anotherSceneAtPath`: the file at the path is another scene (SceneRecoveryScan::AnotherSceneAtPath).
// `sceneFile` goes into a manifest that has none; RecordWrittenBackupScene replaces an earlier one. False when the
// write fails or the manifest does not read.
bool RecordSceneInBackupManifest(const std::filesystem::path& scenePath, const std::string& documentId,
                                 const std::optional<std::vector<GUID>>& savedLayers, bool anotherSceneAtPath,
                                 const std::optional<AssetFileContent>& sceneFile);

// Makes `savedLayers` the list of the scene's backup manifest. Call it after `documentId` wrote the backup scene: a list
// of another document than the owner of the manifest counts as not known. False when the manifest did not get the list.
bool RecordSavedLayers(const std::filesystem::path& scenePath, const std::string& documentId,
                       const std::optional<std::vector<GUID>>& savedLayers);

// The planet height layers that the scene on the disk names and that its backup scene in `backupFolder` does not name
// for the same planet. Empty, with a line in the log, when the backup manifest does not say it.
std::optional<std::vector<GUID>> ReadSavedLayers(const std::filesystem::path& backupFolder,
                                                 const std::filesystem::path& scenePath);

// Records the new path of each scene that moved in every backup of that scene, also when the scene is not open. Each
// element of `reports` has the scenes of one call of AssetManager::AssetsRenamed, which moved at the same time. The
// recorded path names the scene of a backup, so without this a new scene at the old path gets it. The backup of a scene
// that a move replaced is moved aside as an orphan. The log names a manifest that is not written: its backup is then
// offered as an orphan. A move that a manifest already has changes nothing: each editor with the project open reports
// it. A backup with SceneRecoveryScan::AnotherSceneAtPath keeps its path: the file that moves is the other scene.
void RecordMovedScenes(std::span<const std::vector<AssetRename>> reports);

// Records `identity` (Scene::SceneWriteOptions::backupOf) and `sceneFile` (SceneRecoveryScan::SceneFile) in the scene's
// backup manifest after the backup scene was written. Until then the manifest keeps those of the backup scene on disk,
// which can be from before a rename or a save. False when the write fails or the manifest does not read.
bool RecordWrittenBackupScene(const std::filesystem::path& scenePath, const std::string& identity,
                              const std::optional<AssetFileContent>& sceneFile);

// Records in the scene's backup manifest that the backup is older than the last changes of `documentId`, or, with
// `older` false, that autosave has written the backup again. The offer of an older backup says so. Does nothing when
// the scene's backup folder has no manifest of that document. False when the manifest did not read or was not written
// now, so a later call can succeed.
bool RecordSceneBackupAge(const std::filesystem::path& scenePath, const std::string& documentId, bool older);

// Makes the scene's backup folder free for `documentId`. A folder of another document is moved aside as an
// orphan, unless this document opened the scene from disk and the backup is of that scene. A folder with work and no
// manifest counts as one of another document. A folder whose manifest does not read is moved aside in every case, but a
// manifest that did not open now (another program can hold it) keeps its folder. So does a file at the backup name that
// did not open now, when no manifest says whose it is. False for these two, and when the move fails: then write
// nothing. `manifestDoesNotOpen` (when not null) gets true for the first one, which the log then names. The scene's
// backup gets the folder name that the scene has now, and the backup of another scene leaves that name. So each writer
// calls this first.
bool ClaimSceneBackupFolder(const std::filesystem::path& scenePath, const std::string& documentId, bool openedFromDisk,
                            bool* manifestDoesNotOpen);

// A staged payload's GUID and its live file.
struct StagedZonePayload
{
    GUID Guid;
    std::filesystem::path LivePath;
    // Of the live file from which the changes in the staged payload began. Empty when it is not known.
    std::optional<std::filesystem::file_time_type> LiveWriteTime;
    bool IsNew = false; // no save wrote LivePath: a restore makes it
};

// Writes the live file of each staged payload (its GUID, project-relative path and write time) to the scene's backup
// manifest, in one write. Call it before the staged payloads are written. False, and nothing written, when the write
// fails, the manifest does not read or one GUID is null.
bool RecordStagedZonePayloads(const std::filesystem::path& scenePath, std::span<const StagedZonePayload> payloads);

// What a relaunch (or scene open) found on disk for `scenePath`.
struct SceneRecoveryScan
{
    std::filesystem::path ScenePath;
    // The backup folder that the scan read.
    std::filesystem::path Folder;
    // The scene's autosave backup (SceneBackupFile::Backup). Empty when the file at SceneBackupPathFor is
    // missing or is not this scene's backup. A file that does not open now counts as the backup, so no answer passes
    // over its work.
    std::filesystem::path BackupScenePath;

    // The manifest or a usable backup scene is there but does not open or read now, for example while another program
    // holds it. What it says is not known, so a restore changes nothing, and a save to the same path or a clean close
    // deletes no backup scene. A Save As to another path ends the backup of the former scene (EndSceneBackup).
    bool NotReadNow = false;

    // The backup scene holds work that no save wrote to the scene file and that nobody discarded: a good save and a
    // discard remove the backup scene or mark it (RemoveSupersededSceneBackup, DiscardSceneBackups).
    bool BackupSceneUsable = false;

    // The write time of the newest file that the scan offers (the backup scene or a staged payload), and that of the scene
    // file. Empty when no such file gives a time.
    std::optional<std::filesystem::file_time_type> BackupTime;
    std::optional<std::filesystem::file_time_type> SceneTime;

    // SceneTime when it is later than the backup scene: another program wrote the file, or the scene was saved after its
    // backup was kept.
    std::optional<std::filesystem::file_time_type> NewerSceneTime;

    // The scene file that the document of the backup had read or written last. Empty when the manifest does not say it.
    std::optional<AssetFileContent> SceneFile;

    // The backup does not have the last changes (RecordSceneBackupAge).
    bool OlderThanLastChanges = false;

    // The document that wrote to the backup folder last (ClaimSceneBackupFolder). The backup scene can be older and of
    // another document. Empty when the manifest does not say it.
    std::string DocumentId;

    // True when another scene had the path of this backup at the last autosave, so the backup is not of the scene that
    // is there. Empty when the manifest does not say it.
    std::optional<bool> AnotherSceneAtPath;

    // True when the folder has no manifest that reads, so the names of the staged files give StagedPayloads.
    bool PlacedByName = false;

    // The staged payloads on disk that the manifest names (PlacedByName without one) and that carry no superseded mark.
    // One that is left means a crash or a quit that did not resolve the work
    // (SceneEditorController::ShutdownForQuit). LivePayloads[i] is the live file of StagedPayloads[i].
    std::vector<std::filesystem::path> StagedPayloads;
    std::vector<std::filesystem::path> LivePayloads;
    // The files of LivePayloads that no manifest entry matches to the registry's record: the registry does not list
    // the payload's GUID, the entry records another path than the registry lists for it, or the manifest does not
    // read and the staged file's name gives the GUID.
    std::vector<std::filesystem::path> UnmatchedLivePayloads;
    // The files of UnmatchedLivePayloads that were on disk at the scan. The prompt names each of them.
    std::vector<std::filesystem::path> NamedLivePayloads;
    // The files of LivePayloads that no save wrote. A restore of the backup scene makes them and replaces no file.
    // Without that scene, their staged payloads stay in the backup (StrokesNotRestorableText).
    std::vector<std::filesystem::path> NewLivePayloads;
    // The files of LivePayloads with another write time than StagedZonePayload::LiveWriteTime, a save that the staged
    // changes do not have, and the files that are gone since then. No restore writes over a changed file. The prompt of
    // an orphan names no file that is gone, because its scene is gone too.
    std::vector<std::filesystem::path> ChangedLivePayloads;
    std::vector<std::filesystem::path> DeletedLivePayloads;
    // With PlacedByName, the staged files that the registry gives no live file for. A restore gives those that the
    // backup scene names to a new scene, and keeps the others. Only the answer Discard deletes them.
    std::vector<std::filesystem::path> UnplacedPayloads;
    // The staged files with the superseded mark: the live file holds newer bytes (RemoveSupersededStagedPayload), or a
    // discard could not delete them. The scan does not offer them, and a discard deletes them.
    std::vector<std::filesystem::path> SupersededPayloads;

    // The name and the write time of each file with work: the usable backup scene, StagedPayloads and UnplacedPayloads.
    // Sorted by name. An answer compares them (ResolveRecoveryDecision).
    std::vector<std::pair<std::filesystem::path, std::optional<std::filesystem::file_time_type>>> WorkFiles;

    bool RecoveryPending() const { return BackupSceneUsable || !StagedPayloads.empty(); }
};

// Detect leftover autosave staging for `scenePath`, also when the scene file is gone. Pure read — changes nothing.
SceneRecoveryScan ScanForSceneRecovery(const std::filesystem::path& scenePath);

// Moves the backup folder that `scan` read to a kept folder: `Backups/<GUID>.kept`, or `Backups/<GUID>.kept-<n>` when
// that name is taken, with the GUID that the scene has now. No autosave, save or clean close writes or deletes a kept
// folder; only an answer about the backup ends it. False, and the folder stays, when the move fails.
bool KeepSceneBackup(const SceneRecoveryScan& scan);

// True when `folder` has the name of a kept folder.
bool IsKeptBackupFolder(const std::filesystem::path& folder);

// The backups of `scenePath` that KeepSceneBackup kept, also before a rename of the scene, newest first. A kept backup
// scene holds work that the scene does not, also after a later save of the scene. Pure read — changes nothing.
std::vector<SceneRecoveryScan> ScanKeptSceneBackups(const std::filesystem::path& scenePath);

// Moves each backup at `scenePath` aside that has SceneRecoveryScan::AnotherSceneAtPath, also a kept one.
// ScanForOrphanSceneBackups offers it. When the move fails, the backup stays where it is, and the log says so.
void MoveReplacedSceneBackupsAside(const std::filesystem::path& scenePath);

// Moves the kept backups at `scenePath` aside, because a document that is not of their scene has written that file.
// ScanForOrphanSceneBackups offers them as those of a scene that is gone.
void MoveKeptSceneBackupsAside(const std::filesystem::path& scenePath);

// What the backup folder `folder` holds for `scenePath`. Without a folder when it is gone or names another scene now.
// Pure read — changes nothing.
SceneRecoveryScan ScanSceneBackupFolder(const std::filesystem::path& folder, const std::filesystem::path& scenePath);

// True when `scan` has strokes that a restore can bring back now or after a change of their terrain files.
bool HoldsStrokesForLater(const SceneRecoveryScan& scan);

// Gives the kept backup `kept` the scene's backup folder, after an open that took all of it: then autosave, a save and
// a clean close own it. False, and the backup stays kept, when a backup or another file is in that folder, or when the
// move fails. The log says why.
bool ReturnKeptSceneBackup(const SceneRecoveryScan& kept);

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
    // The backup has no work any more, so the answer changed nothing.
    bool BackupIsGone = false;
    // The backup or a saved file is not as the question said, so the answer changed nothing: what to tell the person with
    // the next question about it. Empty for an answer that acted.
    std::string AsksAgainNotice;
    // The scene file that the restore wrote. Empty when it wrote no scene.
    std::filesystem::path ScenePath;
    // The files that were not restored. Then the backup stays.
    std::vector<std::filesystem::path> NotRestored;
};

// Restore writes the backup scene as a new scene and restores the staged payloads; discard deletes the backup.
// The new scene is at the recorded path, or at a free name "<name> (Recovered).scene" in the same folder when a
// file is at the recorded path: then the new scene has terrain files of its own. The answer reads the backup and the
// files that it belongs to again. When they are not as the question said, it changes nothing.
OrphanSceneBackupRestore ResolveOrphanSceneBackup(const OrphanSceneBackup& orphan, SceneBackupChoice choice);

// The scene that WriteEarlierSceneVersion wrote.
struct EarlierSceneCopy
{
    std::filesystem::path ScenePath; // empty when the write failed; the log holds the reason
    bool HasLaterTerrain = false;    // a terrain file of the copy was written on the disk after `earlier`
    bool MissesTerrain = false;      // a terrain file that `earlier` names is gone from the disk
};

// Writes `earlier`, a version of the scene at `scenePath` from before another program changed its file, as a scene of
// its own beside it. The copy has terrain files of its own, with the ground that is on the disk now.
EarlierSceneCopy WriteEarlierSceneVersion(const std::filesystem::path& scenePath, const SceneFileVersion& earlier);

// The body of the prompt for an orphan backup: it names the recorded path.
std::string OrphanSceneBackupPromptText(const OrphanSceneBackup& orphan);

// The notice after a restore that wrote the scene. It names the scene, at the recorded path or at a free name
// beside it.
std::string OrphanSceneBackupRestoredText(const OrphanSceneBackup& orphan, const std::filesystem::path& restoredScenePath);

// The notice after a restore of an orphan backup that wrote nothing or not all of it: the backup is kept.
std::string OrphanSceneBackupNotRestoredText(const OrphanSceneBackup& orphan);

// The answer Discard: deletes the staged payloads, the unplaced staged files (named in one warning), the superseded
// staged files, the backup scene, any leftover atomic-write temps and the manifest. Live files are never touched. A
// backup file that cannot be deleted gets the superseded mark, and a warning names it: the next open does not offer it.
void DiscardSceneBackups(const SceneRecoveryScan& scan);

// The end of the backup `scan` without the answer Discard: DiscardSceneBackups. Work without a manifest that reads
// (PlacedByName) can be that of another document, so it stays, with a warning.
void EndSceneBackup(const SceneRecoveryScan& scan);

// The end of the backup `scan` of a scene that closes cleanly: EndSceneBackup. A backup that does not read now can be
// the work of another document, so it stays. When the backup scene is `written`, the file that the closing document
// `documentId` wrote last, it gets the superseded mark: the next open does not offer it. Its staged payloads go when
// the manifest names that document. Else they can be of another one, and they keep the whole backup.
void EndBackupAtCleanClose(const SceneRecoveryScan& scan, const std::string& documentId,
                           const std::optional<WrittenSceneBackup>& written);

// Deletes each backup that the document `documentId` wrote, except the one in `openedFolder`: a person answered for the
// changes of that document, and another scene is open now.
void DiscardBackupsOfDocument(const std::string& documentId, const std::filesystem::path& openedFolder);

// Deletes each backup that the document `documentId` wrote, except the one that its scene has now. A move of a scene
// file can leave such a backup behind. Call it when no work of the document waits: after a good save, and at a clean
// close. Only the document in the manifest counts, so a folder whose manifest does not read stays.
void DiscardLeftBackups(const std::filesystem::path& scenePath, const std::string& documentId);

// The user's answer to the "Restore unsaved changes?" prompt about `offered`. The answer reads the backup and the files
// that it belongs to again. When they are not as the question said, it changes nothing, and the open asks again about
// what is there now. Discard deletes the backup and points the open at the scene file; when that file is gone, the
// backup stays for ScanForOrphanSceneBackups. Restore reads the backup in its folder, and that backup ends only when all
// of it is in files. It has two ways, and no way writes over a file that changed since the changes in the backup began:
// - The scene file and the terrain files that the backup scene names are as they were: the staged payloads go into
//   their live files, and the open takes the backup scene as unsaved changes of the scene.
// - One of them is another one now, or is not known: the backup becomes a scene of its own beside the scene
//   (RestoresAsNewScene).
struct SceneRecoveryResolution
{
    // The backup has no work any more, so the answer changed nothing.
    bool BackupIsGone = false;
    // File whose CONTENT the editor should load.
    std::filesystem::path ContentPathToOpen;
    // The document identity: the scene, or the new scene of a restore.
    std::filesystem::path DocumentPath;
    // True when ContentPathToOpen is the backup scene (document must open dirty).
    bool OpenedFromBackup = false;
    // Restore only: the staged payloads that were not restored, and the backup scene when the new scene was not
    // written. They stay on disk, and an open of the scene offers them again.
    std::vector<std::filesystem::path> UnpromotedPayloads;
    // The folder of the backup still has work that no open takes and that a second answer can help. So the open asks again
    // about the same backup.
    bool AsksAgain = false;
    // What to tell the person with the question that comes again, or after the open. Empty when the answer did all.
    std::string Notice;
};
SceneRecoveryResolution ResolveRecoveryDecision(const SceneRecoveryScan& offered, SceneBackupChoice choice);

// The text that each offer of `scan` adds when the backup is older than the last changes. Empty when it is not.
std::string OlderBackupText(const SceneRecoveryScan& scan);

// The sentences for the strokes of `scan` that no restore can bring back: no save wrote their terrain file, and the
// backup has no scene that names it. Empty when there are none.
std::string StrokesNotRestorableText(const SceneRecoveryScan& scan);

// True when a restore of `scan` writes the backup as a new scene beside the scene, with terrain files of its own,
// because the scene file or a terrain file that the backup scene names is not the one that the changes began from, or
// because the project has no file for a staged one that it names (UnplacedPayloads). Reads both scenes.
bool RestoresAsNewScene(const SceneRecoveryScan& scan);

// True when a restore of `scan` writes over a terrain file that is on the disk. Its earlier ground is then gone, also
// when the person does not save.
bool RestoreReplacesFiles(const SceneRecoveryScan& scan);

// The text that the offer of a scene's own backup adds when RestoresAsNewScene is true: the cause, with the time of a
// newer scene file, and what Restore does. Empty when it is false.
std::string NewSceneText(const SceneRecoveryScan& scan);

// The title of the dialog that offers a scene's autosaved changes. The log lines about the dialog name it.
inline constexpr const char* kSceneRecoveryPromptTitle = "Restore unsaved changes?";

// True when a restore of `scan` writes a live file outside the asset root, replaces a file in the assets that no
// manifest entry matches, writes a file that was deleted after the staged changes to it began, or leaves the changes to
// a file that was saved since then: the "Restore unsaved changes?" prompt names those files.
bool SceneRestoreNamesLiveFiles(const SceneRecoveryScan& scan);

// The body of the "Restore unsaved changes?" prompt for `offered`, the scene's own backup or a kept one, with each
// live file that SceneRestoreNamesLiveFiles finds. After a Restore that left `unpromotedPayloads`, it counts them,
// names their zones folder and the folder of the backup, states the fix and says what Discard deletes.
std::string SceneRecoveryPromptText(const SceneRecoveryScan& offered,
                                    const std::vector<std::filesystem::path>& unpromotedPayloads);

} // namespace GameEngine::Editor
