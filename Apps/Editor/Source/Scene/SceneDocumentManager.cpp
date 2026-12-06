#include "Scene/SceneDocumentManager.h"

#include "UndoRedo/History/HistoryMutationScope.h"
#include "UndoRedo/UndoRedoService.h"
#include "Scene/WorldSnapshotCommand.h"
#include "Scene/SceneWorldSnapshot.h"

#include "Diagnostics/MainThreadHangWatchdog.h"
#include "Scene/DefaultSceneEntities.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/HlodBakeDriver.h"
#include "Assets/ModelAsset.h"
#include "Core/Engine.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Engine/Rendering/DeviceLostEcsRecovery.h"
#include "Engine/Rendering/HlodRuntime.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Navigation/NavigationBakedDataSave.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneEngineEmbedMaterializer.h"
#include "Terrain/Planet/PlanetHeightLayerSaver.h"
#include "Terrain/TerrainMaterialLibraryMint.h"
#include "Terrain/TerrainZonePayloadSaver.h"
#include "TerrainECS/Scene/TerrainSceneSchemas.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainGrass/Scene/TerrainGrassSceneSchemas.h"
#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "VCSIntegration/IVCSIntegration.h"

#include "ECS/World.h"

#include <algorithm>
#include <cstddef>
#include <format>

