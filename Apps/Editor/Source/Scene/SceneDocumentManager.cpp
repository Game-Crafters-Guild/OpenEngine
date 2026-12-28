#include "Scene/SceneDocumentManager.h"

#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/History/HistoryMutationScope.h"
#include "UndoRedo/UndoRedoService.h"
#include "Scene/WorldSnapshotCommand.h"
#include "Scene/SceneWorldSnapshot.h"

#include "Diagnostics/MainThreadHangWatchdog.h"
#include "Scene/DefaultSceneEntities.h"

#include "AssetCore/AssetEvents.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Assets/HlodBakeDriver.h"
#include "Assets/ModelAsset.h"
#include "Core/Engine.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Engine/Rendering/DeviceLostEcsRecovery.h"
#include "Engine/Rendering/HlodRuntime.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/RenderServices.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Navigation/NavigationBakedDataSave.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneTextDifference.h"
#include "Scene/ScenePayloadRoot.h"
#include "Scene/SceneEngineEmbedMaterializer.h"
#include "Terrain/Planet/PlanetHeightLayerSaver.h"
#include "Terrain/TerrainMaterialLibraryMint.h"
#include "Terrain/TerrainZonePayloadSaver.h"
#include "TerrainECS/Scene/TerrainSceneSchemas.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainGrass/Scene/TerrainGrassSceneSchemas.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "VCSIntegration/IVCSIntegration.h"

#include "ECS/World.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
// One line of a scene text for the log. A baked value can be megabytes long.
std::string QuoteSceneLine(const std::string& line)
{
    constexpr std::size_t kMostBytes = 160;
    if (line.empty())
        return "no such line";
    return std::format("'{}{}'", Utf8Prefix(line, kMostBytes), line.size() > kMostBytes ? "..." : "");
}

void LogUnreportedChange(const std::string& scene, const Scene::SceneTextDifference& difference)
{
    if (!difference.NoSave.empty())
    {
        Logger::Log::Warning("SceneDocument: the changed file of '{}' does not load by itself, because the editor cannot compare "
                             "the open scene with its last version: {}",
                             scene, difference.NoSave);
        return;
    }
    Logger::Log::Warning("SceneDocument: the changed file of '{}' does not load by itself, because the open scene changed "
                         "without an edit. The first difference is in {}: the last version of the file has {}, and the open "
                         "scene has {}. Save As keeps the open scene, and Reload takes the changed file.",
                         scene, difference.Section, QuoteSceneLine(difference.LineInFile),
                         QuoteSceneLine(difference.LineInSave));
}
} // namespace

struct SceneDocumentManager::FileReports
{
    std::mutex Mutex;
    std::vector<std::vector<AssetRename>> Moved; // one element for each report
    std::atomic<bool> SceneFileChanged = false;
    std::atomic<bool> AssetFileChanged = false; // a file of any type
};

class SceneDocumentManager::SaveScope
{
public:
    explicit SaveScope(SceneDocumentManager& document) : m_Document(document) { m_Document.m_IsSaving = true; }
    ~SaveScope() { m_Document.m_IsSaving = false; }
    SaveScope(const SaveScope&) = delete;
    SaveScope& operator=(const SaveScope&) = delete;

private:
    SceneDocumentManager& m_Document;
};

SceneDocumentManager::SceneDocumentManager()
    : m_BackupOwnerId(GUID::Generate().ToString()), m_FileReports(std::make_shared<FileReports>())
{
}

SceneDocumentManager::~SceneDocumentManager()
{
    UnsubscribeFromFileReports();
    Unsubscribe();
}

void SceneDocumentManager::SetWorld(ECS::World* world)
{
    m_World = world;
    SubscribeToFileReports();
}

void SceneDocumentManager::SubscribeToFileReports()
{
    UnsubscribeFromFileReports();
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
        return;
    m_AssetsRenamed = assets->AssetsRenamed.Subscribe(
        [this, reports = m_FileReports](std::span<const AssetRename> renamed)
        {
            {
                std::lock_guard<std::mutex> lock(reports->Mutex);
                reports->Moved.emplace_back(renamed.begin(), renamed.end());
            }
            if (EngineCore::GetInstance().IsMainThread())
                FollowMovedFiles();
        });
    m_SceneFileCallback = assets->GetEventDispatcher().AddCallback(
        [reports = m_FileReports](const AssetEvent& event)
        {
            if (event.EventType == AssetEventType::AssetCreated || event.EventType == AssetEventType::AssetModified)
                reports->AssetFileChanged = true;
            if (event.Type == AssetType::Scene)
                reports->SceneFileChanged = true;
        });
    if (EngineCore::GetInstance().TryGetPrefabLibrary())
        FollowPrefabChanges();
}

void SceneDocumentManager::UnsubscribeFromFileReports()
{
    m_AssetsRenamed.Reset();
    m_PrefabChanging.Reset();
    m_PrefabChanged.Reset();
    if (AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager(); assets && m_SceneFileCallback != 0)
        assets->GetEventDispatcher().RemoveCallback(m_SceneFileCallback);
    m_SceneFileCallback = 0;
}

void SceneDocumentManager::SetUndoRedoService(UndoRedoService* history)
{
    if (m_History != history && m_DirtyRefreshPending)
    {
        m_UntrackedDirty = true;
        m_DirtyRefreshPending = false;
    }
    m_HistoryChanged.Reset();
    m_StepReplayed.Reset();
    m_History = history;
    if (!m_History)
        return;
    m_HistoryChanged = m_History->HistoryChanged().Subscribe([this] { OnHistoryChanged(); });
    m_StepReplayed = m_History->StepReplayed().Subscribe([this] { ResolveReplacedPayloads(); });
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
    ++m_EditCount;
    if (HistoryMutationScope::IsRestoringFor(m_History))
        m_DirtyRefreshPending = true;
    else if (!m_History || !m_History->MarkDocumentChanged(this))
        m_UntrackedDirty = true;
    if (!m_Dirty)
        Logger::Log::Debug("SceneDocumentManager: scene marked dirty");
    m_Dirty = true;
    if (m_BackupState == BackupState::Current)
        m_BackupState = BackupState::Changed;
}

void SceneDocumentManager::MarkClean()
{
    if (m_Dirty)
        Logger::Log::Debug("SceneDocumentManager: scene marked clean");
    m_Dirty = false;
    m_UntrackedDirty = false;
    m_DirtyRefreshPending = false;
    m_BuildOpenAsDirty = false;
    m_FirstFramesLeft = 0;
    if (m_World)
        m_ContentOfFile = Scene::ReadSavedContentMark(*m_World);
    if (m_History)
        m_History->MarkSaved(this, UndoRedoService::RevisionScope::Document);
}

bool SceneDocumentManager::HoldsContentOfFile() const
{
    return m_World && m_ContentOfFile && Scene::ReadSavedContentMark(*m_World) == *m_ContentOfFile;
}

void SceneDocumentManager::KeepContentOfLoadedWorld()
{
    m_ContentOfFile = Scene::ReadSavedContentMark(*m_World);
    m_FirstFramesLeft = kMostFirstFrames;
}

void SceneDocumentManager::FollowFirstFrames(bool isEdited)
{
    if (m_FirstFramesLeft == 0u || m_BuildActive)
        return;
    if (isEdited || !m_World)
    {
        m_FirstFramesLeft = 0;
        return;
    }
    const Scene::SavedContentMark now = Scene::ReadSavedContentMark(*m_World);
    // The load comes in the middle of a frame, so the first call does not close a whole frame.
    const bool isWholeFrame = m_FirstFramesLeft < kMostFirstFrames;
    m_FirstFramesLeft = isWholeFrame && now == m_ContentOfFile ? 0u : m_FirstFramesLeft - 1u;
    m_ContentOfFile = now;
}

bool SceneDocumentManager::HasUnreportedChange()
{
    if (!m_World || !m_ScenePath || HoldsContentOfFile())
        return false;
    Scene::AssetManagerSceneResolver resolver(EngineCore::GetInstance().GetAssetManager(),
                                              EngineCore::GetInstance().GetResolvedAssetRoot(),
                                              Scene::AssetManagerSceneResolver::UnknownFile::Register);
    Scene::SceneWriteOptions options;
    options.assetResolver = &resolver;
    options.assetRootOverride = resolver.GetAssetRoot();
    const std::optional<Scene::SceneTextDifference> difference =
        Scene::FindUnsavedChange(*m_World, *m_ScenePath, m_SceneFileVersion.Text, m_KeptLines, options);
    if (!difference)
        return false;
    LogUnreportedChange(m_DisplaySceneName.value_or("Untitled"), *difference);
    return true;
}

void SceneDocumentManager::FollowPrefabChanges()
{
    m_PrefabChanging = Scene::SubscribePrefabInstancesChanging(
        [this](ECS::World& world)
        {
            if (&world == m_World)
                m_HeldContentBeforePrefab = HoldsContentOfFile();
        });
    m_PrefabChanged = Scene::SubscribePrefabInstancesChanged(
        [this](ECS::World& world)
        {
            if (&world == m_World && std::exchange(m_HeldContentBeforePrefab, false))
                KeepContentOfLoadedWorld();
        });
}

void SceneDocumentManager::RefreshDirtyState()
{
    m_Dirty = m_UntrackedDirty || !m_History || !m_History->IsAtSavedRevision(this);
}

