#include "Scene/SceneEditorController.h"

#include "EditorInputActions.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Editor/Registries/EditorMenuRegistry.h"
#include "Editor/Registries/StatusBarItemRegistry.h"
#include "Editor/Settings/BuildSettingsStore.h"
#include "Editor/Settings/SettingsStore.h"
#include "Editor/Shortcuts/EditorShortcuts.h"
#include "Navigation/NavigationBakedDataSave.h"
#include "Panels/ConfirmActionModal.h"
#include "Panels/RestoreSceneBackupModal.h"
#include "Panels/SaveSceneAsModal.h"
#include "Panels/SaveSceneChangesModal.h"
#include "Projects/ProjectStartupScene.h"
#include "Scene/SceneAutoSaveSettings.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneWorldSnapshot.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Terrain/TerrainZonePayloadSaver.h"
#include "UndoRedo/UndoRedoService.h"
#include "UnsavedDocuments/UnsavedDocumentOwner.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/FileTime.h"
#include "Input/InputSystem.h"
#include "Logger/Logger.h"
#include "Platform/Shell.h"
#include "TerrainECS/TerrainService.h"
#include "Types/PathUtils.h"
#include "Types/StringHash.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/WindowInteraction.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <functional>
#include <iterator>
#include <memory>
#include <span>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
// The sentence of a log line about a backup that does not have the last changes; empty for another backup.
std::string_view OlderBackupLogText(bool olderThanLastChanges)
{
    return olderThanLastChanges ? " The backup is older than your last changes." : "";
}

// The sentence of a log line about a backup that a Restore writes as a new scene; empty for another backup.
std::string_view NewSceneLogText(bool restoresAsNewScene)
{
    return restoresAsNewScene ? " The scene file or a terrain file changed after the backup began, or the project has "
                                "no file for a terrain of the backup: a Restore writes the backup as a new scene "
                                "beside the scene and opens that scene."
                              : "";
}

constexpr size_t kMaxRecentScenes = 10;
constexpr const char* kRecentScenesPrefsKey = "recentScenes";
// While the scene has unsaved work, a backup is written at least this often, also when no signal of a change is seen.
// It bounds the loss from a write that the signals miss (SceneBackupRequest::WriteIfChanged). Longer than the longest
// autosave interval, so a scene that nobody edits is not written at each tick.
constexpr float kLongestTimeWithoutABackupWriteSeconds = 600.0f;

constexpr const char* kStrokesWithoutTerrainText =
    "Strokes on terrain that is no longer in the scene are in no file, and a save does not keep them. To keep them, "
    "choose Cancel and undo the step that removed the terrain.";
// The debug port's names for the "Restore unsaved changes?" dialog: the modal kind that get_editor_state reports and
// the two choices that respond_modal accepts.
constexpr const char* kRestoreBackupModalKind = "restoreBackup";
constexpr const char* kRestoreBackupRestoreChoice = "restore";
constexpr const char* kRestoreBackupDiscardChoice = "discard";

// Per-frame wall-clock budget for the deferred scene-build resolve. Bounds how
// long PumpSceneBuild spends resolving entities each frame before yielding so the
// editor presents a frame — trades load wall-clock for frame cadence. Each pumped
// frame still pays its full render (~50-90ms for a heavy scene), so a *smaller*
// budget renders more intermediate frames but inflates total load time (more
// render passes over the same resolve work). Measured on ElvenRealm (21k
// entities): 100ms budget pumped ~2fps but ran +36% wall-clock over the old
// synchronous freeze; 250ms pumps ~3fps and keeps wall-clock within ~10% of it —
// the resolve work dominates each frame, render is the minority, load stays
// interactive. Raise it toward smoother wall-clock, lower it toward more frames.
constexpr std::chrono::milliseconds kSceneBuildFrameBudget{250};

std::filesystem::path NormalizeRecentScenePath(const std::filesystem::path& path)
{
    if (path.empty())
        return {};

    std::error_code ec;
    std::filesystem::path normalized = path;
    if (!normalized.is_absolute())
        normalized = std::filesystem::absolute(normalized, ec);
    normalized = normalized.lexically_normal();

    std::filesystem::path canonical = std::filesystem::weakly_canonical(normalized, ec);
    if (!ec && !canonical.empty())
        normalized = canonical.lexically_normal();

    return normalized;
}

std::string NormalizeRecentSceneKey(const std::filesystem::path& path)
{
    std::string key = PathToUtf8(NormalizeRecentScenePath(path));
#if defined(_WIN32)
    key = ToLowerAscii(key);
#endif
    return key;
}

// "Assets/Scenes/dupes.scene:6": the file relative to the open project, which
// is how the user finds it in the Assets panel, or absolute when it lies outside
// the project. The log keeps the absolute path.
std::string DescribeLoadFailureLocation(const std::filesystem::path& file, int line)
{
    const std::filesystem::path relative =
        RelativePathUnderRoot(file, EngineCore::GetInstance().GetWorkspaceRoot());
    std::string location = PathToUtf8(relative.empty() ? file : relative);
    if (line > 0)
        location += ":" + std::to_string(line);
    return location;
}

// What a save does with the lines of the scene that did not apply, as a sentence that follows another one. Empty when
// a save loses none of them.
std::string DescribeUnappliedLines(const std::optional<SceneLoadDegraded>& degraded)
{
    if (!degraded || degraded->DroppedCount() == 0)
        return {};
    return std::format(" {} line(s) of the open scene did not apply. {}", degraded->SkippedCount(),
                       degraded->Census.DescribeSave());
}

// What happened to the scene file, for a notice or a question.
std::string DescribeChangedSceneFile(const std::string& scene, const AssetFileContent& changed)
{
    if (changed == kUnreadableAssetFile)
        return std::format("\"{}\" does not read now, so the editor cannot tell if it changed on disk", scene);
    if (changed == kMissingAssetFile)
        return std::format("\"{}\" was deleted or moved on disk after you opened or saved it", scene);
    return std::format("\"{}\" changed on disk after you opened or saved it", scene);
}

// Another scene took the path of the open one, for a notice or a question.
std::string DescribeSceneAtPath(const std::filesystem::path& other, const std::filesystem::path& scene)
{
    return std::format("\"{}\" was renamed to \"{}\", the file of the open scene",
                       DescribeLoadFailureLocation(other, /*line*/ 0), DescribeLoadFailureLocation(scene, /*line*/ 0));
}

// What the answers to the question about `files` do, as sentences. `saysSaveAsKeepsBoth`: a sentence before these ones says
// it already.
std::string DescribeReplacedTerrain(const std::vector<ChangedTerrainFile>& files, bool saysSaveAsKeepsBoth)
{
    std::vector<ChangedTerrainFile> writtenAtSaveAs;
    std::ranges::copy_if(files, std::back_inserter(writtenAtSaveAs), std::not_fn(&ChangedTerrainFile::StaysAtSaveAs));
    std::string saveAs;
    if (!writtenAtSaveAs.empty())
        saveAs = std::format(" Save As... cannot keep both for {}, because the file does not belong to the open scene.",
                             DescribeChangedTerrainFiles(writtenAtSaveAs));
    else if (!saysSaveAsKeepsBoth)
        saveAs = " Save As... keeps both.";
    return std::format("Another program changed terrain data that has unsaved strokes: {}. Replace writes your strokes "
                       "over that change, and the change is lost.{}",
                       DescribeChangedTerrainFiles(files), saveAs);
}

struct SaveBeforeActionPrompt
{
    std::string Message;
    SaveSceneChangesModalLabels Labels;
    SaveSceneChangesModal::MessageFormat Format = SaveSceneChangesModal::MessageFormat::Plain;
};

// Appends an active navigation-bake warning and updates the Save button label when a mesh surface
// has an unfinished bake, so the user chooses before the scene closes or switches.
SaveBeforeActionPrompt BuildSaveBeforeActionPrompt(std::string baseMessage, ECS::World* world)
{
    SaveBeforeActionPrompt prompt{std::move(baseMessage), {}, SaveSceneChangesModal::MessageFormat::Plain};
    if (!world)
        return prompt;
    std::string bakingPrompt = FormatBakingNavigationPromptMarkdown(*world, prompt.Message);
    if (bakingPrompt.empty())
        return prompt;

    prompt.Message = std::move(bakingPrompt);
    prompt.Labels.Save = "Save Without Baked Navigation Data";
    prompt.Format = SaveSceneChangesModal::MessageFormat::Markdown;
    return prompt;
}

std::string ListDocuments(const std::vector<std::string>& documents)
{
    constexpr std::size_t kNamedDocumentLimit = 5;
    return ListFileNames(std::span(documents).first(std::min(documents.size(), kNamedDocumentLimit)), documents.size());
}

// The first of `texts`, one on each line, and the number of the others, which are in the log.
std::string FirstTexts(const std::vector<std::string>& texts)
{
    constexpr std::size_t kShownTextLimit = 5;
    const std::size_t shown = std::min(texts.size(), kShownTextLimit);
    std::string joined = Join(std::span(texts).first(shown), "\n");
    if (texts.size() > shown)
        joined += std::format("\n{} more: see the Log.", texts.size() - shown);
    return joined;
}

// `sceneMessage`, the question about the scene, and the other documents that its answer is for as well.
std::string WithUnsavedDocuments(std::string sceneMessage, const std::vector<std::string>& documents)
{
    if (documents.empty())
        return sceneMessage;
    return std::format("{} The answer is also for {}: {}.", sceneMessage,
                       documents.size() == 1 ? "this unsaved file" : "these unsaved files", ListDocuments(documents));
}

// What `restore` did to the terrain files of `scan`: the files that it replaced and the files that it made. A space
// follows each sentence.
std::string RestoredFilesText(const SceneRecoveryScan& scan, const SceneRecoveryResolution& restore)
{
    std::size_t replaced = 0;
    std::size_t made = 0;
    for (std::size_t i = 0; i < scan.StagedPayloads.size(); ++i)
    {
        if (std::ranges::find(restore.UnpromotedPayloads, scan.StagedPayloads[i]) != restore.UnpromotedPayloads.end())
            continue;
        const bool isNew = std::ranges::find(scan.NewLivePayloads, scan.LivePayloads[i]) != scan.NewLivePayloads.end();
        ++(isNew ? made : replaced);
    }
    std::string text;
    if (replaced > 0 || made == 0)
        text += std::format("The restore replaced the saved version of {} with the autosaved version. ",
                            FormatCount(replaced, "zone file", "zone files"));
    if (made > 0)
        text += std::format("The restore made {} for terrain that had no file. ",
                            FormatCount(made, "zone file", "zone files"));
    return text;
}

// Logs the Restore that the open of `scenePath` took because the recovery dialog cannot show. `restore` resolved
// `scan`. False when the open must stop: a scene open would scan again, find the files that stay staged and come
// back here in a loop.
bool ReportRestoreWithoutDialog(const std::filesystem::path& scenePath, const SceneRecoveryScan& scan,
                                const SceneRecoveryResolution& restore)
{
    if (restore.DocumentPath != scan.ScenePath)
    {
        Logger::Log::Warning("SceneEditor: the \"{}\" dialog cannot show, so the autosaved changes of '{}' were "
                             "restored. {}",
                             kSceneRecoveryPromptTitle, PathToUtf8(scenePath), restore.Notice);
        return true;
    }
    const std::string restoredFiles = RestoredFilesText(scan, restore);
    if (restore.OpenedFromBackup && scan.StagedPayloads.size() > restore.UnpromotedPayloads.size())
    {
        Logger::Log::Warning("SceneEditor: the \"{}\" dialog cannot show, so '{}' opens with its autosaved changes as "
                             "unsaved changes. {}Save the scene to keep the restored scene. Open it again and choose "
                             "Don't Save to drop only the changes to the scene file: the zone files keep the "
                             "autosaved version.",
                             kSceneRecoveryPromptTitle, PathToUtf8(scenePath), restoredFiles);
        return true;
    }
    if (restore.OpenedFromBackup)
    {
        Logger::Log::Warning("SceneEditor: the \"{}\" dialog cannot show, so '{}' opens with its autosaved changes as "
                             "unsaved changes. Save the scene to keep them, or open it again and choose Don't Save "
                             "to drop them.",
                             kSceneRecoveryPromptTitle, PathToUtf8(scenePath));
        return true;
    }
    if (restore.AsksAgain)
    {
        const SceneRecoveryScan left = ScanSceneBackupFolder(scan.Folder, scenePath);
        std::string whatStays = "autosaved changes";
        std::string whatToDo = "Correct it, then open the scene again.";
        if (!left.BackupSceneUsable)
        {
            whatStays += " to " + FormatCount(left.StagedPayloads.size(), "file", "files");
            if (const std::string lost = StrokesNotRestorableText(left); !lost.empty())
                whatToDo = lost + " Without the dialog, open_scene with the restorePolicy 'discard' does that.";
        }
        Logger::Log::Warning("SceneEditor: '{}' does not open, because the \"{}\" dialog cannot show and the {} in "
                             "'{}' are still staged after the restore. {}The log has the reason. {}",
                             PathToUtf8(scenePath), kSceneRecoveryPromptTitle, whatStays, PathToUtf8(left.Folder),
                             restoredFiles, whatToDo);
        return false;
    }
    Logger::Log::Warning("SceneEditor: the \"{}\" dialog cannot show, so '{}' opens with its autosaved changes "
                         "restored. {}",
                         kSceneRecoveryPromptTitle, PathToUtf8(scenePath), restore.Notice);
    return true;
}

// Logs and shows why an open did not run, and puts it in `outError` when it is set.
void ReportRefusedOpen(const char* title, const std::string& refusal, std::string* outError)
{
    Logger::Log::Warning("SceneEditor: {}", refusal);
    ShowSceneViewNoticeOrDialog(title, refusal);
    if (outError)
        *outError = refusal;
}

// The scene's own backup, for the question at the open. Empty for the backup of another scene that had this path, and
// when the scene file went away since the request: the question behind the next open offers these.
SceneRecoveryScan ScanForOpen(const std::filesystem::path& scenePath)
{
    if (!FileSystem::ReadFileFacts(scenePath))
        return {};
    SceneRecoveryScan scan = ScanForSceneRecovery(scenePath);
    if (scan.AnotherSceneAtPath.value_or(false))
        return {};
    if (scan.RecoveryPending() && !scan.AnotherSceneAtPath)
        Logger::Log::Info("SceneEditor: the backup of '{}' does not say if another scene took this path since then",
                          PathToUtf8(scenePath));
    return scan;
}

// Shows what a Restore left for the person to know (SceneRecoveryResolution::Notice).
void ShowRestoreNotice(const std::string& notice)
{
    if (!notice.empty())
        ShowSceneViewNoticeOrDialog("Autosaved changes", notice);
}

// A person chose Restore, and the scene has no backup now.
void ShowNothingRestored(const std::filesystem::path& scenePath)
{
    ShowSceneViewNoticeOrDialog("Changes not restored",
                                "Nothing was restored: \"" + PathToUtf8(scenePath.filename()) +
                                    "\" has no autosaved changes now. If the scene has another name now, open it to "
                                    "get them. If another scene took its place, the next open of a scene offers them.");
}
} // namespace

SceneEditorController::SceneEditorController() = default;