namespace GameEngine::Editor
{
SceneDocumentManager::SceneDocumentManager() : m_BackupOwnerId(GUID::Generate().ToString()) {}

SceneDocumentManager::~SceneDocumentManager()
{
    Unsubscribe();
}

void SceneDocumentManager::SetWorld(ECS::World* world)
{
    m_World = world;
}

void SceneDocumentManager::SetUndoRedoService(UndoRedoService* history)
{
    if (m_History != history && m_DirtyRefreshPending)
    {
        m_UntrackedDirty = true;
        m_DirtyRefreshPending = false;
    }
    m_HistoryChanged.Reset();
    m_History = history;
    if (m_History)
        m_HistoryChanged = m_History->HistoryChanged().Subscribe([this] { OnHistoryChanged(); });
}

std::optional<std::string> SceneDocumentManager::GetDisplaySceneName() const
{
    if (m_DisplaySceneName.has_value() && !m_DisplaySceneName->empty())
        return m_DisplaySceneName;
    if (m_ScenePath.has_value() && !m_ScenePath->empty())
        return PathToUtf8(m_ScenePath->filename());
    return std::nullopt;
}

void SceneDocumentManager::SetChangeNotifications(EditorChangeNotifications* notifications)
{
    if (m_Notifications == notifications)
        return;
    Unsubscribe();
    m_Notifications = notifications;
    Subscribe();
}

void SceneDocumentManager::MarkDirty()
{
    if (HistoryMutationScope::IsRestoringFor(m_History))
        m_DirtyRefreshPending = true;
    else if (!m_History || !m_History->MarkDocumentChanged(this))
        m_UntrackedDirty = true;
    if (!m_Dirty)
        Logger::Log::Debug("SceneDocumentManager: scene marked dirty");
    m_Dirty = true;
}

void SceneDocumentManager::MarkClean()
{
    if (m_Dirty)
        Logger::Log::Debug("SceneDocumentManager: scene marked clean");
    m_Dirty = false;
    m_UntrackedDirty = false;
    m_DirtyRefreshPending = false;
    m_BuildOpenAsDirty = false;
    if (m_History)
        m_History->MarkSaved(this, UndoRedoService::RevisionScope::Document);
}

void SceneDocumentManager::RefreshDirtyState()
{
    m_Dirty = m_UntrackedDirty || !m_History || !m_History->IsAtSavedRevision(this);
}

void SceneDocumentManager::OnHistoryChanged()
{
    if (!m_History || m_History->HasOpenInteractiveEdit())
        return;
    m_DirtyRefreshPending = false;
    RefreshDirtyState();
}

void SceneDocumentManager::SetHierarchyUiCaptureForSave(std::function<Scene::SceneHierarchyUi()> capture)
{
    m_HierarchyUiCaptureForSave = std::move(capture);
}

// The line that carries a failed save's reason. WriteSceneFile returns the reason and logs only one
// line of its own, for a file it could not write to disk.
static void LogSaveFailure(const std::filesystem::path& scenePath, const Scene::SceneIOError& error)
{
    Logger::Log::Error("SceneDocument: '{}' failed to save at {}:{}: {}", PathToUtf8(scenePath), PathToUtf8(error.file),
                       error.line, error.message);
}

// After a good save the scene file holds the work that its autosave backup kept, so the backup goes.
static void RemoveAutosaveBackupOf(const std::filesystem::path& scenePath)
{
    if (const std::filesystem::path backup = SceneBackupPathFor(scenePath); IsSceneBackupOf(backup, scenePath))
    {
        std::error_code ec;
        std::filesystem::remove(backup, ec);
    }
}

bool SceneDocumentManager::ClaimBackupFolder(const std::filesystem::path& scenePath) const
{
    // The backup folder keys the scene, so another spelling of the opened path is the same scene.
    const bool openedFromDisk = m_PathOpenedFromDisk.has_value()
                                && SceneBackupFolderFor(*m_PathOpenedFromDisk) == SceneBackupFolderFor(scenePath);
    return ClaimSceneBackupFolder(scenePath, m_BackupOwnerId, openedFromDisk);
}

std::optional<SceneHierarchyUiFromFile> SceneDocumentManager::ConsumeHierarchyUiFromLastDocumentLoad()
{
    std::optional<SceneHierarchyUiFromFile> out = std::move(m_PendingHierarchyUiFromLoad);
    m_PendingHierarchyUiFromLoad.reset();
    return out;
}

void SceneDocumentManager::SetEditorCameraCaptureForSave(std::function<Scene::SceneEditorCamera()> capture)
{
    m_EditorCameraCaptureForSave = std::move(capture);
}

std::optional<SceneEditorCameraFromFile> SceneDocumentManager::ConsumeEditorCameraFromLastDocumentLoad()
{
    std::optional<SceneEditorCameraFromFile> out = std::move(m_PendingEditorCameraFromLoad);
    m_PendingEditorCameraFromLoad.reset();
    return out;
}

void SceneDocumentManager::SetSceneScopedGeneratorRelease(std::function<void()> release)
{
    m_SceneScopedGeneratorRelease = std::move(release);
}

void SceneDocumentManager::RecordLoadFailure(const std::filesystem::path& documentPath,
                                             const std::filesystem::path& contentPath,
                                             const Scene::SceneIOError& error)
{
    SceneLoadFailure failure{};
    failure.DocumentPath = documentPath;
    failure.Message = error.message;
    failure.ErrorFile = error.file.empty() ? contentPath : error.file;
    failure.ErrorLine = error.line;
    failure.WorldCleared = error.worldCleared;
    failure.EntitiesInWorld = m_World ? m_World->GetEntityCount() : 0;

    std::string where =
        failure.ErrorFile.empty() ? PathToUtf8(failure.DocumentPath) : PathToUtf8(failure.ErrorFile);
    if (!failure.ErrorFile.empty() && failure.ErrorLine > 0)
        where += ":" + std::to_string(failure.ErrorLine);
    // The log lines below end the reason with their own period, so one the
    // loader's sentence already carries is dropped rather than doubled.
    std::string why = failure.Message.empty() ? "no error reported" : failure.Message;
    if (why.ends_with('.'))
        why.pop_back();

    if (failure.WorldCleared)
    {
        // The document cannot go on naming a scene that is not in the world:
        // the window title would keep showing it, and Save would write this
        // partial world straight over that file.
        m_ScenePath.reset();
        m_DisplaySceneName = PathToUtf8(failure.DocumentPath.filename()) + " (LOAD FAILED)";
        m_PartialLoadDocument = failure.DocumentPath;

        // A degraded record describes the document the clear just destroyed. Left standing it
        // would report a scene that is no longer open, alongside the failure for the one that
        // replaced it — two different files described as the current state at once. A failure
        // that did NOT clear leaves its degraded document open and still degraded, so the record
        // only goes with the world.
        m_LastLoadDegraded.reset();

        if (failure.EntitiesInWorld == 0)
        {
            Logger::Log::Error("SceneDocument: '{}' failed to load at {}: {}. The world was cleared and is empty. "
                               "The document has no path, so Save asks for a new file name until a scene opens.",
                               PathToUtf8(failure.DocumentPath), where, why);
        }
        else
        {
            Logger::Log::Error("SceneDocument: '{}' failed to load at {}: {}. The world was already cleared and "
                               "now holds {} from that file, a partial load and not a scene. The document has no "
                               "path, so Save asks for a new file name until a scene opens.",
                               PathToUtf8(failure.DocumentPath), where, why,
                               FormatCount(failure.EntitiesInWorld, "entity", "entities"));
        }
    }
    else
    {
        // Not cleared: a pre-Clear replace failure (world untouched) or an
        // additive one (the world survives, but this file's entities may have
        // landed before the abort). The world is described as it was before
        // this open: the document, the partial load an earlier failure left,
        // or an untitled scene.
        const std::string entities = FormatCount(failure.EntitiesInWorld, "entity", "entities");
        std::string state;
        if (m_ScenePath)
            state = "'" + PathToUtf8(m_ScenePath->filename()) + "' stays open, and the world holds " + entities + ".";
        else if (m_PartialLoadDocument)
            state = "The world still holds " + entities + " from the partial load of '" +
                    PathToUtf8(m_PartialLoadDocument->filename()) + "'.";
        else
            state = "The untitled scene stays open, and the world holds " + entities + ".";
        Logger::Log::Error("SceneDocument: '{}' failed to load at {}: {}. {}", PathToUtf8(failure.DocumentPath),
                           where, why, state);
    }

    m_LastLoadFailure = std::move(failure);
}

void SceneDocumentManager::RecordLoadDegradation(const std::filesystem::path& documentPath,
                                                 Scene::SceneDegradation census)
{
    if (!census.IsDegraded())
    {
        m_LastLoadDegraded.reset();
        return;
    }

    const std::size_t dropped = census.DroppedCount();
    Logger::Log::Error("SceneDocument: '{}' loaded with {} line(s) that did not apply (a save writes {} "
                       "back as written and does not keep {}). The scene is open and usable; Save asks "
                       "before it writes over the file.",
                       PathToUtf8(documentPath), census.skips.size(), census.skips.size() - dropped,
                       dropped);

    SceneLoadDegraded record{};
    record.DocumentPath = documentPath;
    record.Census = std::move(census);
    m_LastLoadDegraded = std::move(record);
    RefreshDisplayNameForDegradation();
}

void SceneDocumentManager::RefreshDisplayNameForDegradation()
{
    // The title is the one thing the user cannot miss, and a scene that is quietly missing part of
    // itself looks exactly like a healthy one. Mark it for as long as the record stands — the
    // decoration is display-only and never reaches the file or the document path.
    if (!m_ScenePath.has_value())
        return;
    const std::string base = PathToUtf8(m_ScenePath->filename());
    m_DisplaySceneName = m_LastLoadDegraded.has_value() ? base + " (PARTIAL LOAD)" : base;
}

std::optional<SceneLoadDegraded> SceneDocumentManager::GetOutstandingLoadDegraded() const
{
    if (!m_LastLoadDegraded.has_value())
        return std::nullopt;
    // No world to ask means no way to know what has retired. Report the load-time record rather
    // than an empty one: the failure mode of guessing "nothing is outstanding" is a surface that
    // calls a degraded scene healthy, which is the bug this whole change is about.
    if (!m_World)
        return m_LastLoadDegraded;

    SceneLoadDegraded outstanding{};
    outstanding.DocumentPath = m_LastLoadDegraded->DocumentPath;
    for (const Scene::SceneDegradation::Skip& s : m_LastLoadDegraded->Census.skips)
    {
        if (Scene::SkipIsOutstanding(*m_World, s))
            outstanding.Census.skips.push_back(s);
    }
    if (outstanding.Census.skips.empty())
        return std::nullopt;
    return outstanding;
}

std::size_t SceneDocumentManager::OutstandingDegradedSkipCount() const
{
    if (!m_LastLoadDegraded.has_value())
        return 0;
    // Same conservative fallback as above: with no world, every skip stays outstanding, so the
    // guard keeps the answer the load gave it instead of being dropped by an unanswerable question.
    if (!m_World)
        return m_LastLoadDegraded->SkippedCount();
    return Scene::OutstandingSkipCount(*m_World, m_LastLoadDegraded->Census);
}

std::optional<Scene::SceneDegradation::Skip> SceneDocumentManager::DiscardLoadSkip(std::size_t index)
{
    if (!m_LastLoadDegraded.has_value() || index >= m_LastLoadDegraded->Census.skips.size())
        return std::nullopt;
    std::vector<Scene::SceneDegradation::Skip>& skips = m_LastLoadDegraded->Census.skips;
    Scene::SceneDegradation::Skip skip = std::move(skips[index]);
    skips.erase(skips.begin() + static_cast<std::ptrdiff_t>(index));
    MarkDirty();
    return skip;
}

void SceneDocumentManager::RestoreLoadSkip(std::size_t index, Scene::SceneDegradation::Skip skip)
{
    if (!m_LastLoadDegraded.has_value())
        return;
    std::vector<Scene::SceneDegradation::Skip>& skips = m_LastLoadDegraded->Census.skips;
    skips.insert(skips.begin() + static_cast<std::ptrdiff_t>(std::min(index, skips.size())), std::move(skip));
    MarkDirty();
}

bool SceneDocumentManager::WouldRefuseDegradedOverwrite(const std::filesystem::path& targetPath,
                                                        DegradedSavePolicy policy) const
{
    // Counted, not merely present: once the user has discarded every preserved override the guard
    // is protecting nothing, and refusing the save would be nagging about a decision they made.
    // A never-preserved skip retires only with its entity or component, so a scene that would
    // genuinely lose data stays guarded.
    if (OutstandingDegradedSkipCount() == 0)
        return false;
    if (policy == DegradedSavePolicy::SaveAnyway)
        return false;
    // Only the file this document was READ from is irreplaceable. Any other target is a copy.
    return m_ScenePath.has_value() &&
           m_ScenePath->lexically_normal() == targetPath.lexically_normal();
}

std::string SceneDocumentManager::DescribeDegradedRefusal(const std::filesystem::path& targetPath) const
{
    // The OUTSTANDING counts, not the load-time ones: an override the user has already discarded is
    // not something this refusal protects, so counting it would overstate what is at stake.
    // WouldRefuseDegradedOverwrite gates this call on outstanding > 0, so the view is non-empty.
    const std::optional<SceneLoadDegraded> outstanding = GetOutstandingLoadDegraded();
    return std::format("refusing to save over '{}': {} line(s) in it did not apply, and saving "
                       "would not keep {} of them. Save As to another file, or confirm explicitly to "
                       "overwrite.",
                       PathToUtf8(targetPath),
                       outstanding.has_value() ? outstanding->SkippedCount() : 0,
                       outstanding.has_value() ? outstanding->DroppedCount() : 0);
}

bool SceneDocumentManager::OpenSceneReplace(const std::filesystem::path& scenePath)
{
    return OpenSceneFromFile(scenePath, scenePath, /*openAsDirty*/ false);
}

bool SceneDocumentManager::OpenSceneRecovered(const std::filesystem::path& backupScenePath,
                                              const std::filesystem::path& scenePath)
{
    // The recovered state exists only in the backup until the user saves it, so
    // the document opens dirty: IsDirty reads the build's flag while the resolve
    // pump runs, and FinishSceneBuild marks it dirty after the MarkClean at its tail.
    if (!OpenSceneFromFile(backupScenePath, scenePath, /*openAsDirty*/ true))
        return false;
    Logger::Log::Info("SceneDocument: recovering '{}' from '{}'", PathToUtf8(scenePath),
                      PathToUtf8(backupScenePath.filename()));
    return true;
}

bool SceneDocumentManager::OpenSceneFromFile(const std::filesystem::path& contentPath,
                                             const std::filesystem::path& documentPath,
                                             bool openAsDirty)
{
    if (!m_World)
        return false;

    auto* rs = EngineCore::GetInstance().GetRenderServices();

    Logger::Log::Info("SceneDocument: loading (replace) '{}'", PathToUtf8(contentPath));

    Scene::EnsureTerrainSceneSchemasRegistered();
    Scene::EnsureTerrainGrassSceneSchemasRegistered();

    auto& am = EngineCore::GetInstance().GetAssetManager();
    Scene::AssetManagerSceneResolver resolver(am, EngineCore::GetInstance().GetResolvedAssetRoot(),
                                              Scene::AssetManagerSceneResolver::UnknownFile::Register);
    const Scene::SceneReadOptions readOptions{.AssetResolver = &resolver,
                                              .AssetRootOverride = resolver.GetAssetRoot(),
                                              .ProjectRoot = EngineCore::GetInstance().GetWorkspaceRoot()};
    Scene::SceneEngineEmbedMaterializer embedMat(am);

    const auto tLoad0 = std::chrono::steady_clock::now();
    Editor::HangWatchdogPhase watchdogPhase("SceneLoad.ParseInstantiate");
    const Scene::SceneInstantiateOptions instantiateOptions{.ClearWorldFirst = true, .EmbedMaterializer = &embedMat};
    const Scene::SceneReadResult read = Scene::ReadSceneDocument(contentPath, readOptions);
    if (!read)
    {
        // The read checks every file before the world is touched, so the outgoing
        // scene and its scene-scoped state stay as they are.
        RecordLoadFailure(documentPath, contentPath, *read.Error);
        return false;
    }

    // Everything scoped to the outgoing scene dies here, before InstantiateSceneDocument
    // reaches World::Clear.
    ReleaseSceneScopedState(rs);
    Scene::SceneInstantiateResult instantiated = Scene::InstantiateSceneDocument(*m_World, read.Document, instantiateOptions);
    const double loadMs = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - tLoad0)
                              .count();
    if (!instantiated)
    {
        // A failure that stops mid-placement leaves a partial scene in the cleared world.
        // A scene that the room check refuses leaves the world empty.
        // A component or field that does not apply is skipped, and the load succeeds.
        // The proxies were retired above, so rebuild them against whatever the
        // user is now looking at — while m_ScenePath still names the outgoing
        // scene, because that is the scene those proxies belong to.
        // RecordLoadFailure drops that name afterwards for the cleared case.
        //
        // WHAT TO DO with a half-loaded world (leave it, empty it, reload the
        // outgoing scene) is an open design question. This function only refuses
        // to pretend it did not happen.
        if (rs && m_ScenePath.has_value())
            ReconcileHlodForScene(*m_ScenePath, *rs);

        RecordLoadFailure(documentPath, contentPath, *instantiated.Error);
        return false;
    }