void SceneDocumentManager::OnHistoryChanged()
{
    ++m_EditCount;
    if (!m_History || m_History->HasOpenInteractiveEdit())
        return;
    // A play session has a history of its own, and its planets end with it.
    const bool isEditHistory = !IsSaveBlockedByPlayMode();
    // After Clear, the root of the history is no older state.
    if (isEditHistory && m_History->GetHistoryNodes().empty())
        m_PlanetLayers.ForgetReplaced();
    ResolveReplacedPayloads();
    if (m_World && isEditHistory)
        m_PlanetLayers.Observe(*m_World);
    m_DirtyRefreshPending = false;
    RefreshDirtyState();
}

void SceneDocumentManager::ResolveReplacedPayloads()
{
    auto* terrain = TerrainECS::TerrainService::TryGet();
    if (!terrain || !m_World)
        return;
    if (!m_PayloadMoves.Empty())
        Editor::ResolveReplacedZonePayloads(*m_World, *terrain, m_PayloadMoves);
    terrain->ForgetUndoOfNamedZonePayloads(*m_World);
    // Play has a history of its own, whose states say nothing about the saves before it. A step in an open compound has
    // no state yet: the end of the compound comes here again.
    if (!IsSaveBlockedByPlayMode() && !(m_History && m_History->HasOpenCompound()))
        Editor::ResolveReplacedHeightLayers(*m_World, *terrain, m_PlanetLayers,
                                            m_History ? m_History->GetCurrentNodeId() : 0);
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

bool SceneDocumentManager::ReplaceAutosave(std::span<const UnsavedTerrainStrokes> unsaved)
{
    const std::filesystem::path& scenePath = *m_ScenePath;
    // A deleted planet or zone that an undo brings back is staged again.
    m_ZoneStagingLedger = {};
    // The unsaved strokes go into the folder before the older copies leave it, so a crash here loses none of them.
    bool staged = unsaved.empty();
    if (!staged && RecordSceneInBackupManifest(scenePath, m_BackupOwnerId, m_PlanetLayers.SavedLayersOutside(*m_World),
                                               /*anotherSceneAtPath*/ false, m_SceneFileContent))
    {
        FlushTerrainBackup(ZonePayloadFlushMode::StageBackup);
        staged = !BackupMissesTerrain();
    }
    RemoveSupersededSceneBackup(scenePath, m_WrittenBackup);
    std::vector<std::filesystem::path> kept;
    for (const UnsavedTerrainStrokes& strokes : unsaved)
        kept.push_back(StagedZonePayloadPathFor(scenePath, strokes.Asset, strokes.File));
    RemoveSupersededStagedPayloads(scenePath, kept);
    if (!unsaved.empty())
        RecordBackupAge(!staged);
    return staged;
}

bool SceneDocumentManager::RecordBackupAge(bool older)
{
    const bool ageRecorded = RecordSceneBackupAge(*m_ScenePath, m_BackupOwnerId, older);
    m_BackupState = !older        ? BackupState::Current
                    : ageRecorded ? BackupState::None
                                  : BackupState::Changed;
    return ageRecorded;
}

bool SceneDocumentManager::IsOpenedFromDisk(const std::filesystem::path& scenePath) const
{
    // The identity keys the scene, so another spelling of the opened path is the same scene.
    return m_PathOpenedFromDisk.has_value()
           && EqualsIgnoreCase(SceneBackupIdentityFor(*m_PathOpenedFromDisk), SceneBackupIdentityFor(scenePath));
}

bool SceneDocumentManager::ClaimBackupFolder(const std::filesystem::path& scenePath, bool* manifestDoesNotOpen) const
{
    return ClaimSceneBackupFolder(scenePath, m_BackupOwnerId, IsOpenedFromDisk(scenePath), manifestDoesNotOpen);
}

std::optional<SceneHierarchyUiFromFile> SceneDocumentManager::ConsumeHierarchyUiFromLastDocumentLoad()
{
    std::optional<SceneHierarchyUiFromFile> out = std::move(m_PendingHierarchyUiFromLoad);
    m_PendingHierarchyUiFromLoad.reset();
    return out;
}

void SceneDocumentManager::SetEditorCameraCapture(std::function<Scene::SceneEditorCamera()> capture)
{
    m_EditorCameraCapture = std::move(capture);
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

// "<file>:<line>" of the line that stopped the load, or the file alone when the line is unknown.
static std::string DescribeLoadStop(const SceneLoadFailure& failure)
{
    std::string where = PathToUtf8(failure.ErrorFile.empty() ? failure.DocumentPath : failure.ErrorFile);
    if (!failure.ErrorFile.empty() && failure.ErrorLine > 0)
        where += ":" + std::to_string(failure.ErrorLine);
    return where;
}

// The loader's reason without its last period, for a sentence that goes on or ends with a period of its own.
static std::string DescribeLoadStopReason(const SceneLoadFailure& failure)
{
    std::string why = failure.Message.empty() ? "no error reported" : failure.Message;
    if (why.ends_with('.'))
        why.pop_back();
    return why;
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

    const std::string where = DescribeLoadStop(failure);
    const std::string why = DescribeLoadStopReason(failure);

    std::string state;
    if (failure.WorldCleared)
    {
        // The scene that was open is gone, so no path and no record may name it: a save would write the empty world
        // over its file.
        TakeUntitledDocument();
        state = "The scene before it is closed, and the world is empty.";
    }
    else
    {
        state = (m_ScenePath ? "'" + PathToUtf8(m_ScenePath->filename()) + "'" : std::string("The untitled scene")) +
                " stays open, and the world holds " + FormatCount(failure.EntitiesInWorld, "entity", "entities") + ".";
    }
    Logger::Log::Error("SceneDocument: '{}' failed to load at {}: {}. {}", PathToUtf8(failure.DocumentPath), where,
                       why, state);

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

    Logger::Log::Error("SceneDocument: '{}' loaded with {} line(s) that did not apply. {} The scene is open and "
                       "usable{}.",
                       PathToUtf8(documentPath), census.skips.size(), census.DescribeSave(),
                       census.DroppedCount() > 0 ? "; Save asks before it writes over the file" : "");

    SceneLoadDegraded record{};
    record.DocumentPath = documentPath;
    record.Census = std::move(census);
    m_LastLoadDegraded = std::move(record);
    RefreshDisplayName();
}

void SceneDocumentManager::RefreshDisplayName()
{
    // The title is the one thing the user cannot miss, and a scene that is quietly missing part of
    // itself looks exactly like a healthy one. Mark it for as long as the record stands — the
    // decoration is display-only and never reaches the file or the document path.
    if (!m_ScenePath.has_value())
        return;
    m_DisplaySceneName = PathToUtf8(m_ScenePath->filename());
    if (m_LastLoadDegraded.has_value())
        *m_DisplaySceneName += " (PARTIAL LOAD)";
    if (m_ChangedSceneFile == kMissingAssetFile)
        *m_DisplaySceneName += " (FILE MISSING)";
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

std::size_t SceneDocumentManager::CountLinesThatASaveLoses() const
{
    if (!m_LastLoadDegraded.has_value())
        return 0;
    // Same conservative fallback as above: with no world, every skip stays outstanding, so the
    // guard keeps the answer the load gave it instead of being dropped by an unanswerable question.
    if (!m_World)
        return m_LastLoadDegraded->DroppedCount();
    return Scene::OutstandingSkipCount(*m_World, m_LastLoadDegraded->Census,
                                       Scene::SceneDegradation::SaveEffect::Removes);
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
    // A line that a save writes back needs no answer. A lost one retires only with its entity or component, or when the
    // user discards it, so a scene that would genuinely lose data stays guarded.
    if (CountLinesThatASaveLoses() == 0)
        return false;
    if (policy == DegradedSavePolicy::SaveAnyway)
        return false;
    // Only the file this document was READ from is irreplaceable. Any other target is a copy. One file can have two
    // paths, by the letter case or a link, so the disk decides.
    return m_ScenePath.has_value() && FileSystem::PathAsOnDisk(*m_ScenePath) == FileSystem::PathAsOnDisk(targetPath);
}

std::string SceneDocumentManager::DescribeDegradedRefusal(const std::filesystem::path& targetPath) const
{
    // The OUTSTANDING counts, not the load-time ones: an override the user has already discarded is
    // not something this refusal protects, so counting it would overstate what is at stake.
    // WouldRefuseDegradedOverwrite gates this call on a lost line, so the view is non-empty.
    const std::optional<SceneLoadDegraded> outstanding = GetOutstandingLoadDegraded();
    return std::format("'{}' was not saved: {} line(s) of this file did not apply, and a save over it would not keep "
                       "{} of them. Save under another name, or use Save, which asks before it writes over the file.",
                       PathToUtf8(targetPath),
                       outstanding.has_value() ? outstanding->SkippedCount() : 0,
                       outstanding.has_value() ? outstanding->DroppedCount() : 0);
}

std::optional<std::filesystem::path> SceneDocumentManager::FindSceneThatSaveReplaces() const
{
    if (!m_ScenePath || !m_SceneAtDocumentPath)
        return std::nullopt;
    // A file that the system cannot look at counts as there.
    std::error_code ec;
    std::filesystem::path extended;
    const bool isGone = !std::filesystem::exists(FileSystem::SystemPathOf(*m_ScenePath, extended), ec) && !ec;
    return isGone ? std::nullopt : m_SceneAtDocumentPath;
}

const std::filesystem::path* SceneDocumentManager::GetSceneThatAnUpdatePutHere() const
{
    return m_ScenePath && m_SceneAtDocumentPath && m_IsSceneAtPathFromDatabase ? &*m_SceneAtDocumentPath : nullptr;
}

std::string SceneSaveReplacements::Describe() const
{
    std::vector<std::string> reasons;
    if (OtherScene)
        reasons.push_back(std::format("it would replace another scene: '{}' was renamed to this path",
                                      PathToUtf8(*OtherScene)));
    else if (SceneFile == kUnreadableAssetFile)
        reasons.push_back("this file does not read now, so the editor cannot tell if it changed");
    else if (SceneFile == kMissingAssetFile)
        reasons.push_back("this file was deleted or moved after the editor opened or saved it");
    else if (SceneFile)
        reasons.push_back("this file changed on disk after the editor opened or saved it");
    if (!Terrain.empty())
        reasons.push_back(std::format("another program changed terrain data that it would replace: {}",
                                      DescribeChangedTerrainFiles(Terrain)));
    return Join(reasons, ", and ");
}

bool SceneSaveReplacements::StaysAtSaveAs() const
{
    return std::ranges::all_of(Terrain, &ChangedTerrainFile::StaysAtSaveAs);
}

bool SceneSaveReplacements::NeedsNewFile() const
{
    return OtherScene || SceneFile || std::ranges::any_of(Terrain, &ChangedTerrainFile::StaysAtSaveAs);
}

std::optional<AssetFileContent> SceneDocumentManager::FindChangedSceneFile() const
{
    return m_ScenePath ? FindChangedAssetFile(*m_ScenePath, m_SceneFileContent) : std::nullopt;
}

void SceneDocumentManager::SetSceneFileVersion(std::optional<SceneFileVersion> version)
{
    // Without a version, nobody knows what the file holds: when it is there it counts as changed, and a backup records
    // nothing of it.
    m_SceneFileContent = version ? std::optional(AssetFileContentOf(version->Text)) : std::nullopt;
    m_SceneFileVersion =
        version ? std::move(*version) : SceneFileVersion{{}, std::filesystem::file_time_type::clock::now()};
    m_ChangedSceneFile.reset();
}

std::optional<AssetFileContent> SceneDocumentManager::GetChangedSceneFile()
{
    LookAtSceneFile();
    return m_ScenePath && !m_SceneAtDocumentPath ? m_ChangedSceneFile : std::nullopt;
}

bool SceneDocumentManager::IsSceneFileStill(const AssetFileContent& changed)
{
    if (FindChangedSceneFile() == changed)
        return true;
    m_ChangedSceneFile.reset();
    m_FileReports->SceneFileChanged = true;
    return false;
}

void SceneDocumentManager::LookAtSceneFile()
{
    const bool assetReported =
        m_FileReports->AssetFileChanged.exchange(false) && (m_SceneFileLook.IsActive() || m_ChangedSceneFile);
    if (m_FileReports->SceneFileChanged.exchange(false) || assetReported)
        m_SceneFileLook.Begin();
    // Without a scene file there is no change, and the look ends.
    if (!m_SceneFileLook.IsActive() || !m_SceneFileLook.Update(m_ScenePath.value_or(std::filesystem::path()),
                                                               m_SceneFileContent, m_ChangedSceneFile))
        return;
    RefreshDisplayName();
    // A file that does not read now is looked at again.
    if (m_SceneFileLook.IsActive())
        return;
    ++m_SceneFileLookNumber;
    // The scene and its file agree again, so an earlier version that did not load is no news.
    if (!m_ChangedSceneFile && m_LastLoadFailure && m_LastLoadFailure->DocumentPath == m_ScenePath)
        m_LastLoadFailure.reset();
}

SceneSaveReplacements SceneDocumentManager::FindWhatSaveReplaces(const std::filesystem::path& target)
{
    SceneSaveReplacements replaced;
    if (m_ScenePath && AssetPathKey(target) == AssetPathKey(*m_ScenePath))
    {
        replaced.OtherScene = FindSceneThatSaveReplaces();
        replaced.SceneFile = FindChangedSceneFile();
    }
    const auto* terrain = TerrainECS::TerrainService::TryGet();
    if (!terrain || !m_World)
        return replaced;
    // The save writes the present files, also of a component that was copied before an earlier save.
    ResolveReplacedPayloads();
    const ScenePayloadRoot root(target, m_ScenePath, m_PayloadMoves.FormerZonesFolders());
    const AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    Editor::FindChangedZoneFiles(*m_World, root, registry, *terrain, replaced.Terrain);
    Editor::FindChangedHeightLayerFiles(*m_World, root, registry, *terrain, m_PlanetLayers, replaced.Terrain);
    return replaced;
}

SceneSaveReplacements SceneDocumentManager::TakeWhatSaveReplaces(const std::filesystem::path& target,
                                                                 DegradedSavePolicy policy, SaveProgress& progress)
{
    SceneSaveReplacements replaced = FindWhatSaveReplaces(target);
    if (policy != DegradedSavePolicy::LeaveChangedTerrain)
        return replaced;
    std::ranges::transform(replaced.Terrain, std::back_inserter(progress.TerrainToLeave), &ChangedTerrainFile::Path);
    replaced.Terrain.clear();
    return replaced;
}

std::vector<GUID> SceneDocumentManager::FindTerrainDataSavedInPlace()
{
    const auto* terrain = TerrainECS::TerrainService::TryGet();
    if (!terrain || !m_World)
        return {};
    const ScenePayloadRoot root(m_ScenePath.value_or(std::filesystem::path{}), m_ScenePath,
                                m_PayloadMoves.FormerZonesFolders());
    const AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    std::vector<GUID> data;
    Editor::FindZonePayloadsSavedInPlace(*m_World, root, registry, *terrain, data);
    Editor::FindHeightLayersSavedInPlace(*m_World, root, registry, *terrain, m_PlanetLayers, data);
    return data;
}

bool SceneDocumentManager::OpenSceneReplace(const std::filesystem::path& scenePath)
{
    return OpenSceneFromFile(scenePath, scenePath, /*openAsDirty*/ false);
}

bool SceneDocumentManager::ReloadSceneInPlace()
{
    if (!m_ScenePath)
        return false;
    SceneHierarchyUiFromFile hierarchy;
    if (m_HierarchyUiCaptureForSave)
        hierarchy.Ui = m_HierarchyUiCaptureForSave();
    SceneEditorCameraFromFile camera;
    if (m_EditorCameraCapture)
        camera.Camera = m_EditorCameraCapture();

    if (!OpenSceneFromFile(std::filesystem::path(*m_ScenePath), std::filesystem::path(*m_ScenePath),
                           /*openAsDirty*/ false, /*needsEachFile*/ true))
        return false;
    // The panels take both in a later frame.
    m_PendingHierarchyUiFromLoad = std::move(hierarchy);
    m_PendingEditorCameraFromLoad = std::move(camera);
    return true;
}

bool SceneDocumentManager::OpenSceneRecovered(const std::filesystem::path& backupScenePath,
                                              const std::filesystem::path& scenePath)
{
    // The recovered state exists only in the backup until the user saves it, so
    // the document opens dirty: IsDirty reads the build's flag while the resolve
    // pump runs, and FinishSceneBuild marks it dirty.
    const std::string closedDocument = m_BackupOwnerId;
    if (!OpenSceneFromFile(backupScenePath, scenePath, /*openAsDirty*/ true))
        return false;
    // The person answered for the changes of the closed document before this open. Autosave can have written them again
    // while the question about the backup waited.
    const std::filesystem::path openedFolder = backupScenePath.parent_path();
    DiscardBackupsOfDocument(closedDocument, openedFolder);
    // A kept backup with strokes that wait for a later restore stays whole.
    bool isOwnBackup = backupScenePath == SceneBackupPathFor(scenePath);
    if (IsKeptBackupFolder(openedFolder))
    {
        const SceneRecoveryScan kept = ScanSceneBackupFolder(openedFolder, scenePath);
        isOwnBackup = !HoldsStrokesForLater(kept) && ReturnKeptSceneBackup(kept);
    }
    // The backup stays until a save, also when autosave cannot write a new one. As its owner, this document records
    // when it becomes older than the last changes.
    if (isOwnBackup)
        RecordSceneInBackupManifest(scenePath, m_BackupOwnerId, m_PlanetLayers.SavedLayersOutside(*m_World),
                                    /*anotherSceneAtPath*/ false, m_SceneFileContent);
    Logger::Log::Info("SceneDocument: recovering '{}' from '{}'", PathToUtf8(scenePath),
                      PathToUtf8(backupScenePath.filename()));
    return true;
}

bool SceneDocumentManager::OpenSceneFromFile(const std::filesystem::path& contentPath,
                                             const std::filesystem::path& documentPath,
                                             bool openAsDirty, bool needsEachFile)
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
                                              .ProjectRoot = EngineCore::GetInstance().GetWorkspaceRoot(),
                                              .CopyOf = documentPath};
    Scene::SceneEngineEmbedMaterializer embedMat(am);

    // Before the read of the document: a file that changes during the open then counts as changed.
    std::optional<SceneFileVersion> sceneFile = SceneFileVersion{{}, std::filesystem::file_time_type::clock::now()};
    if (!ReadFileTextShared(documentPath, sceneFile->Text))
        sceneFile.reset();
    const auto tLoad0 = std::chrono::steady_clock::now();
    Editor::HangWatchdogPhase watchdogPhase("SceneLoad.ParseInstantiate");
    const Scene::SceneReadResult read = Scene::ReadSceneDocument(contentPath, readOptions);
    if (!read)
    {
        // The read checks every file before the world is touched, so the outgoing
        // scene and its scene-scoped state stay as they are.
        RecordLoadFailure(documentPath, contentPath, *read.Error);
        return false;
    }
    if (const Scene::SceneIOError* lost = needsEachFile ? Scene::FindLostFile(read.Document) : nullptr)
    {
        RecordLoadFailure(documentPath, contentPath, *lost);
        m_LastLoadFailure->LacksOnlyAFile = true;
        return false;
    }

    // Everything scoped to the outgoing scene dies directly before World::Clear. A scene that is
    // refused before the clear leaves the outgoing scene and that state as they are. The kept lines change there too.
    Scene::KeptSceneLines keptLines =
        Scene::ReadKeptSceneLines(contentPath, &resolver).value_or(Scene::KeptSceneLines{});
    keptLines.File = documentPath;
    const auto replaceScopedState = [this, rs, &keptLines]
    {
        ReleaseSceneScopedState(rs);
        m_KeptLines = std::move(keptLines);
    };
    const Scene::SceneInstantiateOptions instantiateOptions{.ClearWorldFirst = true,
                                                            .BeforeClear = replaceScopedState,
                                                            .EmbedMaterializer = &embedMat};
    Scene::SceneInstantiateResult instantiated = Scene::InstantiateSceneDocument(*m_World, read.Document, instantiateOptions);
    const double loadMs = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - tLoad0)
                              .count();
    if (!instantiated)
    {
        RecordLoadFailure(documentPath, contentPath, *instantiated.Error);
        return false;
    }

    m_LastLoadFailure.reset();
    m_ScenePath = documentPath;
    m_SceneAtDocumentPath.reset();
    m_NameInSceneFile = contentPath == documentPath ? Scene::ReadSceneHeaderName(documentPath) : std::string{};
    m_BackupOwnerId = GUID::Generate().ToString();
    m_WrittenBackup.reset();
    m_PathOpenedFromDisk = documentPath;
    SetSceneFileVersion(std::move(sceneFile));
    m_DisplaySceneName = PathToUtf8(documentPath.filename());
    // After the display name, which this may decorate.
    RecordLoadDegradation(documentPath, std::move(instantiated.Degradation));
    m_ZoneStagingLedger = {};
    m_BackupHoldsUnsavedScene = false;
    m_BackupState = BackupState::None;
    // The unsaved changes went with the closed scene. From here on the mark means a change of this one.
    MarkClean();
    // The planets of a backup count as planets of the scene on the disk too. A mark too many gives a planet a new
    // file, or leaves out the autosave of a planet of a subscene, and a mark too few loses a saved sculpt.
    m_PlanetLayers.ObserveSaved(*m_World);
    if (openAsDirty)
        m_PlanetLayers.AddSavedOfUnknownPlanets(ReadSavedLayers(contentPath.parent_path(), documentPath));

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
        GiveSceneViewToBuild();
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
    GiveSceneViewToBuild();
    m_BuildPump.StepBudgeted(*m_World, *rs, budget);
    m_BuildPumpCpuMs +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStep).count();

    if (m_BuildPump.IsComplete())
        FinishSceneBuild(rs);
}