SceneEditorController::~SceneEditorController()
{
    // Call ShutdownForQuit while the engine is alive so backups resolve and in-flight build assets
    // release before EngineCore::Shutdown. This destructor does no engine work.
    if (m_NoticeModal)
        Editor::SetSceneViewNoticeDialog({});
}

void SceneEditorController::AttachToRoot(UIElement& root,
                                        ECS::World& world,
                                        EditorChangeNotifications& notifications,
                                        UndoRedoService* undoRedo)
{
    m_World = &world;
    m_Notifications = &notifications;
    m_UndoRedo = undoRedo;

    // UI modals
    {
        auto saveChanges = std::make_unique<SaveSceneChangesModal>("scene");
        saveChanges->SetWindowWidthClass("modal-window-560");
        m_SaveChangesModal = saveChanges.get();
        root.AddChild(std::move(saveChanges));

        auto saveAs = std::make_unique<SaveSceneAsModal>();
        m_SaveAsModal = saveAs.get();
        root.AddChild(std::move(saveAs));

        auto recovery = std::make_unique<RestoreSceneBackupModal>();
        m_RecoveryModal = recovery.get();
        root.AddChild(std::move(recovery));

        auto notice = std::make_unique<ConfirmActionModal>();
        notice->SetWindowWidthClass("modal-window-560");
        m_NoticeModal = notice.get();
        root.AddChild(std::move(notice));
        Editor::SetSceneViewNoticeDialog(
            [this](const std::string& title, const std::string& text, const SceneViewNoticeAction& action,
                   const SceneViewNoticeAction& close) {
                if (action.OnAction)
                    ShowNoticeQuestion(title, text, action, close);
                else
                    ShowNoticeDialog(title, text, close.OnAction);
            });

        auto revertConfirm = std::make_unique<ConfirmActionModal>();
        m_RevertConfirmModal = revertConfirm.get();
        root.AddChild(std::move(revertConfirm));
        m_RevertConfirmModal->SetOnConfirm([this]() {
            if (!m_Doc)
                return;
            // RequestRevertScene refuses before this modal can open, so play
            // mode should be unreachable here. Asked anyway: the dialog
            // can outlive the state it opened in.
            if (m_Doc->IsSaveBlockedByPlayMode())
            {
                Logger::Log::Error("SceneEditor: cannot revert the scene until play mode returns to Edit");
                return;
            }
            const auto path = m_Doc->GetScenePath();
            if (!path || path->empty())
            {
                // Same discard flag as Save Changes → Don't Save, so Update()
                // does not re-prompt before executing the pending NewScene.
                m_IgnoreDirtyForNextPending = true;
                RequestNewScene();
                return;
            }
            // Revert reloads the saved scene: its dialog names no kept backup, so it does not answer about one.
            if (RequestOpenScene(*path, /*additive*/ false, OpenRestorePolicy::Discard) && m_Pending)
                m_Pending->offersKeptBackup = false;
        });
    }

    // Document manager
    m_Doc = std::make_unique<SceneDocumentManager>();
    m_Doc->SetWorld(m_World);
    m_Doc->SetUndoRedoService(m_UndoRedo);
    m_Doc->SetChangeNotifications(m_Notifications);
    m_Doc->MarkClean();
    // Supplied before this point: the owner wires it at service-construction
    // time, which runs well ahead of AttachToRoot.
    if (m_SceneScopedGeneratorRelease)
        m_Doc->SetSceneScopedGeneratorRelease(m_SceneScopedGeneratorRelease);
    if (m_PlayModeProbe)
        m_Doc->SetPlayModeProbe(m_PlayModeProbe);

    if (m_SaveAsModal)
    {
        m_SaveAsModal->SetOnSave([this](const std::filesystem::path& path)
                                 {
                                     if (!m_Doc)
                                         return;
                                     // DoSaveAsFlow refuses before this modal can open, so play
                                     // mode should be unreachable here. Asked anyway: the dialog
                                     // can outlive the state it opened in.
                                     if (RefuseSaveDuringPlay(nullptr))
                                         return;
                                     if (m_EagerScenePersistence)
                                     {
                                         m_UntitledSavePromptActive = false;
                                         if (m_PendingNewSceneNaming)
                                         {
                                             // A name for a brand-new scene: start fresh under it. The
                                             // current scene is discarded — cancel was the way to keep it.
                                             m_PendingNewSceneNaming = false;
                                             EndUnansweredRecoveryQuestion();
                                             CleanupBackupsForCleanClose();
                                             ReplaceWithUntitledScene();
                                             if (FinishSceneSave(m_Doc->SaveAs(path)))
                                                 ShowSaveWarnings();
                                             else
                                                 ShowSaveFailure();
                                             m_UntitledSavePromptShownForEpisode = false;
                                             return;
                                         }
                                     }
                                     DoSaveAs(path);
                                 });
        m_SaveAsModal->SetOnCancel([this]() { CancelSaveAs(); });
    }

    LoadAutoSavePreferences();

    auto& menus = EditorMenuRegistry::Get();
    m_MenuItems.clear();
    m_MenuItems.push_back(menus.RegisterMenuItem({"File/New Scene", 0, [this]() { RequestNewScene(); }}));
    m_MenuItems.push_back(menus.RegisterMenuItem({"File/Open Scene...", 1, [this]() { RequestLoadScene(); }}));
    m_MenuItems.push_back(menus.RegisterMenuItem(
        {"File/Save Scene", 2, [this]() { RequestSaveScene(); }, "Global", "Save Scene"}));
    m_MenuItems.push_back(menus.RegisterMenuItem(
        {"File/Save Scene As...", 3, [this]() { RequestSaveSceneAs(); }, "Global", "Save Scene As"}));
}

void SceneEditorController::Update(Input::InputSystem* inputSystem)
{
    if (!m_Doc)
        return;

    // Before the save shortcuts, so that a save goes to the file where it is now.
    m_Doc->FollowMovedFiles();
    m_Doc->FollowFirstFrames(IsSceneDirty() || IsGestureHeld());
    FollowChangedSceneFile();
    TakeNewTextsOfAllDocuments(m_UndoRedo);

    // Q6 slice 3b: recover baked HLOD proxies after an in-place device rebuild
    // (no-op unless the device's rebuild generation moved since last frame).
    m_Doc->PollDeviceRebuildAndRecoverHlod();

    if (inputSystem && !Editor::ShouldSuppressEditorShortcutActions())
    {
        if (inputSystem->WasActionTriggered(EditorInput::kEditorSaveSceneAs))
        {
            RequestSaveSceneAs();
        }
        else if (inputSystem->WasActionTriggered(EditorInput::kEditorSaveScene))
        {
            RequestSaveScene();
        }
    }

    if (m_Pending.has_value() && m_Pending->kind != PendingAction::Kind::None)
    {
        PendingAction a = *m_Pending;
        m_Pending.reset();

        // If the user already chose "Don't Save" for this pending action,
        // do not prompt again in the next frame (otherwise we loop forever).
        // A non-Prompt restore policy (headless automation) answers the dirty
        // prompt as Don't Save without showing it.
        const bool policyAnswersDirtyPrompt =
            a.restorePolicy != OpenRestorePolicy::Prompt && !a.asksAboutOutgoingChanges;
        const bool losesWork = a.ClosesScene() && !a.followsSave ? ClosingLosesWork() : IsSceneDirty();
        const bool shouldPromptDirty = losesWork && m_SaveChangesModal
                                    && !m_IgnoreDirtyForNextPending && !policyAnswersDirtyPrompt
                                    && !a.outgoingChangesDiscarded;
        if (shouldPromptDirty)
        {
            PromptIfDirtyThen(a);
        }
        else
        {
            m_IgnoreDirtyForNextPending = false;
            Execute(a);
        }
    }

    // Drive the deferred scene-build resolve. Execute() above may have begun a
    // build this frame (OpenSceneReplace defers the per-entity GPU resolve); this
    // spends a bounded slice on it and yields, so the frame still renders and the
    // scene materializes progressively over subsequent frames. No-op when idle.
    if (m_Doc)
        m_Doc->PumpSceneBuild(kSceneBuildFrameBudget);
    if (m_World && !m_Doc->IsSaveBlockedByPlayMode())
    {
        // Not in Play: the objects that a game makes would each move to another archetype.
        GivePlacesToNewRows(*m_World);
        m_SharedSculptNotice.Update(*m_World, *m_Doc);
    }

    RefreshSaveBeforeActionPrompt();
    MaybePromptSaveUntitledScene();
}

bool SceneEditorController::IsSceneBuildInProgress() const
{
    return m_Doc && m_Doc->IsSceneBuildInProgress();
}

void SceneEditorController::DrainSceneBuild()
{
    if (m_Doc)
        m_Doc->DrainSceneBuild();
}

bool SceneEditorController::GetSceneBuildProgress(uint64_t& outProcessed, uint64_t& outTotal) const
{
    return m_Doc && m_Doc->GetSceneBuildProgress(outProcessed, outTotal);
}

bool SceneEditorController::HandleAssetOpen(const std::filesystem::path& path)
{
    if (path.empty())
        return false;
    const std::string ext = LowerCaseExtension(path);
    if (ext != ".scene")
        return false;

    Logger::Log::Info("SceneEditor: request open scene '{}'", PathToUtf8(path));
    RequestOpenScene(path, /*additive*/ false);
    return true;
}

bool SceneEditorController::RefuseOpenDuringPlay(const std::string& subject, const std::string& afterStop,
                                                 std::string* outError) const
{
    if (!m_PlayModeProbe || !m_PlayModeProbe())
        return false;
    ReportRefusedOpen("Not opened during Play Mode",
                      subject + " did not open: Play Mode is running. Stop Play Mode, then " + afterStop + ".",
                      outError);
    return true;
}

bool SceneEditorController::RefuseOpenDuringProjectSwitch(const std::string& scene, std::string* outError) const
{
    if (!m_ProjectSwitch)
        return false;
    ReportRefusedOpen("Not opened during a project switch",
                      scene + " did not open: the project \"" + PathToUtf8(m_ProjectSwitch->OpeningProject.filename()) +
                          "\" is opening.",
                      outError);
    return true;
}

bool SceneEditorController::RequestOpenScene(const std::filesystem::path& path, bool additive,
                                             OpenRestorePolicy restorePolicy, std::string* outError)
{
    if (path.empty())
        return false;
    // Before anything runs for the open: the outgoing scene's clean close would discard its backups,
    // and the scan would take the staging of the scene that shares the stem.
    if (!IsSceneFilePath(path))
    {
        const std::string refusal = SceneFileNameRefusal(path);
        Logger::Log::Error("SceneEditor: {}", refusal);
        ShowNoticeDialog("Scene could not be opened", refusal);
        if (outError)
            *outError = refusal;
        return false;
    }
    if (const std::string scene = "\"" + PathToUtf8(path.filename()) + "\"";
        RefuseOpenDuringPlay(scene, "open the scene", outError) || RefuseOpenDuringProjectSwitch(scene, outError))
        return false;
    // Relative paths (IPC/scripted opens) resolve through the same implicit
    // source priority every other project-file reference uses — project mount
    // first, then registered sources such as 'editor' — never the process CWD.
    // The path takes the names of the disk. A link keeps its own path, because the include
    // paths of a scene start from there. Resolving at this single funnel
    // keeps the downstream open machinery (dirty prompt, crash-recovery scan,
    // document path, recent-scenes list) on one canonical absolute path for
    // UI and IPC alike.
    const AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const std::filesystem::path resolved = assets.ResolveAssetPath(path);
    PendingAction a{};
    a.kind = additive ? PendingAction::Kind::OpenAdditive : PendingAction::Kind::OpenReplace;
    a.path = AssetPath(resolved.empty() ? path : resolved).WithNameOnDisk();
    a.restorePolicy = restorePolicy;
    m_Pending = a;
    return true;
}

SceneWorldSnapshot SceneEditorController::CaptureWorldSnapshot() const
{
    if (!m_Doc)
        return {};
    return m_Doc->CaptureWorldSnapshot();
}

bool SceneEditorController::ApplyWorldSnapshot(const SceneWorldSnapshot& snapshot)
{
    if (!m_Doc)
        return false;
    return m_Doc->ApplyWorldSnapshot(snapshot);
}

std::optional<std::filesystem::path> SceneEditorController::GetActiveScenePath() const
{
    if (!m_Doc)
        return std::nullopt;
    return m_Doc->GetScenePath();
}

const std::filesystem::path* SceneEditorController::FindActiveScenePath() const
{
    return m_Doc && m_Doc->GetScenePath() ? &*m_Doc->GetScenePath() : nullptr;
}

std::optional<std::string> SceneEditorController::GetActiveSceneDisplayName() const
{
    if (!m_Doc)
        return std::nullopt;
    return m_Doc->GetDisplaySceneName();
}

const std::optional<SceneLoadFailure>& SceneEditorController::GetLastSceneLoadFailure() const
{
    static const std::optional<SceneLoadFailure> kNoDocument{};
    return m_Doc ? m_Doc->GetLastLoadFailure() : kNoDocument;
}

const std::optional<SceneLoadDegraded>& SceneEditorController::GetLastSceneLoadDegraded() const
{
    static const std::optional<SceneLoadDegraded> kNoDocument{};
    return m_Doc ? m_Doc->GetLastLoadDegraded() : kNoDocument;
}

std::optional<SceneLoadDegraded> SceneEditorController::GetOutstandingSceneLoadDegraded() const
{
    return m_Doc ? m_Doc->GetOutstandingLoadDegraded() : std::nullopt;
}

std::vector<std::filesystem::path> SceneEditorController::GetRecentScenePaths() const
{
    std::vector<std::filesystem::path> scenes;

    SettingsStore prefs = OpenEditorPreferences();
    std::string err;
    (void)prefs.Load(&err);

    const auto& root = prefs.Json();
    const auto it = root.find(kRecentScenesPrefsKey);
    if (it == root.end() || !it->is_array())
        return scenes;

    FastHashSet<std::string, StringHash, std::equal_to<>> seen;
    for (const auto& item : *it)
    {
        if (!item.is_string())
            continue;

        const std::filesystem::path normalized = NormalizeRecentScenePath(
            PathFromUtf8(item.get<std::string>()));
        if (normalized.empty() || !IsSceneFilePath(normalized))
            continue;

        if (!FileSystem::IsNameTaken(normalized))
            continue;

        const std::string key = NormalizeRecentSceneKey(normalized);
        if (key.empty() || !seen.insert(key).second)
            continue;

        scenes.push_back(normalized);
        if (scenes.size() >= kMaxRecentScenes)
            break;
    }

    return scenes;
}

bool SceneEditorController::IsSceneDirty() const
{
    if (!m_Doc)
        return false;
    if (m_Doc->IsDirty())
        return true;
    // Brush strokes mutate zone payloads and planet height layers, never ECS
    // components, so the document flag alone misses stroke-only sessions. The
    // quit/switch prompts must fire for them: autosave never touches the live
    // .tzone and .gepage files, so closing without saving discards them.
    auto* terrain = TerrainECS::TerrainService::TryGet();
    if (!terrain)
        return false;
    if (!m_World)
        return terrain->AnyZonePayloadNeedsSave();
    // Stop brings back the terrain that the game removed, so in Play its strokes count too.
    return AnyZoneNeedsSave(*m_World, *terrain) || terrain->AnyPlanetHeightLayerNeedsSave(*m_World) ||
           (m_Doc->IsSaveBlockedByPlayMode() && terrain->HoldsStrokesWithoutTerrain(*m_World));
}