    m_LastLoadFailure.reset();
    m_PartialLoadDocument.reset();
    m_ScenePath = documentPath;
    m_BackupOwnerId = GUID::Generate().ToString();
    m_PathOpenedFromDisk = documentPath;
    m_DisplaySceneName = PathToUtf8(documentPath.filename());
    // After the display name, which this may decorate.
    RecordLoadDegradation(documentPath, std::move(instantiated.Degradation));
    m_ZoneStagingLedger = {};

    m_PendingHierarchyUiFromLoad = SceneHierarchyUiFromFile{read.Document.HierarchyUi};
    m_PendingEditorCameraFromLoad = SceneEditorCameraFromFile{read.Document.EditorCamera};

    // The scene FILE is loaded (all entities exist); the per-entity GPU mesh/
    // material resolve is the expensive part (~20s for a 21k-entity scene). Defer
    // it to a per-frame budgeted pump so the editor keeps presenting frames and
    // entities materialize progressively (RenderExtractionSystem safely skips the
    // not-yet-resolved). FinishSceneBuild runs the one-shot tail (HLOD reconcile,
    // structure notify, MarkClean) once the pump drains — see PumpSceneBuild.
    m_BuildDocumentPath = documentPath;
    m_BuildOpenAsDirty = openAsDirty;
    m_BuildActive = true;
    m_BuildStartTime = std::chrono::steady_clock::now();
    m_BuildPumpCpuMs = 0.0;

    if (rs)
    {
        m_BuildPump.ReportLoadingWork(EngineCore::GetInstance().GetSceneLoadTracker());
        m_BuildPump.Begin(*m_World, *rs);
    }

    Logger::Log::Info("SceneDocument: loaded file '{}' in {:.0f}ms main thread "
                      "(read {:.1f} / parse {:.1f} / validate {:.1f} / sources {:.1f} / clear {:.1f} / "
                      "instantiate {:.1f} ms); resolving {} entities across frames",
                      PathToUtf8(documentPath), loadMs, read.Timings.ReadMs, read.Timings.ParseMs,
                      read.Timings.ValidateMs, read.Timings.SourcesMs, instantiated.Timings.ClearMs,
                      instantiated.Timings.InstantiateMs, m_BuildPump.TotalItems());

    // A scene with nothing to resolve (or a headless run with no renderer)
    // completes immediately — run the tail this frame instead of waiting a pump
    // tick, preserving the synchronous-open contract for those cases.
    if (!rs || m_BuildPump.IsComplete())
        FinishSceneBuild(rs);

    return true;
}

void SceneDocumentManager::PumpSceneBuild(std::chrono::milliseconds budget)
{
    if (!m_BuildActive)
        return;

    auto* rs = EngineCore::GetInstance().GetRenderServices();
    if (!rs)
    {
        // Renderer vanished mid-build (device teardown): finish the bookkeeping
        // so the document doesn't wedge in a permanently-building state.
        FinishSceneBuild(nullptr);
        return;
    }

    // The pump uploads GPU mesh/texture resources through persistently-mapped
    // pools. An in-place device rebuild frees those pools (AwaitingReprovision)
    // until the Q6 recovery re-provisions them, so stepping meanwhile is an
    // upload-time use-after-free. Hold the build — don't step, don't finish —
    // until the device is Healthy again; the render loop is suppressed while not
    // Healthy too, so waiting costs no visible frames.
    if (auto* device = rs->GetDevice();
        device && device->GetDeviceHealth() != Rendering::DeviceHealth::Healthy)
        return;

    const auto tStep = std::chrono::steady_clock::now();
    m_BuildPump.StepBudgeted(*m_World, *rs, budget);
    m_BuildPumpCpuMs +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStep).count();

    if (m_BuildPump.IsComplete())
        FinishSceneBuild(rs);
}

