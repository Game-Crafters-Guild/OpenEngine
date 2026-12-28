#pragma once

#include "AssetCore/AssetFileContent.h"
#include "Assets/AssetFileLook.h"
#include "DrivenFields/DrivenLinesLeftOutLog.h"
#include "EditorChangeNotifications.h"
#include "Engine/Rendering/SceneBuildPump.h"
#include "Events/Event.h"
#include "Scene/KeptSceneLines.h"
#include "Scene/SavedContentMark.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneFileVersion.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneLoadFailure.h"
#include "Scene/ScenePayloadMoves.h"
#include "Terrain/ChangedTerrainFile.h"
#include "Terrain/Planet/PlanetLayerReferences.h"
#include "Terrain/TerrainMaterialLibraryMint.h"
#include "Terrain/TerrainZonePayloadSaver.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
struct AssetRename;
namespace ECS
{
class World;
}
namespace Engine::Renderer
{
class RenderServices;
}

namespace Editor
{
class UndoRedoService;
struct SceneRecoveryScan;
struct SceneWorldSnapshot;

// Refusal text shared by every manual-save entry point that declines while play
// mode is active. It has to read correctly in all four non-Edit states, so it
// names the destination (Edit) as the requirement and makes the stop CONDITIONAL:
// ChangeReview is reached after play has already stopped, where an unconditional
// "stop play" is an instruction the user cannot carry out. The closing clause
// names the flow that does carry play-time editor edits into the authored scene —
// PlayModeManager stages the undo commands recorded during play, and the change
// review applies or discards them.
inline constexpr const char* kSaveBlockedDuringPlayMessage =
    "Scene save is disabled until play mode returns to Edit - stop play if it is running, "
    "then apply or discard the play-time edits the change review offers.";

// The [hierarchy_ui] section of the last scene load, until the hierarchy panel takes it. Ui is empty
// when the file has no such section.
struct SceneHierarchyUiFromFile
{
    std::optional<Scene::SceneHierarchyUi> Ui;
};

// The [editor_camera] section of the last scene load, until the scene view takes it. Camera is empty
// when the file has no such section.
struct SceneEditorCameraFromFile
{
    std::optional<Scene::SceneEditorCamera> Camera;
};

// The files that a save would replace although the editor did not read or write them last. A save refuses them, unless
// the caller's DegradedSavePolicy says otherwise.
struct SceneSaveReplacements
{
    // The old path of another scene that was renamed to the path of the document (FindSceneThatSaveReplaces).
    std::optional<std::filesystem::path> OtherScene;
    // The present text of the scene file, when it is not the one that the editor read or wrote last. kMissingAssetFile
    // when the file is gone: it can have a new name that the editor does not know yet.
    std::optional<AssetFileContent> SceneFile;
    std::vector<ChangedTerrainFile> Terrain;

    bool IsEmpty() const { return !OtherScene && !SceneFile && Terrain.empty(); }
    // True when the save only brings back the scene file, which is not there any more.
    bool IsMissingFileOnly() const { return SceneFile == kMissingAssetFile && Terrain.empty(); }
    // Why the save stops, for a sentence that starts with "because".
    std::string Describe() const;
    // True when a save to a new path replaces none of these files.
    bool StaysAtSaveAs() const;
    // True when a save to a new path leaves one of these files as it is, and still writes the work of the editor.
    bool NeedsNewFile() const;
    bool operator==(const SceneSaveReplacements& other) const = default;
};

// Editor-side state for the currently edited world as a .scene document.
// This tracks:
// - which .scene file (if any) backs the current world
// - whether the world has unsaved changes
class SceneDocumentManager
{
  public:
    SceneDocumentManager();
    ~SceneDocumentManager();

    void SetWorld(ECS::World* world);
    void SetUndoRedoService(UndoRedoService* history);
    void SetChangeNotifications(EditorChangeNotifications* notifications);

    ECS::World* GetWorld() const { return m_World; }

    bool HasScenePath() const { return m_ScenePath.has_value(); }
    const std::optional<std::filesystem::path>& GetScenePath() const { return m_ScenePath; }
    // The zone payload that has the data of `payload` now: a save can have given it another GUID (ScenePayloadMoves).
    GUID ResolveReplacedZonePayload(const GUID& payload) const { return m_PayloadMoves.Resolve(payload); }
    std::optional<std::string> GetDisplaySceneName() const;
    /// The name the last open or save gave the document (the file name, marked on an open with lines that did not
    /// apply); none for a new scene. GetDisplaySceneName prints it when it is set and not empty, else the path's file
    /// name.
    const std::optional<std::string>& GetGivenSceneName() const { return m_DisplaySceneName; }