bool SceneEditorController::ClosingLosesWork() const
{
    return IsSceneDirty() || HoldsStrokesWithoutTerrain();
}

bool SceneEditorController::ClosingProjectLosesWork() const
{
    return ClosingLosesWork() || !NamesOfAllUnsavedDocuments().empty();
}

bool SceneEditorController::HoldsStrokesWithoutTerrain() const
{
    const auto* terrain = TerrainECS::TerrainService::TryGet();
    return m_Doc && m_World && terrain && terrain->HoldsStrokesWithoutTerrain(*m_World);
}

void SceneEditorController::MarkSceneDirty()
{
    if (m_Doc)
        m_Doc->MarkDirty();
}

bool SceneEditorController::IsSceneOpenPending() const
{
    if (m_ProjectSwitch)
        return true;
    if (m_Pending.has_value() && m_Pending->kind != PendingAction::Kind::None)
        return true;
    return m_BootFlowActiveProbe && m_BootFlowActiveProbe();
}

bool SceneEditorController::IsSceneChangeAwaitingAnswer() const
{
    if (m_NoticeKind == NoticeKind::HeldSceneChange && m_NoticeModal && m_NoticeModal->IsVisible())
        return true;
    if (m_PendingNewSceneNaming && m_SaveAsModal && m_SaveAsModal->IsVisible())
        return true;
    if (m_RevertConfirmModal && m_RevertConfirmModal->IsVisible())
        return true;
    return m_AfterPrompt.has_value() && IsAnyModalOpen();
}

bool SceneEditorController::IsAnyModalOpen() const
{
    return (m_SaveAsModal && m_SaveAsModal->IsVisible())
        || (m_SaveChangesModal && m_SaveChangesModal->IsVisible())
        || (m_RecoveryModal && m_RecoveryModal->IsVisible())
        || (m_RevertConfirmModal && m_RevertConfirmModal->IsVisible())
        || (m_NoticeModal && m_NoticeModal->IsVisible());
}

std::string SceneEditorController::GetActiveModalKind() const
{
    if (m_SaveChangesModal && m_SaveChangesModal->IsVisible())
        return "saveChanges";
    if (m_RecoveryModal && m_RecoveryModal->IsVisible())
        return kRestoreBackupModalKind;
    if (m_SaveAsModal && m_SaveAsModal->IsVisible())
        return "saveAs";
    if (m_RevertConfirmModal && m_RevertConfirmModal->IsVisible())
        return "revertScene";
    if (m_NoticeModal && m_NoticeModal->IsVisible())
    {
        if (!m_NoticeModal->IsNotice())
            return "noticeQuestion";
        return m_NoticeKind == NoticeKind::LoadFailure ? "loadFailed" : "notice";
    }
    return {};
}

bool SceneEditorController::RespondToActiveModal(const std::string& choice, std::string* outError)
{
    auto fail = [outError](const std::string& msg)
    {
        if (outError)
            *outError = msg;
        return false;
    };

    if (m_SaveChangesModal && m_SaveChangesModal->IsVisible())
    {
        if (choice == "save")
            m_SaveChangesModal->ChooseSave();
        else if (choice == "dontSave")
            m_SaveChangesModal->ChooseDontSave();
        else if (choice == "cancel")
            m_SaveChangesModal->ChooseCancel();
        else
            return fail("saveChanges modal accepts: save, dontSave, cancel");
        return true;
    }
    if (m_RecoveryModal && m_RecoveryModal->IsVisible())
    {
        if (choice == kRestoreBackupRestoreChoice)
            m_RecoveryModal->ChooseRestore();
        else if (choice == kRestoreBackupDiscardChoice)
            m_RecoveryModal->ChooseDiscard();
        else
            return fail(std::string(kRestoreBackupModalKind) + " modal accepts: " + kRestoreBackupRestoreChoice +
                        ", " + kRestoreBackupDiscardChoice);
        return true;
    }
    if (m_SaveAsModal && m_SaveAsModal->IsVisible())
    {
        if (choice == "cancel")
            m_SaveAsModal->ChooseCancel();
        else
            return fail("saveAs modal accepts: cancel (drive Save through save_scene with a path)");
        return true;
    }
    if (m_RevertConfirmModal && m_RevertConfirmModal->IsVisible())
    {
        if (choice == "confirm")
            m_RevertConfirmModal->ChooseConfirm();
        else if (choice == "cancel")
            m_RevertConfirmModal->ChooseCancel();
        else
            return fail("revertScene modal accepts: confirm, cancel");
        return true;
    }
    if (m_NoticeModal && m_NoticeModal->IsVisible())
    {
        if (!m_NoticeModal->IsNotice())
        {
            if (choice != "confirm" && choice != "cancel")
                return fail("noticeQuestion modal accepts: confirm, cancel");
            choice == "confirm" ? m_NoticeModal->ChooseConfirm() : m_NoticeModal->ChooseCancel();
            return true;
        }
        if (choice != "ok")
            return fail(GetActiveModalKind() + " modal accepts: ok");
        m_NoticeModal->ChooseConfirm();
        return true;
    }
    return fail("No scene modal is visible");
}

void SceneEditorController::SetHierarchyUiCaptureForSave(std::function<Scene::SceneHierarchyUi()> capture)
{
    if (!m_Doc)
        return;
    m_Doc->SetHierarchyUiCaptureForSave(std::move(capture));
}

std::optional<SceneHierarchyUiFromFile> SceneEditorController::ConsumeHierarchyUiFromLastDocumentLoad()
{
    if (!m_Doc)
        return std::nullopt;
    return m_Doc->ConsumeHierarchyUiFromLastDocumentLoad();
}

void SceneEditorController::SetEditorCameraCapture(std::function<Scene::SceneEditorCamera()> capture)
{
    if (!m_Doc)
        return;
    m_Doc->SetEditorCameraCapture(std::move(capture));
}

std::optional<SceneEditorCameraFromFile> SceneEditorController::ConsumeEditorCameraFromLastDocumentLoad()
{
    if (!m_Doc)
        return std::nullopt;
    return m_Doc->ConsumeEditorCameraFromLastDocumentLoad();
}

void SceneEditorController::SetSceneScopedGeneratorRelease(std::function<void()> release)
{
    // Held here, not just forwarded: the owner wires this at service-construction
    // time, before AttachToRoot builds m_Doc. Dropping it when m_Doc is absent
    // (what every other setter here does) silently disarms the release, and an
    // unarmed release is indistinguishable from a working one until a scene swap
    // destroys entities of the incoming scene.
    m_SceneScopedGeneratorRelease = std::move(release);
    if (m_Doc)
        m_Doc->SetSceneScopedGeneratorRelease(m_SceneScopedGeneratorRelease);
}

void SceneEditorController::DropUndoHistoryIfTheWorldWasCleared()
{
    if (!m_UndoRedo || !m_Doc)
        return;

    const auto& failure = m_Doc->GetLastLoadFailure();
    if (!failure || !failure->WorldCleared)
        return;

    // The open failed, but not before World::Clear destroyed the world every entry on this stack was recorded against.
    // Clear recycles entity indices and can restart versions, so their EntityHandles can pass IsValid against unrelated
    // entities (SceneSwapOrdering.RetireAfterClearDestroysAnEntityOfTheIncomingScene). The successful swap sites clear
    // for the same reason.
    m_UndoRedo->Clear();
}

std::string SceneEditorController::DescribeOpenScene() const
{
    const auto path = m_Doc ? m_Doc->GetScenePath() : std::nullopt;
    return path ? PathToUtf8(path->filename()) : std::string("The untitled scene");
}

void SceneEditorController::ShowLoadFailure(LoadFailureKind kind, const std::string& sceneBefore)
{
    if (!m_NoticeModal || !m_Doc)
        return;
    const auto& failure = m_Doc->GetLastLoadFailure();
    if (!failure)
        return;

    const std::string name = PathToUtf8(failure->DocumentPath.filename());
    ConfirmActionModal::Notice notice{};
    if (failure->WorldCleared)
    {
        notice.Title = "Scene failed to load";
        notice.Closing = name + " did not load. " + sceneBefore + " closed before the error, and the world is empty. "
                         "The files on disk are unchanged.";
    }
    else if (kind == LoadFailureKind::Additive)
    {
        notice.Title = "Scene could not be added";
        notice.Closing = name + " was not added. " + sceneBefore + " stays as it was.";
    }
    else
    {
        notice.Title = "Scene failed to load";
        notice.Closing = name + " did not load. " + sceneBefore + " stays open.";
    }
    if (kind == LoadFailureKind::Recovered)
        notice.Closing += " The autosave backup was left in place.";

    notice.Message = failure->Message.empty() ? "The loader reported no reason." : failure->Message;
    notice.Detail = DescribeLoadFailureLocation(failure->ErrorFile, failure->ErrorLine);
    notice.DismissLabel = "OK";
    m_NoticeKind = NoticeKind::LoadFailure;
    m_NoticeModal->SetOnConfirm({});
    m_NoticeModal->SetOnCancel({});
    m_NoticeModal->ShowNotice(notice);
}

void SceneEditorController::ShowNoticeDialog(const std::string& title, const std::string& text,
                                             std::function<void()> onClosed)
{
    if (!m_NoticeModal)
        return;
    ConfirmActionModal::Notice notice{};
    notice.Title = title;
    notice.Message = text;
    notice.DismissLabel = "OK";
    m_NoticeKind = NoticeKind::Message;
    m_NoticeModal->SetOnConfirm(onClosed);
    m_NoticeModal->SetOnCancel(std::move(onClosed));
    m_NoticeModal->ShowNotice(notice);
}

void SceneEditorController::ShowNoticeQuestion(const std::string& title, const std::string& text,
                                               const SceneViewNoticeAction& action,
                                               const SceneViewNoticeAction& close)
{
    if (!m_NoticeModal)
        return;
    m_NoticeKind = NoticeKind::Message;
    m_NoticeModal->SetOnConfirm(action.OnAction);
    m_NoticeModal->SetOnCancel(close.OnAction);
    m_NoticeModal->Show(title, text, action.Label, close.Label.empty() ? "Cancel" : close.Label);
}

void SceneEditorController::ShowSaveFailure()
{
    if (const std::optional<std::string>& failure = m_Doc->GetLastSaveFailure())
        ShowNoticeDialog("The save did not finish", *failure);
}

bool SceneEditorController::ShowSaveFailureWarnings(std::function<void()> onDismiss, NoticeKind kind)
{
    if (!m_Doc || !m_NoticeModal)
        return false;
    const std::vector<SceneDocumentManager::SaveWarning>& warnings = m_Doc->GetLastSaveWarnings();
    if (warnings.empty())
        return false;
    // A held action goes on when the notice closes, so the notice takes the text for that case.
    const bool actionFollows = static_cast<bool>(onDismiss);
    std::vector<std::string> texts;
    texts.reserve(warnings.size());
    for (const SceneDocumentManager::SaveWarning& warning : warnings)
        texts.push_back(actionFollows ? warning.BeforeActionMarkdown : warning.Markdown);
    if (onDismiss)
    {
        auto dismissHeld = std::make_shared<std::function<void()>>(std::move(onDismiss));
        auto runOnce = [dismissHeld]()
        {
            if (!dismissHeld || !*dismissHeld)
                return;
            std::function<void()> fn = std::move(*dismissHeld);
            *dismissHeld = nullptr;
            if (fn)
                fn();
        };
        m_NoticeModal->SetOnConfirm(runOnce);
        m_NoticeModal->SetOnCancel(runOnce);
    }
    else
    {
        m_NoticeModal->SetOnConfirm({});
        m_NoticeModal->SetOnCancel({});
    }
    ConfirmActionModal::Notice notice{};
    notice.Title = "Baked navigation data could not be written";
    notice.MessageMarkdown = Join(texts, "\n\n");
    notice.DismissLabel = "OK";
    m_NoticeKind = kind;
    m_NoticeModal->ShowNotice(notice);
    return true;
}

void SceneEditorController::RunActionHeldBySaveAs(const std::optional<PendingAction>& nextAction,
                                                  const std::function<void()>& proceed)
{
    if (nextAction.has_value())
        m_Pending = *nextAction;
    if (proceed)
        proceed();
}

void SceneEditorController::ShowSaveWarnings()
{
    if (!m_Doc)
        return;
    if (ShowSaveFailureWarnings())
        return;
    if (const std::optional<std::string>& passiveNotice = m_Doc->GetLastSaveNotice();
        passiveNotice.has_value() && !passiveNotice->empty())
    {
        Editor::ShowSceneViewNoticeOrDialog("Navigation surfaces are still baking", *passiveNotice);
    }
}

std::string SceneEditorController::WithStrokesThatTheCloseLoses(std::string baseMessage) const
{
    // Terrain that the game removes comes back at Stop, so in Play the text would not be true.
    if (m_Doc->IsSaveBlockedByPlayMode() || !HoldsStrokesWithoutTerrain())
        return baseMessage;
    return (IsSceneDirty() ? baseMessage + " " : std::string()) + kStrokesWithoutTerrainText;
}

void SceneEditorController::ShowSaveBeforeActionPrompt(const std::string& title, std::string baseMessage)
{
    // Entry-sample before reading world state (ChangeGate contract): any write during the build
    // compares greater on the next frame.
    const uint64_t entryVersion = m_World ? m_World->GetGlobalSystemVersion() : 0;
    const std::size_t surfaceCount =
        m_World ? m_World->Query<ECS::Read<Components::NavigationSurface>>().Count() : 0;
    const uint64_t bakeStateDigest =
        (m_World && surfaceCount > 0) ? ComputeNavigationBakeStateDigest(*m_World, surfaceCount) : 0;
    const SaveBeforeActionPrompt prompt =
        BuildSaveBeforeActionPrompt(baseMessage, surfaceCount > 0 ? m_World : nullptr);
    m_ActiveSavePrompt = ActiveSavePrompt{std::move(baseMessage),
                                          prompt.Message,
                                          prompt.Labels.Save,
                                          ECS::ChangeGate{entryVersion},
                                          surfaceCount,
                                          bakeStateDigest};
    m_SaveChangesModal->Show(title, prompt.Message, prompt.Labels, prompt.Format);
}