void SceneDocumentManager::DrainSceneBuild()
{
    if (!m_BuildActive)
        return;

    auto* rs = EngineCore::GetInstance().GetRenderServices();
    if (!rs)
    {
        FinishSceneBuild(nullptr);
        return;
    }

    // Same device-health gate as PumpSceneBuild: draining uploads through mapped
    // pools, unsafe while AwaitingReprovision. If the device isn't Healthy we
    // can't drain now — leave the build active; the caller proceeds against a
    // still-partial world (rare device-lost-mid-load; the Q6 recovery re-resolves
    // on the next Healthy tick).
    if (auto* device = rs->GetDevice();
        device && device->GetDeviceHealth() != Rendering::DeviceHealth::Healthy)
        return;

    Editor::HangWatchdogPhase watchdogPhase("SceneBuild.DrainNow");
    const auto tDrain = std::chrono::steady_clock::now();
    m_BuildPump.DrainNow(*m_World, *rs);
    m_BuildPumpCpuMs +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tDrain).count();
    FinishSceneBuild(rs);
}

void SceneDocumentManager::FinishSceneBuild(Engine::Renderer::RenderServices* renderServices)
{
    // The tail runs as one main-thread block (HLOD reconcile, structure-change
    // fan-out incl. MissingAssetTracker rescan, hierarchy rebuild) while the
    // frozen "Loading scene N/M" overlay still shows the pump's last counts.
    Editor::HangWatchdogPhase watchdogPhase("SceneBuild.FinishTail");

    const std::filesystem::path documentPath =
        m_BuildDocumentPath.value_or(m_ScenePath.value_or(std::filesystem::path{}));

    if (renderServices)
    {
        // HLOD: reconcile this scene's baked proxy clusters (if any) against the
        // now fully-resolved entities so far static clusters can switch to their
        // merged proxy at range. Keyed by the document identity — a recovered open
        // must resolve the real scene's bake, not one for the backup file.
        ReconcileHlodForScene(documentPath, *renderServices);
        // Sync the recovery poll baseline so a rebuild that preceded this load does
        // not double-reconcile the freshly-reconciled proxies (see PollDeviceRebuild...).
        if (auto* device = renderServices->GetDevice())
            m_LastDeviceRebuildGeneration = device->GetDeviceRebuildGeneration();
    }

    if (m_Notifications)
    {
        EditorChangeNotifications::WorldStructureChangedEvent e{};
        e.world = m_World;
        e.kind = EditorChangeNotifications::ChangeKind::Commit;
        m_Notifications->NotifyWorldStructureChanged(e);
    }

    // The structure event above marks the document dirty, so reset it to the clean baseline.
    // A recovery open is then dirty again, because its state exists only in the backup.
    // A save during the build clears m_BuildOpenAsDirty, so the saved scene stays clean.
    const bool openedDirty = m_BuildOpenAsDirty;
    MarkClean();
    if (openedDirty)
        MarkDirty();

    const double buildS = std::chrono::duration<double>(
                              std::chrono::steady_clock::now() - m_BuildStartTime)
                              .count();
    // Wall-clock spans the frames the budgeted pump waited through; the CPU
    // figure is the work itself. A delta-based reload could only ever skip the
    // second number, so quoting the first would overstate its prize.
    Logger::Log::Info("SceneDocument: loaded '{}' (dirty={}); resolve pump drained "
                      "{} items in {:.1f}s wall, {:.0f}ms main-thread CPU",
                      PathToUtf8(documentPath), openedDirty ? "true" : "false",
                      m_BuildPump.ProcessedItems(), buildS, m_BuildPumpCpuMs);

    m_BuildPump.Reset();
    m_BuildActive = false;
    m_BuildDocumentPath.reset();
    m_BuildOpenAsDirty = false;
}

void SceneDocumentManager::CancelSceneBuild()
{
    // Contract: this MUST run before any World::Clear / scene swap. The pump holds
    // ECS::EntityHandles into the current world; World::Clear restarts entity
    // versions WITHOUT changing the world id, so a leaked handle would silently
    // alias a freshly-seeded entity (an ABA the generational IsValid check cannot
    // catch). All swap sites (OpenSceneFromFile, LoadSceneAdditive, NewSceneUntitled)
    // call this first.
    m_BuildPump.Reset();
    m_BuildActive = false;
    m_BuildDocumentPath.reset();
    m_BuildOpenAsDirty = false;
}

void SceneDocumentManager::ReleaseSceneScopedState(Engine::Renderer::RenderServices* renderServices)
{
    // The pump holds EntityHandles into the outgoing world.
    CancelSceneBuild();

    // Proxy meshes have no release path besides Retire (C7), and the cluster's
    // proxy handles stop meaning anything the moment the world is cleared.
    if (renderServices && m_World)
        renderServices->GetHlodRuntime().Retire(*m_World, renderServices->GetMeshGPURegistry());

    // The spline generators cache handles to their generated entities and retire
    // them on a later sweep, keyed off the spline entity still being present. An
    // incoming scene without that spline makes the whole cached set unvisited, so
    // the sweep retires it — against the NEW world, where World::Clear's version
    // restart has made every stale handle validate against the incoming entity
    // that recycled its index. Same hazard the HLOD retire above answers.
    //
    // This site covers the clears that pass through here, and is NOT the whole
    // guarantee: World::DeserializeWorld clears the world too (play-mode exit,
    // undo snapshot restore) and never reaches this function, so the generators
    // additionally drop their caches when the lifecycle reset generation moves.
    if (m_SceneScopedGeneratorRelease)
        m_SceneScopedGeneratorRelease();

    // A replace-open discards the previous session's zone payload edits, so the
    // incoming scene's zones re-resolve from their .tzone files. A leaked
    // resident payload would keep NeedsSave forever (phantom-dirty document) and
    // the next explicit Save would persist strokes the user chose to discard.
    // The planet's sculpt and modifier layers discard the same way.
    if (auto* terrain = TerrainECS::TerrainService::TryGet())
    {
        terrain->ClearZonePayloads();
        terrain->ResetPlanetSculpt();
    }
}

bool SceneDocumentManager::GetSceneBuildProgress(uint64_t& outProcessed, uint64_t& outTotal) const
{
    if (!m_BuildActive)
        return false;
    outProcessed = static_cast<uint64_t>(m_BuildPump.ProcessedItems());
    outTotal = static_cast<uint64_t>(m_BuildPump.TotalItems());
    return true;
}

void SceneDocumentManager::ReconcileHlodForScene(const std::filesystem::path& scenePath,
                                                 Engine::Renderer::RenderServices& renderServices)
{
    if (!m_World)
        return;

    // WorldTransform is derived (not serialized); on a fresh load no frame has
    // ticked yet, so seed it with one hierarchy pass first — the reconcile gathers
    // member world positions and recomputes the C3 staleness hash from them, and
    // they must match the values the bake stored.
    auto& assetManager = EngineCore::GetInstance().GetAssetManager();
    Hlod::HlodRuntime& hlod = renderServices.GetHlodRuntime();
    const std::filesystem::path hlodFile = Hlod::ResolveHlodCacheFile(assetManager, scenePath);
    if (!hlodFile.empty() && std::filesystem::exists(hlodFile))
    {
        Engine::Renderer::TransformHierarchySystem hierarchy;
        hierarchy.Update(*m_World, 0.0f);
        m_World->ProcessCommands();

        Hlod::ModelResolver modelResolver = [&assetManager](const GUID& guid) -> const ModelAsset* {
            return dynamic_cast<const ModelAsset*>(assetManager.GetAsset(guid).get());
        };
        hlod.ReconcileScene(*m_World, renderServices.GetMeshGPURegistry(), hlodFile,
                            PathToUtf8(scenePath.stem()), modelResolver);
    }
    else
    {
        // No bake for this scene: release any prior scene's proxy meshes.
        hlod.Retire(*m_World, renderServices.GetMeshGPURegistry());
    }
}