void SceneDocumentManager::GiveSceneViewToBuild()
{
    // Until the Scene View takes the camera of the opened file, it still stands where the last scene was seen from.
    if (m_PendingEditorCameraFromLoad && m_PendingEditorCameraFromLoad->Camera)
        m_BuildPump.SetViewPoint(m_PendingEditorCameraFromLoad->Camera->Position);
    else if (m_EditorCameraCapture)
        m_BuildPump.SetViewPoint(m_EditorCameraCapture().Position);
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
    const bool changedDuringBuild = m_Dirty;
    const bool changedOutsideHistory = m_UntrackedDirty;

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

    // The structure event above marks the document dirty, so reset it, but keep the mark of a change during the build.
    // The undo of a recorded change still takes its mark back.
    // A recovery open is dirty in any case, because its state exists only in the backup.
    // A save during the build clears m_BuildOpenAsDirty, so the saved scene stays clean.
    const bool openedDirty = m_BuildOpenAsDirty;
    if (changedDuringBuild)
        m_UntrackedDirty = changedOutsideHistory;
    else
    {
        MarkClean();
        if (m_World)
            KeepContentOfLoadedWorld();
    }
    if (openedDirty)
    {
        MarkDirty();
        m_BackupState = changedDuringBuild ? BackupState::Changed : BackupState::Current;
    }

    const double buildS = std::chrono::duration<double>(
                              std::chrono::steady_clock::now() - m_BuildStartTime)
                              .count();
    // Wall-clock spans the frames the budgeted pump waited through; the CPU
    // figure is the work itself. A delta-based reload could only ever skip the
    // second number, so quoting the first would overstate its prize.
    Logger::Log::Info("SceneDocument: loaded '{}' (dirty={}); resolve pump drained "
                      "{} items in {:.1f}s wall, {:.0f}ms main-thread CPU",
                      PathToUtf8(documentPath), m_Dirty ? "true" : "false",
                      m_BuildPump.ProcessedItems(), buildS, m_BuildPumpCpuMs);

    m_BuildPump.Reset();
    m_BuildActive = false;
    m_BuildDocumentPath.reset();
    m_BuildOpenAsDirty = false;
}

