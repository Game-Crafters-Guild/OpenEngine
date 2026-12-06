#include "Scene/SceneEditorController.h"

#include "EditorInputActions.h"
#include "Editor/Registries/EditorMenuRegistry.h"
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
#include "UndoRedo/UndoRedoService.h"

#include "Assets/AssetManager.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Input/InputSystem.h"
#include "Logger/Logger.h"
#include "Platform/Shell.h"
#include "TerrainECS/TerrainService.h"
#include "Types/PathUtils.h"
#include "Types/StringHash.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <system_error>

namespace GameEngine::Editor
{
namespace
{
constexpr size_t kMaxRecentScenes = 10;
constexpr const char* kRecentScenesPrefsKey = "recentScenes";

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

// Why a Save As failed. Only the name and degradation refusals offer a remedy: a disk error on a
// healthy document gets none, so it does not point the caller at a guard that did not stop it.
std::string DescribeSaveAsFailure(const std::filesystem::path& scenePath, bool refusedAsDegraded)
{
    if (!IsSceneFilePath(scenePath))
        return SceneFileNameRefusal(scenePath);
    if (refusedAsDegraded)
        return "scene save-as refused: this document did not fully load, and this is the file it was read "
               "from — save to a different path, or pass force=true to overwrite it anyway";
    return "scene save-as failed";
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
            [this](const std::string& title, const std::string& text) { ShowNoticeDialog(title, text); });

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
            RequestOpenScene(*path, /*additive*/ false, OpenRestorePolicy::Discard);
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
                                             CleanupBackupsForCleanClose();
                                             m_Doc->NewSceneUntitled(EngineCore::GetInstance().GetRenderServices());
                                             if (m_UndoRedo)
                                                 m_UndoRedo->Clear();
                                             if (m_Doc->SaveAs(path))
                                             {
                                                 AddRecentScenePath(path);
                                                 if (m_OnAfterSave)
                                                     m_OnAfterSave(path);
                                                 ShowSaveWarnings();
                                             }
                                             else
                                                 ShowSaveFailure();
                                             m_UntitledSavePromptShownForEpisode = false;
                                             return;
                                         }
                                     }
                                     if (!m_Doc->SaveAs(path))
                                     {
                                         ShowSaveFailure();
                                         return;
                                     }
                                     AddRecentScenePath(path);
                                     if (m_OnAfterSave)
                                         m_OnAfterSave(path);
                                     // Inside a save-before-action flow, Save As shows no passive notice (the dialog
                                     // offered the choice); a failed write opens the failure window before the action goes on.
                                     const bool closesSceneAfterSave =
                                         m_AfterPrompt.has_value() || static_cast<bool>(m_DeferredProceedAfterSave);
                                     if (!closesSceneAfterSave)
                                     {
                                         ShowSaveWarnings();
                                         return;
                                     }
                                     std::optional<PendingAction> nextAction = std::move(m_AfterPrompt);
                                     m_AfterPrompt.reset();
                                     m_DeferredCancelAfterSave = {};
                                     auto proceed = std::move(m_DeferredProceedAfterSave);
                                     m_DeferredProceedAfterSave = {};
                                     auto continueAfterSaveAs =
                                         [this, nextAction = std::move(nextAction), proceed = std::move(proceed)]()
                                     { RunActionHeldBySaveAs(nextAction, proceed); };
                                     if (!ShowSaveFailureWarnings(continueAfterSaveAs))
                                         continueAfterSaveAs();
                                 });
        m_SaveAsModal->SetOnCancel([this]() {
            m_AfterPrompt.reset();
            m_DeferredProceedAfterSave = {};
            if (auto canceled = std::move(m_DeferredCancelAfterSave))
            {
                m_DeferredCancelAfterSave = {};
                canceled();
            }
            if (m_EagerScenePersistence)
            {
                // New-scene cancel keeps the current scene; untitled-prompt cancel just
                // declines to save now. Both stop re-prompting until the next episode.
                m_PendingNewSceneNaming = false;
                m_UntitledSavePromptActive = false;
            }
        });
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
            a.restorePolicy != OpenRestorePolicy::Prompt;
        const bool shouldPromptDirty = IsSceneDirty() && m_SaveChangesModal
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