void SceneDocumentManager::PollDeviceRebuildAndRecoverHlod()
{
    if (!m_World || !m_ScenePath.has_value())
        return;

    auto* rs = EngineCore::GetInstance().GetRenderServices();
    if (!rs)
        return;
    auto* device = rs->GetDevice();
    if (!device)
        return;

    // Defer until the device is Healthy again — NOT merely AwaitingReprovision.
    // ReconcileScene below calls RegisterSubmesh -> UploadMesh, which writes through
    // MeshGPURegistry's persistently-mapped VMA pools. A rebuild frees those pools and
    // RenderServices::OnDeviceRebuilt does not re-provision the registry — slice 4 does,
    // before rendering resumes. Running the reconcile during AwaitingReprovision is an
    // upload-time use-after-free. The generation poll is preserved inside the helper
    // (it does not consume the generation while suppressed), so recovery fires on the
    // first Healthy tick after re-provision. Extraction-phase pollers (e.g. the eztree
    // package's system) need no equivalent gate: RenderingLoop suppresses that phase
    // until Healthy.
    if (!Engine::Renderer::ShouldRunHealthyGatedDeviceRecovery(
            device->GetDeviceHealth(), device->GetDeviceRebuildGeneration(),
            m_LastDeviceRebuildGeneration))
        return;

    Logger::Log::Warning(
        "Q6 slice 3b: re-reconciling HLOD proxies after device rebuild (scene='{}')",
        PathToUtf8(m_ScenePath->filename()));
    ReconcileHlodForScene(*m_ScenePath, *rs);
}

bool SceneDocumentManager::LoadSceneAdditive(const std::filesystem::path& scenePath)
{
    if (!m_World)
        return false;

    if (m_History)
        m_History->CommitPendingEdit();
    const auto before = m_History ? m_World->SerializeWorld() : std::vector<uint8_t>{};

    // Additive load resolves synchronously below (ResolveModelMeshRenderers picks
    // up everything still unresolved); drop any deferred replace-open build first
    // so its pump doesn't keep touching a world this load is mutating underneath.
    CancelSceneBuild();

    Scene::EnsureTerrainSceneSchemasRegistered();
    Scene::EnsureTerrainGrassSceneSchemasRegistered();

    auto& am = EngineCore::GetInstance().GetAssetManager();
    Scene::AssetManagerSceneResolver resolver(am, EngineCore::GetInstance().GetResolvedAssetRoot(),
                                              Scene::AssetManagerSceneResolver::UnknownFile::Register);
    const Scene::SceneReadOptions readOptions{.AssetResolver = &resolver,
                                              .AssetRootOverride = resolver.GetAssetRoot(),
                                              .ProjectRoot = EngineCore::GetInstance().GetWorkspaceRoot()};
    Scene::SceneEngineEmbedMaterializer embedMat(am);

    const Scene::SceneInstantiateOptions instantiateOptions{.ClearWorldFirst = false, .EmbedMaterializer = &embedMat};
    const Scene::SceneReadResult read = Scene::ReadSceneDocument(scenePath, readOptions);
    if (!read)
    {
        // The read checks every file before the world is touched, so the world is unchanged.
        RecordLoadFailure(scenePath, scenePath, *read.Error);
        return false;
    }
    Scene::SceneInstantiateResult instantiated = Scene::InstantiateSceneDocument(*m_World, read.Document, instantiateOptions);
    if (!instantiated)
    {
        // An additive load never clears, so the open document survives — but the
        // entities this file did create before aborting are still in the world.
        RecordLoadFailure(scenePath, scenePath, *instantiated.Error);
        RecordAdditiveLoad(before);
        return false;
    }
    Scene::SceneDegradation& degradation = instantiated.Degradation;

    // Additive entities join the world, so they join the next Save — anything this file could not
    // apply is data the document would write back stripped, exactly like the replace case. Merge it
    // in rather than replacing: the record guards what is in the WORLD, not what the last call read.
    // A clean additive therefore leaves a standing record alone; it recovers nothing.
    if (degradation.IsDegraded())
    {
        SceneLoadDegraded merged =
            m_LastLoadDegraded.value_or(SceneLoadDegraded{m_ScenePath.value_or(scenePath), {}});
        merged.Census.skips.insert(merged.Census.skips.end(),
                                   std::make_move_iterator(degradation.skips.begin()),
                                   std::make_move_iterator(degradation.skips.end()));
        Logger::Log::Error("SceneDocument: additive load of '{}' has {} line(s) that did not apply; "
                           "the open document now carries {} in total and Save is guarded.",
                           PathToUtf8(scenePath), degradation.skips.size(), merged.SkippedCount());
        m_LastLoadDegraded = std::move(merged);
        RefreshDisplayNameForDegradation();
    }

    // An additive load restores no outgoing scene and adopts no document
    // identity, so succeeding on top of a cleared-world failure recovers
    // nothing — it only adds entities to the partial load already there. The
    // record and the "(LOAD FAILED)" name are the only things saying so, and
    // clearing them here would put back the impersonation the failure ended.
    if (!m_LastLoadFailure.has_value() || !m_LastLoadFailure->WorldCleared)
    {
        m_LastLoadFailure.reset();
        m_DisplaySceneName = PathToUtf8(scenePath.filename());
    }

    // Resolve model asset GUIDs to GPU mesh handles for entities loaded from the scene file.
    if (auto* rs = EngineCore::GetInstance().GetRenderServices())
    {
        Engine::Renderer::ResolveModelMeshRenderers(*m_World, *rs);
        // Register any standalone .material assets referenced by entities so the
        // renderer doesn't skip meshes whose material isn't yet in the registry
        // (model-embedded materials are already registered above).
        Engine::Renderer::ResolveStandaloneMaterials(*m_World, *rs);
    }

    m_PendingHierarchyUiFromLoad.reset();
    m_PendingEditorCameraFromLoad.reset();

    RecordAdditiveLoad(before);
    return true;
}

void SceneDocumentManager::RecordAdditiveLoad(const std::vector<uint8_t>& before)
{
    if (!m_History)
    {
        MarkDirty();
        NotifyWorldStructure(m_Notifications, m_World);
        return;
    }
    auto after = m_World->SerializeWorld();
    if (before == after)
        return;
    m_History->CommitAlreadyApplied(std::make_unique<WorldSnapshotCommand>(
        "Open Scene Additive", m_World, m_Notifications, before, std::move(after)),
        [this]() {
            MarkDirty();
            NotifyWorldStructure(m_Notifications, m_World);
        });
}

void SceneDocumentManager::NewSceneUntitled(Engine::Renderer::RenderServices* renderServices)
{
    ReleaseSceneScopedState(renderServices);

    if (m_World)
    {
        m_World->Clear();
        m_World->ProcessCommands();
        SeedDefaultSceneEntities(*m_World, renderServices);
    }
    m_ScenePath.reset();
    m_BackupOwnerId = GUID::Generate().ToString();
    m_PathOpenedFromDisk.reset();
    m_DisplaySceneName.reset();
    m_LastLoadFailure.reset(); // this world is now a new scene, not a failed one
    m_PartialLoadDocument.reset();
    m_LastLoadDegraded.reset();
    m_ZoneStagingLedger = {};

    m_PendingHierarchyUiFromLoad = SceneHierarchyUiFromFile{};
    m_PendingEditorCameraFromLoad = SceneEditorCameraFromFile{};

    if (m_Notifications)
    {
        EditorChangeNotifications::WorldStructureChangedEvent e{};
        e.world = m_World;
        e.kind = EditorChangeNotifications::ChangeKind::Commit;
        m_Notifications->NotifyWorldStructureChanged(e);
    }

    MarkClean();
}