void SceneDocumentManager::CancelSceneBuild()
{
    // Contract: this MUST run before any World::Clear / scene swap. The pump holds
    // ECS::EntityHandles into the current world; World::Clear can restart entity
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
    // the sweep retires it — against the NEW world, where a version restart
    // in World::Clear can make every stale handle validate against the incoming entity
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
    // The history that could bring back a replaced payload reference belongs to the outgoing scene.
    m_PayloadMoves = {};
    m_PlanetLayers = {};
    m_NamedWithoutBackup.clear();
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
    const auto before = m_History ? StepCapture(*m_World).WholeWorld() : std::vector<uint8_t>{};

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
        // A failed additive load leaves none of its entities, so there is nothing to undo.
        RecordLoadFailure(scenePath, scenePath, *instantiated.Error);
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
                           "the open document now carries {} in total{}.",
                           PathToUtf8(scenePath), degradation.skips.size(), merged.SkippedCount(),
                           merged.DroppedCount() > 0 ? " and Save is guarded" : "");
        m_LastLoadDegraded = std::move(merged);
        RefreshDisplayName();
    }

    m_LastLoadFailure.reset();
    m_DisplaySceneName = PathToUtf8(scenePath.filename());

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
    auto after = StepCapture(*m_World).WholeWorld();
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
        if (AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager())
            assets->GetReferencesFoundByPath().Forget(GUID::Null()); // the references of the scene that was open
    }
    TakeUntitledDocument();
}

void SceneDocumentManager::TakeUntitledDocument()
{
    m_ScenePath.reset();
    SetSceneFileVersion(std::nullopt);
    m_SceneAtDocumentPath.reset();
    m_KeptLines = {};
    m_BackupOwnerId = GUID::Generate().ToString();
    m_WrittenBackup.reset();
    m_PathOpenedFromDisk.reset();
    m_DisplaySceneName.reset();
    m_LastLoadFailure.reset();
    m_LastLoadDegraded.reset();
    m_ZoneStagingLedger = {};
    m_BackupHoldsUnsavedScene = false;
    m_BackupState = BackupState::None;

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
    // The world of the editor does not have the run state of the game, so the file of the player would lose it.
    if (Scene::IsSavedGame(targetPath))
    {
        const bool isOpenScene =
            m_ScenePath.has_value() && FileSystem::PathAsOnDisk(*m_ScenePath) == FileSystem::PathAsOnDisk(targetPath);
        return std::format("'{}' was not saved. This is a saved game. {}", PathToUtf8(targetPath),
                           isOpenScene ? "Use Save As to make a scene of it." : "Choose another name.");
    }
    if (WouldRefuseDegradedOverwrite(targetPath, policy))
        return DescribeDegradedRefusal(targetPath);
    return {};
}

// The single refusal both write paths take, so a site cannot acquire one guard and miss the other.
bool SceneDocumentManager::RefuseSaveWrite(const std::filesystem::path& targetPath,
                                           DegradedSavePolicy policy)
{
    std::string reason = DescribeSaveRefusal(targetPath, policy);
    if (reason.empty())
        return false;
    Logger::Log::Error("SceneDocument: {}", reason);
    m_LastSaveFailure = std::move(reason);
    return true;
}

// Where a save stopped.
enum class SaveStop
{
    BeforeTheSceneFile,
    AtTheSceneFile, // the cause says what the file holds: a browser can lose it (FileSystem::ReplaceFileContents)
};