    // The last scene open that failed. One whose WorldCleared is set left an empty untitled document. A later open that
    // succeeds, a new scene and a save clear it.
    const std::optional<SceneLoadFailure>& GetLastLoadFailure() const { return m_LastLoadFailure; }

    // The last scene open that loaded but could not apply everything in the file. Unlike a failure,
    // the document is real and keeps its path — this is what Save interposes on, and what tells the
    // user which assignments are missing before they overwrite the file.
    //
    // Cleared by whatever gives the world a different document (a successful replace/recovery open,
    // NewSceneUntitled, SaveAs to a new path) and by an accepted SaveAnyway, after which the file on
    // disk and the world agree again.
    // The record as the load left it, less the skips the user discarded (DiscardLoadSkip). The title
    // decoration reads it. A report of what a save does now reads the outstanding view below: an
    // override can retire after the load, and this record does not see it.
    const std::optional<SceneLoadDegraded>& GetLastLoadDegraded() const { return m_LastLoadDegraded; }

    // The same record filtered to the skips still outstanding against the world — see
    // Scene::SkipIsOutstanding. This is what the debug surface reports and what the save guard and
    // its prompt count, so that a field the user discarded stops being described as text a save
    // will write back. Allocates; take it once per report rather than per row.
    std::optional<SceneLoadDegraded> GetOutstandingLoadDegraded() const;

    // The number of the lines above that a save of the scene loses, without a copy of the record. The save guard and the
    // autosave ask only this: a line that a save writes back needs no answer of the user.
    std::size_t CountLinesThatASaveLoses() const;

    // Takes the skip at `index` out of the last load's record: the user discards an override line that a save
    // drops, so the save guard stops counting it. Empty when there is no such skip. Marks the document dirty.
    std::optional<Scene::SceneDegradation::Skip> DiscardLoadSkip(std::size_t index);
    // Puts back at `index` a skip that DiscardLoadSkip took out: the undo of the discard. Marks the document dirty.
    void RestoreLoadSkip(std::size_t index, Scene::SceneDegradation::Skip skip);

    // Whether a save aimed at `targetPath` would be refused because it loses lines of the file that this
    // document was read from, and that path is this file. Callers use it to tell that refusal apart
    // from an ordinary write failure, which has no force/confirm escape to point the user at.
    bool WouldRefuseDegradedOverwrite(const std::filesystem::path& targetPath,
                                      DegradedSavePolicy policy) const;

    // The old path of another scene that was renamed to the path of this document and is still there. Save refuses to
    // replace that scene unless the caller passes SaveAnyway.
    std::optional<std::filesystem::path> FindSceneThatSaveReplaces() const;

    // The same old path when an update by version control made that rename, for a notice. Null for a rename in the
    // editor, because the person made it. No call to the file system.
    const std::filesystem::path* GetSceneThatAnUpdatePutHere() const;

    // What a save to `target` replaces now: a Save for the path of the document, else a Save As. The answer to a
    // question holds only while a second call gives an equal value.
    SceneSaveReplacements FindWhatSaveReplaces(const std::filesystem::path& target);

    // The zone payloads and planet height layers with unsaved changes whose files the next Save writes in place. The
    // other ones get a new file.
    std::vector<GUID> FindTerrainDataSavedInPlace();

    // A scene opened from its backup is dirty from the open on: its build can run for many frames
    // before FinishSceneBuild sets the flag, and the backup is the only copy of that state.
    bool IsDirty() const { return m_Dirty || (m_BuildActive && m_BuildOpenAsDirty); }
    /// Changes outside the attached history remain dirty until MarkClean.
    void MarkDirty();
    /// Accept the current scene as the clean baseline. A recovered open's state then counts as
    /// saved, also when its build is still running.
    void MarkClean();
    /// True when a save would write another text than the document last read or wrote, although no edit reported a change.
    /// The log names the first object and field. After a write into the world it makes the text of a save, so call it only
    /// before a step that drops the world. It does not make the scene unsaved.
    bool HasUnreportedChange();
    /// Call it once in each frame. The systems prepare a loaded scene in its first frames, and that is no change. An edit in
    /// that time (`isEdited`) ends it.
    void FollowFirstFrames(bool isEdited);