void SceneEditorController::RefreshSaveBeforeActionPrompt()
{
    if (!m_ActiveSavePrompt.has_value())
        return;
    if (!m_SaveChangesModal || !m_SaveChangesModal->IsVisible())
    {
        m_ActiveSavePrompt.reset();
        return;
    }
    if (!m_World)
        return;

    const uint64_t entryVersion = m_World->GetGlobalSystemVersion();
    const auto surfaceQuery = m_World->Query<ECS::Read<Components::NavigationSurface>>();
    const std::size_t surfaceCount = surfaceQuery.Count();
    if (surfaceCount == 0 && m_ActiveSavePrompt->NavigationSurfaceCount == 0)
    {
        m_ActiveSavePrompt->NavigationSurfaceGate.LastRunVersion = entryVersion;
        return;
    }

    const bool surfaceCountChanged = surfaceCount != m_ActiveSavePrompt->NavigationSurfaceCount;
    const bool columnChanged =
        surfaceQuery.ColumnChangedSince<Components::NavigationSurface>(m_ActiveSavePrompt->NavigationSurfaceGate);
    if (!surfaceCountChanged && !columnChanged)
    {
        m_ActiveSavePrompt->NavigationSurfaceGate.LastRunVersion = entryVersion;
        return;
    }

    // NavigationSurfaceSystem visits surfaces with a write query every frame, so also gate the
    // rebuild on a zero-allocation digest of the mesh surfaces' bake state.
    const uint64_t bakeStateDigest = surfaceCount > 0 ? ComputeNavigationBakeStateDigest(*m_World, surfaceCount) : 0;
    m_ActiveSavePrompt->NavigationSurfaceGate.LastRunVersion = entryVersion;
    if (!surfaceCountChanged && bakeStateDigest == m_ActiveSavePrompt->NavigationBakeStateDigest)
        return;

    m_ActiveSavePrompt->NavigationSurfaceCount = surfaceCount;
    m_ActiveSavePrompt->NavigationBakeStateDigest = bakeStateDigest;
    const SaveBeforeActionPrompt prompt =
        BuildSaveBeforeActionPrompt(m_ActiveSavePrompt->BaseMessage, surfaceCount > 0 ? m_World : nullptr);
    if (prompt.Message == m_ActiveSavePrompt->RenderedMessage && prompt.Labels.Save == m_ActiveSavePrompt->SaveLabel)
        return;
    m_SaveChangesModal->UpdatePrompt(prompt.Message, prompt.Labels, prompt.Format);
    m_ActiveSavePrompt->RenderedMessage = prompt.Message;
    m_ActiveSavePrompt->SaveLabel = prompt.Labels.Save;
}

void SceneEditorController::Execute(const PendingAction& a)
{
    if (m_UndoRedo)
        m_UndoRedo->CommitPendingEdit();
    if (!m_Doc)
        return;

    // Every action here replaces or adds to the world, so a failure notice still
    // on screen from an earlier open no longer describes it.
    if (m_NoticeModal)
        m_NoticeModal->Hide();
    EndUnansweredRecoveryQuestion();

    switch (a.kind)
    {
    case PendingAction::Kind::NewScene:
        // The outgoing document closes cleanly here (any dirty state was
        // resolved by the prompt in Update), so its autosave staging is stale.
        CleanupBackupsForCleanClose();
        ReplaceWithUntitledScene();
        return;
    case PendingAction::Kind::OpenReplace:
    {
        CleanupBackupsForCleanClose();
        // A backup of the incoming scene holds work of a session that did not close cleanly. The dialog or a
        // non-Prompt policy answers, and the answer queues the open again: OpenRecovered or a plain OpenReplace.
        // The orphan prompt behind the open offers the backups of a scene that had this path before. This scene gets no
        // offer of them, also when they did not move.
        MoveReplacedSceneBackupsAside(a.path);
        SceneRecoveryScan scan = ScanForOpen(a.path);
        // The open of the project's startup scene asks nobody: often no person watches a start, and a dialog that
        // nobody answers leaves the world without the scene. It keeps the backup and loads the saved scene.
        const bool keepsBackup = a.opensProjectStartupScene && scan.RecoveryPending() && KeepSceneBackup(scan);
        // Every other open of the scene that may answer about it offers its newest kept backup, which stays in its
        // folder until the answer: a quit, an autosave or another open while the dialog waits does not reach it.
        if (!a.opensProjectStartupScene && a.offersKeptBackup && !scan.RecoveryPending())
        {
            std::vector<SceneRecoveryScan> kept = ScanKeptSceneBackups(a.path);
            if (!kept.empty())
                scan = std::move(kept.front());
        }
        if (!a.backupAskedAgain.empty())
        {
            if (SceneRecoveryScan asked = ScanSceneBackupFolder(a.backupAskedAgain, a.path); asked.RecoveryPending())
                scan = std::move(asked);
        }
        if (scan.RecoveryPending() && !keepsBackup)
        {
            OpenRestorePolicy policy = a.restorePolicy;
            if (policy == OpenRestorePolicy::Prompt && m_RecoveryModal)
            {
                if (BeginRecoveryPrompt(scan, a))
                    return;
                // No dialog can ask, so the open takes the dialog's default answer. Restore keeps the backup scene
                // until a save or a discard; it moves each staged file that it can write into its live file.
                policy = OpenRestorePolicy::Restore;
            }
            const SceneBackupChoice choice =
                policy == OpenRestorePolicy::Restore ? SceneBackupChoice::Restore : SceneBackupChoice::Discard;
            const std::optional<SceneRecoveryResolution> answer =
                policy == OpenRestorePolicy::Prompt ? std::nullopt
                                                    : AnswerOfferedBackup(scan, choice, a.asksAboutOutgoingChanges);
            if (answer)
            {
                if (policy != a.restorePolicy && !ReportRestoreWithoutDialog(a.path, scan, *answer))
                    return;
                PendingAction next = OpenAfterAnswer(scan, *answer);
                next.offersOrphanBackups = false;
                m_IgnoreDirtyForNextPending = true;
                m_Pending = next;
                return;
            }
        }
        const std::string sceneBefore = DescribeOpenScene();
        if (m_Doc->OpenSceneReplace(a.path))
        {
            AddRecentScenePath(a.path);
            // A replace-open builds a brand-new world; the outgoing scene's undo
            // history no longer applies to it (mirrors NewScene). Without this, a
            // Ctrl+Z during the new scene's deferred build would restore the OLD
            // scene's snapshot over the half-built new one. NewScene clears above.
            if (m_UndoRedo)
                m_UndoRedo->Clear();
            // The notice's Restore waited for the outgoing scene, which was then saved over this one.
            if (a.asksAboutOutgoingChanges && !scan.RecoveryPending())
                ShowNothingRestored(a.path);
            ShowRestoreNotice(a.restoreNotice);
            // The orphan prompt comes after the open, so it never replaces the prompts of the scene that opens.
            if (a.restorePolicy == OpenRestorePolicy::Prompt && a.offersOrphanBackups)
                BeginOrphanBackupPrompt();
        }
        else
        {
            DropUndoHistoryIfTheWorldWasCleared();
            ShowLoadFailure(LoadFailureKind::Replace, sceneBefore);
        }
        // After the open: an open clears the Scene View notices of the scene before it.
        if (a.opensProjectStartupScene)
            ReportKeptStartupBackup(a.path);
        return;
    }
    case PendingAction::Kind::OpenRecovered:
    {
        const std::filesystem::path backup = m_RecoveredBackupScenePath;
        m_RecoveredBackupScenePath.clear();
        const std::string sceneBefore = DescribeOpenScene();
        if (m_Doc->OpenSceneRecovered(backup, a.path))
        {
            ForgetReportedAutoSaveProblems();
            AddRecentScenePath(a.path);
            if (m_UndoRedo)
                m_UndoRedo->Clear();
            // The open can have taken the kept backup that the start reported.
            RefreshKeptStartupBackup();
            ShowRestoreNotice(a.restoreNotice);
        }
        else
        {
            DropUndoHistoryIfTheWorldWasCleared();
            // Deliberately silent about the world: whether the outgoing scene
            // survived is the recorded failure's story, and RecordLoadFailure
            // has already announced it at Error with the entity count.
            Logger::Log::Warning("SceneEditor: recovery open of '{}' failed, so '{}' was not opened "
                                 "and its backup file was left in place",
                                 PathToUtf8(backup), PathToUtf8(a.path));
            ShowLoadFailure(LoadFailureKind::Recovered, sceneBefore);
        }
        return;
    }
    case PendingAction::Kind::OpenAdditive:
    {
        if (!m_World)
        {
            if (m_Doc->LoadSceneAdditive(a.path))
                AddRecentScenePath(a.path);
            return;
        }

        // Resolve any in-flight replace-open build FIRST, so `before` captures a
        // fully-resolved world. LoadSceneAdditive below cancels the pump, so
        // without this `before` would snapshot unresolved entities while `after`
        // (post sync-resolve) has them resolved — undo would then mass-revert them
        // to meshGpuHandleId==0 and hide them forever.
        if (m_Doc->IsSceneBuildInProgress())
            m_Doc->DrainSceneBuild();

        const std::string sceneBefore = DescribeOpenScene();
        if (m_Doc->LoadSceneAdditive(a.path))
            AddRecentScenePath(a.path);
        else
            ShowLoadFailure(LoadFailureKind::Additive, sceneBefore);
        return;
    }
    default:
        return;
    }
}

void SceneEditorController::AnswerRecoveryPrompt(const SceneRecoveryScan& offered, SceneBackupChoice choice)
{
    Logger::Log::Info("SceneEditor: the \"{}\" dialog for '{}' was answered with {}", kSceneRecoveryPromptTitle,
                      PathToUtf8(offered.ScenePath), choice == SceneBackupChoice::Restore ? "Restore" : "Discard");
    m_OpenHeldForRecovery.clear();
    const std::optional<SceneRecoveryResolution> answer = AnswerOfferedBackup(offered, choice, /*tellsThePerson*/ true);
    PendingAction next{};
    next.kind = PendingAction::Kind::OpenReplace;
    next.path = offered.ScenePath;
    next.offersKeptBackup = false;
    if (answer)
        next = OpenAfterAnswer(offered, *answer);
    // The dirty prompt resolved before Execute reached the scan, so it does not come again. When the backup is gone, it
    // comes before the open replaces unsaved changes.
    m_IgnoreDirtyForNextPending = answer.has_value();
    m_Pending = next;
}

bool SceneEditorController::BeginRecoveryPrompt(const SceneRecoveryScan& offered, const PendingAction& open)
{
    if (!m_RecoveryModal)
        return false;

    // Both answers re-queue the open as a pending action: opens never run inside UI callbacks (same deferral as
    // RequestOpenScene).
    const std::filesystem::path scenePath = offered.ScenePath;
    m_RecoveryModal->SetOnRestore([this, offered]() { AnswerRecoveryPrompt(offered, SceneBackupChoice::Restore); });
    m_RecoveryModal->SetOnDiscard([this, offered]() { AnswerRecoveryPrompt(offered, SceneBackupChoice::Discard); });

    const std::string before = open.restoreNotice.empty() ? std::string{} : open.restoreNotice + "\n";
    if (!m_RecoveryModal->Show(kSceneRecoveryPromptTitle,
                               before + SceneRecoveryPromptText(offered, open.unpromotedPayloads),
                               /*enterRestores*/ !RestoreReplacesFiles(offered)))
        return false;
    m_OpenHeldForRecovery = scenePath;
    Logger::Log::Info("SceneEditor: the open of '{}' waits for an answer in the \"{}\" dialog: choose Restore or "
                      "Discard. Through the debug port, get_editor_state reports the modal '{}'; answer it with "
                      "respond_modal and the choice '{}' or '{}'.{}{}",
                      PathToUtf8(scenePath), kSceneRecoveryPromptTitle, kRestoreBackupModalKind,
                      kRestoreBackupRestoreChoice, kRestoreBackupDiscardChoice,
                      NewSceneLogText(RestoresAsNewScene(offered)),
                      OlderBackupLogText(offered.OlderThanLastChanges));
    return true;
}

void SceneEditorController::EndUnansweredRecoveryQuestion()
{
    if (m_RecoveryModal && m_RecoveryModal->IsVisible())
    {
        m_RecoveryModal->Hide();
        Logger::Log::Info("SceneEditor: the \"{}\" dialog for '{}' closed without an answer, because another open ran. "
                          "Its backup stays on disk: open the scene again to restore or discard it.",
                          kSceneRecoveryPromptTitle, PathToUtf8(m_OpenHeldForRecovery));
    }
    m_OpenHeldForRecovery.clear();
}

std::optional<SceneRecoveryResolution> SceneEditorController::AnswerOfferedBackup(const SceneRecoveryScan& offered,
                                                                                  SceneBackupChoice choice,
                                                                                  bool tellsThePerson)
{
    const SceneRecoveryResolution answer = ResolveRecoveryDecision(offered, choice);
    RefreshKeptStartupBackup();
    if (answer.BackupIsGone)
    {
        if (tellsThePerson && choice == SceneBackupChoice::Restore)
            ShowNothingRestored(offered.ScenePath);
        return std::nullopt;
    }
    return answer;
}

SceneEditorController::PendingAction SceneEditorController::OpenAfterAnswer(const SceneRecoveryScan& offered,
                                                                            const SceneRecoveryResolution& answer)
{
    PendingAction next{};
    next.kind = answer.OpenedFromBackup ? PendingAction::Kind::OpenRecovered : PendingAction::Kind::OpenReplace;
    next.path = answer.DocumentPath;
    next.unpromotedPayloads = answer.UnpromotedPayloads;
    next.restoreNotice = answer.Notice;
    next.offersKeptBackup = false;
    if (answer.AsksAgain)
        next.backupAskedAgain = offered.Folder;
    if (answer.OpenedFromBackup)
        m_RecoveredBackupScenePath = answer.ContentPathToOpen;
    return next;
}

namespace
{
// The time of a kept backup for a person: local time, in the form that the editor shows for a file.
std::string KeptBackupLocalTime(const SceneEditorController::KeptStartupBackup& kept)
{
    const std::string text = kept.BackupTime ? FileSystem::LocalFileTimeText(*kept.BackupTime) : std::string();
    return text.empty() ? std::string("an unknown time") : text;
}

// The time of a kept backup for a tool and the log: ISO 8601 UTC.
std::string KeptBackupUtcTime(const SceneEditorController::KeptStartupBackup& kept)
{
    return kept.BackupTime ? FileSystem::UtcFileTimeText(*kept.BackupTime) : std::string("an unknown time");
}

// True when the kept backup of `sceneEditor` (none when it is null) is `shown`: the same backup with the same time.
bool ShowsKeptBackupOf(const SceneEditorController* sceneEditor,
                       const std::optional<SceneEditorController::KeptStartupBackup>& shown)
{
    const auto* kept = sceneEditor && sceneEditor->GetKeptStartupBackup() ? &*sceneEditor->GetKeptStartupBackup() : nullptr;
    if (!kept || !shown)
        return !kept && !shown;
    return kept->ScenePath == shown->ScenePath && kept->BackupFolder == shown->BackupFolder &&
           kept->BackupTime == shown->BackupTime;
}
} // namespace

void SceneEditorController::ReportKeptStartupBackup(const std::filesystem::path& scenePath)
{
    m_KeptBackupScene = scenePath;
    RefreshKeptStartupBackup();
    if (!m_KeptStartupBackup)
        return;
    Logger::Log::Warning("SceneEditor: the startup scene '{}' opened its saved version. Its autosaved changes from {} "
                         "that were not saved are kept in '{}' until you restore or discard them: choose Restore or "
                         "Discard in the Scene View notice, or open the scene again and answer the dialog; through the "
                         "debug port, call open_scene with the restorePolicy '{}' or '{}'.{}{}",
                         PathToNativeUtf8(scenePath), KeptBackupUtcTime(*m_KeptStartupBackup),
                         PathToNativeUtf8(m_KeptStartupBackup->BackupFolder), kRestoreBackupRestoreChoice,
                         kRestoreBackupDiscardChoice,
                         NewSceneLogText(m_KeptStartupBackup->RestoresAsNewScene),
                         OlderBackupLogText(m_KeptStartupBackup->OlderThanLastChanges));
}