void SceneDocumentManager::SetPlayModeProbe(std::function<bool()> isNotEditing)
{
    m_PlayModeProbe = std::move(isNotEditing);
}

bool SceneDocumentManager::IsSaveBlockedByPlayMode() const
{
    return m_PlayModeProbe && m_PlayModeProbe();
}

std::string SceneDocumentManager::DescribeSaveRefusal(const std::filesystem::path& targetPath,
                                                      DegradedSavePolicy policy) const
{
    // Play mode is asked first and answers absolutely. SaveAnyway is the user confirming a
    // DEGRADED overwrite; it is not, and must never become, a way to write a simulated world
    // over the authored one — that write has no confirmed form.
    if (IsSaveBlockedByPlayMode())
        return kSaveBlockedDuringPlayMessage;
    if (!IsSceneFilePath(targetPath))
        return SceneFileNameRefusal(targetPath);
    if (WouldRefuseDegradedOverwrite(targetPath, policy))
        return DescribeDegradedRefusal(targetPath);
    return {};
}

// The single refusal both write paths take, so a site cannot acquire one guard and miss the other.
bool SceneDocumentManager::RefuseSaveWrite(const std::filesystem::path& targetPath,
                                           DegradedSavePolicy policy) const
{
    const std::string reason = DescribeSaveRefusal(targetPath, policy);
    if (reason.empty())
        return false;
    Logger::Log::Error("SceneDocument: {}", reason);
    return true;
}

// The user's words for a save that stopped before its file was written.
static std::string DescribeStoppedSave(const std::filesystem::path& scenePath, std::string_view step,
                                       std::string_view why)
{
    return std::format("'{}' was not saved: the step '{}' failed: {}. The file on disk is as it was, and the "
                       "scene keeps its unsaved changes; fix the cause and save again.",
                       PathToUtf8(scenePath), step, why);
}

// Called only from inside a catch block. A save step that throws ends the save here, not the
// Editor: before the write the scene stays unsaved and its old file whole; after it the scene is saved.
bool SceneDocumentManager::ReportThrownSaveStep(const std::filesystem::path& scenePath, const SaveProgress& progress)
{
    std::string why = "an exception that is not a std::exception";
    try
    {
        throw;
    }
    catch (const std::exception& e)
    {
        why = e.what();
    }
    catch (...)
    {
    }
    if (progress.SceneWritten)
    {
        Logger::Log::Error("SceneDocument: '{}' was saved, but the step '{}' after the write failed: {}",
                           PathToUtf8(scenePath), progress.Step, why);
        return true;
    }
    m_LastSaveFailure = DescribeStoppedSave(scenePath, progress.Step, why);
    Logger::Log::Error("SceneDocument: {}", *m_LastSaveFailure);
    return false;
}

bool SceneDocumentManager::Save(DegradedSavePolicy degradedPolicy)
{
    m_LastSaveFailure.reset();
    m_LastSaveWarnings.clear();
    m_LastSaveNotice.reset();
    SaveProgress progress;
    try
    {
        return SaveSteps(degradedPolicy, progress);
    }
    catch (...)
    {
        return ReportThrownSaveStep(m_ScenePath.value_or(std::filesystem::path{}), progress);
    }
}

bool SceneDocumentManager::SaveAs(const std::filesystem::path& scenePath, DegradedSavePolicy degradedPolicy)
{
    m_LastSaveFailure.reset();
    m_LastSaveWarnings.clear();
    m_LastSaveNotice.reset();
    SaveProgress progress;
    try
    {
        return SaveAsSteps(scenePath, degradedPolicy, progress);
    }
    catch (...)
    {
        return ReportThrownSaveStep(scenePath, progress);
    }
}

SceneBackupWrite SceneDocumentManager::SaveBackupCopy()
{
    m_LastSaveFailure.reset();
    SaveProgress progress;
    try
    {
        return SaveBackupCopySteps(progress);
    }
    catch (...)
    {
        // The backup is the last write of its function, so a throw always comes before it.
        ReportThrownSaveStep(m_ScenePath.has_value() ? SceneBackupPathFor(*m_ScenePath) : std::filesystem::path{},
                             progress);
        return SceneBackupWrite::Failed;
    }
}

bool SceneDocumentManager::SaveSteps(DegradedSavePolicy degradedPolicy, SaveProgress& progress)
{
    progress.Step = "commit pending edit";
    if (m_History)
        m_History->CommitPendingEdit();
    if (!m_World)
        return false;
    if (!m_ScenePath.has_value())
        return false;
    // Before ANY sidecar is flushed: the zone/sculpt/material-library writes below are themselves
    // destructive, so a refusal that happened after them would still have modified the project.
    progress.Step = "save checks";
    if (RefuseSaveWrite(*m_ScenePath, degradedPolicy))
        return false;

    progress.Step = "asset resolver";
    Scene::SceneWriteOptions opts{};
    auto& am = EngineCore::GetInstance().GetAssetManager();
    auto& reg = am.GetRegistry();
    Scene::AssetManagerSceneResolver resolver(am, EngineCore::GetInstance().GetResolvedAssetRoot(),
                                              Scene::AssetManagerSceneResolver::UnknownFile::Register);
    opts.assetResolver = &resolver;
    opts.assetRootOverride = resolver.GetAssetRoot();
    Scene::SceneHierarchyUi hierarchySnap{};
    const Scene::SceneHierarchyUi* hierarchyPtr = nullptr;
    if (m_HierarchyUiCaptureForSave)
    {
        progress.Step = "hierarchy state capture";
        hierarchySnap = m_HierarchyUiCaptureForSave();
        hierarchyPtr = &hierarchySnap;
    }
    opts.hierarchyUi = hierarchyPtr;
    Scene::SceneEditorCamera cameraSnap{};
    const Scene::SceneEditorCamera* cameraPtr = nullptr;
    if (m_EditorCameraCaptureForSave)
    {
        progress.Step = "editor camera capture";
        cameraSnap = m_EditorCameraCaptureForSave();
        cameraPtr = &cameraSnap;
    }
    opts.editorCamera = cameraPtr;
    const bool ownsBackupFolder = ClaimBackupFolder(*m_ScenePath);
    // Persist brush-authored terrain zone payloads (+ swap their refs to the file-backed GUIDs)
    // before the scene captures them.
    if (auto* terrain = TerrainECS::TerrainService::TryGet())
    {
        progress.Step = "terrain zone payloads";
        Editor::FlushDirtyZonePayloads(*m_World, *m_ScenePath, reg, *terrain,
                                       Editor::ZonePayloadFlushMode::SaveMintAndSwap,
                                       &m_ZoneStagingLedger);
        Editor::FlushPlanetHeightLayer(*m_World, *m_ScenePath, reg, *terrain,
                                       Editor::ZonePayloadFlushMode::SaveMintAndSwap, &m_ZoneStagingLedger,
                                       m_Notifications);
    }
    // A terrain authored before material libraries existed gains one here, minted from the
    // per-layer fields it already shades with, so the scene captures the reference below. Same
    // mint-and-swap contract as the payloads above; a terrain that already binds one is untouched.
    progress.Step = "terrain material library mint";
    Editor::MintMissingTerrainMaterialLibraries(*m_World, *m_ScenePath,
                                                EngineCore::GetInstance().GetAssetManager());
    // Baked navigation tiles go beside the scene, and their reference into it.
    progress.Step = "navigation data";
    const Editor::NavigationBakedDataSaveReport navigationSave =
        Editor::WriteNavigationBakedDataForSave(*m_World, *m_ScenePath, EngineCore::GetInstance().GetAssetManager());
    if (!navigationSave.FailureNoticeMarkdown.empty())
        m_LastSaveWarnings.push_back(
            {navigationSave.FailureNoticeMarkdown, navigationSave.FailureNoticeBeforeActionMarkdown});
    if (!navigationSave.PassiveNotice.empty())
        m_LastSaveNotice = navigationSave.PassiveNotice;
    // Announced before the file is touched: a file watcher can report the save landing
    // before this thread gets to, and the announcement is what marks that report as this
    // write arriving rather than as a second change.
    progress.Step = "scene file write";
    auto sceneWrite = EngineCore::GetInstance().GetAssetManager().ExpectWrite(*m_ScenePath);
    const Scene::SceneIOResult written = Scene::WriteSceneFile(*m_World, *m_ScenePath, opts);
    if (!written)
    {
        LogSaveFailure(*m_ScenePath, *written.Error);
        m_LastSaveFailure = DescribeStoppedSave(*m_ScenePath, progress.Step, written.Error->message);
        return false;
    }
    progress.SceneWritten = true;
    progress.Step = "bookkeeping after the write";
    m_LastSaveLinesLeftOut = written.LinesLeftOut;
    m_LinesLeftOutLog.OnDocumentSaved(*m_ScenePath, *m_World, written.LinesLeftOut);

    // The user accepted this overwrite, and the file on disk is now a faithful copy of the world.
    // Whatever could not be read is either back in the file verbatim or gone by consent — either
    // way there is nothing left for the guard to protect, so it must stop asking.
    m_LastLoadDegraded.reset();
    RefreshDisplayNameForDegradation();

    MarkClean();
    if (ownsBackupFolder)
        RemoveAutosaveBackupOf(*m_ScenePath);

    // Report our own write: this is the change drive, so the asset's registry metadata
    // never lags the file just produced, on any host.
    sceneWrite.Report(*m_ScenePath);
    Editor::AssignSavedSceneToTerrains(*m_World, m_ScenePath, *m_ScenePath, reg);

    // Wake the VCS poll so the panel reflects the saved scene on the next
    // tick instead of waiting up to one polling interval.
    if (auto* vcs = Editor::EditorVcsProviderRegistry::Get().ActiveIntegration())
        vcs->RefreshStatus();

    return true;
}