    // Replace the world contents with the given scene.
    bool OpenSceneReplace(const std::filesystem::path& scenePath);
    // Opens the file of the open scene again. The camera, the selection and the open rows of the Hierarchy stay as the
    // editor has them: those in the file are not used.
    // False also when a prefab or a subscene of the new version does not read: a pull can write that file later.
    bool ReloadSceneInPlace();
    // Crash-recovery accept: load the backup scene's CONTENT but keep `scenePath`
    // as the document identity, and open dirty — the recovered state is unsaved
    // until the user explicitly saves it. After the open, the backup of the closed document ends, and a kept backup
    // that the open took whole becomes the scene's own one.
    bool OpenSceneRecovered(const std::filesystem::path& backupScenePath,
                            const std::filesystem::path& scenePath);
    // Add entities from a scene into the current world.
    bool LoadSceneAdditive(const std::filesystem::path& scenePath);
    // Clears the world and starts a new untitled scene seeded by SeedDefaultSceneEntities.
    // The plane and spheres need renderServices: pass the engine's services.
    // Null seeds only the non-mesh entities, for headless tests.
    void NewSceneUntitled(Engine::Renderer::RenderServices* renderServices);

    // Play mode simulates the authored world IN PLACE (PlayModeManager keeps a
    // same-world snapshot and restores it on exit), so while it runs the world
    // holds runtime state, not authored state. The probe reports "play mode is
    // not in its Edit state". Unset means never blocked — a headless or
    // standalone document has no play mode.
    void SetPlayModeProbe(std::function<bool()> isNotEditing);
    bool IsSaveBlockedByPlayMode() const;

    // Why a write to `targetPath` would be refused, in words for the user, or empty when it may proceed.
    // Play mode, a name that is not a scene file name (IsSceneFilePath) and a saved game (Scene::IsSavedGame) are
    // refused for every policy; DegradedSavePolicy::SaveAnyway overrides only a degraded overwrite. Reads the header
    // of the file.
    std::string DescribeSaveRefusal(const std::filesystem::path& targetPath,
                                    DegradedSavePolicy policy) const;

    // Save to current scene path (returns false if untitled).
    //
    // Refuses while play mode is active (see DescribeSaveRefusal). Unless the caller passes SaveAnyway, it also
    // refuses to replace a file of another program (FindWhatSaveReplaces), and a document that loaded DEGRADED:
    // writing back a scene this build could not fully read replaces the user's unreadable data with whatever the
    // fields defaulted to, and the source file is the one copy of it that exists. The refusal
    // happens before any sidecar (.tzone/height layer .gepage/material-library) is touched, so a refused save
    // writes nothing at all.
    bool Save(DegradedSavePolicy degradedPolicy = DegradedSavePolicy::Refuse);
    // Save to a new path and set it as the document path. Saving a degraded document to a DIFFERENT
    // path is the sanctioned escape (the source survives untouched); targeting the document's own
    // path is a Save in disguise and takes the same guard. Play mode refuses either way — a
    // runtime snapshot under a new name would still steal the document identity. A saved game is refused for every
    // policy: the world does not hold the run state of the game.
    bool SaveAs(const std::filesystem::path& scenePath,
                DegradedSavePolicy degradedPolicy = DegradedSavePolicy::Refuse);
    // Why the last Save, SaveAs or SaveBackupCopy did not write everything, in words for the user: why it was refused
    // (DescribeSaveRefusal), the step that failed and its reason, the scene that a Save would replace, or the terrain
    // file that the backup misses. The scene file is as it was, unless the text says that the scene was saved or that
    // the file can no longer be read. Empty when that save went through, and for a backup that was refused.
    const std::optional<std::string>& GetLastSaveFailure() const { return m_LastSaveFailure; }
    // A blocking warning of the last Save or SaveAs, in Markdown: as shown after the save, and as shown
    // when an action (a quit, a scene change) goes on after the warning closes.
    struct SaveWarning
    {
        std::string Markdown;
        std::string BeforeActionMarkdown;
    };
    // Blocking warnings from parts of the last Save or SaveAs that could not write optional sidecar
    // data (for example, a failed baked navigation data write).
    const std::vector<SaveWarning>& GetLastSaveWarnings() const { return m_LastSaveWarnings; }
    // Non-blocking notice from the last Save or SaveAs when optional sidecar data was skipped
    // without a write failure (for example, a navigation bake in progress). Plain text.
    const std::optional<std::string>& GetLastSaveNotice() const { return m_LastSaveNotice; }
    // The lines that the last Save or SaveAs that wrote its file left out, because another component sets their
    // fields each frame (Scene/DrivenFields.h).
    const std::vector<Scene::DrivenLineLeftOut>& GetLastSaveLinesLeftOut() const { return m_LastSaveLinesLeftOut; }

