#pragma once

#include "DrivenFields/DrivenLinesLeftOutLog.h"
#include "EditorChangeNotifications.h"
#include "Engine/Rendering/SceneBuildPump.h"
#include "Events/Event.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneLoadFailure.h"
#include "Terrain/TerrainZonePayloadSaver.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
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
struct SceneWorldSnapshot;
enum class SceneBackupWrite : std::uint8_t;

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
    std::optional<std::string> GetDisplaySceneName() const;

    // The last scene open that failed. A failure whose WorldCleared is set means
    // the document has NO path: the world holds a partial load, so this manager
    // refuses to keep naming (and therefore refuses to let Save overwrite) the
    // scene that is no longer in it.
    //
    // Cleared by whatever gives the world a document again — a successful
    // replace or recovery open, NewSceneUntitled, or SaveAs. A successful
    // ADDITIVE load clears it only when the standing failure left the document
    // intact: additive restores nothing and names nothing, so on a cleared world
    // it just adds entities to the partial load, and dropping the record there
    // would resume claiming the world is a scene.
    const std::optional<SceneLoadFailure>& GetLastLoadFailure() const { return m_LastLoadFailure; }

    // The document a failed open left partly loaded in the world, for as long as the world holds
    // that partial load. It outlives the failure record that set it: a later open that fails
    // before the clear replaces the record but leaves this world in place. Cleared by what gives
    // the world a document again (a successful replace or recovery open, NewSceneUntitled, SaveAs);
    // an additive load adds to the partial load and leaves it standing.
    const std::optional<std::filesystem::path>& GetPartialLoadDocument() const { return m_PartialLoadDocument; }

    // The last scene open that loaded but could not apply everything in the file. Unlike a failure,
    // the document is real and keeps its path — this is what Save interposes on, and what tells the
    // user which assignments are missing before they overwrite the file.
    //
    // Cleared by whatever gives the world a different document (a successful replace/recovery open,
    // NewSceneUntitled, SaveAs to a new path) and by an accepted SaveAnyway, after which the file on
    // disk and the world agree again.
    // The record as the load left it, less the skips the user discarded (DiscardLoadSkip). The title
    // decoration and the autosave gate read it. A report of what a save does now reads the outstanding
    // view below: an override can retire after the load, and this record does not see it.
    const std::optional<SceneLoadDegraded>& GetLastLoadDegraded() const { return m_LastLoadDegraded; }

    // The same record filtered to the skips still outstanding against the world — see
    // Scene::SkipIsOutstanding. This is what the debug surface reports and what the save guard and
    // its prompt count, so that a field the user discarded stops being described as text a save
    // will write back. Allocates; take it once per report rather than per row.
    std::optional<SceneLoadDegraded> GetOutstandingLoadDegraded() const;

    // Cheap count of the above, for the guard's yes/no. Zero means every unreadable assignment has
    // been adjudicated and there is nothing left for the guard to protect.
    std::size_t OutstandingDegradedSkipCount() const;

    // Takes the skip at `index` out of the last load's record: the user discards an override line that a save
    // drops, so the save guard stops counting it. Empty when there is no such skip. Marks the document dirty.
    std::optional<Scene::SceneDegradation::Skip> DiscardLoadSkip(std::size_t index);
    // Puts back at `index` a skip that DiscardLoadSkip took out: the undo of the discard. Marks the document dirty.
    void RestoreLoadSkip(std::size_t index, Scene::SceneDegradation::Skip skip);

    // Whether a save aimed at `targetPath` would be refused because this document did not fully
    // load and that path is the file it was read from. Callers use it to tell that refusal apart
    // from an ordinary write failure, which has no force/confirm escape to point the user at.
    bool WouldRefuseDegradedOverwrite(const std::filesystem::path& targetPath,
                                      DegradedSavePolicy policy) const;

    // A scene opened from its backup is dirty from the open on: its build can run for many frames
    // before FinishSceneBuild sets the flag, and the backup is the only copy of that state.
    bool IsDirty() const { return m_Dirty || (m_BuildActive && m_BuildOpenAsDirty); }
    /// Changes outside the attached history remain dirty until MarkClean.
    void MarkDirty();
    /// Accept the current scene as the clean baseline. A recovered open's state then counts as
    /// saved, also when its build is still running.
    void MarkClean();

    // Replace the world contents with the given scene.
    bool OpenSceneReplace(const std::filesystem::path& scenePath);
    // Crash-recovery accept: load the backup scene's CONTENT but keep `scenePath`
    // as the document identity, and open dirty — the recovered state is unsaved
    // until the user explicitly saves it.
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

    // Why a write to `targetPath` would be refused, or empty when it may proceed. Play mode and a name
    // that is not a scene file name (IsSceneFilePath) are refused for every policy;
    // DegradedSavePolicy::SaveAnyway overrides only a degraded overwrite.
    std::string DescribeSaveRefusal(const std::filesystem::path& targetPath,
                                    DegradedSavePolicy policy) const;

    // Save to current scene path (returns false if untitled).
    //
    // Refuses while play mode is active (see DescribeSaveRefusal), and refuses a document that
    // loaded DEGRADED unless the caller passes SaveAnyway: writing back a
    // scene this build could not fully read replaces the user's unreadable data with whatever the
    // fields defaulted to, and the source file is the one copy of it that exists. The refusal
    // happens before any sidecar (.tzone/height layer .gepage/material-library) is touched, so a refused save
    // writes nothing at all.
    bool Save(DegradedSavePolicy degradedPolicy = DegradedSavePolicy::Refuse);
    // Save to a new path and set it as the document path. Saving a degraded document to a DIFFERENT
    // path is the sanctioned escape (the source survives untouched); targeting the document's own
    // path is a Save in disguise and takes the same guard. Play mode refuses either way — a
    // runtime snapshot under a new name would still steal the document identity.
    bool SaveAs(const std::filesystem::path& scenePath,
                DegradedSavePolicy degradedPolicy = DegradedSavePolicy::Refuse);
    // Why the last Save, SaveAs or SaveBackupCopy stopped before its file was written, in words for
    // the user: the step and its reason. Empty when that save went through or was refused.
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
    SceneBackupWrite SaveBackupCopy();

    // Editor hierarchy foldout/selection snapshot for the next save (embedded as [hierarchy_ui]).
    void SetHierarchyUiCaptureForSave(std::function<Scene::SceneHierarchyUi()> capture);

    // Consumes embedded [hierarchy_ui] state from the last OpenSceneReplace / NewSceneUntitled (once).
    std::optional<SceneHierarchyUiFromFile> ConsumeHierarchyUiFromLastDocumentLoad();

    // Editor scene-view camera pose snapshot for the next save (embedded as [editor_camera]).
    void SetEditorCameraCaptureForSave(std::function<Scene::SceneEditorCamera()> capture);

    // Consumes embedded [editor_camera] state from the last OpenSceneReplace (once).
    std::optional<SceneEditorCameraFromFile> ConsumeEditorCameraFromLastDocumentLoad();

    // The call that releases the generated entities the outgoing world holds (the editor services).
    // Runs inside ReleaseSceneScopedState, before World::Clear restarts entity versions, so no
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
    // A structure change of the world marks the scene, except a refresh and the two ends of Play.
    void OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& event);

    // Shared open path: load `contentPath` into the world, adopt `documentPath`
    // as the document identity (recovery loads backup content under the real
    // scene's identity). `openAsDirty` opens the document dirty once the build
    // finishes (crash-recovery: the recovered state is unsaved).
    bool OpenSceneFromFile(const std::filesystem::path& contentPath,
                           const std::filesystem::path& documentPath,
                           bool openAsDirty);

    // Run the one-shot tail of a scene open once the resolve pump drains: HLOD
    // reconcile (skipped when `renderServices` is null — headless), structure
    // notify, and MarkClean (+ MarkDirty for a recovery open). Clears build state.
    void FinishSceneBuild(Engine::Renderer::RenderServices* renderServices);

    // Release everything scoped to the OUTGOING scene, immediately before the
    // world is swapped: the in-flight resolve build, this scene's HLOD proxy
    // clusters, and the resident terrain zone-payload / planet-sculpt edits.
    //
    // Must run BEFORE World::Clear, not after. Clear recycles entity indices and
    // restarts versions in place, so a cluster's proxy handle held across it
    // aliases an unrelated freshly-loaded entity that IsValid cannot distinguish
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

    // Announce and record `error`; `contentPath` names the file when the error names none. When the
    // world was already cleared, drop the document identity: nothing may report a scene not in the world.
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

    // The one refusal both write paths take: logs whichever reason applies and returns true.
    bool RefuseSaveWrite(const std::filesystem::path& targetPath, DegradedSavePolicy policy) const;

    // Makes the backup folder of `scenePath` this document's (ClaimSceneBackupFolder). False: write nothing there.
    bool ClaimBackupFolder(const std::filesystem::path& scenePath) const;

    // Re-derives the display name from the scene path, decorating it while a degraded record stands.
    void RefreshDisplayNameForDegradation();

    // The step a save is in, so that a step that throws is named in the error. SceneWritten is
    // true once the scene's bytes are on disk.
    struct SaveProgress
    {
        std::string_view Step;
        bool SceneWritten = false;
    };
    // The bodies of Save, SaveAs and SaveBackupCopy. Their public callers contain a throw.
    bool SaveSteps(DegradedSavePolicy degradedPolicy, SaveProgress& progress);
    bool SaveAsSteps(const std::filesystem::path& scenePath, DegradedSavePolicy degradedPolicy,
                     SaveProgress& progress);
    SceneBackupWrite SaveBackupCopySteps(SaveProgress& progress);
    // Called only from inside a catch block: logs the step that threw and why, and records it in
    // m_LastSaveFailure when the scene was not written. Returns whether the scene was written.
    bool ReportThrownSaveStep(const std::filesystem::path& scenePath, const SaveProgress& progress);

    std::optional<std::filesystem::path> m_ScenePath;
    // The owner id in the manifest of each backup folder this document writes. A new scene or an open makes a
    // new one.
    std::string m_BackupOwnerId;
    // The scene file the last completed open read. Its backup folder is this document's, whoever wrote it.
    std::optional<std::filesystem::path> m_PathOpenedFromDisk;
    std::optional<std::string> m_LastSaveFailure;
    std::vector<SaveWarning> m_LastSaveWarnings;
    std::optional<std::string> m_LastSaveNotice;
    std::vector<Scene::DrivenLineLeftOut> m_LastSaveLinesLeftOut;
    DrivenLinesLeftOutLog m_LinesLeftOutLog;
    std::optional<std::string> m_DisplaySceneName;
    std::optional<SceneLoadFailure> m_LastLoadFailure;
    std::optional<std::filesystem::path> m_PartialLoadDocument;
    std::optional<SceneLoadDegraded> m_LastLoadDegraded;
    UndoRedoService* m_History = nullptr;
    EventSubscription m_HistoryChanged;
    void RefreshDirtyState();
    void OnHistoryChanged();
    bool m_Dirty = false;
    bool m_UntrackedDirty = false;
    bool m_DirtyRefreshPending = false;

    std::optional<SceneHierarchyUiFromFile> m_PendingHierarchyUiFromLoad;
    std::function<Scene::SceneHierarchyUi()> m_HierarchyUiCaptureForSave;

    std::optional<SceneEditorCameraFromFile> m_PendingEditorCameraFromLoad;
    std::function<Scene::SceneEditorCamera()> m_EditorCameraCaptureForSave;

    std::function<void()> m_SceneScopedGeneratorRelease;

    // Last device rebuild generation seen by PollDeviceRebuildAndRecoverHlod, so
    // the HLOD re-reconcile runs at most once per rebuild.
    uint64_t m_LastDeviceRebuildGeneration = 0;

    // Deferred scene-build state. A replace-open Begins the pump and returns; the
    // per-frame PumpSceneBuild drains it, then FinishSceneBuild runs the tail.
    Engine::Renderer::SceneBuildPump m_BuildPump;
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
    // nothing. See ZonePayloadFlushMode::BackupExistingOnly.
    ZonePayloadStagingLedger m_ZoneStagingLedger;
};

} // namespace Editor
} // namespace GameEngine