bool SceneDocumentManager::SaveAsSteps(const std::filesystem::path& scenePath, DegradedSavePolicy degradedPolicy,
                                       SaveProgress& progress)
{
    progress.Step = "commit pending edit";
    if (m_History)
        m_History->CommitPendingEdit();
    if (!m_World)
        return false;
    // Save As to a DIFFERENT path is the sanctioned escape for a degraded document: the source file
    // survives untouched, so there is nothing to guard. Targeting the document's own path is a Save
    // wearing a different name — the debug server can ask for exactly that — and takes the guard.
    //
    // The play-mode half of this refusal has no such escape, and DescribeSaveRefusal applies it to
    // every target: Save As adopts the new path as the document identity, so a play-time snapshot
    // would leave the document naming the snapshot once play restores the authored world, and the
    // terrain mint-and-swap below would rewrite zone payload refs that play mode holds a pre-play
    // snapshot of.
    progress.Step = "save checks";
    if (RefuseSaveWrite(scenePath, degradedPolicy))
        return false;

    // Announced before the target is touched: a file watcher can report the write landing
    // before this thread gets to, and the announcement marks that report as this write.
    progress.Step = "asset resolver";
    auto sceneWrite = EngineCore::GetInstance().GetAssetManager().ExpectWrite(scenePath);

    Scene::SceneWriteOptions opts{};
    auto& am = EngineCore::GetInstance().GetAssetManager();
    auto& reg = am.GetRegistry();
    Scene::AssetManagerSceneResolver resolver(am, EngineCore::GetInstance().GetResolvedAssetRoot(),
                                              Scene::AssetManagerSceneResolver::UnknownFile::Register);
    opts.assetResolver = &resolver;
    opts.assetRootOverride = resolver.GetAssetRoot();
    Scene::SceneHierarchyUi hierarchySnap{};
    const Scene::SceneHierarchyUi* hierarchyPtr = nullptr;
    if (m_HierarchyUiCaptureForSave)
    {
        progress.Step = "hierarchy state capture";
        hierarchySnap = m_HierarchyUiCaptureForSave();
        hierarchyPtr = &hierarchySnap;
    }
    opts.hierarchyUi = hierarchyPtr;
    Scene::SceneEditorCamera cameraSnap{};
    const Scene::SceneEditorCamera* cameraPtr = nullptr;
    if (m_EditorCameraCaptureForSave)
    {
        progress.Step = "editor camera capture";
        cameraSnap = m_EditorCameraCaptureForSave();
        cameraPtr = &cameraSnap;
    }
    opts.editorCamera = cameraPtr;
    const bool ownsBackupFolder = ClaimBackupFolder(scenePath);
    const bool ownsPreviousBackupFolder = !m_ScenePath.has_value() || ClaimBackupFolder(*m_ScenePath);
    if (auto* terrain = TerrainECS::TerrainService::TryGet())
    {
        progress.Step = "terrain zone payloads";
        Editor::FlushDirtyZonePayloads(*m_World, scenePath, reg, *terrain,
                                       Editor::ZonePayloadFlushMode::SaveMintAndSwap,
                                       &m_ZoneStagingLedger);
        Editor::FlushPlanetHeightLayer(*m_World, scenePath, reg, *terrain,
                                       Editor::ZonePayloadFlushMode::SaveMintAndSwap, &m_ZoneStagingLedger,
                                       m_Notifications);
    }
    progress.Step = "terrain material library mint";
    Editor::MintMissingTerrainMaterialLibraries(*m_World, scenePath,
                                                EngineCore::GetInstance().GetAssetManager());
    progress.Step = "navigation data";
    const Editor::NavigationBakedDataSaveReport navigationSave =
        Editor::WriteNavigationBakedDataForSave(*m_World, scenePath, EngineCore::GetInstance().GetAssetManager());
    if (!navigationSave.FailureNoticeMarkdown.empty())
        m_LastSaveWarnings.push_back(
            {navigationSave.FailureNoticeMarkdown, navigationSave.FailureNoticeBeforeActionMarkdown});
    if (!navigationSave.PassiveNotice.empty())
        m_LastSaveNotice = navigationSave.PassiveNotice;

    // The new file keeps the comments, includes, resources and embeds of the scene it is saved from.
    // They go through the one atomic write, so the target is its old file or the new one.
    progress.Step = "scene file write";
    if (m_ScenePath.has_value())
        opts.preserveFrom = *m_ScenePath;
    const Scene::SceneIOResult written = Scene::WriteSceneFile(*m_World, scenePath, opts);
    if (!written)
    {
        LogSaveFailure(scenePath, *written.Error);
        m_LastSaveFailure = DescribeStoppedSave(scenePath, progress.Step, written.Error->message);
        return false;
    }
    progress.SceneWritten = true;
    progress.Step = "bookkeeping after the write";
    m_LastSaveLinesLeftOut = written.LinesLeftOut;
    m_LinesLeftOutLog.OnDocumentSaved(scenePath, *m_World, written.LinesLeftOut);

    const std::optional<std::filesystem::path> previousScenePath = m_ScenePath;
    m_ScenePath = scenePath;
    m_DisplaySceneName = PathToUtf8(scenePath.filename());
    // Save As is how a user adopts a half-loaded world deliberately, under a name
    // they chose. Once it is on disk it is a document again, not a failed load.
    m_LastLoadFailure.reset();
    m_PartialLoadDocument.reset();
    // Whatever this world is, the file now on disk is a faithful copy of it, so the document and its
    // source agree again and there is nothing left for the guard to protect.
    m_LastLoadDegraded.reset();
    MarkClean();
    // After a Save As to a new path the saved file also holds the work of the scene the document came
    // from, so that scene's backups go too.
    if (ownsBackupFolder)
        RemoveAutosaveBackupOf(scenePath);
    if (ownsPreviousBackupFolder && previousScenePath.has_value() && !previousScenePath->empty()
        && SceneBackupFolderFor(*previousScenePath) != SceneBackupFolderFor(scenePath))
        DiscardSceneBackups(ScanForSceneRecovery(*previousScenePath));

    // Report our own write: without it the scene just authored has no registry identity
    // until something else scans for it.
    sceneWrite.Report(scenePath);
    Editor::AssignSavedSceneToTerrains(*m_World, previousScenePath, scenePath, reg);

    // Wake the VCS poll: a new file appeared (or the target was overwritten)
    // and the panel should reflect it on the next tick.
    if (auto* vcs = Editor::EditorVcsProviderRegistry::Get().ActiveIntegration())
        vcs->RefreshStatus();

    return true;
}