    // Autosave tick: stage dirty payloads and, when there is unsaved work, write the backup scene in the scene's
    // backup folder (SceneBackupRecovery.h). It writes no live file, no file that is not the scene's backup, and
    // does not change the document path or dirty state. The result says what the tick did.
    SceneBackupWrite SaveBackupCopy(SceneBackupRequest request = SceneBackupRequest::Write);
    // The notice for SceneBackupWrite::MissesSculpt about the planets and terrain modifiers that no earlier notice
    // named since the last save or open. Empty when there is none.
    std::optional<std::string> TakeSculptBackupNotice();
    // The tick of an autosave that is off: writes no backup. When the scene or its terrain changed after the backup of
    // this document, marks that backup as older, once. A mark that was not written is tried again at the next tick.
    void MarkBackupOlderAfterChanges();
    // Deletes the backups that this document left in other folders (Editor::DiscardLeftBackups): after a good save, and
    // at a clean close.
    void DiscardLeftBackups() const;
    // True when this document wrote the backup of `scan`.
    bool WroteBackup(const SceneRecoveryScan& scan) const;
    // Ends the backup of the open scene and those that this document left in other folders, because the document closes
    // cleanly.
    void EndBackupsAtCleanClose() const;

    // Editor hierarchy foldout/selection snapshot for the next save (embedded as [hierarchy_ui]).
    void SetHierarchyUiCaptureForSave(std::function<Scene::SceneHierarchyUi()> capture);

    // Consumes embedded [hierarchy_ui] state from the last OpenSceneReplace / NewSceneUntitled (once).
    std::optional<SceneHierarchyUiFromFile> ConsumeHierarchyUiFromLastDocumentLoad();

    // Gives the Scene View's camera: a save writes it as [editor_camera], and a scene build brings first what is
    // largest from there.
    void SetEditorCameraCapture(std::function<Scene::SceneEditorCamera()> capture);

    // Consumes embedded [editor_camera] state from the last OpenSceneReplace (once).
    std::optional<SceneEditorCameraFromFile> ConsumeEditorCameraFromLastDocumentLoad();

    // The call that releases the generated entities the outgoing world holds (the editor services).
    // Runs inside ReleaseSceneScopedState, before World::Clear can restart entity versions, so no
    // stale handle aliases an entity of the incoming scene (SceneSwapOrderingTests).
    void SetSceneScopedGeneratorRelease(std::function<void()> release);

    // The world snapshot that Play takes at entry and puts back at Stop. The apply also puts back the
    // mark of changes outside the history, so a mark made in Play ends with the Play world.
    // Without a world, the capture returns a snapshot with an empty World.
    SceneWorldSnapshot CaptureWorldSnapshot() const;
    bool ApplyWorldSnapshot(const SceneWorldSnapshot& snapshot);

    // Q6 slice 3b: an in-place device rebuild frees the baked HLOD proxy submeshes
    // this scene registered (runtime-generated, so slice 4's asset re-upload does
    // not cover them). Poll the device rebuild generation and, when it moves,
    // re-reconcile — HlodRuntime::ReconcileScene Retires the dead proxies and
    // respawns + re-registers them from the .gehlod cache. Call once per frame from
    // the scene controller; no-op when no rebuild happened or no scene is loaded.
    void PollDeviceRebuildAndRecoverHlod();

    // Drive the deferred scene-build resolve for one frame. A replace-open loads
    // the scene file synchronously but defers the per-entity GPU mesh/material
    // resolve to this budgeted pump so the editor keeps presenting frames while
    // the scene materializes. No-op when no build is in progress. When the pump
    // drains, runs the one-shot tail (HLOD reconcile, structure notify, MarkClean).
    void PumpSceneBuild(std::chrono::milliseconds budget);

    // Resolve any in-flight scene build to completion right now (runs the tail).
    // Called before a world-mutating edit / undo capture / undo-redo so those
    // never touch a half-resolved world — an unresolved MeshRenderer baked into
    // an undo snapshot re-hides the entity permanently. No-op when no build is
    // active, and (like the pump) a no-op while the device is not Healthy.
    void DrainSceneBuild();

    // Main thread, once per frame: the document follows its scene file when the file watcher, on its own thread,
    // reported a move. A move on the main thread is followed at once, and one during a save after the save: all files of
    // a save belong to one path.
    void FollowMovedFiles();

    // Main thread: the scene file while it holds another text than the one that the editor read or wrote last. After a
    // report of the file watcher it looks at the file (AssetFileLook). kMissingAssetFile while the file is gone.
    std::optional<AssetFileContent> GetChangedSceneFile();
    // True when the file at the document's path is another scene: one that was renamed to that path, or one that
    // another program copied there, whose header has another name. A header without a name says nothing: false.
    // Reads the header of the file.
    bool IsAnotherSceneAtPath() const;
    // The number of the look that found GetChangedSceneFile. While that change stands, a new look begins also when
    // another asset file comes or changes, because the scene can name that file.
    uint32 GetSceneFileLook() const { return m_SceneFileLookNumber; }
    // Main thread: true while the scene file still is `changed`. Else GetChangedSceneFile looks at the file again.
    bool IsSceneFileStill(const AssetFileContent& changed);
    // The scene file as the open or the save of this document read or wrote it. The text is empty when the document has
    // no scene file. Each open, save and new scene gives another time.
    const SceneFileVersion& GetSceneFileVersion() const { return m_SceneFileVersion; }

