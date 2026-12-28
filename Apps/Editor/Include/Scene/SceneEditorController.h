#pragma once

#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneFileVersion.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneLoadFailure.h"
#include "Terrain/SharedSculptNotice.h"
#include "ECS/ChangeFilter.h"
#include "Types/ScopedSubscription.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine
{
class ConfirmActionModal;
class RestoreSceneBackupModal;
class SaveSceneAsModal;
class SaveSceneChangesModal;
class UIElement;
class UIManager;
namespace ECS
{
class World;
}
namespace Input
{
class InputSystem;
}

// Editor glue for scene authoring UX:
// - Handles Ctrl+S (save/save-as)
// - Handles open scene (replace/additive) with dirty prompting
// - Owns SceneDocumentManager + scene modals
namespace Editor
{
class UndoRedoService;
class EditorChangeNotifications;
class SceneDocumentManager;
struct SceneViewNoticeAction;
struct SceneWorldSnapshot;
struct StatusBarItemDisplay;
class StatusBarItemRegistry;

class SceneEditorController
{
  public:
    SceneEditorController();
    ~SceneEditorController();

    void AttachToRoot(UIElement& root,
                      ECS::World& world,
                      Editor::EditorChangeNotifications& notifications,
                      Editor::UndoRedoService* undoRedo);

    // Called per frame from EditorApplication::Update (outside UI callbacks).
    void Update(Input::InputSystem* inputSystem);

    // Hook from AssetsPanel double-click open.
    // Returns true if the controller handled the open.
    bool HandleAssetOpen(const std::filesystem::path& path);

    // Headless/automation answer for the prompts an open can raise. Prompt is
    // the interactive default. Discard and Restore both resolve the dirty-scene
    // prompt as Don't Save; they differ on the crash-recovery prompt: Discard
    // deletes the autosave staging and opens the last saved state, Restore
    // promotes it and opens the autosaved work.
    enum class OpenRestorePolicy
    {
        Prompt,
        Discard,
        Restore
    };

    // Queues the open of `path` for the next Update. Refused while Play Mode runs, because the open would replace the
    // world that Stop puts back, and while a project switch runs (CloseSceneForProjectSwitch). A refusal shows a notice
    // that states the cause and returns false, with that text in `outError` when it is set.
    bool RequestOpenScene(const std::filesystem::path& path, bool additive,
                          OpenRestorePolicy restorePolicy = OpenRestorePolicy::Prompt, std::string* outError = nullptr);

    // Create a fresh untitled scene (prompts to save if dirty). Refused with a notice while a project switch runs.
    void RequestNewScene();

    // Called once a project has opened, with the workspace root already on it:
    // opens the project's startup scene (Projects/ProjectStartupScene.h), or a
    // default scene when it names none. Prompts like any open when the outgoing
    // scene is dirty, unless `outgoingChangesDiscarded`: the outgoing scene is
    // the interim one of the boot, which holds no work.
    void OpenProjectStartupScene(const std::filesystem::path& projectRoot, bool outgoingChangesDiscarded);

    // Starts the switch to `openingProject`, while the asset registry and the C++ modules are those of the outgoing
    // project: closes the scene and its dialogs, and leaves an untitled scene. No scene opens and Play does not start
    // until OpenProjectStartupScene or ReopenSceneAfterFailedProjectSwitch. `changesDiscarded`: the user chose Don't
    // Save; any other change goes into the autosave backup.
    void CloseSceneForProjectSwitch(const std::filesystem::path& openingProject, bool changesDiscarded);
    // Ends a switch that failed, once the outgoing project is open again: opens the scene that the switch closed. An
    // untitled scene has no file to open.
    void ReopenSceneAfterFailedProjectSwitch();

    // Top toolbar save icon / menu: same behavior as Editor.Global.SaveScene (Ctrl+S).
    void RequestSaveScene();
    /// For an editor that shows nothing, after a lost graphics device: saves the scene and the unsaved documents of
    /// each UnsavedDocumentOwner, and asks nothing. What its own file cannot take without a question goes into a new
    /// file beside it. A document without a file, and an open saved game, go into the assets folder (FreeRecoveredPath).
    /// Strokes on terrain that no new file can take stay unsaved. Returns what the user has to read before the editor
    /// exits, also about `droppedPlayEdits` (PlayModeManager::ExitPlayModeWithoutReview); empty when each document is in
    /// its own file.
    std::string SaveAllWithoutAScreen(const std::vector<std::string>& droppedPlayEdits);
    /// Save As dialog (e.g. toolbar save with Shift held).
    void RequestSaveSceneAs();
    // Discard unsaved edits. Saved documents reload from disk; untitled
    // documents become a new default scene. Shows a confirmation first.
    // Play mode is a no-op (the simulated world must not replace the document).
    void RequestRevertScene();

    // Play-state probe forwarded to the document manager, which refuses saves for
    // as long as it reports true. See SceneDocumentManager::SetPlayModeProbe.
    // Held until AttachToRoot builds the document if it arrives before that.
    void SetPlayModeProbe(std::function<bool()> isNotEditing);

    // Synchronous save for automation/IPC (no modal). Both route through
    // SceneDocumentManager::Save / SaveAs so hierarchy-UI capture + MarkClean +
    // recent-list + OnAfterSave happen exactly as the menu path does.
    // Both refuse while play mode runs, reporting kSaveBlockedDuringPlayMessage.
    // Save to the active scene path; fails (sets *outError) when the document is untitled.
    // Automation save. Refuses a degraded document, and a save that replaces a file of another program
    // (SceneDocumentManager::FindWhatSaveReplaces), unless `degradedPolicy` says otherwise, and reports why in outError
    // so the caller can print the loss before deciding.
    bool SaveActiveScene(std::string* outError,
                         DegradedSavePolicy degradedPolicy = DegradedSavePolicy::Refuse);
    // Save to `scenePath` and adopt it as the active document path.
    bool SaveActiveSceneAs(const std::filesystem::path& scenePath, std::string* outError,
                           DegradedSavePolicy degradedPolicy = DegradedSavePolicy::Refuse);

    // Periodic autosave to the scene's folder in the project's `.Editor/Backups` folder (see settings).
    // Call from EditorApplication::Update.
    // When another file holds that name, autosave keeps it and shows one notice for the opened scene.
    void TickAutoSave(float deltaSeconds, bool inhibitWhileNotEditing);
    // The auto-save preferences. The controller reads them from the editor preferences when it
    // attaches; the tick reads no file, so the settings page reports each change here.
    void SetAutoSaveEnabled(bool enabled);
    void SetAutoSaveIntervalSeconds(double seconds);

    /// For an action that closes the project ("quitting", "opening another project"): when that loses work
    /// (ClosingProjectLosesWork), asks once "Save before <action>?" for the scene and for the unsaved documents of each
    /// UnsavedDocumentOwner, which the question names; otherwise invokes `proceed` immediately. When the user Saves (or
    /// chooses Don't Save / completes Save As), `proceed` runs exactly once, told whether the changes were discarded
    /// (Don't Save). The answer belongs to that action alone: a caller whose scene change follows passes it on
    /// (OpenProjectStartupScene), and any other scene change still asks. Cancel, in the prompt or in Save As, runs
    /// `canceled` (optional) instead. When a document is not saved, the question comes back with the reason. A Cancel
    /// in a question of a document runs neither.
    void PromptSaveBefore(const std::string& action, std::function<void(bool changesDiscarded)> proceed,
                          std::function<void()> canceled);

    // Runs `open` for the project `projectPath` after the prompt to save the scene's changes (PromptSaveBefore).
    // Refused while Play Mode runs, at the request and again at the prompt's answer, because Play can start while the
    // prompt waits. A project that the editor does not open (DescribeUnopenableProject) is refused before the prompt,
    // and `pickAnother` runs when the person closes that notice. A refusal shows a notice that states the fix. False
    // when the request is refused.
    bool RequestProjectOpen(const std::filesystem::path& projectPath, std::function<void(bool changesDiscarded)> open,
                            std::function<void()> pickAnother);

    // Clean close of the active document (scene switch, a resolved quit): delete its backup folder, so the next open
    // of this scene shows no recovery prompt. Call it while the engine is alive: the folder is found through the asset
    // registry. No-op for an untitled document.
    void CleanupBackupsForCleanClose();

    // Quit teardown of the active document while the engine is alive: resolves autosave backups before
    // cancelling any in-flight scene build so build-pump assets release before EngineCore::Shutdown.
    void ShutdownForQuit(bool unsavedChangesDiscarded);

    // The world snapshot that Play takes at entry and puts back at Stop (SceneDocumentManager).
    SceneWorldSnapshot CaptureWorldSnapshot() const;
    bool ApplyWorldSnapshot(const SceneWorldSnapshot& snapshot);

    std::optional<std::filesystem::path> GetActiveScenePath() const;
    // Null without a saved scene. For a caller that compares the path each frame, because it copies nothing.
    const std::filesystem::path* FindActiveScenePath() const;
    std::optional<std::string> GetActiveSceneDisplayName() const;
    std::vector<std::filesystem::path> GetRecentScenePaths() const;

    // The last scene open that failed. A replace-open failure that had already
    // cleared the world leaves NO active scene path — the entities on screen are
    // a partial load, and this is the only thing that says so.
    const std::optional<SceneLoadFailure>& GetLastSceneLoadFailure() const;

    // The document of the open scene; null until AttachToRoot.
    SceneDocumentManager* GetDocument() const { return m_Doc.get(); }

    // The last scene open that loaded without being able to apply everything in the file, less the
    // skips the user discarded: see SceneDocumentManager::GetLastLoadDegraded.
    const std::optional<SceneLoadDegraded>& GetLastSceneLoadDegraded() const;

    // The same record filtered to what is still outstanding, which is what Save is guarded on and
    // what any surface reporting on a save must use: see
    // SceneDocumentManager::GetOutstandingLoadDegraded.
    std::optional<SceneLoadDegraded> GetOutstandingSceneLoadDegraded() const;

    // True when a save of the scene would write something: the question of the unsaved mark and of the Save button.
    bool IsSceneDirty() const;
    // True when work is lost if the scene closes: IsSceneDirty, and strokes on terrain that is no longer in the scene,
    // which no save writes and which an undo can bring back. The question of everything that closes or replaces it.
    bool ClosingLosesWork() const;
    // True when work is lost if the project closes: ClosingLosesWork, and the unsaved documents of each
    // UnsavedDocumentOwner, which stay when another scene opens. The question of a quit and of the open of another
    // project (PromptSaveBefore).
    bool ClosingProjectLosesWork() const;
    void MarkSceneDirty();

    // True while a replace-open's deferred entity resolve is still draining across
    // frames (see SceneDocumentManager::PumpSceneBuild). Gates interactions that a
    // half-built world would corrupt — play-mode enter, autosave, undoable edits.
    bool IsSceneBuildInProgress() const;
    // Resolve any in-flight scene build to completion now. Wired to the undo
    // service's before-mutation hook so any edit / undo / redo operates on a fully
    // resolved world instead of baking unresolved entities into history.
    void DrainSceneBuild();
    // Scene-build progress for a load indicator; false when no build is active.
    bool GetSceneBuildProgress(uint64_t& outProcessed, uint64_t& outTotal) const;

    // True while a requested open has not replaced the world yet: boot still owns the scene, a project switch runs, or
    // an open waits for the next Update. Play Mode does not start then: the open would run in Play, and Stop would put
    // back a world that is not the opened scene.
    bool IsSceneOpenPending() const;

    // True while the open of another scene, a new scene or a revert waits for the person: in its own question, in "Save
    // changes?", in the Save As that follows it, or in the notice about a save before it. Play Mode does not start then,
    // for the same reason.
    bool IsSceneChangeAwaitingAnswer() const;

    bool IsAnyModalOpen() const;
    // Shows `text` under `title` in the one-button notice. `onClosed` runs when the person closes it.
    void ShowNoticeDialog(const std::string& title, const std::string& text, std::function<void()> onClosed = {});
    // Shows `text` under `title` with the button of `action` and the one of `close`, which is Cancel when it is empty.
    void ShowNoticeQuestion(const std::string& title, const std::string& text, const SceneViewNoticeAction& action,
                            const SceneViewNoticeAction& close);
    // The scene whose open waits for an answer in the "Restore unsaved changes?" dialog; empty when no open waits.
    const std::filesystem::path& GetOpenHeldForRecovery() const { return m_OpenHeldForRecovery; }

    // An autosave backup that the open of the project's startup scene found. That open asks nobody: it loads the
    // saved scene, keeps the backup (KeepSceneBackup) and reports it in the log and in a Scene View notice.
    struct KeptStartupBackup
    {
        std::filesystem::path ScenePath;
        std::filesystem::path BackupFolder;
        std::optional<std::filesystem::file_time_type> BackupTime;     // SceneRecoveryScan::BackupTime
        bool OlderThanLastChanges = false;                             // SceneRecoveryScan::OlderThanLastChanges
        std::optional<std::filesystem::file_time_type> NewerSceneTime; // SceneRecoveryScan::NewerSceneTime
        bool RestoresAsNewScene = false;                               // Editor::RestoresAsNewScene
    };
    // The newest backup that a start kept for the startup scene, until an answer about it ends it: Restore or Discard
    // in the notice, or the next open of the scene that is not a start. Empty when no kept backup waits.
    const std::optional<KeptStartupBackup>& GetKeptStartupBackup() const { return m_KeptStartupBackup; }
    // The status bar's line for GetKeptStartupBackup, so that a user with no Scene View on screen sees it too. Empty
    // while no kept backup waits.
    StatusBarItemDisplay DescribeKeptStartupBackupStatus() const;
    // "" when no scene modal is visible, else saveChanges | saveAs | restoreBackup | revertScene |
    // loadFailed | notice | noticeQuestion.
    std::string GetActiveModalKind() const;
    // Automation: answer the visible scene modal by choice name —
    // saveChanges: save | dontSave | cancel; restoreBackup: restore | discard;
    // saveAs: cancel only (Save needs the name field + overwrite flow);
    // revertScene: confirm | cancel; loadFailed: ok; notice: ok; noticeQuestion: confirm | cancel.
    // Returns false with *outError when no modal is visible or the choice
    // doesn't apply to it.
    bool RespondToActiveModal(const std::string& choice, std::string* outError);

    void SetHierarchyUiCaptureForSave(std::function<Scene::SceneHierarchyUi()> capture);
    std::optional<SceneHierarchyUiFromFile> ConsumeHierarchyUiFromLastDocumentLoad();

    void SetEditorCameraCapture(std::function<Scene::SceneEditorCamera()> capture);
    std::optional<SceneEditorCameraFromFile> ConsumeEditorCameraFromLastDocumentLoad();

    // Releases the generated entities of the outgoing world on
    // every scene swap (SceneDocumentManager::SetSceneScopedGeneratorRelease).
    void SetSceneScopedGeneratorRelease(std::function<void()> release);

    // Callback invoked after a successful scene save (Save or Save-As).
    // Receives the absolute path of the saved scene file.
    void SetOnAfterSave(std::function<void(const std::filesystem::path&)> callback)
    {
        m_OnAfterSave = std::move(callback);
    }

    // Eager scene persistence (ApplicationConfig::PersistScenesEagerly): name a
    // new scene on creation and prompt once to save an untitled one, so auto-save
    // (which needs a file) can run. Off, the controller behaves as before.
    void SetEagerScenePersistence(bool enabled) { m_EagerScenePersistence = enabled; }
    // Reports true while boot still owns the scene: the project picker is open
    // (its modal owns the screen) or a startup scene is queued but not yet
    // requested. The untitled-scene save prompt defers to it, so it never asks
    // about the interim empty scene a startup scene is about to replace.
    void SetBootFlowActiveProbe(std::function<bool()> probe)
    {
        m_BootFlowActiveProbe = std::move(probe);
    }
    // Calls the visitor for the UI of each editor window. A reload looks there for typed text and for a drag.
    using ForEachWindowUi = std::function<void(const std::function<void(const UIManager&)>&)>;
    void SetForEachWindowUi(ForEachWindowUi forEachWindowUi) { m_ForEachWindowUi = std::move(forEachWindowUi); }

  private:
    struct PendingAction
    {
        enum class Kind
        {
            None,
            NewScene,
            OpenReplace,
            OpenAdditive,
            // Crash-recovery accept: open the backup scene's content under the
            // real scene's document identity (path = real scene; the backup path
            // rides in m_RecoveredBackupScenePath).
            OpenRecovered
        };
        Kind kind = Kind::None;
        std::filesystem::path path;
        OpenRestorePolicy restorePolicy = OpenRestorePolicy::Prompt;
        // False for an open that a Restore or Discard without a prompt queued: it shows no orphan prompt.
        bool offersOrphanBackups = true;
        // The outgoing scene is the interim one of the boot: its changes are dropped with no question.
        bool outgoingChangesDiscarded = false;
        // The open of the project's startup scene: it keeps a backup that it finds and does not ask about it.
        bool opensProjectStartupScene = false;
        // A person asked for this open: unsaved changes of the outgoing scene ask first, whatever the restore policy.
        bool asksAboutOutgoingChanges = false;
        // The person chose Save in the question before this action, so strokes that no save writes ask no second time.
        bool followsSave = false;
        // False for Revert and for an open that an answer about a backup queued: neither answers about a kept backup.
        bool offersKeptBackup = true;
        // The backup folder of an answer that asks again (SceneRecoveryResolution::AsksAgain). This open asks about it.
        std::filesystem::path backupAskedAgain;
        // Staged payloads that the Restore which queued this open did not promote. A recovery
        // prompt that this open shows counts them; every other open has none.
        std::vector<std::filesystem::path> unpromotedPayloads;
        // What the answer which queued this open tells the person (SceneRecoveryResolution::Notice).
        std::string restoreNotice;

        // An added scene closes nothing, so strokes on removed terrain stay for an undo.
        bool ClosesScene() const { return kind != Kind::OpenAdditive; }
    };

    // Why the changed scene file does not load by itself, although nothing is unsaved.
    enum class KeepReason : uint8
    {
        DoesNotLoad,
        UnreportedChange, // the open scene can have a change that no edit made
        AnotherScene      // the file at the path of the open scene is another scene
    };
    void Execute(const PendingAction& a);
    // Clean close at quit only when unsaved work was resolved (no unsaved changes, or Don't Save set
    // `unsavedChangesDiscarded`). A quit that asked nobody (device-loss Restart/Exit, debug-port
    // shutdown, a tool's exit) keeps the backups so the next open offers to restore the work.
    void CleanupBackupsForQuit(bool unsavedChangesDiscarded);
    // The next scene that opens reports its own autosave refusal and failure.
    void ForgetReportedAutoSaveProblems();
    // Ends the open document with its undo steps. The caller has settled its unsaved changes and its backups.
    void ReplaceWithUntitledScene();
    // A replace-open that failed AFTER World::Clear leaves an undo stack whose
    // entries name a world that no longer exists. Called on the failure branch
    // of both replace-open paths; no-op for a failure that never reached the
    // clear, whose document — and therefore whose history — is intact.
    void DropUndoHistoryIfTheWorldWasCleared();
    // Which open failed: the record says whether the world was cleared, but not
    // whether the open was additive or a crash recovery.
    enum class LoadFailureKind
    {
        Replace,
        Recovered,
        Additive
    };
    // The scene in the world, as the subject of a sentence. An open takes it first, because a failure after the clear
    // drops the name of the scene that was there.
    std::string DescribeOpenScene() const;
    // Shows the last recorded load failure to the user: the loader's message,
    // the project-relative file:line, and what is in the world now. Called on
    // the failure branch of every open path.
    void ShowLoadFailure(LoadFailureKind kind, const std::string& sceneBefore);
    // Shows why the user's Save or Save As stopped, from the document's record. A refused save
    // leaves no record and shows nothing here. Called on the failure branch of every save command.
    void ShowSaveFailure();
    enum class NoticeKind : uint8_t
    {
        Message,
        LoadFailure,
        HeldSceneChange, // a scene change goes on when the person closes the notice
    };
    // Opens the blocking write-failure notice modal when the last save recorded sidecar write
    // failures. When `onDismiss` is non-empty, the notice says that the action goes on, and closing
    // it runs `onDismiss` once. `kind` is HeldSceneChange when that action is a scene change. Returns
    // true when the blocking notice was opened.
    bool ShowSaveFailureWarnings(std::function<void()> onDismiss = {}, NoticeKind kind = NoticeKind::Message);
    // Runs the action that a Save As inside a save-before-action flow held until the save ended:
    // the pending scene change, then the caller's proceed.
    void RunActionHeldBySaveAs(const std::optional<PendingAction>& nextAction, const std::function<void()>& proceed);
    // Surfaces warnings after a completed Save or Save As: opens the notice modal when a sidecar
    // write failed, or shows a Scene View notice (falling back to a notice dialog when no Scene
    // View is on screen) when optional data was skipped.
    void ShowSaveWarnings();
    // Opens the save-before-action dialog and arms the change gate that refreshes it while open.
    void ShowSaveBeforeActionPrompt(const std::string& title, std::string baseMessage);
    bool HoldsStrokesWithoutTerrain() const;
    // The text of the question before the scene closes: `baseMessage`, and the strokes that a save does not keep.
    std::string WithStrokesThatTheCloseLoses(std::string baseMessage) const;
    // The scene's part of SaveAllWithoutAScreen.
    std::string SaveSceneWithoutAScreen();
    // The question of PromptSaveBefore. `notSaved` holds the reasons of a save that an earlier answer started.
    void AskToSaveBefore(const std::string& action, const std::vector<std::string>& notSaved,
                         std::function<void(bool changesDiscarded)> proceed, std::function<void()> canceled);
    // Refreshes an open save-before-action modal when navigation-bake status changes or finishes.
    void RefreshSaveBeforeActionPrompt();
    void PromptIfDirtyThen(PendingAction next);
    // True while Play Mode runs: an open of `subject` (a quoted file name or "A new scene") would replace the world
    // that Stop puts back under the new name. Then it shows a notice that states the fix and puts it in `outError`.
    // `afterStop` is what the user can do after Stop, for example "open the scene".
    bool RefuseOpenDuringPlay(const std::string& subject, const std::string& afterStop, std::string* outError) const;
    // True while a project switch runs. Then it shows a notice that `scene` (a quoted file name or "A new scene") did
    // not open and puts it in `outError`.
    bool RefuseOpenDuringProjectSwitch(const std::string& scene, std::string* outError) const;
    // Show the "Restore unsaved changes?" prompt for the backup `offered` that `open`, the open of its scene, found. The
    // prompt also says what an earlier answer did not do. False when the dialog cannot show.
    bool BeginRecoveryPrompt(const SceneRecoveryScan& offered, const PendingAction& open);
    // Takes the answer to that prompt and queues the open that follows it.
    void AnswerRecoveryPrompt(const SceneRecoveryScan& offered, SceneBackupChoice choice);
    // An open that runs while the "Restore unsaved changes?" prompt waits closes it unanswered and releases the held
    // open. Its backup stays on disk, and no later answer of that prompt acts on the world that the open replaced.
    void EndUnansweredRecoveryQuestion();
    // Takes the answer `choice` about the offered backup `offered`, which is read again where it lies. An answer about
    // files that changed since the question changes nothing and asks again. Empty when the backup is gone or is of
    // another scene now: then nothing changes, and `tellsThePerson` shows a notice for a Restore that says so.
    std::optional<SceneRecoveryResolution> AnswerOfferedBackup(const SceneRecoveryScan& offered,
                                                               SceneBackupChoice choice, bool tellsThePerson);
    // The open that follows the answer `answer` about `offered`.
    PendingAction OpenAfterAnswer(const SceneRecoveryScan& offered, const SceneRecoveryResolution& answer);
    // Reports the newest backup that a start kept for the startup scene `scenePath` in the log and in the notice that
    // offers the restore.
    void ReportKeptStartupBackup(const std::filesystem::path& scenePath);
    // Follows a change of the scene file by another program. A scene with no unsaved work loads again by itself. For
    // every other scene a notice with Save As and Reload stands until the scene and its file agree again.
    void FollowChangedSceneFile();
    // True when a reload would lose something: unsaved changes, steps of another panel, undone steps, or typed text
    // that is not entered yet.
    bool HasUnsavedWork() const;
    // The reason that the present look found, if any.
    std::optional<KeepReason> GetKeepReason() const;
    // Leaves the changed file to the notice, which names `reason`.
    void KeepOpenScene(KeepReason reason);
    // True while no answer, gesture, drag, popup, build or open needs the open scene.
    bool CanReloadSceneNow() const;
    // True while a drag, a brush stroke or another edit of the undo history is open.
    bool IsGestureHeld() const;
    void ReloadChangedScene(const AssetFileContent& changed);
    // Shows or clears the notice for `changed` (SceneDocumentManager::GetChangedSceneFile) and `other`, the scene that an
    // update by version control put at the path, or null.
    void RefreshChangedSceneNotice(const std::optional<AssetFileContent>& changed, const std::filesystem::path* other);
    // The text of that notice for a file that changed.
    std::string DescribeKeptOpenScene(const AssetFileContent& changed) const;
    // Shows `text` with a button that keeps `before`, the version of `scenePath` from before a reload.
    void OfferEarlierScene(const std::filesystem::path& scenePath, SceneFileVersion before, std::string text);
    void KeepEarlierScene();
    void DropEarlierScene();
    // Reads the kept backups of the startup scene again after an answer, and updates GetKeptStartupBackup.
    void RefreshKeptStartupBackup();
    // The notice's Restore: opens the newest kept backup as unsaved changes of its scene. Unsaved changes of the open
    // scene ask first.
    void RestoreKeptStartupBackup();
    // The notice's Discard: deletes the newest kept backup.
    void DiscardKeptStartupBackup();
    // Shows the prompt for one backup whose scene is not in the project, if no other prompt is open. Each backup is
    // offered once in a session; the next one waits for the next open. `askedAgain`, the folder of an answered backup,
    // offers that one again, with `before` first in the prompt. False when no prompt shows.
    bool BeginOrphanBackupPrompt(const std::filesystem::path& askedAgain = {}, const std::string& before = {});
    // A restore that writes the scene shows the "Changes restored" notice. A restore that leaves files kept
    // shows the "Changes not restored" notice, and the next open offers the backup again. An answer about a backup that
    // changed since the question asks again at once.
    void ResolveOfferedOrphanBackup(const OrphanSceneBackup& orphan, SceneBackupChoice choice);
    void RequestLoadScene();
    void DoSave();
    // Save that has already cleared (or does not need) the guards of the document.
    void DoSaveConfirmed(DegradedSavePolicy degradedPolicy);
    // Explains what saving a degraded scene would cost and offers Save Anyway / Save As / Cancel.
    void PromptDegradedThenSave();
    // Names the files that a save would replace (SceneDocumentManager::FindWhatSaveReplaces), and offers Save As /
    // Replace / Cancel. `saveAsPath` is the path of a Save As, and empty for a save to the scene's own file.
    void PromptReplaceThenSave(const SceneSaveReplacements& replaced,
                               const std::optional<std::filesystem::path>& saveAsPath);
    // The answer Replace to a question about `asked`. Asks again when the save would replace something else now.
    void ReplaceAndSave(const SceneSaveReplacements& asked, const std::optional<std::filesystem::path>& saveAsPath);
    // True, with the reason in outError, when an automation save to `target` would replace a file that the editor did
    // not read or write last.
    bool RefuseToReplace(const std::filesystem::path& target, DegradedSavePolicy policy, std::string* outError) const;
    void DoSaveAsFlow();
    // Saves under the name that the dialog gave. Asks first when the save would replace a file of another program.
    void DoSaveAs(const std::filesystem::path& path);
    // Save As that has already cleared (or does not need) the question. Then the action that waits for the save runs.
    void DoSaveAsConfirmed(const std::filesystem::path& path, DegradedSavePolicy degradedPolicy);
    // Ends the action that waits for a Save As, for example a quit.
    void CancelSaveAs();
    // Eager persistence only: if the active scene has no file (the seeded boot
    // scene, or an opened untitled scene), prompt once to name and save it so
    // auto-save can run. A no-op while a scene build, play mode, or another save
    // prompt is in progress.
    void MaybePromptSaveUntitledScene();
    // True (and reports kSaveBlockedDuringPlayMessage to the log and to *outError)
    // when the document refuses saves because play mode is running. Called at the
    // manual entry points so the refusal surfaces where the user acted; the
    // document's own guard is what makes the refusal binding.
    bool RefuseSaveDuringPlay(std::string* outError) const;
    void LoadAutoSavePreferences();
    // The last autosave problem that the user was told about.
    struct ReportedAutoSaveProblem
    {
        std::filesystem::path ScenePath;
        std::string Text;
    };
    // False while a scene dialog is open or a tool holds a gesture, such as a brush stroke: a later tick shows the
    // notice.
    bool CanShowAutoSaveNotice() const;
    // One notice and one log line for each autosave problem, not for each tick, until `reported` is cleared or the
    // text changes. Waits for CanShowAutoSaveNotice.
    void ReportAutoSaveProblem(ReportedAutoSaveProblem& reported, const std::filesystem::path& scenePath,
                               const std::string& title, const std::string& text);
    // What each save of the open scene does last; `saved` is the document's answer. Returns `saved`: the caller shows
    // the warnings or the failure of the save.
    bool FinishSceneSave(bool saved);
    void AddRecentScenePath(const std::filesystem::path& path) const;

    ECS::World* m_World = nullptr; // not owned
    Editor::EditorChangeNotifications* m_Notifications = nullptr; // not owned
    Editor::UndoRedoService* m_UndoRedo = nullptr; // not owned

    std::unique_ptr<Editor::SceneDocumentManager> m_Doc;
    Editor::SharedSculptNotice m_SharedSculptNotice;
    // Survives until AttachToRoot builds m_Doc, which is where it lands.
    std::function<void()> m_SceneScopedGeneratorRelease;
    // Same hold-until-AttachToRoot contract as the release above.
    std::function<bool()> m_PlayModeProbe;
    SaveSceneChangesModal* m_SaveChangesModal = nullptr; // owned by UI tree
    SaveSceneAsModal* m_SaveAsModal = nullptr; // owned by UI tree
    RestoreSceneBackupModal* m_RecoveryModal = nullptr; // owned by UI tree
    ConfirmActionModal* m_RevertConfirmModal = nullptr; // owned by UI tree
    // The editor's one-button notice: a failed scene load, and a Scene View notice when no Scene View is on screen.
    ConfirmActionModal* m_NoticeModal = nullptr; // owned by UI tree; notice mode
    NoticeKind m_NoticeKind = NoticeKind::Message;

    std::optional<PendingAction> m_Pending;
    std::optional<PendingAction> m_AfterPrompt;
    bool m_IgnoreDirtyForNextPending = false;

    // Live state of an open save-before-action dialog so navigation-bake changes refresh it in place.
    struct ActiveSavePrompt
    {
        std::string BaseMessage;
        std::string RenderedMessage;
        std::string SaveLabel;
        ECS::ChangeGate NavigationSurfaceGate{};
        std::size_t NavigationSurfaceCount = 0;
        uint64_t NavigationBakeStateDigest = 0;
    };
    std::optional<ActiveSavePrompt> m_ActiveSavePrompt;

    // Web scene-persistence prompts. Auto-save only runs once a scene has a file
    // (TickAutoSave gates on HasScenePath), so on web New Scene names the scene up
    // front, and an untitled scene reached any other way (the seeded boot scene, an
    // opened untitled scene) is prompted once to save. See RequestNewScene() and
    // MaybePromptSaveUntitledScene().
    bool m_EagerScenePersistence = false;
    bool m_PendingNewSceneNaming = false;
    bool m_UntitledSavePromptActive = false;
    bool m_UntitledSavePromptShownForEpisode = false;
    std::function<bool()> m_BootFlowActiveProbe;

    // Set while a project switch runs (CloseSceneForProjectSwitch).
    struct ProjectSwitch
    {
        std::filesystem::path OpeningProject;
        std::optional<std::filesystem::path> ClosedScene; // not set for an untitled scene
    };
    std::optional<ProjectSwitch> m_ProjectSwitch;

    // The scene that BeginRecoveryPrompt holds the open of until the dialog's answer. Empty when no open waits.
    std::filesystem::path m_OpenHeldForRecovery;
    // Backup scene consumed by the next OpenRecovered pending action.
    std::filesystem::path m_RecoveredBackupScenePath;
    // The startup scene whose kept backups the start reported; empty when none waits.
    std::filesystem::path m_KeptBackupScene;
    std::optional<KeptStartupBackup> m_KeptStartupBackup;
    // The scene that the notice of RefreshChangedSceneNotice names, and what happened to its file: another version, or
    // the old path of another scene. Both are empty while no notice shows.
    std::filesystem::path m_SceneInNotice;
    std::optional<AssetFileContent> m_SceneFileInNotice;
    std::optional<std::filesystem::path> m_OtherSceneInNotice;
    // The reason, and the look (SceneDocumentManager::GetSceneFileLook) that found it. It ends with its look, because the
    // next one can find another file.
    struct KeptOpenScene
    {
        uint32 Look = 0;
        KeepReason Reason{};
    };
    std::optional<KeptOpenScene> m_KeptOpenScene;
    // The version of the scene from before a reload, until the user answers, or saves or closes the scene.
    struct EarlierScene
    {
        std::filesystem::path ScenePath;
        SceneFileVersion File;
        std::filesystem::file_time_type ReloadTime; // SceneFileVersion::Time of the document after the reload
    };
    std::optional<EarlierScene> m_EarlierScene;
    ForEachWindowUi m_ForEachWindowUi;
    // The orphan backups offered in this session: each one is offered once.
    std::vector<std::filesystem::path> m_OfferedOrphanBackups;

    float m_AutoSaveAccumSeconds = 0.0f;
    // Since the last tick that wrote a backup. Time in which autosave is held counts too.
    float m_SecondsSinceBackupWrite = 0.0f;
    bool m_AutoSaveEnabledCached = true;
    float m_AutoSaveIntervalCachedSec = 120.0f;
    // The reported refusal of the autosave. Cleared when the scene closes or autosave resumes.
    ReportedAutoSaveProblem m_ReportedAutoSaveRefusal;
    // The reported failure of a backup write. Cleared when the scene closes, at each save, and when a backup is
    // written.
    ReportedAutoSaveProblem m_ReportedAutoSaveFailure;

    std::function<void(const std::filesystem::path&)> m_OnAfterSave;

    /// When non-empty, invoked after a successful Save As (used for quit flow).
    std::function<void()> m_DeferredProceedAfterSave;
    std::function<void()> m_DeferredCancelAfterSave;

    // The File menu items; they call this controller, so they go when it goes.
    std::vector<ScopedSubscription> m_MenuItems;
};

/// Registers the status bar line of the kept startup backup (SceneEditorController::DescribeKeptStartupBackupStatus).
/// `controller` returns the scene editor, or null while there is none. Main thread only.
void RegisterKeptStartupBackupStatusItem(StatusBarItemRegistry& registry,
                                         std::function<const SceneEditorController*()> controller);

} // namespace Editor
} // namespace GameEngine