void SceneEditorController::FollowChangedSceneFile()
{
    // After a save or an open, the document has another version.
    if (m_EarlierScene && m_EarlierScene->ReloadTime != m_Doc->GetSceneFileVersion().Time)
        DropEarlierScene();
    // In Play neither the reload nor a button of the notice can act, so both wait for the end of Play.
    std::optional<AssetFileContent> changed;
    const std::filesystem::path* other = nullptr;
    if (!m_Doc->IsSaveBlockedByPlayMode())
    {
        changed = m_Doc->GetChangedSceneFile();
        other = m_Doc->GetSceneThatAnUpdatePutHere();
    }
    const bool isKept = GetKeepReason().has_value();
    const bool isThere = changed && changed != kUnreadableAssetFile && changed != kMissingAssetFile;
    const bool canLoad = isThere && !changed->EndsInTheMiddle && !isKept;
    if (canLoad && !HasUnsavedWork())
    {
        // The wait for a dialog or a gesture can be long, so the file is read once more.
        if (!CanReloadSceneNow() || !m_Doc->IsSceneFileStill(*changed))
            return;
        // The last look before the world goes: a write that no edit reported stays, and the notice asks. Nobody knows if
        // the person wants another scene that a pull put there, or the open scene, which can have a new path.
        if (m_Doc->IsAnotherSceneAtPath())
            KeepOpenScene(KeepReason::AnotherScene);
        else if (m_Doc->HasUnreportedChange())
            KeepOpenScene(KeepReason::UnreportedChange);
        else
        {
            ReloadChangedScene(*changed);
            return;
        }
    }
    else if (changed && m_KeptOpenScene && !isKept)
    {
        // The reason of an earlier look is an old one: the file that was missing can be there now.
        m_KeptOpenScene.reset();
        m_SceneFileInNotice.reset();
    }
    RefreshChangedSceneNotice(changed, other);
}

std::optional<SceneEditorController::KeepReason> SceneEditorController::GetKeepReason() const
{
    if (!m_KeptOpenScene || m_KeptOpenScene->Look != m_Doc->GetSceneFileLook())
        return std::nullopt;
    return m_KeptOpenScene->Reason;
}

void SceneEditorController::KeepOpenScene(KeepReason reason)
{
    m_KeptOpenScene = KeptOpenScene{m_Doc->GetSceneFileLook(), reason};
    m_SceneFileInNotice.reset(); // a notice that stands already gets the reason
}

bool SceneEditorController::HasUnsavedWork() const
{
    if (ClosingLosesWork() || (m_UndoRedo && m_UndoRedo->HoldsWorkOutside(m_Doc.get())))
        return true;
    bool typed = false;
    if (m_ForEachWindowUi)
        m_ForEachWindowUi([&typed](const UIManager& ui) { typed = typed || HoldsUncommittedText(ui); });
    return typed;
}

bool SceneEditorController::CanReloadSceneNow() const
{
    bool busy = false;
    if (m_ForEachWindowUi)
        m_ForEachWindowUi([&busy](const UIManager& ui) { busy = busy || HoldsDragOrPopup(ui); });
    return !IsAnyModalOpen() && !IsGestureHeld() && !busy && !IsSceneOpenPending() && !m_Doc->IsSceneBuildInProgress();
}

bool SceneEditorController::IsGestureHeld() const
{
    return m_UndoRedo && (m_UndoRedo->HasHeldGesture() || m_UndoRedo->HasOpenInteractiveEdit());
}

void SceneEditorController::ReloadChangedScene(const AssetFileContent& changed)
{
    const std::filesystem::path scenePath = *m_Doc->GetScenePath();
    const std::string scene = PathToUtf8(scenePath.filename());
    const std::string outgoing = DescribeOpenScene();
    SceneFileVersion before = m_Doc->GetSceneFileVersion();
    // Another editor with the same scene can have a backup there, so only the backup of this document goes.
    if (const SceneRecoveryScan scan = ScanForSceneRecovery(scenePath); m_Doc->WroteBackup(scan))
        DiscardSceneBackups(scan);
    m_Doc->DiscardLeftBackups();
    if (m_Doc->ReloadSceneInPlace())
    {
        m_KeptOpenScene.reset();
        const bool dropsSteps = m_UndoRedo && m_UndoRedo->CanUndo();
        if (m_UndoRedo)
            m_UndoRedo->Clear();
        OfferEarlierScene(scenePath, std::move(before),
                          std::format("\"{}\" was loaded again, because its file changed on disk.{}", scene,
                                      dropsSteps ? " The undo history starts again." : ""));
        return;
    }
    DropUndoHistoryIfTheWorldWasCleared();
    if (m_Doc->GetLastLoadFailure() && m_Doc->GetLastLoadFailure()->WorldCleared)
    {
        ShowLoadFailure(LoadFailureKind::Replace, outgoing);
        OfferEarlierScene(scenePath, std::move(before),
                          std::format("The new version of \"{}\" did not load completely. The scene before it is closed.",
                                      scene));
        return;
    }
    // Another program held or wrote the file during the load, so that failure says nothing about the file.
    if (!m_Doc->IsSceneFileStill(changed))
        return;
    KeepOpenScene(KeepReason::DoesNotLoad);
}

void SceneEditorController::OfferEarlierScene(const std::filesystem::path& scenePath, SceneFileVersion before,
                                              std::string text)
{
    // The notice is in the Scene View only. The line in the log stays for a user who was in the other program.
    Logger::Log::Info("SceneEditor: {}", text);
    // Of two changes in a row, the first one replaced the version of this editor.
    if (!m_EarlierScene)
        m_EarlierScene = EarlierScene{scenePath, std::move(before), {}};
    m_EarlierScene->ReloadTime = m_Doc->GetSceneFileVersion().Time;
    if (AssetFileContentOf(m_EarlierScene->File.Text) == AssetFileContentOf(m_Doc->GetSceneFileVersion().Text))
    {
        DropEarlierScene();
        ShowSceneViewNotice(std::move(text));
        return;
    }
    ShowSceneViewStandingNotice(SceneViewStandingNoticeKind::ReloadedScene, std::move(text),
                                {"OK", "Go on with the version on disk.", [this]() { DropEarlierScene(); }},
                                {"Keep Earlier Version",
                                 "Write the version from before the change as a new scene beside this one.",
                                 [this]() { KeepEarlierScene(); }});
}

void SceneEditorController::KeepEarlierScene()
{
    if (!m_EarlierScene)
        return;
    // The scene file can have another name since the reload. After a load that stopped, no scene is open.
    const EarlierSceneCopy copy =
        WriteEarlierSceneVersion(m_Doc->GetScenePath().value_or(m_EarlierScene->ScenePath), m_EarlierScene->File);
    if (copy.ScenePath.empty())
    {
        ShowSceneViewNotice("The earlier version was not written. The Log panel says why.");
        return;
    }
    std::string text = std::format("\"{}\" has the earlier version.{}{}", PathToUtf8(copy.ScenePath.filename()),
                                   copy.HasLaterTerrain ? " Terrain that changed on disk is in its new form." : "",
                                   copy.MissesTerrain ? " Some of its terrain is gone from the disk." : "");
    Logger::Log::Info("SceneEditor: {}", text);
    DropEarlierScene();
    ShowSceneViewNotice(std::move(text));
}

void SceneEditorController::DropEarlierScene()
{
    m_EarlierScene.reset();
    ClearSceneViewStandingNotice(SceneViewStandingNoticeKind::ReloadedScene);
}

void SceneEditorController::RefreshChangedSceneNotice(const std::optional<AssetFileContent>& changed,
                                                      const std::filesystem::path* other)
{
    const bool isShown = changed || other;
    const bool isSameOther = other ? m_OtherSceneInNotice == *other : !m_OtherSceneInNotice;
    if (changed == m_SceneFileInNotice && isSameOther && (!isShown || m_SceneInNotice == *m_Doc->GetScenePath()))
        return;
    m_SceneFileInNotice = changed;
    m_OtherSceneInNotice = other ? std::optional(*other) : std::nullopt;
    if (!isShown)
    {
        ClearSceneViewStandingNotice(SceneViewStandingNoticeKind::ChangedSceneFile);
        return;
    }
    m_SceneInNotice = *m_Doc->GetScenePath();
    const bool isMissing = changed == kMissingAssetFile;
    SceneViewNoticeAction reload;
    if (!isMissing && changed != kUnreadableAssetFile)
        reload = {"Reload", "Open the file that is there now. The unsaved changes of the open scene are lost.",
                  [this]() { RequestRevertScene(); }};
    ShowSceneViewStandingNotice(
        SceneViewStandingNoticeKind::ChangedSceneFile,
        other ? DescribeSceneAtPath(*other, m_SceneInNotice) + ". The open scene stays as it is."
              : DescribeKeptOpenScene(*changed),
        {"Save As...",
         isMissing ? "Save the open scene under a new name."
                   : "Save the open scene under a new name. The file that is there now stays.",
         [this]() { RequestSaveSceneAs(); }},
        std::move(reload));
}

std::string SceneEditorController::DescribeKeptOpenScene(const AssetFileContent& changed) const
{
    std::string text = DescribeChangedSceneFile(PathToUtf8(m_SceneInNotice.filename()), changed);
    const std::optional<KeepReason> reason = GetKeepReason();
    const auto& failure = m_Doc->GetLastLoadFailure();
    const bool isNotLoaded = failure && reason == KeepReason::DoesNotLoad;
    if (isNotLoaded)
        text += std::format(", and {}: {} ({})",
                            failure->LacksOnlyAFile ? "a file that the new version needs does not load"
                                                    : "the new version does not load",
                            failure->Message, DescribeLoadFailureLocation(failure->ErrorFile, failure->ErrorLine));
    else if (changed.EndsInTheMiddle)
        text += ", and the new version ends in the middle of a line";
    else if (reason == KeepReason::AnotherScene)
        text += ", and the file is another scene now";
    text += ". The open scene stays as it is";
    if (reason == KeepReason::UnreportedChange)
        text += ", because it can have a change that no edit made. The Log panel says more";
    else if (changed.EndsInTheMiddle)
        text += ". Reload loads the file as it is";
    else if (isNotLoaded && failure->LacksOnlyAFile)
        text += ". Without unsaved changes, the new version loads by itself as soon as that file reads. Reload loads it "
                "now, without what the file has";
    return text + ".";
}

void SceneEditorController::RefreshKeptStartupBackup()
{
    const std::vector<SceneRecoveryScan> kept =
        m_KeptBackupScene.empty() ? std::vector<SceneRecoveryScan>{} : ScanKeptSceneBackups(m_KeptBackupScene);
    if (kept.empty())
    {
        m_KeptBackupScene.clear();
        m_KeptStartupBackup.reset();
        ClearSceneViewStandingNotice(SceneViewStandingNoticeKind::KeptBackup);
        return;
    }
    m_KeptStartupBackup = KeptStartupBackup{m_KeptBackupScene, kept.front().Folder, kept.front().BackupTime,
                                            kept.front().OlderThanLastChanges,
                                            kept.front().NewerSceneTime, RestoresAsNewScene(kept.front())};
    const bool asNewScene = m_KeptStartupBackup->RestoresAsNewScene;
    ShowSceneViewStandingNotice(SceneViewStandingNoticeKind::KeptBackup,
                                "\"" + PathToUtf8(m_KeptBackupScene.filename()) + "\" has autosaved changes from " +
                                    KeptBackupLocalTime(*m_KeptStartupBackup) +
                                    (asNewScene ? " that were not saved. Discard deletes them."
                                                : " that were not saved. Restore opens them as unsaved changes of the "
                                                  "scene; Discard deletes them.") +
                                    NewSceneText(kept.front()) + OlderBackupText(kept.front()),
                                {"Restore", asNewScene ? "Write the autosaved changes as a new scene and open it"
                                                       : "Open the autosaved changes as unsaved changes of this scene",
                                 [this]() { RestoreKeptStartupBackup(); }},
                                {"Discard", "Delete the autosaved changes. This cannot be undone. The saved scene does not change.",
                                 [this]() { DiscardKeptStartupBackup(); }});
}

void SceneEditorController::RestoreKeptStartupBackup()
{
    if (!m_KeptStartupBackup)
        return;
    const std::vector<SceneRecoveryScan> kept = ScanKeptSceneBackups(m_KeptStartupBackup->ScenePath);
    // Another scene took the place of this one, or another editor answered about the backup.
    if (kept.empty())
    {
        const std::filesystem::path scenePath = m_KeptStartupBackup->ScenePath;
        RefreshKeptStartupBackup();
        ShowNothingRestored(scenePath);
        return;
    }
    // A restore that writes or replaces live files that the dialog names asks in the dialog first.
    const bool namesLiveFiles = SceneRestoreNamesLiveFiles(kept.front());
    if (RequestOpenScene(m_KeptStartupBackup->ScenePath, /*additive*/ false,
                         namesLiveFiles ? OpenRestorePolicy::Prompt : OpenRestorePolicy::Restore) &&
        m_Pending)
        m_Pending->asksAboutOutgoingChanges = true;
}

void SceneEditorController::DiscardKeptStartupBackup()
{
    if (!m_KeptStartupBackup)
        return;
    const std::vector<SceneRecoveryScan> kept = ScanKeptSceneBackups(m_KeptStartupBackup->ScenePath);
    // Discard deletes only the backup that the notice shows. The refresh below shows another one.
    if (!kept.empty())
    {
        const bool isShown = kept.front().Folder == m_KeptStartupBackup->BackupFolder
                             && kept.front().BackupTime == m_KeptStartupBackup->BackupTime;
        Logger::Log::Info("SceneEditor: Discard in the notice about the autosaved changes of '{}' in '{}'{}",
                          PathToNativeUtf8(m_KeptStartupBackup->ScenePath),
                          PathToNativeUtf8(m_KeptStartupBackup->BackupFolder),
                          isShown ? "" : ". They changed after the notice, so nothing was deleted, and the notice "
                                         "shows what is there now");
        if (isShown)
            (void)ResolveRecoveryDecision(kept.front(), SceneBackupChoice::Discard);
    }
    RefreshKeptStartupBackup();
}

void RegisterKeptStartupBackupStatusItem(StatusBarItemRegistry& registry,
                                         std::function<const SceneEditorController*()> controller)
{
    // The kept display holds the line of `shown` (none at the first poll), so a poll with the same backup kept leaves
    // it as it is and asks for no memory. The bar keeps the display between polls, so a backup that ends empties it.
    registry.Register({"KeptSceneBackup", [controller = std::move(controller),
                                           shown = std::optional<SceneEditorController::KeptStartupBackup>()](
                                              StatusBarItemDisplay& display) mutable {
                           const SceneEditorController* sceneEditor = controller();
                           if (ShowsKeptBackupOf(sceneEditor, shown))
                               return;
                           shown = sceneEditor ? sceneEditor->GetKeptStartupBackup() : std::nullopt;
                           display = sceneEditor ? sceneEditor->DescribeKeptStartupBackupStatus() : StatusBarItemDisplay{};
                       }});
}

Editor::StatusBarItemDisplay SceneEditorController::DescribeKeptStartupBackupStatus() const
{
    if (!m_KeptStartupBackup)
        return {};
    const std::string scene = PathToUtf8(m_KeptStartupBackup->ScenePath.filename());
    return {scene + ": autosaved changes to restore or discard",
            "The autosaved changes of \"" + scene + "\" from " + KeptBackupLocalTime(*m_KeptStartupBackup) +
                " were not saved. Choose Restore or Discard in the notice of the Scene View, or open the scene and "
                "answer the dialog."};
}