    // Drop an in-flight scene build without finishing it, releasing assets held by
    // the resolve pump. Call before World::Clear on a scene swap and at quit.
    void CancelSceneBuild();

    // True while a deferred scene build is resolving (open began, pump not yet
    // drained). Consumers gate interactions that a half-built world would break
    // (play-mode enter, autosave, undoable edits).
    bool IsSceneBuildInProgress() const { return m_BuildActive; }

    // Progress for a scene-view load indicator. Returns false (leaving args
    // untouched) when no build is active.
    bool GetSceneBuildProgress(uint64_t& outProcessed, uint64_t& outTotal) const;

  private:
    void Unsubscribe();
    void Subscribe();
    void SubscribeToFileReports();
    void UnsubscribeFromFileReports();
    // The present text of the scene file, when it is not the one that the editor read or wrote last. A file that does
    // not read counts as changed (kUnreadableAssetFile), because nobody knows what a save would replace. So does a file
    // that is gone (kMissingAssetFile): it can have a new name, and a save would write the old one again.
    std::optional<AssetFileContent> FindChangedSceneFile() const;
    // Goes on with the look at the scene file that a report began (GetChangedSceneFile).
    void LookAtSceneFile();
    void SetSceneFileVersion(std::optional<SceneFileVersion> version);
    // A structure change of the world marks the scene, except a refresh and the two ends of Play.
    void OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& event);
    // For one call of AssetManager::AssetsRenamed, whose moves happened at the same time. The document takes the new path
    // of its scene file, so that a save does not write the old one again. It does not follow another scene that had taken
    // the path of that file. `scenes` has the files of `report` that are scenes and left their old path. A program that
    // left a new file there moved no scene, but another scene that came to the path of the document still counts.
    void FollowReport(std::span<const AssetRename> report, std::span<const AssetRename> scenes);
    // The scene file of the document is at `path` now.
    void FollowSceneFile(const std::filesystem::path& path);
    // Reads m_KeptLines from the file at the document's path, so a save keeps what another program changed there. The
    // lines stay as they are when the file is gone, cannot be read or is another scene (IsAnotherSceneAtPath).
    void TakeKeptLinesOfSceneFile(Scene::ISceneAssetResolver& resolver);

    // Shared open path: load `contentPath` into the world, adopt `documentPath`
    // as the document identity (recovery loads backup content under the real
    // scene's identity). `openAsDirty` opens the document dirty once the build
    // finishes (crash-recovery: the recovered state is unsaved).
    bool OpenSceneFromFile(const std::filesystem::path& contentPath,
                           const std::filesystem::path& documentPath,
                           bool openAsDirty,
                           bool needsEachFile = false);

    // Run the one-shot tail of a scene open once the resolve pump drains: HLOD
    // reconcile (skipped when `renderServices` is null — headless), structure
    // notify, and MarkClean, unless the scene changed during the build. A recovery open ends dirty. Clears build state.
    void FinishSceneBuild(Engine::Renderer::RenderServices* renderServices);

    // Release everything scoped to the OUTGOING scene, immediately before the
    // world is swapped: the in-flight resolve build, this scene's HLOD proxy
    // clusters, and the resident terrain zone-payload / planet-sculpt edits.
    //
    // Must run BEFORE World::Clear, not after. Clear recycles entity indices and
    // can restart versions in place, so a cluster's proxy handle held across it
    // can alias an unrelated freshly-loaded entity that IsValid cannot distinguish
    // — and Retire would destroy it.
    //
    // Callers are the two swap sites, OpenSceneFromFile and NewSceneUntitled.
    // NEVER LoadSceneAdditive: that path keeps the world, so retiring proxies
    // there destroys the surviving scene's far-field geometry and the payload
    // reset discards its live terrain edits.
    void ReleaseSceneScopedState(Engine::Renderer::RenderServices* renderServices);

    // Reconcile (or retire) this scene's baked HLOD proxy clusters against the
    // current world. Shared by OpenSceneReplace and the device-rebuild recovery.
    void ReconcileHlodForScene(const std::filesystem::path& scenePath,
                               Engine::Renderer::RenderServices& renderServices);

    ECS::World* m_World = nullptr; // not owned
    EditorChangeNotifications* m_Notifications = nullptr; // not owned

    std::function<bool()> m_PlayModeProbe;

    EditorChangeNotifications::SubscriptionToken m_SubComponent{};
    EditorChangeNotifications::SubscriptionToken m_SubStructure{};