SceneBackupWrite SceneDocumentManager::SaveBackupCopySteps(SaveProgress& progress)
{
    progress.Step = "backup checks";
    if (!m_World || !m_ScenePath.has_value())
        return SceneBackupWrite::Skipped;

    // Autosave is unattended, so it can never ask. It still backs up a degraded scene whose text was
    // fully preserved — that backup round-trips and crash protection is worth keeping — but it will
    // not write one that DROPS data, because crash recovery would later restore that stripped file
    // as though it were the user's work.
    if (m_LastLoadDegraded.has_value())
    {
        for (const Scene::SceneDegradation::Skip& skip : m_LastLoadDegraded->Census.skips)
        {
            if (!skip.preserved && Scene::SkipIsOutstanding(*m_World, skip))
                return SceneBackupWrite::Skipped;
        }
    }

    auto& am = EngineCore::GetInstance().GetAssetManager();
    auto& reg = am.GetRegistry();

    // Only an explicit Save writes the live payload files. The timer stages them in the scene's backup folder,
    // once per stroke (the ledger), until the recovery prompt restores or discards them.
    if (!ClaimBackupFolder(*m_ScenePath))
        return SceneBackupWrite::Failed;
    uint32_t stagedPayloads = 0;
    if (auto* terrain = TerrainECS::TerrainService::TryGet())
    {
        progress.Step = "terrain zone payload staging";
        stagedPayloads = Editor::FlushDirtyZonePayloads(
            *m_World, *m_ScenePath, reg, *terrain,
            Editor::ZonePayloadFlushMode::BackupExistingOnly, &m_ZoneStagingLedger);
        stagedPayloads += Editor::FlushPlanetHeightLayer(*m_World, *m_ScenePath, reg, *terrain,
                                                         Editor::ZonePayloadFlushMode::BackupExistingOnly,
                                                         &m_ZoneStagingLedger, m_Notifications);
    }

    // Only write the backup scene when there is unsaved work to protect. An
    // unconditional rewrite would leave a "newer than the scene" backup after
    // every idle interval, turning a crash in a clean session into a spurious
    // recovery prompt on the next open.
    if (!m_Dirty && stagedPayloads == 0)
        return SceneBackupWrite::Skipped;

    const std::filesystem::path& src = *m_ScenePath;
    const std::filesystem::path backupPath = SceneBackupPathFor(src);

    std::error_code ec;
    // A file at the backup name that is not this scene's backup is kept: the caller tells the user.
    if (std::filesystem::exists(backupPath, ec) && !IsSceneBackupOf(backupPath, src))
        return SceneBackupWrite::RefusedNameTaken;
    if (!RecordSceneInBackupManifest(src, m_BackupOwnerId))
        return SceneBackupWrite::Failed;

    progress.Step = "asset resolver";
    Scene::SceneWriteOptions opts{};
    Scene::AssetManagerSceneResolver resolver(am, EngineCore::GetInstance().GetResolvedAssetRoot(),
                                              Scene::AssetManagerSceneResolver::UnknownFile::Register);
    opts.assetResolver = &resolver;
    opts.assetRootOverride = resolver.GetAssetRoot();
    opts.preserveFrom = src;
    Scene::SceneHierarchyUi hierarchySnap{};
    const Scene::SceneHierarchyUi* hierarchyPtr = nullptr;
    if (m_HierarchyUiCaptureForSave)
    {
        progress.Step = "hierarchy state capture";
        hierarchySnap = m_HierarchyUiCaptureForSave();
        hierarchyPtr = &hierarchySnap;
    }
    opts.hierarchyUi = hierarchyPtr;
    Scene::SceneEditorCamera cameraSnap{};
    const Scene::SceneEditorCamera* cameraPtr = nullptr;
    if (m_EditorCameraCaptureForSave)
    {
        progress.Step = "editor camera capture";
        cameraSnap = m_EditorCameraCaptureForSave();
        cameraPtr = &cameraSnap;
    }
    progress.Step = "backup file write";
    opts.editorCamera = cameraPtr;
    opts.backupOf = SceneBackupIdentityFor(src);
    const Scene::SceneIOResult written = Scene::WriteSceneFile(*m_World, backupPath, opts);
    if (!written)
    {
        LogSaveFailure(backupPath, *written.Error);
        return SceneBackupWrite::Failed;
    }
    return SceneBackupWrite::Written;
}

SceneWorldSnapshot SceneDocumentManager::CaptureWorldSnapshot() const
{
    if (!m_World)
        return {};
    return {.World = m_World->SerializeWorld(), .UntrackedDirty = m_UntrackedDirty};
}

bool SceneDocumentManager::ApplyWorldSnapshot(const SceneWorldSnapshot& snapshot)
{
    if (!m_World)
        return false;
    m_World->DeserializeWorld(snapshot.World);
    m_World->ProcessCommands();
    m_UntrackedDirty = snapshot.UntrackedDirty;
    RefreshDirtyState();
    return true;
}

void SceneDocumentManager::Unsubscribe()
{
    if (m_Notifications)
    {
        if (m_SubComponent)
            m_Notifications->Unsubscribe(m_SubComponent);
        if (m_SubStructure)
            m_Notifications->Unsubscribe(m_SubStructure);
    }
    m_SubComponent = {};
    m_SubStructure = {};
}

void SceneDocumentManager::Subscribe()
{
    if (!m_Notifications)
        return;

    m_SubComponent = m_Notifications->SubscribeComponentChanged(
        [this](const EditorChangeNotifications::ComponentChangedEvent& event)
        {
            if (!m_World || event.world != m_World)
                return;
            if (event.kind == EditorChangeNotifications::ChangeKind::InspectorRebuild)
                return;
            if (event.Untracked)
                m_UntrackedDirty = true;
            MarkDirty();
        });

    m_SubStructure = m_Notifications->SubscribeWorldStructureChanged(
        [this](const EditorChangeNotifications::WorldStructureChangedEvent& event) { OnWorldStructureChanged(event); });
}

void SceneDocumentManager::OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& event)
{
    if (!m_World || event.world != m_World)
        return;
    if (event.kind == EditorChangeNotifications::ChangeKind::InspectorRebuild)
        return;
    // Play and Stop are no edit of the scene: Stop restores the scene as it was before Play.
    if (event.change == EditorChangeNotifications::StructureChange::PlayBegan ||
        event.change == EditorChangeNotifications::StructureChange::PlayEnded)
        return;
    MarkDirty();
}

} // namespace GameEngine::Editor