// The user's words for a save that did not write its scene file.
static std::string DescribeStoppedSave(const std::filesystem::path& scenePath, std::string_view step, SaveStop stop,
                                       const ScenePayloadPlacements& payloads, std::string_view why)
{
    // Some causes are whole sentences.
    if (why.ends_with('.'))
        why.remove_suffix(1);
    // A stopped save takes back the files that it made, but not what it wrote into a file that was there. A stop at
    // one of these files leaves the strokes of the others unwritten.
    const bool filesHaveTheStrokes =
        payloads.StopReason.empty() && payloads.CreatedFiles.empty() &&
        std::ranges::any_of(payloads.Placed, [](const PlacedScenePayload& payload)
                            { return payload.BeforeUnsaved && payload.After == payload.Before; });
    const std::string_view sceneFile =
        stop == SaveStop::BeforeTheSceneFile ? "The scene file is as it was, and the scene" : "The scene";
    return std::format("'{}' was not saved: the step '{}' failed: {}. {} keeps its unsaved changes; fix the cause and "
                       "save again before you close the editor.{}",
                       PathToUtf8(scenePath), step, why, sceneFile,
                       filesHaveTheStrokes ? " The terrain files that this save wrote already have your strokes." : "");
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
    catch (const std::bad_alloc&)
    {
        why = progress.SceneWritten ? std::string_view("there is not enough memory") : Scene::kNoMemoryToSave;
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
        return !m_LastSaveFailure.has_value();
    }
    m_LastSaveFailure =
        DescribeStoppedSave(scenePath, progress.Step, SaveStop::BeforeTheSceneFile, progress.Payloads, why);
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
        if (!progress.SceneWritten)
            ReturnSaveProgress(progress);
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
        if (!progress.SceneWritten)
            ReturnSaveProgress(progress);
        return ReportThrownSaveStep(scenePath, progress);
    }
}

ScenePayloadRoot SceneDocumentManager::PayloadRootOf(const std::filesystem::path& target,
                                                     const SaveProgress& progress) const
{
    ScenePayloadRoot root(target, m_ScenePath, m_PayloadMoves.FormerZonesFolders());
    root.Leave(progress.TerrainToLeave);
    return root;
}

// The write order of a save, for the sculpt file of a subscene:
// 1. Before the scene file, each planet of the scene, and each reference that an undo can bring back, leaves that file.
// 2. After the scene file, the planet that came with the subscene writes it in place (FinishScenePayloads).
// 3. The other copies of the subscene load the written file again.
bool SceneDocumentManager::FlushScenePayloads(const ScenePayloadRoot& root, TerrainECS::TerrainService& terrain,
                                              SaveProgress& progress)
{
    ResolveReplacedPayloads();
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    Editor::FlushDirtyZonePayloads(*m_World, root, registry, terrain, Editor::ZonePayloadFlushMode::SaveMintAndSwap,
                                   &m_ZoneStagingLedger, &progress.Payloads);
    if (progress.Payloads.StopReason.empty())
        Editor::FlushPlanetHeightLayers(*m_World, root, registry, terrain, m_PlanetLayers,
                                        Editor::ZonePayloadFlushMode::SaveMintAndSwap, &m_ZoneStagingLedger,
                                        m_Notifications, &progress.Payloads);
    return progress.Payloads.StopReason.empty();
}

std::vector<UnsavedTerrainStrokes> SceneDocumentManager::FinishScenePayloads(const std::filesystem::path& scenePath,
                                                                             SaveProgress& progress)
{
    m_PayloadMoves.Record(progress.Payloads.Placed, scenePath, m_ScenePath);
    m_PlanetLayers.Record(progress.Payloads.Placed, m_History ? m_History->GetNewestNodeId() : 0);
    m_PlanetLayers.ObserveSaved(*m_World);
    m_NamedWithoutBackup.clear();
    Editor::RemoveEmptiedPayloadFiles(progress.Payloads);

    auto* terrain = TerrainECS::TerrainService::TryGet();
    if (!terrain)
        return {};
    progress.Step = "sculpts of the subscenes";
    std::vector<UnsavedTerrainStrokes> unsaved = std::move(progress.Payloads.Unsaved);
    std::ranges::move(Editor::SaveSubscenePlanetLayers(*m_World, PayloadRootOf(scenePath, progress),
                                                       EngineCore::GetInstance().GetAssetManager().GetRegistry(),
                                                       *terrain, m_PlanetLayers, &m_ZoneStagingLedger, m_Notifications),
                      std::back_inserter(unsaved));
    if (unsaved.empty())
        return {};
    std::string reasons;
    for (const UnsavedTerrainStrokes& strokes : unsaved)
        reasons += std::format("{} strokes on \"{}\" were not saved: {}", reasons.empty() ? "the" : ". The",
                               EntityDisplayName(*m_World, strokes.Entity), strokes.Reason);
    m_LastSaveFailure = std::format("'{}' was saved, but {}. The editor keeps them as unsaved changes; fix the cause and "
                                    "save again before you close the editor.",
                                    PathToUtf8(scenePath), reasons);
    Logger::Log::Error("SceneDocument: {}", *m_LastSaveFailure);
    return unsaved;
}

bool SceneDocumentManager::StopSaveBeforeSceneWrite(const std::filesystem::path& scenePath,
                                                    const SaveProgress& progress, std::string_view why)
{
    ReturnSaveProgress(progress);
    m_LastSaveFailure =
        DescribeStoppedSave(scenePath, progress.Step, SaveStop::BeforeTheSceneFile, progress.Payloads, why);
    Logger::Log::Error("SceneDocument: {}", *m_LastSaveFailure);
    return false;
}

void SceneDocumentManager::ReturnSaveProgress(const SaveProgress& progress)
{
    const ScenePayloadPlacements& payloads = progress.Payloads;
    auto* terrain = TerrainECS::TerrainService::TryGet();
    if (terrain && m_World)
    {
        Editor::ReturnPlacedZonePayloads(*m_World, *terrain, payloads.Placed);
        Editor::ReturnPlacedHeightLayer(*m_World, *terrain, payloads.Placed, m_Notifications);
    }
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    if (m_World)
        Editor::ReturnMintedTerrainMaterialLibraries(*m_World, assets, progress.MintedLibraries);
    for (const std::filesystem::path& file : payloads.CreatedFiles)
    {
        assets.UnregisterAssetPath(file);
        std::filesystem::path extended;
        std::error_code ec;
        std::filesystem::remove(FileSystem::SystemPathOf(file, extended), ec);
    }
}

SceneDocumentManager::BackedUpState SceneDocumentManager::ReadBackedUpState() const
{
    return {.Edits = m_EditCount,
            .Content = Scene::ReadSavedContentMark(*m_World),
            .UnstagedFile = m_ZoneStagingLedger.UnstagedFile,
            .MissesEmptiedSculpt = m_ZoneStagingLedger.MissesEmptiedSculpt,
            .MissesStrokesForAnotherEditor = m_ZoneStagingLedger.MissesStrokesForAnotherEditor,
            .WithoutBackup = m_ZoneStagingLedger.WithoutBackup,
            .SavedLayers = m_PlanetLayers.SavedLayersOutside(*m_World),
            .FileTime = WriteTimeOf(SceneBackupPathFor(*m_ScenePath)),
            .SceneFileTime = WriteTimeOf(*m_ScenePath)};
}

bool SceneDocumentManager::IsBackupUpToDate(const std::optional<BackedUpState>& backedUp) const
{
    if (!backedUp || (m_History && m_History->HasOpenInteractiveEdit()))
        return false;
    if (*backedUp != ReadBackedUpState())
        return false;
    const SceneRecoveryScan offered = ScanForSceneRecovery(*m_ScenePath);
    return WroteBackup(offered) && offered.BackupSceneUsable;
}

SceneBackupWrite SceneDocumentManager::SaveBackupCopy(SceneBackupRequest request)
{
    m_LastSaveFailure.reset();
    SaveProgress progress;
    try
    {
        const SceneBackupWrite result = SaveBackupCopySteps(request, progress);
        // A backup that is up to date can still miss the terrain that it missed when it was written.
        const bool hasBackup = result == SceneBackupWrite::MissesTerrain || result == SceneBackupWrite::UpToDate;
        if (hasBackup && !m_ZoneStagingLedger.UnstagedFile.empty())
            m_LastSaveFailure = SceneBackupMissesTerrainText(*m_ScenePath, m_ZoneStagingLedger.UnstagedFile);
        return result;
    }
    catch (...)
    {
        // The backup is the last write of its function, so a throw always comes before it.
        ReportThrownSaveStep(m_ScenePath.has_value() ? SceneBackupPathFor(*m_ScenePath) : std::filesystem::path{},
                             progress);
        if (m_ScenePath.has_value())
            RecordSceneBackupAge(*m_ScenePath, m_BackupOwnerId, /*older*/ true);
        return SceneBackupWrite::Failed;
    }
}