    void RecordAdditiveLoad(const std::vector<uint8_t>& before);

    // Makes the world, whose content is already in place, a new clean document with no path and no record of the scene
    // before it.
    void TakeUntitledDocument();

    // Announce and record `error`; `contentPath` names the file when the error names none. A failure that
    // cleared the world makes the document an untitled one.
    void RecordLoadFailure(const std::filesystem::path& documentPath,
                           const std::filesystem::path& contentPath,
                           const Scene::SceneIOError& error);

    // Announce and record `census` against `documentPath` when it holds anything, or clear a
    // standing record when it does not. Called after every successful document load.
    void RecordLoadDegradation(const std::filesystem::path& documentPath,
                               Scene::SceneDegradation census);

    // The degraded-overwrite refusal text for `targetPath`, naming what a save would cost.
    // Only valid while a degraded record stands (WouldRefuseDegradedOverwrite gates the call).
    std::string DescribeDegradedRefusal(const std::filesystem::path& targetPath) const;

    // The one refusal both write paths take: logs whichever reason applies, keeps it for GetLastSaveFailure
    // and returns true.
    bool RefuseSaveWrite(const std::filesystem::path& targetPath, DegradedSavePolicy policy);

    // True when the document was read from the scene file at `scenePath`.
    bool IsOpenedFromDisk(const std::filesystem::path& scenePath) const;

    // Makes the backup folder of `scenePath` this document's (ClaimSceneBackupFolder). False: write nothing there.
    bool ClaimBackupFolder(const std::filesystem::path& scenePath, bool* manifestDoesNotOpen = nullptr) const;

    // Re-derives the display name from the scene path, decorating it while a degraded record stands and while the scene
    // file is gone.
    void RefreshDisplayName();

    // The step a save is in, so that a step that throws is named in the error. SceneWritten is
    // true once the scene's bytes are on disk.
    struct SaveProgress
    {
        std::string_view Step;
        bool SceneWritten = false;
        ScenePayloadPlacements Payloads; // what the save did to the payloads so far
        std::vector<MintedTerrainMaterialLibrary> MintedLibraries; // the material libraries that the save made
        std::vector<std::filesystem::path> TerrainToLeave; // DegradedSavePolicy::LeaveChangedTerrain
    };
    // Where a save to `target` writes its terrain files.
    ScenePayloadRoot PayloadRootOf(const std::filesystem::path& target, const SaveProgress& progress) const;
    // FindWhatSaveReplaces(target). `policy` can move the changed terrain files to `progress`: the save leaves them.
    SceneSaveReplacements TakeWhatSaveReplaces(const std::filesystem::path& target, DegradedSavePolicy policy,
                                               SaveProgress& progress);
    // Writes the payloads of a save into `root`; false when one has no file that the saved scene can name.
    bool FlushScenePayloads(const ScenePayloadRoot& root, TerrainECS::TerrainService& terrain, SaveProgress& progress);
    // Ends a save before its scene file: gives back what `progress` did and keeps `why` for the failure notice.
    bool StopSaveBeforeSceneWrite(const std::filesystem::path& scenePath, const SaveProgress& progress,
                                  std::string_view why);
    // For a save whose scene file was not written: gives back the payload references and the material library
    // bindings that `progress` changed, and deletes the files that the save made.
    void ReturnSaveProgress(const SaveProgress& progress);
    // Stages the terrain changes in the scene's backup folder, or only looks for them (FindUnstaged). Returns how many
    // files it wrote; m_ZoneStagingLedger says what the folder misses.
    uint32_t FlushTerrainBackup(ZonePayloadFlushMode mode);
    bool BackupMissesTerrain() const;
    // `result`, or what the backup misses of the terrain after FlushTerrainBackup.
    SceneBackupWrite WithMissedTerrain(SceneBackupWrite result) const;
    // For a save that wrote the scene file `scenePath`: records what `progress` did to the payload references, deletes
    // the payload files that the scene names no longer, and writes the sculpts of the subscenes. Returns the strokes
    // that are not written; m_LastSaveFailure then has the reasons. Call it before m_ScenePath changes.
    std::vector<UnsavedTerrainStrokes> FinishScenePayloads(const std::filesystem::path& scenePath,
                                                           SaveProgress& progress);
    // For a save that wrote the scene file at m_ScenePath and owns its backup folder: the backup folder then has the
    // `unsaved` strokes as they are now, and nothing older. Returns false when it misses strokes.
    bool ReplaceAutosave(std::span<const UnsavedTerrainStrokes> unsaved);
    // Records whether the backup on the disk is `older` than the last changes. False when the manifest did not get it.
    bool RecordBackupAge(bool older);
    // The bodies of Save, SaveAs and SaveBackupCopy. Their public callers contain a throw.
    bool SaveSteps(DegradedSavePolicy degradedPolicy, SaveProgress& progress);
    bool SaveAsSteps(const std::filesystem::path& scenePath, DegradedSavePolicy degradedPolicy,
                     SaveProgress& progress);
    SceneBackupWrite SaveBackupCopySteps(SceneBackupRequest request, SaveProgress& progress);
    // The state that a backup written now holds.
    struct BackedUpState
    {
        uint64 Edits = 0; // m_EditCount
        Scene::SavedContentMark Content;
        // The terrain that the backup does not hold (m_ZoneStagingLedger). Its manifest says so.
        std::filesystem::path UnstagedFile;
        bool MissesEmptiedSculpt = false;
        bool MissesStrokesForAnotherEditor = false;
        std::vector<TerrainWithoutBackup> WithoutBackup;
        // The list of saved layers in the manifest (PlanetLayerReferences::SavedLayersOutside).
        std::optional<std::vector<GUID>> SavedLayers;
        // The write time of the backup scene. Another editor can write it too, and a save that cannot delete it puts a
        // mark there (RemoveSupersededSceneBackup).
        std::optional<std::filesystem::file_time_type> FileTime;
        // The write time of the scene file. When another program writes that file, for example a pull, the next backup
        // takes the comments, includes and materials that it has now (m_KeptLines).
        std::optional<std::filesystem::file_time_type> SceneFileTime;