bool SceneEditorController::BeginOrphanBackupPrompt(const std::filesystem::path& askedAgain, const std::string& before)
{
    if (!m_RecoveryModal || IsAnyModalOpen())
        return false;
    for (const OrphanSceneBackup& orphan : ScanForOrphanSceneBackups())
    {
        const std::filesystem::path& folder = orphan.Scan.Folder;
        const bool isOffered = std::ranges::find(m_OfferedOrphanBackups, folder) != m_OfferedOrphanBackups.end();
        if (askedAgain.empty() ? isOffered : folder != askedAgain)
            continue;
        m_RecoveryModal->SetOnRestore([this, orphan]() { ResolveOfferedOrphanBackup(orphan, SceneBackupChoice::Restore); });
        m_RecoveryModal->SetOnDiscard([this, orphan]() { ResolveOfferedOrphanBackup(orphan, SceneBackupChoice::Discard); });
        // A backup is offered only when the dialog showed, so a dialog that cannot show offers it at the next open.
        if (!m_RecoveryModal->Show(kSceneRecoveryPromptTitle, before + OrphanSceneBackupPromptText(orphan),
                                   /*enterRestores*/ !RestoreReplacesFiles(orphan.Scan)))
            return false;
        m_OfferedOrphanBackups.push_back(folder);
        return true;
    }
    return false;
}

void SceneEditorController::ResolveOfferedOrphanBackup(const OrphanSceneBackup& orphan, SceneBackupChoice choice)
{
    const OrphanSceneBackupRestore result = ResolveOrphanSceneBackup(orphan, choice);
    if (result.BackupIsGone)
    {
        if (choice == SceneBackupChoice::Restore)
            ShowNothingRestored(orphan.Scan.ScenePath);
        return;
    }
    if (!result.AsksAgainNotice.empty())
    {
        std::erase(m_OfferedOrphanBackups, orphan.Scan.Folder);
        // The open of a scene that came back asks about its backup. No question finds an orphan without its manifest.
        if (!BeginOrphanBackupPrompt(orphan.Scan.Folder, result.AsksAgainNotice + "\n"))
            ShowNoticeDialog("Autosaved changes",
                             std::format("{} The changes stay in the folder \"{}\". If \"{}\" is in the project again, "
                                         "open it to restore or discard them.",
                                         result.AsksAgainNotice, PathToUtf8(orphan.Scan.Folder),
                                         PathToUtf8(orphan.Scan.ScenePath.filename())));
        return;
    }
    if (!result.NotRestored.empty())
    {
        std::erase(m_OfferedOrphanBackups, orphan.Scan.Folder);
        const std::string written =
            result.ScenePath.empty() ? std::string{} : OrphanSceneBackupRestoredText(orphan, result.ScenePath) + " ";
        ShowNoticeDialog("Changes not restored", written + OrphanSceneBackupNotRestoredText(orphan));
        return;
    }
    if (!result.ScenePath.empty())
        ShowNoticeDialog("Changes restored", OrphanSceneBackupRestoredText(orphan, result.ScenePath));
}

void SceneEditorController::CleanupBackupsForCleanClose()
{
    ForgetReportedAutoSaveProblems();
    if (m_Doc)
        m_Doc->EndBackupsAtCleanClose();
}

void SceneEditorController::ForgetReportedAutoSaveProblems()
{
    m_ReportedAutoSaveRefusal = {};
    m_ReportedAutoSaveFailure = {};
}

void SceneEditorController::ShutdownForQuit(bool unsavedChangesDiscarded)
{
    // Resolve backups before cancelling the build: CancelSceneBuild clears the recovery dirty flag.
    CleanupBackupsForQuit(unsavedChangesDiscarded);
    m_SharedSculptNotice.EndProject();
    if (m_Doc)
        m_Doc->CancelSceneBuild();
}

void SceneEditorController::ReplaceWithUntitledScene()
{
    m_Doc->NewSceneUntitled(EngineCore::GetInstance().GetRenderServices());
    if (m_UndoRedo)
        m_UndoRedo->Clear();
}

void SceneEditorController::CloseSceneForProjectSwitch(const std::filesystem::path& openingProject,
                                                       bool changesDiscarded)
{
    if (!m_Doc)
        return;
    if (m_UndoRedo)
        m_UndoRedo->CommitPendingEdit();
    // An answer in one of these dialogs would act on the opened project. Cancel also ends the action that waits for the
    // answer or for the save, for example a quit.
    if (m_SaveChangesModal && m_SaveChangesModal->IsVisible())
        m_SaveChangesModal->ChooseCancel();
    // The first Cancel of Save As can take back only its question to replace a file.
    while (m_SaveAsModal && m_SaveAsModal->IsVisible())
        m_SaveAsModal->ChooseCancel();
    EndUnansweredRecoveryQuestion();
    if (m_NoticeModal)
        m_NoticeModal->Hide();
    if (m_RevertConfirmModal)
        m_RevertConfirmModal->Hide();
    // An open that waits for the next Update is one of the outgoing project.
    m_Pending.reset();
    m_IgnoreDirtyForNextPending = false;
    if (changesDiscarded)
        DiscardAllUnsavedDocuments();
    const std::optional<std::filesystem::path> closed = m_Doc->GetScenePath();
    if (!IsSceneDirty() || changesDiscarded)
        CleanupBackupsForCleanClose();
    else if (const SceneBackupWrite backup = m_Doc->SaveBackupCopy(); backup == SceneBackupWrite::Written)
        Logger::Log::Warning("SceneEditor: the scene '{}' changed after the question to save it. An autosave backup "
                             "holds the change: open the scene again to restore it.",
                             PathToUtf8(*closed));
    else if (backup == SceneBackupWrite::MissesTerrain || backup == SceneBackupWrite::MissesSculpt)
        Logger::Log::Error("SceneEditor: the terrain of the scene '{}' changed after the question to save it. Its "
                           "autosave copy was not written, so the change is lost. When the scene has other changes, an "
                           "autosave backup holds them: open the scene again to restore them.",
                           PathToUtf8(*closed));
    else
        Logger::Log::Error("SceneEditor: the open scene changed after the question to save it. No autosave backup "
                           "holds the change, so it is lost.");
    m_SharedSculptNotice.EndProject();
    ReplaceWithUntitledScene();
    // Nobody asked for this untitled scene, so MaybePromptSaveUntitledScene asks for no name.
    m_UntitledSavePromptShownForEpisode = true;
    m_ProjectSwitch = ProjectSwitch{openingProject, closed};
}

void SceneEditorController::ReopenSceneAfterFailedProjectSwitch()
{
    const std::optional<ProjectSwitch> ended = std::exchange(m_ProjectSwitch, std::nullopt);
    if (ended && ended->ClosedScene)
        RequestOpenScene(*ended->ClosedScene, /*additive*/ false);
}

void SceneEditorController::CleanupBackupsForQuit(bool unsavedChangesDiscarded)
{
    if (IsSceneDirty() && !unsavedChangesDiscarded)
    {
        // The line names backups only when the next open of the scene finds one to offer. A backup of the scene that
        // had this path before does not have the changes of this one.
        const bool named = m_Doc && m_Doc->HasScenePath();
        const SceneRecoveryScan scan = named ? ScanForSceneRecovery(*m_Doc->GetScenePath()) : SceneRecoveryScan{};
        if (scan.RecoveryPending() && (!scan.AnotherSceneAtPath.value_or(false) || m_Doc->WroteBackup(scan)))
        {
            Logger::Log::Info("SceneEditor: quit with unsaved changes that were not saved or discarded; kept the "
                              "autosave backups of '{}'",
                              PathToUtf8(*m_Doc->GetScenePath()));
            return;
        }
        Logger::Log::Warning("SceneEditor: quit with unsaved changes to {} that were not saved or discarded. No "
                             "autosave backup holds them, so they are lost.",
                             named ? "'" + PathToUtf8(*m_Doc->GetScenePath()) + "'" : std::string("the untitled scene"));
        return;
    }
    CleanupBackupsForCleanClose();
}

void SceneEditorController::PromptIfDirtyThen(PendingAction next)
{
    if (!m_Doc || !m_SaveChangesModal)
        return;

    m_AfterPrompt = next;
    m_AfterPrompt->followsSave = true;

    const std::string baseMessage = m_Doc->HasScenePath()
                                        ? "The current scene has unsaved changes. Save before changing scenes?"
                                        : "The current scene has unsaved changes and has not been saved yet. Save "
                                          "before changing scenes?";

    m_SaveChangesModal->SetOnSave([this]()
                                 {
                                     m_ActiveSavePrompt.reset();
                                     if (!m_Doc)
                                         return;
                                     // The document would refuse this write anyway; asking here is
                                     // what states the reason instead of the scene change simply
                                     // not happening.
                                     if (RefuseSaveDuringPlay(nullptr))
                                         return;
                                     if (m_Doc->HasScenePath())
                                     {
                                         if (FinishSceneSave(m_Doc->Save()))
                                         {
                                             std::optional<PendingAction> nextAction = std::move(m_AfterPrompt);
                                             m_AfterPrompt.reset();
                                             auto continuePending = [this, nextAction = std::move(nextAction)]()
                                             {
                                                 if (nextAction.has_value())
                                                     m_Pending = *nextAction;
                                             };
                                             if (!ShowSaveFailureWarnings(continuePending,
                                                                          NoticeKind::HeldSceneChange))
                                                 continuePending();
                                         }
                                         else
                                         {
                                             // A later Save As must not start this scene change.
                                             m_AfterPrompt.reset();
                                             ShowSaveFailure();
                                         }
                                         return;
                                     }
                                     DoSaveAsFlow();
                                 });
    m_SaveChangesModal->SetOnDontSave([this]()
                                     {
                                         m_ActiveSavePrompt.reset();
                                         if (m_AfterPrompt.has_value())
                                         {
                                             // Mark that we should execute the next pending action even though the
                                             // document is still dirty (user explicitly chose to discard changes).
                                             m_IgnoreDirtyForNextPending = true;
                                             m_Pending = *m_AfterPrompt;
                                             m_AfterPrompt.reset();
                                         }
                                     });
    m_SaveChangesModal->SetOnCancel([this]()
                                    {
                                        m_ActiveSavePrompt.reset();
                                        m_AfterPrompt.reset();
                                        m_IgnoreDirtyForNextPending = false;
                                    });

    ShowSaveBeforeActionPrompt("Save changes?",
                               next.ClosesScene() ? WithStrokesThatTheCloseLoses(baseMessage) : baseMessage);
}

void SceneEditorController::PromptSaveBefore(const std::string& action,
                                             std::function<void(bool changesDiscarded)> proceed,
                                             std::function<void()> canceled)
{
    if (proceed)
        AskToSaveBefore(action, /*notSaved*/ {}, std::move(proceed), std::move(canceled));
}

void SceneEditorController::AskToSaveBefore(const std::string& action, const std::vector<std::string>& notSaved,
                                            std::function<void(bool changesDiscarded)> proceed,
                                            std::function<void()> canceled)
{
    if (!m_Doc || !m_SaveChangesModal)
    {
        proceed(false);
        return;
    }
    const bool losesSceneWork = ClosingLosesWork();
    const std::vector<std::string> unsavedDocuments = NamesOfAllUnsavedDocuments();
    if (!losesSceneWork && unsavedDocuments.empty())
    {
        proceed(false);
        return;
    }

    const std::string baseMessage =
        m_Doc->HasScenePath()
            ? "Save changes to the scene before " + action + "?"
            : "The scene has unsaved changes and has not been saved yet. Save before " + action + "?";

    // The dialog asks this question from here on, so a scene change that it held does not go on.
    m_AfterPrompt.reset();

    auto proceedHeld = std::make_shared<std::function<void(bool)>>(std::move(proceed));
    auto finish = [proceedHeld](bool changesDiscarded) {
        if (!proceedHeld || !*proceedHeld)
            return;
        std::function<void(bool)> fn = std::move(*proceedHeld);
        *proceedHeld = nullptr;
        if (fn)
            fn(changesDiscarded);
    };

    // A document that is not saved asks again, with the reason in the question.
    auto saveDocumentsAndFinish = [this, action, finish, canceled]()
    {
        SaveAllUnsavedDocuments(m_SaveChangesModal->GetParent(),
                                [this, action, finish, canceled](const std::vector<std::string>& texts)
                                {
                                    if (texts.empty() && NamesOfAllUnsavedDocuments().empty())
                                        finish(false);
                                    else
                                        AskToSaveBefore(action, texts, finish, canceled);
                                });
    };
    m_SaveChangesModal->SetOnSave([this, losesSceneWork, saveDocumentsAndFinish, canceled]() {
        m_ActiveSavePrompt.reset();
        if (!m_Doc)
            return;
        if (!losesSceneWork)
        {
            saveDocumentsAndFinish();
            return;
        }
        // Refused during play, and the action does NOT proceed: finish stays unrun, because
        // discarding unsaved authored work is not a reasonable reading of "Save". The user is
        // told what to do; Don't Save remains the deliberate way out.
        if (RefuseSaveDuringPlay(nullptr))
            return;
        if (m_Doc->HasScenePath())
        {
            if (FinishSceneSave(m_Doc->Save()))
            {
                if (!ShowSaveFailureWarnings(saveDocumentsAndFinish))
                    saveDocumentsAndFinish();
            }
            else
                ShowSaveFailure();
            return;
        }
        m_DeferredProceedAfterSave = saveDocumentsAndFinish;
        m_DeferredCancelAfterSave = canceled;
        DoSaveAsFlow();
    });
    m_SaveChangesModal->SetOnDontSave([this, finish]() {
        m_ActiveSavePrompt.reset();
        finish(true);
    });
    m_SaveChangesModal->SetOnCancel([this, proceedHeld, canceled]() {
        m_ActiveSavePrompt.reset();
        m_DeferredProceedAfterSave = {};
        m_DeferredCancelAfterSave = {};
        if (proceedHeld)
            *proceedHeld = nullptr;
        if (canceled)
            canceled();
    });

    const std::string reasons = notSaved.empty() ? std::string() : FirstTexts(notSaved) + "\n";
    std::string title = losesSceneWork ? "Save scene?" : "Save changes?";
    if (!notSaved.empty())
        title = "Some of your work is not saved";
    if (losesSceneWork)
    {
        ShowSaveBeforeActionPrompt(
            title, reasons + WithUnsavedDocuments(WithStrokesThatTheCloseLoses(baseMessage), unsavedDocuments));
        return;
    }
    m_ActiveSavePrompt.reset();
    m_SaveChangesModal->Show(title, std::format("{}Save changes to {} before {}?", reasons,
                                                ListDocuments(unsavedDocuments), action));
}