void SceneEditorController::RequestOpenScene(const std::filesystem::path& path, bool additive,
                                             OpenRestorePolicy restorePolicy)
{
    if (path.empty())
        return;
    // Before anything runs for the open: the outgoing scene's clean close would discard its backups,
    // and the scan would take the staging of the scene that shares the stem.
    if (!IsSceneFilePath(path))
    {
        const std::string refusal = SceneFileNameRefusal(path);
        Logger::Log::Error("SceneEditor: {}", refusal);
        ShowNoticeDialog("Scene could not be opened", refusal);
        return;
    }
    // Relative paths (IPC/scripted opens) resolve through the same implicit
    // source priority every other project-file reference uses — project mount
    // first, then registered sources such as 'editor' — never the process CWD.
    // Absolute paths pass through unchanged. Resolving at this single funnel
    // keeps the downstream open machinery (dirty prompt, crash-recovery scan,
    // document path, recent-scenes list) on one canonical absolute path for
    // UI and IPC alike.
    const std::filesystem::path resolved =
        EngineCore::GetInstance().GetAssetManager().ResolveAssetPath(path);
    PendingAction a{};
    a.kind = additive ? PendingAction::Kind::OpenAdditive : PendingAction::Kind::OpenReplace;
    a.path = resolved.empty() ? path : resolved;
    a.restorePolicy = restorePolicy;
    m_Pending = a;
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

        std::error_code ec;
        if (!std::filesystem::exists(normalized, ec) || !std::filesystem::is_regular_file(normalized, ec))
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
    if (auto* terrain = TerrainECS::TerrainService::TryGet())
        return terrain->AnyZonePayloadNeedsSave() || terrain->AnyPlanetHeightLayerNeedsSave();
    return false;
}