        bool operator==(const BackedUpState&) const = default;
    };
    BackedUpState ReadBackedUpState() const;
    // True when the next open offers a backup that holds the scene as it is now, as far as `backedUp` tells: this
    // document wrote it last, and since then no edit, no open edit and no recorded write to the world, and no other
    // program wrote the scene file.
    bool IsBackupUpToDate(const std::optional<BackedUpState>& backedUp) const;
    // Called only from inside a catch block: logs the step that threw and why, and records it in
    // m_LastSaveFailure when the scene was not written. Returns whether the save wrote everything before the throw.
    bool ReportThrownSaveStep(const std::filesystem::path& scenePath, const SaveProgress& progress);

    std::optional<std::filesystem::path> m_ScenePath;
    // The old path of another scene that was renamed to m_ScenePath, until this document writes over it.
    std::optional<std::filesystem::path> m_SceneAtDocumentPath;
    bool m_IsSceneAtPathFromDatabase = false; // an update by version control made that rename
    // The owner id in the manifest of each backup folder this document writes. A new scene or an open makes a
    // new one.
    std::string m_BackupOwnerId;
    // The backup scene that this document wrote last, for a save while a program holds the backup or its manifest.
    // Empty after an open.
    std::optional<WrittenSceneBackup> m_WrittenBackup;
    // The scene file the last completed open read. Its backup folder is this document's, whoever wrote it.
    std::optional<std::filesystem::path> m_PathOpenedFromDisk;
    // The scene file as this document last read or wrote it. A backup records it, so a restore replaces no scene file
    // that another program changed.
    std::optional<AssetFileContent> m_SceneFileContent;
    SceneFileVersion m_SceneFileVersion; // the text that m_SceneFileContent is about
    std::optional<AssetFileContent> m_ChangedSceneFile; // the result of the last look
    AssetFileLook m_SceneFileLook;
    uint32 m_SceneFileLookNumber = 0;
    std::optional<std::string> m_LastSaveFailure;
    std::vector<SaveWarning> m_LastSaveWarnings;
    std::optional<std::string> m_LastSaveNotice;
    std::vector<Scene::DrivenLineLeftOut> m_LastSaveLinesLeftOut;
    DrivenLinesLeftOutLog m_LinesLeftOutLog;
    std::optional<std::string> m_DisplaySceneName;
    std::optional<SceneLoadFailure> m_LastLoadFailure;
    std::optional<SceneLoadDegraded> m_LastLoadDegraded;
    UndoRedoService* m_History = nullptr;
    EventSubscription m_HistoryChanged;
    EventSubscription m_StepReplayed;
    // What the asset manager reported, on whichever thread, until FollowMovedFiles and GetChangedSceneFile take it. The
    // subscriptions hold it too: the file watcher's call can end after the document.
    struct FileReports;
    std::shared_ptr<FileReports> m_FileReports;
    class SaveScope; // m_IsSaving for the time of a save
    bool m_IsSaving = false;
    EventSubscription m_AssetsRenamed;
    uint32 m_SceneFileCallback = 0; // the handle at the asset event dispatcher
    void RefreshDirtyState();
    void OnHistoryChanged();
    // Points the zones and the planets that name a payload reference that a save replaced (an undo, a redo or a
    // restored component brought it back) at the reference of the open scene. A planet keeps a replaced reference that
    // a step after that save gave it.
    void ResolveReplacedPayloads();
    bool m_Dirty = false;
    bool m_UntrackedDirty = false;
    bool m_DirtyRefreshPending = false;
    // What a save writes beside the world (TakeKeptLinesOfSceneFile). A new scene has no such lines.
    Scene::KeptSceneLines m_KeptLines;
    // The name in the header of the file at m_ScenePath when this document last read or wrote it. It is not the file
    // name when a person copied or renamed the file. Empty after a restore, which reads the backup.
    std::string m_NameInSceneFile;