bool SceneEditorController::RequestProjectOpen(const std::filesystem::path& projectPath,
                                               std::function<void(bool changesDiscarded)> open,
                                               std::function<void()> pickAnother)
{
    const std::string project = "\"" + PathToUtf8(projectPath.filename()) + "\"";
    if (RefuseOpenDuringPlay(project, "open the project", nullptr))
        return false;
    if (const std::string refusal = DescribeUnopenableProject(projectPath); !refusal.empty())
    {
        Logger::Log::Error("Editor: the project '{}' did not open. {}", PathToUtf8(projectPath), refusal);
        ShowNoticeDialog(kProjectNotOpenedTitle, refusal, std::move(pickAnother));
        return false;
    }
    PromptSaveBefore(
        "opening another project",
        [this, project, open = std::move(open)](bool changesDiscarded)
        {
            // Play can start while the prompt waits.
            if (!RefuseOpenDuringPlay(project, "open the project", nullptr))
                open(changesDiscarded);
        },
        [projectPath]()
        { Logger::Log::Info("Editor: kept the current project; '{}' was not opened", PathToUtf8(projectPath)); });
    return true;
}

void SceneEditorController::SetPlayModeProbe(std::function<bool()> isNotEditing)
{
    m_PlayModeProbe = std::move(isNotEditing);
    if (m_Doc)
        m_Doc->SetPlayModeProbe(m_PlayModeProbe);
}

bool SceneEditorController::RefuseSaveDuringPlay(std::string* outError) const
{
    if (!m_Doc || !m_Doc->IsSaveBlockedByPlayMode())
        return false;
    Logger::Log::Error("SceneEditor: {}", kSaveBlockedDuringPlayMessage);
    if (outError)
        *outError = kSaveBlockedDuringPlayMessage;
    return true;
}

void SceneEditorController::DoSave()
{
    if (!m_Doc)
        return;
    // Play mode is refused BEFORE the degraded prompt can open: during play the write that
    // prompt exists to confirm is refused whichever button the user picks, so opening it would
    // ask a question with no answer. Play-only here — a degraded document in Edit mode must
    // still get its prompt rather than a flat refusal.
    if (RefuseSaveDuringPlay(nullptr))
        return;
    // A save that no answer can make is refused without a question.
    const bool canSaveInPlace =
        m_Doc->HasScenePath()
        && m_Doc->DescribeSaveRefusal(*m_Doc->GetScenePath(), DegradedSavePolicy::SaveAnyway).empty();
    if (canSaveInPlace && m_SaveChangesModal)
    {
        if (const SceneSaveReplacements replaced = m_Doc->FindWhatSaveReplaces(*m_Doc->GetScenePath());
            !replaced.IsEmpty())
        {
            m_AfterPrompt.reset(); // Ctrl+S behind "Save changes?": this question takes its dialog
            PromptReplaceThenSave(replaced, /*saveAsPath*/ std::nullopt);
            return;
        }
    }
    // A document that could not be fully read must not overwrite lines that it lost on a reflex Ctrl+S.
    // Ask first, naming what would be lost; every other path is unchanged.
    if (canSaveInPlace && m_Doc->CountLinesThatASaveLoses() > 0 && m_SaveChangesModal)
    {
        m_AfterPrompt.reset(); // as above
        PromptDegradedThenSave();
        return;
    }
    DoSaveConfirmed(DegradedSavePolicy::Refuse);
}

void SceneEditorController::DoSaveConfirmed(DegradedSavePolicy degradedPolicy)
{
    if (!m_Doc)
        return;
    if (m_Doc->HasScenePath())
    {
        if (!FinishSceneSave(m_Doc->Save(degradedPolicy)))
        {
            ShowSaveFailure();
            return;
        }
        ShowSaveWarnings();
        return;
    }
    DoSaveAsFlow();
}

void SceneEditorController::DoSaveAsFlow()
{
    if (!m_SaveAsModal)
        return;
    // Refuse before the dialog opens: a name typed into a modal that is going to
    // be refused on commit is wasted work.
    if (RefuseSaveDuringPlay(nullptr))
        return;
    const auto& dir = EngineCore::GetInstance().GetResolvedAssetRoot();
    m_SaveAsModal->Show(dir);
}

void SceneEditorController::MaybePromptSaveUntitledScene()
{
    if (!m_EagerScenePersistence || !m_Doc || !m_SaveAsModal)
        return;
    if (m_Doc->HasScenePath())
    {
        // Saved: re-arm for the next untitled episode (a later New Scene or open).
        m_UntitledSavePromptShownForEpisode = false;
        return;
    }
    // One prompt per untitled episode; never stack on another flow or mid-build.
    if (m_UntitledSavePromptShownForEpisode || m_PendingNewSceneNaming ||
        m_UntitledSavePromptActive || IsAnyModalOpen())
        return;
    if (m_Pending.has_value() || m_Doc->IsSceneBuildInProgress())
        return;
    // Never prompt while boot owns the scene: the picker's modal owns the screen
    // until a project is chosen, and a queued startup scene replaces the interim
    // empty scene the moment the world path settles.
    if (m_BootFlowActiveProbe && m_BootFlowActiveProbe())
        return;
    // m_PlayModeProbe() is true while play mode runs (not editing).
    if (m_PlayModeProbe && m_PlayModeProbe())
        return;

    m_UntitledSavePromptShownForEpisode = true;
    m_UntitledSavePromptActive = true;
    m_SaveAsModal->Show(EngineCore::GetInstance().GetResolvedAssetRoot());
}

void SceneEditorController::OpenProjectStartupScene(const std::filesystem::path& projectRoot,
                                                    bool outgoingChangesDiscarded)
{
    m_ProjectSwitch.reset();
    ProjectStartupSceneCandidates candidates;
    candidates.GlobalBuildScenes = LoadGlobalBuildScenes();
    SettingsStore settings = OpenProjectSettings(projectRoot);
    std::string err;
    (void)settings.Load(&err);
    candidates.StartupScene = ReadProjectStartupScene(settings);
    candidates.RecentScenes = GetRecentScenePaths();

    const std::optional<std::filesystem::path> scene = ResolveProjectStartupScene(projectRoot, candidates);
    // Both requests below replace m_Pending with their own action, except a new scene under eager
    // persistence, which asks for a name first and queues nothing: the answer is stamped only on an
    // action this call queued, never on an unrelated one already pending.
    bool queuesAction = !m_EagerScenePersistence;
    if (scene)
    {
        Logger::Log::Info("Editor: opening the project's startup scene '{}'", PathToNativeUtf8(*scene));
        queuesAction = RequestOpenScene(*scene, /*additive*/ false);
        if (queuesAction && m_Pending)
            m_Pending->opensProjectStartupScene = true;
    }
    else
    {
        Logger::Log::Info("Editor: '{}' names no startup scene; opening a default scene", PathToUtf8(projectRoot));
        RequestNewScene();
    }
    if (queuesAction && m_Pending)
        m_Pending->outgoingChangesDiscarded = outgoingChangesDiscarded;
}

void SceneEditorController::RequestNewScene()
{
    if (RefuseOpenDuringPlay("A new scene", "make the new scene", nullptr) ||
        RefuseOpenDuringProjectSwitch("A new scene", nullptr))
        return;
    if (m_EagerScenePersistence)
    {
        // Name the new scene up front so it has a file the moment it exists (auto-save
        // needs one). Cancel keeps the current scene — nothing changes until a name is
        // committed. Handled in the Save As modal's OnSave/OnCancel (new-scene branch).
        if (m_SaveAsModal)
        {
            m_PendingNewSceneNaming = true;
            m_SaveAsModal->Show(EngineCore::GetInstance().GetResolvedAssetRoot());
            return;
        }
    }
    PendingAction a{};
    a.kind = PendingAction::Kind::NewScene;
    m_Pending = a;
}

void SceneEditorController::RequestLoadScene()
{
    const auto path = Platform::SelectFile(EngineCore::GetInstance().GetResolvedAssetRoot(),
                                         "Scene files", "*.scene");
    if (!path.empty())
        RequestOpenScene(path, false);
}

void SceneEditorController::RequestSaveScene()
{
    DoSave();
}

std::string SceneEditorController::SaveAllWithoutAScreen(const std::vector<std::string>& droppedPlayEdits)
{
    std::vector<std::string> texts;
    for (const std::string& edit : droppedPlayEdits)
        Logger::Log::Error("SceneEditor: '{}', made while Play ran, is not in the scene", edit);
    if (!droppedPlayEdits.empty())
        texts.push_back(std::format("Not in the scene: {} edit(s) made while Play ran ({}).", droppedPlayEdits.size(),
                                    ListDocuments(droppedPlayEdits)));
    if (std::string scene = SaveSceneWithoutAScreen(); !scene.empty())
        texts.push_back(std::move(scene));
    if (HoldsStrokesWithoutTerrain())
        texts.push_back("Brush strokes on terrain that is no longer in the scene are in no file, and a save does not "
                        "keep them.");
    for (const std::string& text : texts)
        Logger::Log::Error("SceneEditor: {}", text);
    SaveAllUnsavedDocuments(/*questionRoot*/ nullptr, [&texts](std::vector<std::string> documents)
                            { std::ranges::move(documents, std::back_inserter(texts)); });
    std::string shown = FirstTexts(texts);
    if (ClosingProjectLosesWork())
        shown += std::format("{}The editor still has unsaved work. When it closes, that work is lost, unless an "
                             "autosave backup has it.",
                             shown.empty() ? "" : "\n");
    return shown;
}

std::string SceneEditorController::SaveSceneWithoutAScreen()
{
    if (!m_Doc || !IsSceneDirty())
        return {};
    const std::optional<std::filesystem::path> own = m_Doc->GetScenePath();
    const SceneSaveReplacements replaced = own ? m_Doc->FindWhatSaveReplaces(*own) : SceneSaveReplacements{};
    const bool isSavedGame = own && Scene::IsSavedGame(*own);
    std::filesystem::path base = own.value_or("Untitled.scene");
    // A game keeps its files outside of the project, where a scene is not an asset.
    if (!own || isSavedGame)
        base = EngineCore::GetInstance().GetAssetManager().GetAssetRoot() / base.filename();
    std::string why;
    if (!own)
        why = "it had no file";
    else if (isSavedGame)
        why = std::format("'{}' is a saved game, and only the game writes it", PathToUtf8(own->filename()));
    else if (replaced.NeedsNewFile())
        why = std::format("a save of '{}' must ask first, and nobody can answer: {}", PathToUtf8(own->filename()),
                          replaced.Describe());
    else if (m_Doc->WouldRefuseDegradedOverwrite(*own, DegradedSavePolicy::Refuse))
        why = "lines of its file did not apply, and a save would take them out of the file";

    std::vector<std::string> texts;
    bool saved = false;
    if (why.empty())
        saved = m_Doc->Save(DegradedSavePolicy::LeaveChangedTerrain);
    else
    {
        const std::filesystem::path file = FreeRecoveredPath(base);
        saved = m_Doc->SaveAs(file, DegradedSavePolicy::LeaveChangedTerrain);
        if (m_Doc->GetScenePath() == file)
            texts.push_back(std::format("The scene is in the new file '{}', because {}.", PathToUtf8(file), why));
    }
    if (!FinishSceneSave(saved))
        texts.push_back(m_Doc->GetLastSaveFailure().value_or("The scene was not saved."));
    return Join(texts, " ");
}

void SceneEditorController::RequestSaveSceneAs()
{
    DoSaveAsFlow();
}

void SceneEditorController::RequestRevertScene()
{
    if (!m_Doc || !m_RevertConfirmModal)
        return;
    // Reloading replaces the world play mode is simulating in place. Stop first.
    if (m_Doc->IsSaveBlockedByPlayMode())
    {
        Logger::Log::Error("SceneEditor: cannot revert the scene until play mode returns to Edit");
        return;
    }

    const auto path = m_Doc->GetScenePath();
    const bool untitled = !path || path->empty();
    // A clean untitled document is already a blank scene — nothing to discard.
    if (untitled && !ClosingLosesWork())
        return;

    std::string message = untitled
        ? "This scene has not been saved. Discard all changes?"
        : (ClosingLosesWork()
               ? "Discard unsaved changes and reload \"" + PathToUtf8(path->filename()) + "\" from disk?"
               : "Reload \"" + PathToUtf8(path->filename()) + "\" from disk?");
    if (m_UndoRedo && m_UndoRedo->HoldsWorkOutside(m_Doc.get()))
        message += "\nThe undo history goes too: it holds steps of other panels or steps that you undid.";
    m_RevertConfirmModal->Show("Revert Scene?", message, "Revert");
}

void SceneEditorController::PromptDegradedThenSave()
{
    if (!m_Doc || !m_SaveChangesModal)
        return;
    // Outstanding, not load-time: the prompt's whole content is a claim about what this save is
    // about to do, and an override the user already discarded is no longer part of that.
    const std::optional<SceneLoadDegraded> degraded = m_Doc->GetOutstandingLoadDegraded();
    if (!degraded.has_value())
        return;

    const std::string msg = std::format(
        "This scene has {} line(s) that did not apply: a value that could not be read, a reference that did not resolve, "
        "a parent that is not there, a field the component does not have, a line that is not an assignment, or a "
        "prefab or subscene whose file did not load. {} The Log panel lists each line and how to fix it.",
        degraded->SkippedCount(), degraded->Census.DescribeSave());

    m_ActiveSavePrompt.reset();
    // This answer does not cover a file of another program that came while the question was open: that save is refused,
    // and a window says why.
    m_SaveChangesModal->SetOnSave(
        [this]()
        {
            const std::optional<std::filesystem::path> path = m_Doc->GetScenePath();
            const bool replaces = path && !m_Doc->FindWhatSaveReplaces(*path).IsEmpty();
            DoSaveConfirmed(replaces ? DegradedSavePolicy::Refuse : DegradedSavePolicy::SaveAnyway);
        });
    m_SaveChangesModal->SetOnDontSave([this]() { DoSaveAsFlow(); });
    m_SaveChangesModal->SetOnCancel([]() {});

    SaveSceneChangesModalLabels labels{};
    labels.Save = "Save Anyway";
    labels.DontSave = "Save As...";
    labels.SaveLosesData = true;
    m_SaveChangesModal->Show("Save an incompletely loaded scene?", msg, labels);
}

void SceneEditorController::DoSaveAs(const std::filesystem::path& path)
{
    // A save that no answer can make is refused without a question.
    if (const SceneSaveReplacements replaced = m_Doc->FindWhatSaveReplaces(path);
        !replaced.IsEmpty() && m_SaveChangesModal
        && m_Doc->DescribeSaveRefusal(path, DegradedSavePolicy::SaveAnyway).empty())
    {
        PromptReplaceThenSave(replaced, path);
        return;
    }
    DoSaveAsConfirmed(path, DegradedSavePolicy::Refuse);
}

void SceneEditorController::DoSaveAsConfirmed(const std::filesystem::path& path, DegradedSavePolicy degradedPolicy)
{
    if (!FinishSceneSave(m_Doc->SaveAs(path, degradedPolicy)))
    {
        // A later Save As must not start the action that waited for this one.
        CancelSaveAs();
        ShowSaveFailure();
        return;
    }
    // Inside a save-before-action flow, Save As shows no passive notice (the dialog offered the choice); a failed write
    // opens the failure window before the action goes on.
    if (!m_AfterPrompt && !m_DeferredProceedAfterSave)
    {
        ShowSaveWarnings();
        return;
    }
    const NoticeKind noticeKind = m_AfterPrompt ? NoticeKind::HeldSceneChange : NoticeKind::Message;
    auto continueAfterSaveAs = [this, nextAction = std::exchange(m_AfterPrompt, std::nullopt),
                                proceed = std::exchange(m_DeferredProceedAfterSave, {})]()
    { RunActionHeldBySaveAs(nextAction, proceed); };
    m_DeferredCancelAfterSave = {};
    if (!ShowSaveFailureWarnings(continueAfterSaveAs, noticeKind))
        continueAfterSaveAs();
}