bool SceneDocumentManager::SaveSteps(DegradedSavePolicy degradedPolicy, SaveProgress& progress)
{
    const SaveScope saving(*this);
    progress.Step = "commit pending edit";
    if (m_History)
    {
        m_History->EndHeldGesture();
        m_History->CommitPendingEdit();
    }
    if (!m_World)
        return false;
    if (!m_ScenePath.has_value())
        return false;
    // Before ANY sidecar is flushed: the zone/sculpt/material-library writes below are themselves
    // destructive, so a refusal that happened after them would still have modified the project.
    progress.Step = "save checks";
    if (RefuseSaveWrite(*m_ScenePath, degradedPolicy))
        return false;
    const SceneSaveReplacements replaced = TakeWhatSaveReplaces(*m_ScenePath, degradedPolicy, progress);
    if (!replaced.IsEmpty() && degradedPolicy != DegradedSavePolicy::SaveAnyway)
    {
        m_LastSaveFailure = std::format("'{}' was not saved, because {}. The scene keeps its unsaved changes. Use Save "
                                        "Scene to choose.",
                                        PathToUtf8(*m_ScenePath), replaced.Describe());
        Logger::Log::Error("SceneDocument: {}", *m_LastSaveFailure);
        return false;
    }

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
    if (m_EditorCameraCapture)
    {
        progress.Step = "editor camera capture";
        cameraSnap = m_EditorCameraCapture();
        cameraPtr = &cameraSnap;
    }
    opts.editorCamera = cameraPtr;
    const bool ownsBackupFolder = ClaimBackupFolder(*m_ScenePath);
    // Persist brush-authored terrain zone payloads (+ swap their refs to the file-backed GUIDs)
    // before the scene captures them.
    if (auto* terrain = TerrainECS::TerrainService::TryGet())
    {
        progress.Step = "terrain zone payloads";
        if (!FlushScenePayloads(PayloadRootOf(*m_ScenePath, progress), *terrain, progress))
            return StopSaveBeforeSceneWrite(*m_ScenePath, progress, progress.Payloads.StopReason);
    }
    // A terrain authored before material libraries existed gains one here, minted from the
    // per-layer fields it already shades with, so the scene captures the reference below. Same
    // mint-and-swap contract as the payloads above; a terrain that already binds one is untouched.
    progress.Step = "terrain material library mint";
    progress.MintedLibraries = Editor::MintMissingTerrainMaterialLibraries(*m_World, *m_ScenePath,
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
    TakeKeptLinesOfSceneFile(resolver);
    opts.keptLines = &m_KeptLines;
    const Scene::SceneIOResult written = Scene::WriteSceneFile(*m_World, *m_ScenePath, opts);
    if (!written)
    {
        ReturnSaveProgress(progress);
        LogSaveFailure(*m_ScenePath, *written.Error);
        m_LastSaveFailure = DescribeStoppedSave(*m_ScenePath, progress.Step, SaveStop::AtTheSceneFile, progress.Payloads,
                                                written.Error->message);
        return false;
    }
    progress.SceneWritten = true;
    progress.Step = "bookkeeping after the write";
    SetSceneFileVersion(SceneFileVersion{written.WrittenText, std::filesystem::file_time_type::clock::now()});
    if (!replaced.IsEmpty())
        Logger::Log::Warning("SceneDocument: the user chose to save '{}', although {}", PathToUtf8(*m_ScenePath),
                             replaced.Describe());
    const bool wroteOverOtherScene = m_SceneAtDocumentPath.has_value();
    m_SceneAtDocumentPath.reset();
    m_NameInSceneFile = Scene::ReadSceneHeaderName(*m_ScenePath);
    // The write settled the references under the file. It has those under no file too: of a restored backup, and of a
    // component that waited for its script.
    resolver.ForgetReferencesFoundByPath({});
    const std::vector<UnsavedTerrainStrokes> unsaved = FinishScenePayloads(*m_ScenePath, progress);
    m_LastSaveLinesLeftOut = written.LinesLeftOut;
    m_LinesLeftOutLog.OnDocumentSaved(*m_ScenePath, *m_World, written.LinesLeftOut);

    // The user accepted this overwrite, and the file on disk is now a faithful copy of the world.
    // Whatever could not be read is either back in the file verbatim or gone by consent — either
    // way there is nothing left for the guard to protect, so it must stop asking.
    m_LastLoadDegraded.reset();
    RefreshDisplayName();

    MarkClean();
    m_BackupHoldsUnsavedScene = false;
    m_BackupState = BackupState::None;
    // Until the files and the backup folder hold all work, a backup that this document left elsewhere can have the rest.
    const bool holdsAllWork = ownsBackupFolder ? ReplaceAutosave(unsaved) : unsaved.empty();
    if (wroteOverOtherScene)
        MoveKeptSceneBackupsAside(*m_ScenePath);
    if (holdsAllWork)
    {
        if (!ownsBackupFolder && m_WrittenBackup)
            MarkWrittenSceneBackup(*m_WrittenBackup);
        DiscardLeftBackups();
    }

    // Report our own write: this is the change drive, so the asset's registry metadata
    // never lags the file just produced, on any host.
    sceneWrite.Report(*m_ScenePath);
    Editor::AssignSavedSceneToTerrains(*m_World, m_ScenePath, *m_ScenePath, reg);

    // Wake the VCS poll so the panel reflects the saved scene on the next
    // tick instead of waiting up to one polling interval.
    if (auto* vcs = Editor::EditorVcsProviderRegistry::Get().ActiveIntegration())
        vcs->RefreshStatus();

    return unsaved.empty();
}

bool SceneDocumentManager::SaveAsSteps(const std::filesystem::path& scenePath, DegradedSavePolicy degradedPolicy,
                                       SaveProgress& progress)
{
    const SaveScope saving(*this);
    progress.Step = "commit pending edit";
    if (m_History)
    {
        m_History->EndHeldGesture();
        m_History->CommitPendingEdit();
    }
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
    // The terrain data that a save under a new name writes in place belongs to a subscene, or to no scene of this
    // document.
    if (const SceneSaveReplacements replaced = TakeWhatSaveReplaces(scenePath, degradedPolicy, progress);
        !replaced.IsEmpty() && degradedPolicy != DegradedSavePolicy::SaveAnyway)
    {
        m_LastSaveFailure = std::format("'{}' was not saved, because {}. The scene keeps its unsaved changes. Save "
                                        "again, to choose.",
                                        PathToUtf8(scenePath), replaced.Describe());
        Logger::Log::Error("SceneDocument: {}", *m_LastSaveFailure);
        return false;
    }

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
    // The new file keeps the lines that no object holds (Scene::KeptSceneLines) of the scene it is saved from.
    // They go through the one atomic write, so the target is its old file or the new one.
    TakeKeptLinesOfSceneFile(resolver);
    opts.keptLines = &m_KeptLines;
    const std::string refusal = Scene::DescribeSaveAsRefusal(*m_World, m_KeptLines, scenePath, &resolver);
    if (!refusal.empty())
    {
        m_LastSaveFailure = std::format("'{}' was not saved: {}.", PathToUtf8(scenePath), refusal);
        Logger::Log::Error("SceneDocument: {}", *m_LastSaveFailure);
        return false;
    }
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
    if (m_EditorCameraCapture)
    {
        progress.Step = "editor camera capture";
        cameraSnap = m_EditorCameraCapture();
        cameraPtr = &cameraSnap;
    }
    opts.editorCamera = cameraPtr;
    const bool ownsBackupFolder = ClaimBackupFolder(scenePath);
    const bool ownsPreviousBackupFolder = !m_ScenePath.has_value() || ClaimBackupFolder(*m_ScenePath);
    if (auto* terrain = TerrainECS::TerrainService::TryGet())
    {
        // The payloads of the open scene go into the new scene's zones folder; the open scene's files keep
        // their bytes. The sculpt of a subscene goes into the file that the subscene names (FinishScenePayloads).
        progress.Step = "terrain zone payloads";
        if (!FlushScenePayloads(PayloadRootOf(scenePath, progress), *terrain, progress))
            return StopSaveBeforeSceneWrite(scenePath, progress, progress.Payloads.StopReason);
    }
    progress.Step = "terrain material library mint";
    progress.MintedLibraries = Editor::MintMissingTerrainMaterialLibraries(*m_World, scenePath,
                                                EngineCore::GetInstance().GetAssetManager());
    progress.Step = "navigation data";
    const Editor::NavigationBakedDataSaveReport navigationSave =
        Editor::WriteNavigationBakedDataForSave(*m_World, scenePath, EngineCore::GetInstance().GetAssetManager());
    if (!navigationSave.FailureNoticeMarkdown.empty())
        m_LastSaveWarnings.push_back(
            {navigationSave.FailureNoticeMarkdown, navigationSave.FailureNoticeBeforeActionMarkdown});
    if (!navigationSave.PassiveNotice.empty())
        m_LastSaveNotice = navigationSave.PassiveNotice;

    progress.Step = "scene file write";
    const Scene::SceneIOResult written = Scene::WriteSceneFile(*m_World, scenePath, opts);
    if (!written)
    {
        ReturnSaveProgress(progress);
        LogSaveFailure(scenePath, *written.Error);
        m_LastSaveFailure = DescribeStoppedSave(scenePath, progress.Step, SaveStop::AtTheSceneFile, progress.Payloads,
                                                written.Error->message);
        return false;
    }
    progress.SceneWritten = true;
    progress.Step = "bookkeeping after the write";
    resolver.ForgetReferencesFoundByPath({}); // as SaveSteps does
    const std::vector<UnsavedTerrainStrokes> unsaved = FinishScenePayloads(scenePath, progress);
    m_LastSaveLinesLeftOut = written.LinesLeftOut;
    m_LinesLeftOutLog.OnDocumentSaved(scenePath, *m_World, written.LinesLeftOut);

    const std::optional<std::filesystem::path> previousScenePath = m_ScenePath;
    m_ScenePath = scenePath;
    SetSceneFileVersion(SceneFileVersion{written.WrittenText, std::filesystem::file_time_type::clock::now()});
    m_SceneAtDocumentPath.reset();
    m_NameInSceneFile = Scene::ReadSceneHeaderName(scenePath);
    TakeKeptLinesOfSceneFile(resolver);
    m_DisplaySceneName = PathToUtf8(scenePath.filename());
    m_LastLoadFailure.reset();
    // Whatever this world is, the file now on disk is a faithful copy of it, so the document and its
    // source agree again and there is nothing left for the guard to protect.
    m_LastLoadDegraded.reset();
    MarkClean();
    m_BackupHoldsUnsavedScene = false;
    m_BackupState = BackupState::None;
    // After a Save As to a new path the saved file and its backup also hold the work of the scene the document came
    // from, so that scene's backups go too.
    const bool holdsAllWork = ownsBackupFolder ? ReplaceAutosave(unsaved) : unsaved.empty();
    if (!IsOpenedFromDisk(scenePath))
    {
        m_PathOpenedFromDisk.reset();
        MoveKeptSceneBackupsAside(scenePath);
    }
    if (ownsPreviousBackupFolder && holdsAllWork && previousScenePath.has_value() && !previousScenePath->empty()
        && SceneBackupFolderFor(*previousScenePath) != SceneBackupFolderFor(scenePath))
        EndSceneBackup(ScanForSceneRecovery(*previousScenePath));
    if (holdsAllWork)
    {
        if (!ownsPreviousBackupFolder && m_WrittenBackup)
            MarkWrittenSceneBackup(*m_WrittenBackup);
        DiscardLeftBackups();
    }

    // Report our own write: without it the scene just authored has no registry identity
    // until something else scans for it.
    sceneWrite.Report(scenePath);
    Editor::AssignSavedSceneToTerrains(*m_World, previousScenePath, scenePath, reg);

    // Wake the VCS poll: a new file appeared (or the target was overwritten)
    // and the panel should reflect it on the next tick.
    if (auto* vcs = Editor::EditorVcsProviderRegistry::Get().ActiveIntegration())
        vcs->RefreshStatus();

    return unsaved.empty();
}

SceneBackupWrite SceneDocumentManager::SaveBackupCopySteps(SceneBackupRequest request, SaveProgress& progress)
{
    progress.Step = "backup checks";
    FollowMovedFiles();
    const SaveScope saving(*this);
    // Each return below that writes no backup leaves the state empty, so the next request writes one.
    std::optional<BackedUpState> backedUp = std::exchange(m_BackedUpState, std::nullopt);
    if (!m_World || !m_ScenePath.has_value())
        return SceneBackupWrite::Skipped;

    // Autosave is unattended, so it can never ask. A backup without the lines that a save loses would come back after a
    // crash as a complete scene, and the next save would then drop the lines from the scene file without a question.
    if (CountLinesThatASaveLoses() > 0)
    {
        // A backup from a time without these lines does not have the change that brought them back, also when that
        // change was an undo to the saved scene.
        RecordSceneBackupAge(*m_ScenePath, m_BackupOwnerId, /*older*/ true);
        return m_Dirty ? SceneBackupWrite::RefusedLosesLines : SceneBackupWrite::Skipped;
    }

    // Only an explicit Save writes the live payload files. The timer stages them in the scene's backup folder,
    // once per stroke (the ledger), until the recovery prompt restores or discards them.
    bool manifestDoesNotOpen = false;
    if (!ClaimBackupFolder(*m_ScenePath, &manifestDoesNotOpen))
    {
        // The claim told the log about the manifest. A second look would read it again and write the same line.
        if (!manifestDoesNotOpen && ReadSceneBackupFile(*m_ScenePath) == SceneBackupFile::DoesNotOpenNow)
            m_LastSaveFailure = SceneBackupDoesNotOpenText(*m_ScenePath);
        return SceneBackupWrite::Failed;
    }
    progress.Step = "terrain zone payload staging";
    const uint32_t stagedPayloads = FlushTerrainBackup(ZonePayloadFlushMode::StageBackup);

    // Only write the backup scene when there is unsaved work to protect. An
    // unconditional rewrite would leave a backup without unsaved work after
    // every idle interval, turning a crash in a clean session into a spurious
    // recovery prompt on the next open. A backup on disk that does not have the present state is marked as older.
    if (!m_Dirty && stagedPayloads == 0 && !BackupSceneMissesPayload(m_ZoneStagingLedger, *m_ScenePath))
    {
        if (m_BackupHoldsUnsavedScene || BackupMissesTerrain())
            RecordSceneBackupAge(*m_ScenePath, m_BackupOwnerId, /*older*/ true);
        return WithMissedTerrain(SceneBackupWrite::Skipped);
    }

    const std::filesystem::path& src = *m_ScenePath;
    const std::filesystem::path backupPath = SceneBackupPathFor(src);

    // A file at the backup name that is not this scene's backup is kept: the caller tells the user.
    const SceneBackupFile presentBackup = ReadSceneBackupFile(src);
    if (presentBackup == SceneBackupFile::AnotherFile)
        return SceneBackupWrite::RefusedNameTaken;
    if (request == SceneBackupRequest::WriteIfChanged && stagedPayloads == 0 && IsBackupUpToDate(backedUp))
    {
        m_BackedUpState = std::move(backedUp);
        return SceneBackupWrite::UpToDate;
    }
    // Nothing says that the file is this scene's backup, and a file that another program uses takes no write.
    if (presentBackup == SceneBackupFile::DoesNotOpenNow)
    {
        m_LastSaveFailure = SceneBackupDoesNotOpenText(src);
        RecordSceneBackupAge(src, m_BackupOwnerId, /*older*/ true);
        return SceneBackupWrite::Failed;
    }
    // From here to the end of the write, the scene names the files that a restore of this backup makes.
    std::optional<BackupPayloadReferences> newPayloads(std::in_place, *m_World, m_ZoneStagingLedger, src);
    const std::optional<std::vector<GUID>> savedLayers = m_PlanetLayers.SavedLayersOutside(*m_World);
    if (!RecordSceneInBackupManifest(src, m_BackupOwnerId, savedLayers, m_SceneAtDocumentPath.has_value(),
                                     m_SceneFileContent))
        return SceneBackupWrite::Failed;

    progress.Step = "asset resolver";
    Scene::SceneWriteOptions opts{};
    Scene::AssetManagerSceneResolver resolver(EngineCore::GetInstance().GetAssetManager(),
                                              EngineCore::GetInstance().GetResolvedAssetRoot(),
                                              Scene::AssetManagerSceneResolver::UnknownFile::Register);
    opts.assetResolver = &resolver;
    opts.assetRootOverride = resolver.GetAssetRoot();
    TakeKeptLinesOfSceneFile(resolver);
    opts.keptLines = &m_KeptLines;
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
    if (m_EditorCameraCapture)
    {
        progress.Step = "editor camera capture";
        cameraSnap = m_EditorCameraCapture();
        cameraPtr = &cameraSnap;
    }
    progress.Step = "backup file write";
    opts.editorCamera = cameraPtr;
    opts.backupOf = SceneBackupIdentityFor(src);
    const Scene::SceneIOResult written = Scene::WriteSceneFile(*m_World, backupPath, opts);
    newPayloads.reset();
    if (!written)
    {
        LogSaveFailure(backupPath, *written.Error);
        m_LastSaveFailure = SceneBackupWriteFailedText(src, written.Error->message);
        RecordSceneBackupAge(src, m_BackupOwnerId, /*older*/ true);
        return SceneBackupWrite::Failed;
    }
    m_WrittenBackup = FindWrittenSceneBackup(backupPath, written.WrittenText.size());
    const bool sceneRecorded = RecordWrittenBackupScene(src, opts.backupOf, m_SceneFileContent);
    RecordBackupSceneOfPayloads(m_ZoneStagingLedger, src);
    RemoveUnusedStagedPayloads(m_ZoneStagingLedger, src);
    m_BackupHoldsUnsavedScene = m_Dirty;
    const bool layersRecorded = RecordSavedLayers(src, m_BackupOwnerId, savedLayers);
    if (RecordBackupAge(BackupMissesTerrain()) && sceneRecorded && layersRecorded)
        m_BackedUpState = ReadBackedUpState();
    return WithMissedTerrain(SceneBackupWrite::Written);
}

uint32_t SceneDocumentManager::FlushTerrainBackup(ZonePayloadFlushMode mode)
{
    m_ZoneStagingLedger.BeginFlush();
    auto* terrain = TerrainECS::TerrainService::TryGet();
    if (!terrain)
        return 0;
    MarkStagedCopies(*m_ScenePath, m_ZoneStagingLedger);
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    const ScenePayloadRoot payloadRoot(*m_ScenePath, m_ScenePath, m_PayloadMoves.FormerZonesFolders());
    uint32_t written =
        Editor::FlushDirtyZonePayloads(*m_World, payloadRoot, registry, *terrain, mode, &m_ZoneStagingLedger);
    if (mode == ZonePayloadFlushMode::FindUnstaged && BackupMissesTerrain())
        return 0;
    written += Editor::FlushPlanetHeightLayers(*m_World, payloadRoot, registry, *terrain, m_PlanetLayers, mode,
                                               &m_ZoneStagingLedger, m_Notifications);
    return written;
}

bool SceneDocumentManager::BackupMissesTerrain() const
{
    return !m_ZoneStagingLedger.UnstagedFile.empty() || m_ZoneStagingLedger.MissesEmptiedSculpt
        || !m_ZoneStagingLedger.WithoutBackup.empty() || m_ZoneStagingLedger.MissesStrokesForAnotherEditor;
}

SceneBackupWrite SceneDocumentManager::WithMissedTerrain(SceneBackupWrite result) const
{
    if (!m_ZoneStagingLedger.UnstagedFile.empty())
        return SceneBackupWrite::MissesTerrain;
    return m_ZoneStagingLedger.WithoutBackup.empty() ? result : SceneBackupWrite::MissesSculpt;
}

std::optional<std::string> SceneDocumentManager::TakeSculptBackupNotice()
{
    std::vector<NamedSculptBackupGap> terrains;
    for (const auto& [entity, gap] : m_ZoneStagingLedger.WithoutBackup)
    {
        if (std::ranges::find(m_NamedWithoutBackup, entity) != m_NamedWithoutBackup.end())
            continue;
        m_NamedWithoutBackup.push_back(entity);
        terrains.push_back({EntityDisplayName(*m_World, entity), gap});
    }
    if (terrains.empty())
        return std::nullopt;
    return SceneBackupMissesSculptText(*m_ScenePath, terrains);
}

void SceneDocumentManager::MarkBackupOlderAfterChanges()
{
    if (m_BackupState == BackupState::None || !m_World || !m_ScenePath)
        return;
    if (m_BackupState == BackupState::Current)
    {
        FlushTerrainBackup(ZonePayloadFlushMode::FindUnstaged);
        if (!BackupMissesTerrain())
            return;
        m_BackupState = BackupState::Changed;
    }
    if (RecordSceneBackupAge(*m_ScenePath, m_BackupOwnerId, /*older*/ true))
        m_BackupState = BackupState::None;
}

void SceneDocumentManager::DiscardLeftBackups() const
{
    if (m_ScenePath)
        Editor::DiscardLeftBackups(*m_ScenePath, m_BackupOwnerId);
}

void SceneDocumentManager::EndBackupsAtCleanClose() const
{
    if (!m_ScenePath.has_value() || m_ScenePath->empty())
        return;
    // A backup of another document, or of the scene that had this path before, can be here when it did not move aside.
    // The open of a scene asked about the backup in its folder.
    const SceneRecoveryScan scan = ScanForSceneRecovery(*m_ScenePath);
    if ((WroteBackup(scan) || IsOpenedFromDisk(*m_ScenePath)) && !scan.AnotherSceneAtPath.value_or(false))
        EndBackupAtCleanClose(scan, m_BackupOwnerId, m_WrittenBackup);
    DiscardLeftBackups();
}

bool SceneDocumentManager::WroteBackup(const SceneRecoveryScan& scan) const
{
    return scan.DocumentId == m_BackupOwnerId;
}

SceneWorldSnapshot SceneDocumentManager::CaptureWorldSnapshot() const
{
    if (!m_World)
        return {};
    return {.World = Scene::CaptureWorldSnapshot(*m_World),
            .UntrackedDirty = m_UntrackedDirty,
            .HoldsFileContent = HoldsContentOfFile()};
}

bool SceneDocumentManager::ApplyWorldSnapshot(const SceneWorldSnapshot& snapshot)
{
    if (!m_World)
        return false;
    Scene::RestoreWorldSnapshot(*m_World, snapshot.World);
    m_UntrackedDirty = snapshot.UntrackedDirty;
    // The first frames of a load do not go on behind Play. PlayEnded begins them again when the world held the content.
    m_FirstFramesLeft = 0;
    m_HeldContentBeforePlay = snapshot.HoldsFileContent;
    if (m_HeldContentBeforePlay)
        m_ContentOfFile = Scene::ReadSavedContentMark(*m_World);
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

// True when `file` is a scene that is no longer at its old path. A row of the asset database says so by itself: the file
// that is at the old path during an update is about to go, or it is a new scene. For a rename in the file system the disk
// decides. A program that keeps a copy before it writes moves the scene away and leaves a new file at its path, which is
// the scene, unless one of the `later` reports put another scene there. A change of the letter case only leaves the same
// file at both paths.
static bool IsMovedScene(const AssetRename& file, std::span<const std::vector<AssetRename>> later)
{
    if (!IsSceneFilePath(file.OldPath) || !IsSceneFilePath(file.NewPath))
        return false;
    std::error_code ec;
    if (file.IsFromDatabase || !std::filesystem::exists(file.OldPath, ec)
        || std::filesystem::equivalent(file.OldPath, file.NewPath, ec))
        return true;
    const auto takesOldPath = [&file](const AssetRename& next)
    { return IsSceneFilePath(next.OldPath) && AssetPathKey(next.NewPath) == AssetPathKey(file.OldPath); };
    return std::ranges::any_of(later, [&takesOldPath](const std::vector<AssetRename>& report)
                               { return std::ranges::any_of(report, takesOldPath); });
}

void SceneDocumentManager::FollowMovedFiles()
{
    if (m_IsSaving)
        return;
    std::vector<std::vector<AssetRename>> reports;
    {
        std::lock_guard<std::mutex> lock(m_FileReports->Mutex);
        reports.swap(m_FileReports->Moved);
    }
    if (reports.empty())
        return;
    std::vector<std::vector<AssetRename>> scenes(reports.size());
    for (size_t i = 0; i < reports.size(); ++i)
    {
        const std::span<const std::vector<AssetRename>> later = std::span(reports).subspan(i + 1u);
        std::ranges::copy_if(reports[i], std::back_inserter(scenes[i]),
                             [later](const AssetRename& file) { return IsMovedScene(file, later); });
    }
    RecordMovedScenes(scenes);
    for (size_t i = 0; i < reports.size(); ++i)
        FollowReport(reports[i], scenes[i]);
}

bool SceneDocumentManager::IsAnotherSceneAtPath() const
{
    if (m_SceneAtDocumentPath)
        return true;
    // The header of this scene has the name that this document found or wrote there, or the file name after a save of
    // the scene in another editor.
    const std::string name = Scene::ReadSceneHeaderName(*m_ScenePath);
    return !name.empty() && name != m_NameInSceneFile
           && !EqualsIgnoreCase(name, PathToNativeUtf8(m_ScenePath->stem()));
}

void SceneDocumentManager::TakeKeptLinesOfSceneFile(Scene::ISceneAssetResolver& resolver)
{
    if (!m_ScenePath || IsAnotherSceneAtPath())
        return;
    if (std::optional<Scene::KeptSceneLines> lines = Scene::ReadKeptSceneLines(*m_ScenePath, &resolver))
        m_KeptLines = *std::move(lines);
}

void SceneDocumentManager::FollowReport(std::span<const AssetRename> report, std::span<const AssetRename> scenes)
{
    if (!m_ScenePath.has_value())
        return;
    const std::string path = AssetPathKey(*m_ScenePath);
    const auto leaves = std::ranges::find_if(scenes, [&path](const AssetRename& file)
                                             { return AssetPathKey(file.OldPath) == path; });
    if (leaves != scenes.end() && !m_SceneAtDocumentPath)
    {
        FollowSceneFile(leaves->NewPath);
        return;
    }
    // The file that leaves is another scene. A save of this document at its new place would write over that scene.
    if (leaves != scenes.end() && AssetPathKey(leaves->NewPath) != path)
        m_SceneAtDocumentPath.reset();

    const auto lands = std::ranges::find_if(report,
                                            [&path](const AssetRename& file)
                                            {
                                                return IsSceneFilePath(file.OldPath) && IsSceneFilePath(file.NewPath)
                                                       && AssetPathKey(file.NewPath) == path
                                                       && AssetPathKey(file.OldPath) != path;
                                            });
    if (lands == report.end())
        return;
    // Also when a program left a copy of the other scene at its old path: the file at this path is still that scene.
    // The other scene brought its backup, which this document did not open. The claim moves that backup aside, so
    // that no autosave writes there and no close deletes it. Its kept backups stay with the file.
    m_SceneAtDocumentPath = lands->OldPath;
    m_IsSceneAtPathFromDatabase = lands->IsFromDatabase;
    m_PathOpenedFromDisk.reset();
    ClaimBackupFolder(*m_ScenePath);
}

void SceneDocumentManager::FollowSceneFile(const std::filesystem::path& path)
{
    Logger::Log::Info("SceneDocument: the open scene moved from {} to {}, and its next save goes there",
                      PathToUtf8(*m_ScenePath), PathToUtf8(path));
    const std::filesystem::path previous = *std::exchange(m_ScenePath, path);
    if (m_PathOpenedFromDisk == previous)
        m_PathOpenedFromDisk = path;
    if (m_BuildDocumentPath == previous)
        m_BuildDocumentPath = path;
    if (m_LastLoadDegraded.has_value() && m_LastLoadDegraded->DocumentPath == previous)
        m_LastLoadDegraded->DocumentPath = path;
    // An update can tell of the move before it writes the new file, and that file can have another text.
    if (m_ChangedSceneFile == kMissingAssetFile)
        m_ChangedSceneFile.reset();
    m_FileReports->SceneFileChanged = true;
    RefreshDisplayName();
}

void SceneDocumentManager::OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& event)
{
    if (!m_World || event.world != m_World)
        return;
    if (event.kind == EditorChangeNotifications::ChangeKind::InspectorRebuild)
        return;
    // Play and Stop are no edit of the scene: Stop restores the scene as it was before Play, and this event comes after its
    // last write.
    if (event.change == EditorChangeNotifications::StructureChange::PlayEnded &&
        std::exchange(m_HeldContentBeforePlay, false))
        KeepContentOfLoadedWorld();
    if (event.change == EditorChangeNotifications::StructureChange::PlayBegan ||
        event.change == EditorChangeNotifications::StructureChange::PlayEnded)
        return;
    MarkDirty();
}

} // namespace GameEngine::Editor