    std::optional<SceneHierarchyUiFromFile> m_PendingHierarchyUiFromLoad;
    std::function<Scene::SceneHierarchyUi()> m_HierarchyUiCaptureForSave;

    std::optional<SceneEditorCameraFromFile> m_PendingEditorCameraFromLoad;
    std::function<Scene::SceneEditorCamera()> m_EditorCameraCapture;

    std::function<void()> m_SceneScopedGeneratorRelease;

    // Last device rebuild generation seen by PollDeviceRebuildAndRecoverHlod, so
    // the HLOD re-reconcile runs at most once per rebuild.
    uint64_t m_LastDeviceRebuildGeneration = 0;

    // Deferred scene-build state. A replace-open Begins the pump and returns; the
    // per-frame PumpSceneBuild drains it, then FinishSceneBuild runs the tail.
    Engine::Renderer::SceneBuildPump m_BuildPump;
    void GiveSceneViewToBuild();
    std::optional<std::filesystem::path> m_BuildDocumentPath;
    bool m_BuildActive = false;
    bool m_BuildOpenAsDirty = false;
    std::chrono::steady_clock::time_point m_BuildStartTime{};

    // Main-thread CPU actually spent inside the resolve pump, summed over every
    // step. Distinct from the wall-clock the build spans: the pump is budgeted
    // per frame, so wall-clock counts the frames it waited through and says
    // nothing about how much work the resolve costs. Only the CPU figure can
    // tell "the pump is expensive" from "the pump is spread thin".
    double m_BuildPumpCpuMs = 0.0;

    // Autosave payload staging bookkeeping (reset on document load): which
    // DataVersion each zone was last staged at, so an idle timer tick re-stages
    // nothing. See ZonePayloadFlushMode::StageBackup.
    ZonePayloadStagingLedger m_ZoneStagingLedger;
    // The backup scene on disk has changes that the saved scene does not have. An undo to the saved scene makes such a
    // backup older than the last changes.
    bool m_BackupHoldsUnsavedScene = false;
    // True when no write came after m_ContentOfFile.
    bool HoldsContentOfFile() const;
    // Keeps m_ContentOfFile up to date over a changed prefab file, which is no change of the scene.
    void FollowPrefabChanges();
    // Takes m_ContentOfFile now, and again in the first frames that follow.
    void KeepContentOfLoadedWorld();
    // The world when it was last the content of the scene file: after a load, a save, a new scene and the end of Play, and
    // after a changed prefab file wrote into it.
    std::optional<Scene::SavedContentMark> m_ContentOfFile;
    // The frames in which FollowFirstFrames still takes m_ContentOfFile again. It ends early after a frame without a write.
    static constexpr uint32 kMostFirstFrames = 8;
    uint32 m_FirstFramesLeft = 0;
    // The world was the content of the file before Play, or before a prefab file change.
    bool m_HeldContentBeforePlay = false;
    bool m_HeldContentBeforePrefab = false;
    EventSubscription m_PrefabChanging;
    EventSubscription m_PrefabChanged;
    // One more for each change that the document or its history reports, an undo included. It never goes back.
    uint64 m_EditCount = 0;
    // The state that the backup on disk holds. Empty after a tick that ended with no backup, or that could not write
    // what the manifest says of it: the scene file, the saved sculpts, the age. An open, a Restore and a save keep it,
    // but it does not match after them: each change adds to m_EditCount, and an open gives a new m_BackupOwnerId.
    std::optional<BackedUpState> m_BackedUpState;
    // The backup on disk that this document wrote or restored, for MarkBackupOlderAfterChanges.
    enum class BackupState
    {
        None,    // there is none, or it is marked as older
        Current, // the scene did not change after it
        Changed, // it waits for the mark
    };
    BackupState m_BackupState = BackupState::None;
    // The payload references that the written saves replaced, until the document opens another scene.
    ScenePayloadMoves m_PayloadMoves;
    PlanetLayerReferences m_PlanetLayers;
    // The planets and terrain modifiers that TakeSculptBackupNotice named.
    std::vector<ECS::EntityHandle> m_NamedWithoutBackup;
};

} // namespace Editor
} // namespace GameEngine