void SceneEditorController::CancelSaveAs()
{
    m_AfterPrompt.reset();
    m_DeferredProceedAfterSave = {};
    if (auto canceled = std::exchange(m_DeferredCancelAfterSave, {}))
        canceled();
    if (m_EagerScenePersistence)
    {
        // New-scene cancel keeps the current scene; untitled-prompt cancel just
        // declines to save now. Both stop re-prompting until the next episode.
        m_PendingNewSceneNaming = false;
        m_UntitledSavePromptActive = false;
    }
}

void SceneEditorController::PromptReplaceThenSave(const SceneSaveReplacements& replaced,
                                                  const std::optional<std::filesystem::path>& saveAsPath)
{
    std::vector<std::string> parts;
    const bool isMissingOnly = replaced.IsMissingFileOnly();
    const std::string writeLabel = isMissingOnly ? "Write Again" : "Replace";
    if (replaced.OtherScene)
        parts.push_back(DescribeSceneAtPath(*replaced.OtherScene, *m_Doc->GetScenePath())
                        + ". Replace writes the open scene over it, and the scene that was renamed is lost. Save As... "
                          "keeps both scenes.");
    else if (replaced.SceneFile == kMissingAssetFile)
        parts.push_back(std::format("{}. {} saves the open scene under the old name. When the file only moved, the "
                                    "project then has two scenes. Save As... saves it under a new name.",
                                    DescribeChangedSceneFile(
                                        DescribeLoadFailureLocation(*m_Doc->GetScenePath(), /*line*/ 0),
                                        *replaced.SceneFile),
                                    writeLabel));
    else if (replaced.SceneFile)
        parts.push_back(std::format("{}. Replace writes the open scene over the file, and the objects of the other "
                                    "version are lost. Save As... keeps both versions.",
                                    DescribeChangedSceneFile(
                                        DescribeLoadFailureLocation(*m_Doc->GetScenePath(), /*line*/ 0),
                                        *replaced.SceneFile)));
    if (!replaced.Terrain.empty())
        parts.push_back(DescribeReplacedTerrain(replaced.Terrain, /*saysSaveAsKeepsBoth*/ !parts.empty()));
    if (!replaced.OtherScene && replaced.SceneFile != kMissingAssetFile && m_Doc->HasScenePath())
        parts.push_back("To take the changed files in place of your changes, choose Cancel, then File > Revert Scene.");
    std::string message = Join(parts, " ");
    if (!saveAsPath || m_Doc->WouldRefuseDegradedOverwrite(*saveAsPath, DegradedSavePolicy::Refuse))
        message += DescribeUnappliedLines(m_Doc->GetOutstandingLoadDegraded());

    m_ActiveSavePrompt.reset();
    // Enter chooses the Save button, so that button is the answer that replaces no file.
    m_SaveChangesModal->SetOnSave([this]() { DoSaveAsFlow(); });
    m_SaveChangesModal->SetOnDontSave([this, replaced, saveAsPath]() { ReplaceAndSave(replaced, saveAsPath); });
    m_SaveChangesModal->SetOnCancel([this]() { CancelSaveAs(); });

    SaveSceneChangesModalLabels labels{};
    labels.Save = "Save As...";
    labels.DontSave = writeLabel;
    m_SaveChangesModal->Show(replaced.OtherScene  ? "Replace another scene?"
                             : isMissingOnly      ? "Write the missing scene file again?"
                             : replaced.SceneFile ? "Replace changed scene?"
                                                  : "Replace changed terrain?",
                             message, labels);
}

void SceneEditorController::ReplaceAndSave(const SceneSaveReplacements& asked,
                                           const std::optional<std::filesystem::path>& saveAsPath)
{
    if (!m_Doc)
        return;
    const std::optional<std::filesystem::path> target = saveAsPath ? saveAsPath : m_Doc->GetScenePath();
    if (!target)
        return;
    const bool answersForEachFile = m_Doc->FindWhatSaveReplaces(*target) == asked;
    if (saveAsPath && answersForEachFile)
        DoSaveAsConfirmed(*saveAsPath, DegradedSavePolicy::SaveAnyway);
    else if (saveAsPath)
        DoSaveAs(*saveAsPath);
    else if (answersForEachFile)
        DoSaveConfirmed(DegradedSavePolicy::SaveAnyway);
    else
        DoSave();
}

bool SceneEditorController::RefuseToReplace(const std::filesystem::path& target, DegradedSavePolicy policy,
                                            std::string* outError) const
{
    if (policy != DegradedSavePolicy::Refuse)
        return false;
    const SceneSaveReplacements replaced = m_Doc->FindWhatSaveReplaces(target);
    if (replaced.IsEmpty())
        return false;
    if (outError)
        *outError = std::format("'{}' was not saved, because {}.{} Pass force=true to {}{}", PathToUtf8(target),
                                replaced.Describe(), DescribeUnappliedLines(m_Doc->GetOutstandingLoadDegraded()),
                                replaced.IsMissingFileOnly() ? "write it again" : "replace it",
                                replaced.StaysAtSaveAs() ? ", or save to a new path" : "");
    return true;
}

bool SceneEditorController::SaveActiveScene(std::string* outError, DegradedSavePolicy degradedPolicy)
{
    if (!m_Doc)
    {
        if (outError)
            *outError = "scene editor not attached";
        return false;
    }
    if (RefuseSaveDuringPlay(outError))
        return false;
    if (!m_Doc->HasScenePath())
    {
        if (outError)
            *outError = "scene is untitled (provide a path to save-as)";
        return false;
    }
    // A save that force=true cannot settle either.
    if (std::string refusal = m_Doc->DescribeSaveRefusal(*m_Doc->GetScenePath(), DegradedSavePolicy::SaveAnyway);
        !refusal.empty())
    {
        if (outError)
            *outError = std::move(refusal);
        return false;
    }
    if (RefuseToReplace(*m_Doc->GetScenePath(), degradedPolicy, outError))
        return false;
    // The guard's refusal is not a failure to report as one: say what is wrong and how to proceed,
    // because this string is what the debug server hands back to whoever asked for the save.
    if (const std::optional<SceneLoadDegraded> degraded = m_Doc->GetOutstandingLoadDegraded();
        degraded.has_value() && degraded->DroppedCount() > 0 && degradedPolicy == DegradedSavePolicy::Refuse)
    {
        if (outError)
            *outError = "scene loaded with " + std::to_string(degraded->SkippedCount()) +
                        " line(s) that did not apply (a save would not keep " +
                        std::to_string(degraded->DroppedCount()) +
                        "); pass force=true to save anyway, or save to a new path";
        return false;
    }
    if (!FinishSceneSave(m_Doc->Save(degradedPolicy)))
    {
        if (outError)
            *outError = m_Doc->GetLastSaveFailure().value_or("scene save failed");
        return false;
    }
    return true;
}

bool SceneEditorController::SaveActiveSceneAs(const std::filesystem::path& scenePath,
                                              std::string* outError,
                                              DegradedSavePolicy degradedPolicy)
{
    if (!m_Doc)
    {
        if (outError)
            *outError = "scene editor not attached";
        return false;
    }
    if (RefuseSaveDuringPlay(outError))
        return false;
    if (scenePath.empty())
    {
        if (outError)
            *outError = "empty scene path";
        return false;
    }
    // A save that force=true cannot settle either is refused by SaveAs, with its reason.
    const bool canForce = m_Doc->DescribeSaveRefusal(scenePath, DegradedSavePolicy::SaveAnyway).empty();
    if (canForce && RefuseToReplace(scenePath, degradedPolicy, outError))
        return false;
    const bool refusedAsDegraded = canForce && m_Doc->WouldRefuseDegradedOverwrite(scenePath, degradedPolicy);
    if (!FinishSceneSave(m_Doc->SaveAs(scenePath, degradedPolicy)))
    {
        if (outError)
        {
            *outError = m_Doc->GetLastSaveFailure().value_or("scene save-as failed");
            // The one refusal that a tool can answer.
            if (refusedAsDegraded)
                *outError += " Pass force=true to save over it.";
        }
        return false;
    }
    return true;
}

bool SceneEditorController::FinishSceneSave(bool saved)
{
    // The changes after a save need an autosave notice of their own. A save that fails can have written the scene file.
    m_ReportedAutoSaveFailure = {};
    // The file can be the startup scene, whose kept backup is then of another scene.
    RefreshKeptStartupBackup();
    const std::optional<std::filesystem::path> path = m_Doc->GetScenePath();
    if (!saved || !path)
        return saved;
    AddRecentScenePath(*path);
    if (m_OnAfterSave)
        m_OnAfterSave(*path);
    return true;
}

void SceneEditorController::AddRecentScenePath(const std::filesystem::path& path) const
{
    const std::filesystem::path normalized = NormalizeRecentScenePath(path);
    if (normalized.empty() || !IsSceneFilePath(normalized))
        return;

    std::vector<std::filesystem::path> scenes = GetRecentScenePaths();
    const std::string key = NormalizeRecentSceneKey(normalized);
    scenes.erase(
        std::remove_if(scenes.begin(), scenes.end(),
                       [&key](const std::filesystem::path& existing)
                       {
                           return NormalizeRecentSceneKey(existing) == key;
                       }),
        scenes.end());
    scenes.insert(scenes.begin(), normalized);
    if (scenes.size() > kMaxRecentScenes)
        scenes.resize(kMaxRecentScenes);

    SettingsStore prefs = OpenEditorPreferences();
    std::string err;
    (void)prefs.Load(&err);

    nlohmann::json recentArray = nlohmann::json::array();
    for (const auto& scenePath : scenes)
        recentArray.push_back(PathToUtf8(scenePath));
    prefs.SetJson(kRecentScenesPrefsKey, recentArray);
    (void)prefs.Save(&err);
}

void SceneEditorController::LoadAutoSavePreferences()
{
    const SceneAutoSavePreferences preferences = ReadSceneAutoSavePreferences();
    m_AutoSaveEnabledCached = preferences.Enabled;
    m_AutoSaveIntervalCachedSec = preferences.IntervalSeconds;
}

void SceneEditorController::SetAutoSaveEnabled(bool enabled)
{
    m_AutoSaveEnabledCached = enabled;
}

void SceneEditorController::SetAutoSaveIntervalSeconds(double seconds)
{
    m_AutoSaveIntervalCachedSec = ClampSceneAutoSaveIntervalSeconds(seconds);
}

void SceneEditorController::TickAutoSave(float deltaSeconds, bool inhibitWhileNotEditing)
{
    m_SecondsSinceBackupWrite += deltaSeconds;
    if (!m_Doc || inhibitWhileNotEditing)
    {
        m_AutoSaveAccumSeconds = 0.0f;
        return;
    }

    // Don't back up a half-resolved world: a deferred scene build can outlast the
    // autosave interval, and a backup taken mid-pump would persist a scene whose
    // entities aren't fully resolved yet. Hold the timer until the build finishes.
    if (m_Doc->IsSceneBuildInProgress())
    {
        m_AutoSaveAccumSeconds = 0.0f;
        return;
    }

    if (!m_Doc->HasScenePath())
    {
        m_AutoSaveAccumSeconds = 0.0f;
        return;
    }

    m_AutoSaveAccumSeconds += deltaSeconds;
    if (m_AutoSaveAccumSeconds < m_AutoSaveIntervalCachedSec)
        return;

    m_AutoSaveAccumSeconds = 0.0f;

    if (!m_AutoSaveEnabledCached)
    {
        m_Doc->MarkBackupOlderAfterChanges();
        return;
    }

    // The tick writes when the next one would come after the limit.
    const bool mustWrite =
        m_SecondsSinceBackupWrite + m_AutoSaveIntervalCachedSec > kLongestTimeWithoutABackupWriteSeconds;
    const SceneBackupWrite result =
        m_Doc->SaveBackupCopy(mustWrite ? SceneBackupRequest::Write : SceneBackupRequest::WriteIfChanged);
    if (result == SceneBackupWrite::Written || result == SceneBackupWrite::MissesTerrain ||
        result == SceneBackupWrite::MissesSculpt)
        m_SecondsSinceBackupWrite = 0.0f;
    const auto scenePath = m_Doc->GetScenePath();
    if ((result == SceneBackupWrite::RefusedNameTaken || result == SceneBackupWrite::RefusedLosesLines) && scenePath)
    {
        ReportAutoSaveProblem(m_ReportedAutoSaveRefusal, *scenePath, "Autosave is off for this scene",
                              result == SceneBackupWrite::RefusedNameTaken ? SceneBackupNameTakenText(*scenePath)
                                                                           : SceneBackupLosesLinesText(*scenePath));
        return;
    }
    // The document has looked at the terrain when it returns one of these three results. An up-to-date backup can still
    // miss a planet whose notice waited for a dialog.
    if ((result == SceneBackupWrite::MissesSculpt || result == SceneBackupWrite::MissesTerrain ||
         result == SceneBackupWrite::UpToDate) &&
        CanShowAutoSaveNotice())
    {
        if (const std::optional<std::string> notice = m_Doc->TakeSculptBackupNotice())
        {
            Logger::Log::Warning("SceneEditor: {}", *notice);
            ShowNoticeDialog("Autosave left out terrain strokes", *notice);
        }
    }
    // An up-to-date backup that still misses terrain gives its notice again: a dialog can have hidden the one before.
    const std::optional<std::string>& failure = m_Doc->GetLastSaveFailure();
    const bool missesTerrain =
        result == SceneBackupWrite::MissesTerrain || (result == SceneBackupWrite::UpToDate && failure.has_value());
    if ((result == SceneBackupWrite::Failed || missesTerrain) && scenePath)
    {
        // The document has no text when the backup folder cannot be written.
        ReportAutoSaveProblem(m_ReportedAutoSaveFailure, *scenePath,
                              result == SceneBackupWrite::Failed ? "Autosave could not back up this scene"
                                                                 : "Autosave could not back up the terrain",
                              failure ? *failure : SceneBackupWriteFailedText(*scenePath, {}));
        return;
    }
    if (result == SceneBackupWrite::Written || result == SceneBackupWrite::MissesSculpt)
    {
        m_ReportedAutoSaveRefusal = {};
        m_ReportedAutoSaveFailure = {};
        Logger::Log::Debug("SceneEditor: autosaved backup scene");
    }
}

bool SceneEditorController::CanShowAutoSaveNotice() const
{
    return !IsAnyModalOpen() && !(m_UndoRedo && m_UndoRedo->HasHeldGesture());
}

void SceneEditorController::ReportAutoSaveProblem(ReportedAutoSaveProblem& reported,
                                                  const std::filesystem::path& scenePath, const std::string& title,
                                                  const std::string& text)
{
    if ((reported.ScenePath == scenePath && reported.Text == text) || !CanShowAutoSaveNotice())
        return;
    reported = {scenePath, text};
    Logger::Log::Warning("SceneEditor: {}", text);
    ShowNoticeDialog(title, text);
}

} // namespace GameEngine::Editor