void SceneEditorController::MarkSceneDirty()
{
    if (m_Doc)
        m_Doc->MarkDirty();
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
        return "restoreBackup";
    if (m_SaveAsModal && m_SaveAsModal->IsVisible())
        return "saveAs";
    if (m_RevertConfirmModal && m_RevertConfirmModal->IsVisible())
        return "revertScene";
    if (m_NoticeModal && m_NoticeModal->IsVisible())
        return m_NoticeIsLoadFailure ? "loadFailed" : "notice";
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
        if (choice == "restore")
            m_RecoveryModal->ChooseRestore();
        else if (choice == "discard")
            m_RecoveryModal->ChooseDiscard();
        else
            return fail("restoreBackup modal accepts: restore, discard");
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

void SceneEditorController::SetEditorCameraCaptureForSave(std::function<Scene::SceneEditorCamera()> capture)
{
    if (!m_Doc)
        return;
    m_Doc->SetEditorCameraCaptureForSave(std::move(capture));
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

    // The open failed, but not before World::Clear destroyed the world every
    // entry on this stack was recorded against. The entries are worse than
    // stale: Clear recycles entity indices and restarts versions, so their
    // EntityHandles pass IsValid against unrelated entities of the partial load
    // (SceneSwapOrdering.RetireAfterClearDestroysAnEntityOfTheIncomingScene),
    // and a snapshot entry would restore the destroyed world straight over it.
    // The successful swap sites clear for the same reason.
    m_UndoRedo->Clear();
}

SceneEditorController::OutgoingWorld SceneEditorController::CaptureOutgoingWorld() const
{
    OutgoingWorld outgoing{};
    if (!m_Doc)
        return outgoing;
    if (const auto path = m_Doc->GetScenePath())
        outgoing.SceneName = PathToUtf8(path->filename());
    else if (const auto& partial = m_Doc->GetPartialLoadDocument())
        outgoing.PartialLoadOf = PathToUtf8(partial->filename());
    return outgoing;
}

void SceneEditorController::ShowLoadFailure(LoadFailureKind kind, const OutgoingWorld& outgoing)
{
    if (!m_NoticeModal || !m_Doc)
        return;
    const auto& failure = m_Doc->GetLastLoadFailure();
    if (!failure)
        return;

    const std::string name = PathToUtf8(failure->DocumentPath.filename());
    const std::string entities = FormatCount(failure->EntitiesInWorld, "entity", "entities");
    // The world before the open, as the subject of a sentence: the document's
    // file, the partial load a previous failed open left, or an untitled scene.
    const std::string before = !outgoing.SceneName.empty()      ? outgoing.SceneName
                               : !outgoing.PartialLoadOf.empty() ? "The partial load of " + outgoing.PartialLoadOf
                                                                 : std::string("The untitled scene");

    // What the user is looking at now. The record knows whether the clear ran;
    // only the caller knows whether the open was additive or a crash recovery,
    // and what the world held before it.
    ConfirmActionModal::Notice notice{};
    if (failure->WorldCleared)
    {
        notice.Title = "Scene loaded only in part";
        const char* gone = outgoing.PartialLoadOf.empty() ? " closed" : " was cleared";
        notice.Closing = name + " was only partly loaded. " + before + gone + " before the error. "
                         "The world now holds " + entities + " from " + name +
                         ". The file on disk is unchanged.";
    }
    else if (kind == LoadFailureKind::Additive)
    {
        notice.Title = "Scene could not be added";
        notice.Closing = name + " was not added. " + before + " stays as it was.";
    }
    else if (kind == LoadFailureKind::AdditivePartial)
    {
        notice.Title = "Scene added only in part";
        notice.Closing = name + " was only partly added. The entities it created before the error stay in "
                         "the world.";
    }
    else if (!outgoing.PartialLoadOf.empty())
    {
        // Nothing to "stay open": the world holds what an earlier failed open
        // left, and still does.
        notice.Title = "Scene failed to load";
        notice.Closing = name + " did not load. The world still holds " + entities + " from " +
                         outgoing.PartialLoadOf + ".";
    }
    else
    {
        notice.Title = "Scene failed to load";
        notice.Closing = name + " did not load. " + before + " stays open.";
    }
    if (kind == LoadFailureKind::Recovered)
        notice.Closing += " The autosave backup was left in place.";

    notice.Message = failure->Message.empty() ? "The loader reported no reason." : failure->Message;
    notice.Detail = DescribeLoadFailureLocation(failure->ErrorFile, failure->ErrorLine);
    notice.DismissLabel = "OK";
    m_NoticeIsLoadFailure = true;
    m_NoticeModal->SetOnConfirm({});
    m_NoticeModal->SetOnCancel({});
    m_NoticeModal->ShowNotice(notice);
}

void SceneEditorController::ShowNoticeDialog(const std::string& title, const std::string& text)
{
    if (!m_NoticeModal)
        return;
    ConfirmActionModal::Notice notice{};
    notice.Title = title;
    notice.Message = text;
    notice.DismissLabel = "OK";
    m_NoticeIsLoadFailure = false;
    m_NoticeModal->SetOnConfirm({});
    m_NoticeModal->SetOnCancel({});
    m_NoticeModal->ShowNotice(notice);
}

void SceneEditorController::ShowSaveFailure()
{
    if (const std::optional<std::string>& failure = m_Doc->GetLastSaveFailure())
        ShowNoticeDialog("Scene was not saved", *failure);
}

bool SceneEditorController::ShowSaveFailureWarnings(std::function<void()> onDismiss)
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
    m_NoticeIsLoadFailure = false;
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
        !ECS::ChangeFilter::Enabled() ||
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

    switch (a.kind)
    {
    case PendingAction::Kind::NewScene:
        // The outgoing document closes cleanly here (any dirty state was
        // resolved by the prompt in Update), so its autosave staging is stale.
        CleanupBackupsForCleanClose();
        m_Doc->NewSceneUntitled(EngineCore::GetInstance().GetRenderServices());
        if (m_UndoRedo)
            m_UndoRedo->Clear();
        return;
    case PendingAction::Kind::OpenReplace:
    {
        CleanupBackupsForCleanClose();
        // Crash recovery: leftover autosave staging for the incoming scene means
        // the previous session ended uncleanly. Ask before opening — the answer
        // re-queues as OpenRecovered (restore) or a plain OpenReplace (discard).
        // A non-Prompt policy resolves the same decision headlessly, mirroring
        // the modal callbacks (opens always run via a re-queued pending action).
        const SceneRecoveryScan scan = ScanForSceneRecovery(a.path);
        if (scan.RecoveryPending())
        {
            if (a.restorePolicy != OpenRestorePolicy::Prompt)
            {
                const SceneBackupChoice choice = a.restorePolicy == OpenRestorePolicy::Restore
                                                     ? SceneBackupChoice::Restore
                                                     : SceneBackupChoice::Discard;
                const SceneRecoveryResolution r = ResolveRecoveryDecision(scan, choice);
                PendingAction next{};
                next.path = r.DocumentPath;
                next.unpromotedPayloads = r.UnpromotedPayloads;
                next.offersOrphanBackups = false;
                if (r.OpenedFromBackup)
                {
                    next.kind = PendingAction::Kind::OpenRecovered;
                    m_RecoveredBackupScenePath = r.ContentPathToOpen;
                }
                else
                {
                    next.kind = PendingAction::Kind::OpenReplace;
                }
                m_IgnoreDirtyForNextPending = true;
                m_Pending = next;
                return;
            }
            if (m_RecoveryModal)
            {
                BeginRecoveryPrompt(a.path, a.unpromotedPayloads);
                return;
            }
        }
        const OutgoingWorld outgoing = CaptureOutgoingWorld();
        if (m_Doc->OpenSceneReplace(a.path))
        {
            AddRecentScenePath(a.path);
            // A replace-open builds a brand-new world; the outgoing scene's undo
            // history no longer applies to it (mirrors NewScene). Without this, a
            // Ctrl+Z during the new scene's deferred build would restore the OLD
            // scene's snapshot over the half-built new one. NewScene clears above.
            if (m_UndoRedo)
                m_UndoRedo->Clear();
            // The orphan prompt comes after the open, so it never replaces the prompts of the scene that opens.
            if (a.restorePolicy == OpenRestorePolicy::Prompt && a.offersOrphanBackups)
                BeginOrphanBackupPrompt();
        }
        else
        {
            DropUndoHistoryIfTheWorldWasCleared();
            ShowLoadFailure(LoadFailureKind::Replace, outgoing);
        }
        return;
    }
    case PendingAction::Kind::OpenRecovered:
    {
        const std::filesystem::path backup = m_RecoveredBackupScenePath;
        m_RecoveredBackupScenePath.clear();
        const OutgoingWorld outgoing = CaptureOutgoingWorld();
        if (m_Doc->OpenSceneRecovered(backup, a.path))
        {
            AddRecentScenePath(a.path);
            if (m_UndoRedo)
                m_UndoRedo->Clear();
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
            ShowLoadFailure(LoadFailureKind::Recovered, outgoing);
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

        const OutgoingWorld outgoing = CaptureOutgoingWorld();
        const auto before = m_World->GetEntityCount();
        const bool loaded = m_Doc->LoadSceneAdditive(a.path);
        const auto after = m_World->GetEntityCount();
        if (loaded)
            AddRecentScenePath(a.path);
        if (!loaded)
            ShowLoadFailure(before != after ? LoadFailureKind::AdditivePartial : LoadFailureKind::Additive,
                            outgoing);
        return;
    }
    default:
        return;
    }
}

void SceneEditorController::BeginRecoveryPrompt(const std::filesystem::path& scenePath,
                                                const std::vector<std::filesystem::path>& unpromotedPayloads)
{
    if (!m_RecoveryModal)
        return;

    // Both answers re-queue the open as a pending action: opens never run inside
    // UI callbacks (same deferral as RequestOpenScene). The dirty prompt already
    // resolved before Execute reached the scan, so skip it on the re-queue.
    m_RecoveryModal->SetOnRestore([this, scenePath]()
    {
        const SceneRecoveryResolution r =
            ResolveRecoveryDecision(ScanForSceneRecovery(scenePath), SceneBackupChoice::Restore);
        PendingAction a{};
        a.path = r.DocumentPath;
        a.unpromotedPayloads = r.UnpromotedPayloads;
        if (r.OpenedFromBackup)
        {
            a.kind = PendingAction::Kind::OpenRecovered;
            m_RecoveredBackupScenePath = r.ContentPathToOpen;
        }
        else
        {
            // Payload-only recovery: no newer backup scene. The plain open scans again, so a
            // staged payload that was not promoted asks again, and the prompt counts it.
            a.kind = PendingAction::Kind::OpenReplace;
        }
        m_IgnoreDirtyForNextPending = true;
        m_Pending = a;
    });
    m_RecoveryModal->SetOnDiscard([this, scenePath]()
    {
        const SceneRecoveryResolution r =
            ResolveRecoveryDecision(ScanForSceneRecovery(scenePath), SceneBackupChoice::Discard);
        PendingAction a{};
        a.kind = PendingAction::Kind::OpenReplace;
        a.path = r.DocumentPath;
        m_IgnoreDirtyForNextPending = true;
        m_Pending = a;
    });

    m_RecoveryModal->Show("Restore unsaved changes?", SceneRecoveryPromptText(scenePath, unpromotedPayloads));
}

void SceneEditorController::BeginOrphanBackupPrompt()
{
    if (!m_RecoveryModal || IsAnyModalOpen())
        return;
    for (const OrphanSceneBackup& orphan : ScanForOrphanSceneBackups())
    {
        if (std::ranges::find(m_OfferedOrphanBackups, orphan.Scan.Folder) != m_OfferedOrphanBackups.end())
            continue;
        m_OfferedOrphanBackups.push_back(orphan.Scan.Folder);
        m_RecoveryModal->SetOnRestore([this, orphan]() { ResolveOfferedOrphanBackup(orphan, SceneBackupChoice::Restore); });
        m_RecoveryModal->SetOnDiscard([this, orphan]() { ResolveOfferedOrphanBackup(orphan, SceneBackupChoice::Discard); });
        m_RecoveryModal->Show("Restore unsaved changes?", OrphanSceneBackupPromptText(orphan));
        return;
    }
}

void SceneEditorController::ResolveOfferedOrphanBackup(const OrphanSceneBackup& orphan, SceneBackupChoice choice)
{
    const OrphanSceneBackupRestore result = ResolveOrphanSceneBackup(orphan, choice);
    if (!result.NotRestored.empty())
    {
        std::erase(m_OfferedOrphanBackups, orphan.Scan.Folder);
        ShowNoticeDialog("Changes not restored", OrphanSceneBackupNotRestoredText(orphan));
        return;
    }
    if (!result.ScenePath.empty())
        ShowNoticeDialog("Changes restored", OrphanSceneBackupRestoredText(orphan, result.ScenePath));
}

void SceneEditorController::CleanupBackupsForCleanClose()
{
    // The next scene that opens reports its own autosave refusal.
    m_AutoSaveRefusalReportedFor.clear();
    m_AutoSaveFailureReportedFor.clear();
    if (!m_Doc)
        return;
    const auto& scenePath = m_Doc->GetScenePath();
    if (!scenePath.has_value() || scenePath->empty())
        return;
    DiscardSceneBackups(ScanForSceneRecovery(*scenePath));
}

void SceneEditorController::ShutdownForQuit(bool unsavedChangesDiscarded)
{
    // Resolve backups before cancelling the build: CancelSceneBuild clears the recovery dirty flag.
    CleanupBackupsForQuit(unsavedChangesDiscarded);
    if (m_Doc)
        m_Doc->CancelSceneBuild();
}

void SceneEditorController::CleanupBackupsForQuit(bool unsavedChangesDiscarded)
{
    if (IsSceneDirty() && !unsavedChangesDiscarded)
    {
        if (m_Doc && m_Doc->HasScenePath())
            Logger::Log::Info("SceneEditor: quit with unsaved changes that were not saved or discarded; kept the "
                              "autosave backups of '{}'",
                              PathToUtf8(*m_Doc->GetScenePath()));
        return;
    }
    CleanupBackupsForCleanClose();
}

void SceneEditorController::PromptIfDirtyThen(PendingAction next)
{
    if (!m_Doc || !m_SaveChangesModal)
        return;

    m_AfterPrompt = next;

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
                                         if (m_Doc->Save())
                                         {
                                             if (auto scenePath = m_Doc->GetScenePath())
                                                 AddRecentScenePath(*scenePath);
                                             if (m_OnAfterSave)
                                             {
                                                 if (auto scenePath = m_Doc->GetScenePath())
                                                     m_OnAfterSave(*scenePath);
                                             }
                                             std::optional<PendingAction> nextAction = std::move(m_AfterPrompt);
                                             m_AfterPrompt.reset();
                                             auto continuePending = [this, nextAction = std::move(nextAction)]()
                                             {
                                                 if (nextAction.has_value())
                                                     m_Pending = *nextAction;
                                             };
                                             if (!ShowSaveFailureWarnings(continuePending))
                                                 continuePending();
                                         }
                                         else
                                             ShowSaveFailure();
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

    ShowSaveBeforeActionPrompt("Save changes?", baseMessage);
}

void SceneEditorController::PromptSaveBefore(const std::string& action,
                                             std::function<void(bool changesDiscarded)> proceed,
                                             std::function<void()> canceled)
{
    if (!proceed)
        return;
    if (!m_Doc || !m_SaveChangesModal)
    {
        proceed(false);
        return;
    }
    // Payload-aware: stroke-only sessions must prompt too (see IsSceneDirty).
    if (!IsSceneDirty())
    {
        proceed(false);
        return;
    }

    const std::string baseMessage =
        m_Doc->HasScenePath()
            ? "Save changes to the scene before " + action + "?"
            : "The scene has unsaved changes and has not been saved yet. Save before " + action + "?";

    auto proceedHeld = std::make_shared<std::function<void(bool)>>(std::move(proceed));
    auto finish = [proceedHeld](bool changesDiscarded) {
        if (!proceedHeld || !*proceedHeld)
            return;
        std::function<void(bool)> fn = std::move(*proceedHeld);
        *proceedHeld = nullptr;
        if (fn)
            fn(changesDiscarded);
    };

    m_SaveChangesModal->SetOnSave([this, finish, canceled]() {
        m_ActiveSavePrompt.reset();
        if (!m_Doc)
            return;
        // Refused during play, and the action does NOT proceed: finish stays unrun, because
        // discarding unsaved authored work is not a reasonable reading of "Save". The user is
        // told what to do; Don't Save remains the deliberate way out.
        if (RefuseSaveDuringPlay(nullptr))
            return;
        if (m_Doc->HasScenePath())
        {
            if (m_Doc->Save())
            {
                if (auto scenePath = m_Doc->GetScenePath())
                    AddRecentScenePath(*scenePath);
                if (m_OnAfterSave)
                {
                    if (auto scenePath = m_Doc->GetScenePath())
                        m_OnAfterSave(*scenePath);
                }
                auto continueAction = [finish]() { finish(false); };
                if (!ShowSaveFailureWarnings(continueAction))
                    continueAction();
            }
            else
                ShowSaveFailure();
            return;
        }
        m_DeferredProceedAfterSave = [finish]() { finish(false); };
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

    ShowSaveBeforeActionPrompt("Save scene?", baseMessage);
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
    // A document that could not be fully read must not overwrite its own file on a reflex Ctrl+S.
    // Ask first, naming what would be lost; every other path is unchanged.
    if (m_Doc->HasScenePath() && m_Doc->OutstandingDegradedSkipCount() > 0 && m_SaveChangesModal)
    {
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
        if (!m_Doc->Save(degradedPolicy))
        {
            ShowSaveFailure();
            return;
        }
        const auto path = m_Doc->GetScenePath();
        if (path)
            AddRecentScenePath(*path);
        if (m_OnAfterSave)
        {
            if (path)
                m_OnAfterSave(*path);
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
        m_UntitledSavePromptActive || m_SaveAsModal->IsVisible())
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
    const bool queuesAction = scene.has_value() || !m_EagerScenePersistence;
    if (scene)
    {
        Logger::Log::Info("Editor: opening the project's startup scene '{}'", scene->string());
        RequestOpenScene(*scene, /*additive*/ false);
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
    if (m_EagerScenePersistence)
    {
        // Name the new scene up front so it has a file the moment it exists (auto-save
        // needs one). Cancel keeps the current scene — nothing changes until a name is
        // committed. Handled in the Save As modal's OnSave/OnCancel (new-scene branch).
        if (m_SaveAsModal)
        {
            if (RefuseSaveDuringPlay(nullptr))
                return;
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
    if (untitled && !IsSceneDirty())
        return;

    const std::string message = untitled
        ? "This scene has not been saved. Discard all changes?"
        : (IsSceneDirty()
               ? "Discard unsaved changes and reload \"" + PathToUtf8(path->filename()) + "\" from disk?"
               : "Reload \"" + PathToUtf8(path->filename()) + "\" from disk?");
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

    const std::size_t dropped = degraded->DroppedCount();
    const std::size_t preserved = degraded->SkippedCount() - dropped;

    std::string msg = "This scene has " + std::to_string(degraded->SkippedCount()) +
                      " line(s) that did not apply: a value that could not be read, a reference that did not "
                      "resolve, a field the component does not have, or a line that is not an assignment.";
    if (dropped > 0)
    {
        msg += " Saving removes " + std::to_string(dropped) + " of them from ";
        msg += PathToUtf8(degraded->DocumentPath.filename()) + ".";
    }
    else
    {
        msg += " Saving writes them back unchanged.";
    }
    if (preserved > 0 && dropped > 0)
        msg += " The other " + std::to_string(preserved) + " are written back unchanged.";
    msg += " The Log panel lists each line and how to fix it.";

    m_ActiveSavePrompt.reset();
    m_SaveChangesModal->SetOnSave([this]() { DoSaveConfirmed(DegradedSavePolicy::SaveAnyway); });
    m_SaveChangesModal->SetOnDontSave([this]() { DoSaveAsFlow(); });
    m_SaveChangesModal->SetOnCancel([]() {});

    SaveSceneChangesModalLabels labels{};
    labels.Save = "Save Anyway";
    labels.DontSave = "Save As...";
    m_SaveChangesModal->Show("Save an incompletely loaded scene?", msg, labels);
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
    // The guard's refusal is not a failure to report as one: say what is wrong and how to proceed,
    // because this string is what the debug server hands back to whoever asked for the save.
    if (const std::optional<SceneLoadDegraded> degraded = m_Doc->GetOutstandingLoadDegraded();
        degraded.has_value() && degradedPolicy == DegradedSavePolicy::Refuse)
    {
        if (outError)
            *outError = "scene loaded with " + std::to_string(degraded->SkippedCount()) +
                        " line(s) that did not apply (a save would not keep " +
                        std::to_string(degraded->DroppedCount()) +
                        "); pass force=true to save anyway, or save to a new path";
        return false;
    }
    if (!m_Doc->Save(degradedPolicy))
    {
        if (outError)
            *outError = "scene save failed";
        return false;
    }
    if (const auto path = m_Doc->GetScenePath())
    {
        AddRecentScenePath(*path);
        if (m_OnAfterSave)
            m_OnAfterSave(*path);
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
    const bool refusedAsDegraded = m_Doc->WouldRefuseDegradedOverwrite(scenePath, degradedPolicy);
    if (!m_Doc->SaveAs(scenePath, degradedPolicy))
    {
        if (outError)
            *outError = DescribeSaveAsFailure(scenePath, refusedAsDegraded);
        return false;
    }
    AddRecentScenePath(scenePath);
    if (m_OnAfterSave)
        m_OnAfterSave(scenePath);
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

    if (!m_AutoSaveEnabledCached || !m_Doc->HasScenePath())
    {
        m_AutoSaveAccumSeconds = 0.0f;
        return;
    }

    m_AutoSaveAccumSeconds += deltaSeconds;
    if (m_AutoSaveAccumSeconds < m_AutoSaveIntervalCachedSec)
        return;

    m_AutoSaveAccumSeconds = 0.0f;

    const SceneBackupWrite result = m_Doc->SaveBackupCopy();
    const auto scenePath = m_Doc->GetScenePath();
    if (result == SceneBackupWrite::RefusedNameTaken && scenePath)
    {
        ReportAutoSaveProblem(m_AutoSaveRefusalReportedFor, *scenePath, "Autosave is off for this scene",
                              SceneBackupNameTakenText(*scenePath));
        return;
    }
    if (result == SceneBackupWrite::Failed && scenePath)
    {
        ReportAutoSaveProblem(m_AutoSaveFailureReportedFor, *scenePath, "Autosave could not back up this scene",
                              SceneBackupWriteFailedText(*scenePath));
        return;
    }
    if (result == SceneBackupWrite::Written)
    {
        m_AutoSaveRefusalReportedFor.clear();
        m_AutoSaveFailureReportedFor.clear();
        Logger::Log::Debug("SceneEditor: autosaved backup scene");
    }
}

void SceneEditorController::ReportAutoSaveProblem(std::filesystem::path& reportedFor,
                                                  const std::filesystem::path& scenePath, const std::string& title,
                                                  const std::string& text)
{
    if (scenePath == reportedFor || IsAnyModalOpen())
        return;
    reportedFor = scenePath;
    Logger::Log::Warning("SceneEditor: {}", text);
    ShowNoticeDialog(title, text);
}

} // namespace GameEngine::Editor
