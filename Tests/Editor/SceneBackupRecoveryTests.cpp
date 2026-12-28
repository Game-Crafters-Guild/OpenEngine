#include <optional>
#include <gtest/gtest.h>

#include "../TerrainZoneTexelTestAccess.h"
#include "EditorChangeNotifications.h"
#include "EditorContext.h"
#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Settings/SettingsStore.h"
#include "EditorInputActions.h"
#include "EngineLogCapture.h"
#include "LogCapture.h"
#include "SceneBackupTestFolders.h"
#include "SceneViewNoticeRecorder.h"
#include "Editor/EditorPaths.h"
#include "Editor/Registries/StatusBarItemRegistry.h"
#include "MissingAssetTracker.h"
#include "Panels/RestoreSceneBackupModal.h"
#include "PlayMode/PlayModeManager.h"
#include "Prefabs/PrefabHierarchyRows.h"
#include "Prefabs/PrefabService.h"
#include "Projects/ProjectStartupScene.h"
#include "Scene/SceneAutoSaveSettings.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/ScenePayloadRoot.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "Scene/SceneIO.h"
#include "Scene/PrefabAuthoring.h"
#include "ScopedEditorUserDataRoot.h"
#include "ScopedNewFilesDenied.h"
#include "ScopedReadOnlyFile.h"
#include "ScopedRenderingLoop.h"
#include "ScopedUnreadableFile.h"
#include "Terrain/TerrainZonePayloadSaver.h"

#include "AssetCore/Asset.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "Core/DeferredActionQueue.h"
#include "Core/Engine.h"
#include "Core/WindowInputRouter.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Engine/Build/GameConfig.h"
#include "Engine/Rendering/RenderServices.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/FileTime.h"
#include "FileSystem/SharedFileRead.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/Device.h"
#include "SharedHeadlessDevice.h"
#include "TerrainECS/Planet/PlanetSculptDab.h"
#include "TerrainECS/Scene/TerrainSceneSchemas.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Label.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UndoRedo/SceneViewDropUndoCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace GameEngine
{
struct RestoreSceneBackupModalTestAccess
{
    // Puts the modal in the state that its constructor leaves when the layout does not load. Returns the dropped root.
    static UIElement* DropLayout(RestoreSceneBackupModal& modal) { return std::exchange(modal.m_Backdrop, nullptr); }
    static void PutLayoutBack(RestoreSceneBackupModal& modal, UIElement* backdrop) { modal.m_Backdrop = backdrop; }
};
} // namespace GameEngine

namespace
{
using namespace GameEngine;
using GameEngine::ECS::World;
using GameEngine::TerrainECS::TerrainService;
using GameEngine::TerrainECS::TerrainZonePayload;
using GameEngine::TerrainECS::ZonePayloadFormat;
using GameEngine::TestUtils::ScopedReadOnlyFile;
using GameEngine::TestUtils::ScopedUnreadableFile;
using GameEngine::SceneBackupTests::IsOnDisk;
using GameEngine::SceneBackupTests::kPlainPathLimit;
using GameEngine::SceneBackupTests::ScopedDeepProject;

// The time of a backup as a prompt gives it.
std::string PromptTimeOf(const Editor::SceneRecoveryScan& scan)
{
    return scan.BackupTime ? " (" + FileSystem::LocalFileTimeText(*scan.BackupTime) + ")" : " (no time)";
}

std::vector<char> ReadAllBytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void WriteBytes(const std::filesystem::path& path, const std::string& bytes)
{
    std::ofstream(path, std::ios::binary) << bytes;
}

// Records one staged payload in the backup manifest of `scenePath`.
bool RecordStagedPayload(const std::filesystem::path& scenePath, const GUID& payloadGuid,
                         const std::filesystem::path& livePayloadPath)
{
    const Editor::StagedZonePayload payload{payloadGuid, livePayloadPath};
    return Editor::RecordStagedZonePayloads(scenePath, std::span(&payload, 1));
}

// "Höhle-日本" in UTF-8. Code page 1252 has no character for U+65E5 or U+672C.
std::filesystem::path NameOutsideTheCodePage()
{
    return PathFromUtf8("H\xC3\xB6hle-\xE6\x97\xA5\xE6\x9C\xAC");
}

// What a crash leaves for the scene `<dir>/<stem>.scene`, written without the recovery code: the saved
// scene an hour old, its newer backup scene with the header mark that autosave writes, and one live
// payload with its staged copy in the editor folder.
struct CrashLeftovers
{
    std::filesystem::path ScenePath;
    std::filesystem::path BackupScenePath;
    std::filesystem::path LivePayload;
    std::filesystem::path StagedPayload;
    GUID PayloadGuid;
};

CrashLeftovers WriteCrashLeftovers(const std::filesystem::path& dir, const std::filesystem::path& stem)
{
    std::filesystem::path zonesFolderName = stem;
    zonesFolderName += "_Zones";
    std::filesystem::path sceneName = stem;
    sceneName += ".scene";

    CrashLeftovers leftovers;
    leftovers.ScenePath = dir / sceneName;
    leftovers.BackupScenePath = Editor::SceneBackupPathFor(leftovers.ScenePath);
    leftovers.LivePayload = dir / zonesFolderName / "Zone_0_0.tzone";
    const GUID payloadGuid = GUID::Generate();
    leftovers.PayloadGuid = payloadGuid;
    leftovers.StagedPayload = Editor::StagedZonePayloadPathFor(leftovers.ScenePath, payloadGuid, leftovers.LivePayload);

    std::filesystem::create_directories(dir / zonesFolderName);
    std::filesystem::create_directories(leftovers.BackupScenePath.parent_path());
    std::filesystem::create_directories(leftovers.StagedPayload.parent_path());
    WriteBytes(leftovers.ScenePath, "saved scene");
    WriteBytes(leftovers.BackupScenePath,
               "[scene name=\"Backup\" version=1 backup_of=\"" + Editor::SceneBackupIdentityFor(leftovers.ScenePath)
                   + "\"]\n");
    WriteBytes(leftovers.LivePayload, "saved payload");
    EXPECT_TRUE(RecordStagedPayload(leftovers.ScenePath, payloadGuid, leftovers.LivePayload));
    WriteBytes(leftovers.StagedPayload, "staged payload");
    std::filesystem::last_write_time(leftovers.ScenePath,
                                     std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    return leftovers;
}

// The paths of the regular files under `root`, relative to it and sorted.
std::vector<std::filesystem::path> FilesUnder(const std::filesystem::path& root)
{
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
    {
        if (entry.is_regular_file())
            files.push_back(entry.path().lexically_relative(root));
    }
    std::sort(files.begin(), files.end());
    return files;
}

// A scratch root under %TEMP% that belongs to THIS PROCESS. A fixed name is
// shared by every EditorTests process on the machine, and SetUp's remove_all
// then deletes a concurrent run's scene out from under it: the loser fails
// once and passes on every retry, which is what this suite was caught doing.
//
// The process id still repeats — it is recycled, and a crashed run leaves a
// directory no TearDown removed — so SetUp keeps clearing the root before it
// uses it.
//
// The root is spelled with its links resolved, as the Editor spells a scene path it resolves (a startup scene), so
// a path the Editor reports compares equal to the one a test made. On macOS the temporary folder is under /var, a
// link to /private/var.
std::filesystem::path ProcessScratchRoot()
{
#if defined(_WIN32)
    const auto pid = static_cast<unsigned long>(_getpid());
#else
    const auto pid = static_cast<unsigned long>(getpid());
#endif
    const std::filesystem::path temp = std::filesystem::temp_directory_path();
    std::error_code ec;
    const std::filesystem::path resolvedTemp = std::filesystem::canonical(temp, ec);
    return (ec ? temp : resolvedTemp) / ("GameEngine_SceneBackupRecoveryTests_" + std::to_string(pid));
}

// Autosave stages dirty zone payloads and the backup scene in the editor folder; only Save writes live files.
// After a crash, ScanForSceneRecovery finds the staging and ResolveRecoveryDecision restores or discards it.
// These tests drive the decision path headless: no UI, no editor process.
class SceneBackupRecoveryTests : public ::testing::Test
{
protected:
    static void SetUpTestSuite() { InitializeEngine(); }

    static void InitializeEngine()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        Scene::EnsureTerrainSceneSchemasRegistered();
    }

    void SetUp() override
    {
        if (!TerrainService::IsInitialized())
            TerrainService::Initialize();
        m_Dir = ProcessScratchRoot();
        m_SceneFolder = m_Dir;
        std::error_code ec;
        RemoveScratch();
        std::filesystem::create_directories(m_Dir, ec);
    }

    void TearDown() override
    {
        // The terrain service outlives the test: a stroke that stays unsaved there makes the scene of a later test ask
        // for a save.
        if (TerrainService* terrain = TerrainService::TryGet())
            terrain->ClearZonePayloads();
        RemoveScratch();
    }

    // Removes the scratch folders and every backup. SetUp calls it too, because a failed test can leave some.
    void RemoveScratch() const
    {
        std::error_code ec;
        SceneBackupTests::RemoveEachBackup();
        // The registry of the process keeps the GUID of each scratch file that a test registered, and a later test
        // reuses the path.
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        for (const std::filesystem::path& root : {m_Dir, AssetRootScratch()})
        {
            for (auto it = std::filesystem::recursive_directory_iterator(root, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            {
                if (!assets.GetRegistry().GetAssetGUID(it->path()).IsNull())
                    assets.UnregisterAssetPath(it->path());
            }
            ec.clear();
        }
        std::filesystem::remove_all(m_Dir, ec);
        std::filesystem::remove_all(AssetRootScratch(), ec);
    }

    // A folder under the asset root that belongs to THIS PROCESS (ProcessScratchRoot names it).
    static std::filesystem::path AssetRootScratch()
    {
        return EngineCore::GetInstance().GetResolvedAssetRoot() / ProcessScratchRoot().filename();
    }

    // A sculpt-zone entity + a resident payload filled to `fill`, marked dirty.
    ECS::EntityHandle MakeDirtyZone(World& world, const GUID& guid, float32 fill)
    {
        ECS::EntityHandle e = world.CreateEntity();
        Components::Transform xf{};
        Components::TerrainSculptZone z{};
        z.ExtentX = 16.0f;
        z.ExtentZ = 16.0f;
        z.PayloadRef.Set(guid);
        world.AddComponentImmediate(e, xf);
        world.AddComponentImmediate(e, z);

        TerrainZonePayload p;
        p.Allocate(ZonePayloadFormat::SculptOffsetR32F, 8, 8);
        TestZoneTexels::Fill<float32>(p, fill);
        TerrainService::Get().SetZonePayload(guid, std::move(p)); // sets NeedsSave
        return e;
    }

    static GUID CurrentPayloadGuid(World& world, ECS::EntityHandle e)
    {
        if (const auto* z = world.GetComponent<Components::TerrainSculptZone>(e))
            return z->PayloadRef.ToGuid();
        return GUID::Null();
    }

    // Simulate a brush stroke on a resident payload: new offsets + the edit
    // notification that bumps DataVersion and re-flags NeedsSave.
    static void Stroke(const GUID& guid, float32 fill)
    {
        const TerrainZonePayload* p = TerrainService::Get().GetZonePayload(guid);
        ASSERT_NE(p, nullptr);
        std::optional<GameEngine::TerrainECS::ZoneTexelWriter> writer = TerrainService::Get().EditZoneTexels(guid);
        for (uint32 z = 0; z < p->Height(); ++z)
            for (uint32 x = 0; x < p->Width(); ++x)
                writer->Offset(x, z) = fill;
        TerrainService::Get().NotifyZonePayloadEdited(
            guid, 0, 0, static_cast<int32>(p->Width()), static_cast<int32>(p->Height()));
    }

    // Editing session that crashed mid-flight:
    //   Save (fill 1.0, live .tzone minted) -> stroke (fill 2.0) -> autosave
    //   tick (stages backup-side) -> hard kill (nothing cleaned up).
    // The scene file is back-dated so the backup-vs-scene mtime comparison is
    // deterministic regardless of filesystem timestamp granularity.
    struct CrashState
    {
        World world; // must outlive doc
        Editor::SceneDocumentManager doc;
        std::filesystem::path scenePath;
        std::filesystem::path liveTzone;
        std::filesystem::path stagedTzone;
        GUID payloadGuid;
        std::vector<char> liveBytesAtSave;   // fill 1.0 — what Save persisted
        std::vector<char> stagedBytesAtCrash; // fill 2.0 — what the autosave staged
        std::vector<std::filesystem::path> filesBeforeTick; // FilesUnder(m_SceneFolder) before the autosave tick
    };

    // The scene `restored` is the backup scene `backupBytes` of `crash` with a terrain file of its own, which has the
    // autosaved strokes. The live file of `crash` stays as it was saved.
    static void ExpectBackupWithTerrainOfItsOwn(const std::filesystem::path& restored,
                                                const std::vector<char>& backupBytes, const CrashState& crash)
    {
        const std::filesystem::path folder = Editor::SceneZonesFolderFor(restored);
        ASSERT_TRUE(std::filesystem::exists(folder)) << "the scene has no terrain files of its own";
        std::vector<std::filesystem::path> files = FilesUnder(folder);
        // A scene that is gone gets its path back, so its old terrain file is in the same folder.
        std::erase_if(files, [&](const std::filesystem::path& file)
                      { return file.extension() != ".tzone" || folder / file == crash.liveTzone; });
        ASSERT_EQ(files.size(), 1u);
        const std::filesystem::path own = folder / files.front();
        EXPECT_EQ(ReadAllBytes(own), crash.stagedBytesAtCrash);
        EXPECT_EQ(ReadAllBytes(crash.liveTzone), crash.liveBytesAtSave);

        const std::vector<char> bytes = ReadAllBytes(restored);
        std::string text(bytes.begin(), bytes.end());
        const std::string ownGuid =
            EngineCore::GetInstance().GetAssetManager().GetRegistry().GetOrCreateAssetGUID(own).ToString();
        const size_t at = text.find(ownGuid);
        ASSERT_NE(at, std::string::npos) << "the scene does not name its terrain file";
        text.replace(at, ownGuid.size(), crash.payloadGuid.ToString());
        EXPECT_EQ(text, std::string(backupBytes.begin(), backupBytes.end()));
    }

    void MakeCrashState(CrashState& s, const std::string& sceneName)
    {
        s.doc.SetWorld(&s.world);
        const GUID authored = GUID::Generate();
        const ECS::EntityHandle zone = MakeDirtyZone(s.world, authored, 1.0f);

        s.scenePath = m_SceneFolder / (sceneName + ".scene");
        ASSERT_TRUE(s.doc.SaveAs(s.scenePath)); // mints the live .tzone, clears NeedsSave

        s.payloadGuid = CurrentPayloadGuid(s.world, zone); // may have swapped to the file GUID
        ASSERT_FALSE(s.payloadGuid.IsNull());

        // The minted live file is the single .tzone in the scene's zones folder.
        const std::filesystem::path zonesDir = Editor::SceneZonesFolderFor(s.scenePath);
        for (const auto& entry : std::filesystem::directory_iterator(zonesDir))
        {
            if (entry.path().extension() == ".tzone")
                s.liveTzone = entry.path();
        }
        ASSERT_FALSE(s.liveTzone.empty());
        ASSERT_TRUE(std::filesystem::exists(s.liveTzone));

        // The staging path resolves the zone through registry metadata; make the
        // GUID -> live-file mapping explicit so the fixture doesn't depend on
        // what the mint path registered in this shared-engine test process.
        auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        AssetMetadata meta{};
        if (!registry.TryGetAssetMetadata(s.payloadGuid, meta) || meta.Path.empty())
        {
            meta.Guid = s.payloadGuid;
            meta.Path = s.liveTzone;
            registry.RegisterAssetMetadata(meta);
        }
        s.liveBytesAtSave = ReadAllBytes(s.liveTzone);
        ASSERT_FALSE(s.liveBytesAtSave.empty());

        std::filesystem::last_write_time(
            s.scenePath, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));

        Stroke(s.payloadGuid, 2.0f);
        s.filesBeforeTick = FilesUnder(m_SceneFolder);
        ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written); // the autosave tick

        s.stagedTzone = Editor::StagedZonePayloadPathFor(s.scenePath, s.payloadGuid, s.liveTzone);
        ASSERT_TRUE(std::filesystem::exists(s.stagedTzone));
        s.stagedBytesAtCrash = ReadAllBytes(s.stagedTzone);
        ASSERT_FALSE(s.stagedBytesAtCrash.empty());
        // ...and the process dies here: no clean-close cleanup runs.
    }

    // The next session opens the scene of `s`, and its autosave stages a stroke of `fill`.
    static void OpenAndAutosaveAStroke(CrashState& s, float32 fill)
    {
        ASSERT_TRUE(s.doc.OpenSceneReplace(s.scenePath));
        ASSERT_NE(TerrainService::Get().ResolveZonePayload(s.payloadGuid), nullptr);
        Stroke(s.payloadGuid, fill);
        s.doc.MarkDirty();
        ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        ASSERT_NE(ReadAllBytes(s.stagedTzone), s.stagedBytesAtCrash);
    }

    // Opens a copy of the scene file of `s` at `copiedScene`. The copy refers to the zone file of the first folder.
    // The open discards the resident payloads, so the zone loads again from that file.
    void OpenCopiedScene(CrashState& s, const std::filesystem::path& copiedScene)
    {
        std::filesystem::create_directories(copiedScene.parent_path());
        std::filesystem::copy_file(s.scenePath, copiedScene);
        ASSERT_TRUE(s.doc.OpenSceneReplace(copiedScene));
        ASSERT_NE(TerrainService::Get().ResolveZonePayload(s.payloadGuid), nullptr);
    }

    // Requests the open of `scenePath` and answers Don't Save when the outgoing scene asks, so the open reaches its
    // recovery scan.
    static void RequestOpenUpToTheScan(Editor::SceneEditorController& controller, const std::filesystem::path& scenePath)
    {
        controller.RequestOpenScene(scenePath, /*additive*/ false);
        controller.Update(nullptr);
        if (controller.GetActiveModalKind() != "saveChanges")
            return;
        ASSERT_TRUE(controller.RespondToActiveModal("dontSave", nullptr));
        controller.Update(nullptr);
    }

    // The "Restore unsaved changes?" dialog under `root`, or null.
    static RestoreSceneBackupModal* FindRecoveryDialog(UIElement& root)
    {
        RestoreSceneBackupModal* modal = nullptr;
        for (const std::unique_ptr<UIElement>& child : root.GetChildren())
        {
            if (auto* found = dynamic_cast<RestoreSceneBackupModal*>(child.get()))
                modal = found;
        }
        return modal;
    }

    // Puts the "Restore unsaved changes?" dialog under `root` in the state that a layout that did not load leaves.
    static void DropRecoveryDialogLayout(UIElement& root)
    {
        RestoreSceneBackupModal* modal = FindRecoveryDialog(root);
        ASSERT_NE(modal, nullptr);
        RestoreSceneBackupModalTestAccess::DropLayout(*modal);
    }

    std::filesystem::path m_Dir;
    // The folder MakeCrashState saves its scene in: m_Dir, outside the asset root, unless a test sets it.
    std::filesystem::path m_SceneFolder;
};

// Staging never touches the live .tzone: byte-identical before/after the
// autosave tick. (Pre-Option-B this fails — the timer overwrote the live file.)
TEST_F(SceneBackupRecoveryTests, StagingLeavesLiveTzoneBytesUntouched)
{
    CrashState s;
    MakeCrashState(s, "staging_live_untouched");

    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.liveBytesAtSave)
        << "autosave staging must not rewrite the live .tzone";
    EXPECT_NE(s.stagedBytesAtCrash, s.liveBytesAtSave)
        << "sanity: the staged bytes actually differ (the stroke changed the payload)";
    EXPECT_TRUE(TerrainService::Get().GetZonePayload(s.payloadGuid)->NeedsSave)
        << "staging must not clear NeedsSave — explicit Save still owns the live write";
}

// The staging ledger quiesces the timer: identical payload -> no re-stage; a
// new stroke -> re-stage.
TEST_F(SceneBackupRecoveryTests, StagingQuiescesUntilNextStroke)
{
    CrashState s;
    MakeCrashState(s, "staging_quiesce");
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    auto& svc = TerrainService::Get();

    Editor::ZonePayloadStagingLedger ledger;
    EXPECT_EQ(Editor::FlushDirtyZonePayloads(s.world, Editor::ScenePayloadRoot(s.scenePath, s.scenePath, {}),
                                             registry, svc, Editor::ZonePayloadFlushMode::StageBackup,
                                             &ledger),
              1u)
        << "fresh ledger: the dirty zone stages once";
    EXPECT_EQ(Editor::FlushDirtyZonePayloads(s.world, Editor::ScenePayloadRoot(s.scenePath, s.scenePath, {}),
                                             registry, svc, Editor::ZonePayloadFlushMode::StageBackup,
                                             &ledger),
              0u)
        << "no stroke since -> idle tick re-stages nothing";

    Stroke(s.payloadGuid, 3.0f);
    EXPECT_EQ(Editor::FlushDirtyZonePayloads(s.world, Editor::ScenePayloadRoot(s.scenePath, s.scenePath, {}),
                                             registry, svc, Editor::ZonePayloadFlushMode::StageBackup,
                                             &ledger),
              1u)
        << "a new stroke bumps DataVersion -> re-stages";
}

// Two editors have the scene open. What the other one does to the backup folder can delete the staged terrain of this
// one, and the next autosave writes it again, once.
TEST_F(SceneBackupRecoveryTests, AnAutosaveWritesTheTerrainAgainThatAnotherEditorDeletedFromTheBackup)
{
    CrashState s;
    MakeCrashState(s, "two_editors");
    ASSERT_NO_FATAL_FAILURE(OpenAndAutosaveAStroke(s, 3.0f));
    const std::vector<char> stroke = ReadAllBytes(s.stagedTzone);
    const auto close = [&s] { Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(s.scenePath)); };
    const auto writeOwnBackup = [&s]
    { ASSERT_TRUE(Editor::RecordSceneInBackupManifest(s.scenePath, GUID::Generate().ToString(), {}, false, {})); };
    const std::pair<const char*, std::function<void()>> others[] = {
        {"closes the scene", close},
        {"closes the scene, and then one autosaves it",
         [&]
         {
             close();
             writeOwnBackup();
         }},
        {"saves the scene", [&s] { Editor::RemoveSupersededStagedPayloads(s.scenePath, {}); }},
        {"leaves the file without its entry in the manifest",
         [&s] { std::filesystem::remove(Editor::SceneBackupFolderFor(s.scenePath) / "Manifest.json"); }},
    };
    for (const auto& [what, act] : others)
    {
        SCOPED_TRACE(what);
        ASSERT_NO_FATAL_FAILURE(act());

        ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        ASSERT_EQ(Editor::ScanForSceneRecovery(s.scenePath).StagedPayloads.size(), 1u) << "a crash loses the stroke";
        EXPECT_EQ(ReadAllBytes(s.stagedTzone), stroke);
        const std::filesystem::file_time_type written = std::filesystem::last_write_time(s.stagedTzone);
        ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        EXPECT_EQ(std::filesystem::last_write_time(s.stagedTzone), written) << "a copy that is there is written again";
    }
}

// A pull or another program can write or delete a terrain file after the last autosave.
TEST_F(SceneBackupRecoveryTests, TheRestoreQuestionNamesATerrainFileThatIsWrittenOrDeletedAfterTheAutosave)
{
    m_SceneFolder = AssetRootScratch() / "AfterTheAutosave";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    ASSERT_NO_FATAL_FAILURE(OpenAndAutosaveAStroke(s, 3.0f));
    const auto asks = [&s](std::string_view words)
    {
        return Editor::SceneRecoveryPromptText(Editor::ScanForSceneRecovery(s.scenePath), {}).find(words)
               != std::string::npos;
    };
    constexpr std::string_view kSaved = "saved after the autosaved changes to them began";
    constexpr std::string_view kDeleted = "deleted after the autosaved changes to them began";
    EXPECT_FALSE(asks(kSaved) || asks(kDeleted));
    std::filesystem::last_write_time(s.liveTzone,
                                     std::filesystem::last_write_time(s.liveTzone) + std::chrono::seconds(2));
    EXPECT_TRUE(asks(kSaved));
    ASSERT_TRUE(std::filesystem::remove(s.liveTzone));
    EXPECT_TRUE(asks(kDeleted));
    EXPECT_TRUE(asks("/AfterTheAutosave/Level_Zones/"));
    EXPECT_FALSE(asks(kSaved));
    ASSERT_TRUE(RecordStagedPayload(s.scenePath, s.payloadGuid, s.liveTzone));
    EXPECT_FALSE(asks(kDeleted)) << "an entry without the time says nothing about the file";
}

// The other editor is the one in use, so its copy of the terrain file stays until this editor has a new stroke.
TEST_F(SceneBackupRecoveryTests, AnAutosaveLeavesTheTerrainThatAnotherEditorAutosavedOverItsOwn)
{
    CrashState s;
    MakeCrashState(s, "two_strokes");
    ASSERT_NO_FATAL_FAILURE(OpenAndAutosaveAStroke(s, 3.0f));
    const std::string other = "the stroke of the other editor";
    WriteBytes(s.stagedTzone, other);
    std::filesystem::last_write_time(s.stagedTzone,
                                     std::filesystem::file_time_type::clock::now() + std::chrono::seconds(1));

    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    }
    EXPECT_EQ(ReadAllBytes(s.stagedTzone), std::vector<char>(other.begin(), other.end()));
    EXPECT_TRUE(Editor::ScanForSceneRecovery(s.scenePath).OlderThanLastChanges);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "another editor autosaved its own changes"), 1u);

    Stroke(s.payloadGuid, 4.0f);
    ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_NE(ReadAllBytes(s.stagedTzone), std::vector<char>(other.begin(), other.end()));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(s.scenePath).OlderThanLastChanges);
}

// The terrain of the other editor changes nothing in the scene of this one, whose strokes are in no backup now.
TEST_F(SceneBackupRecoveryTests, ATickMarksTheBackupOlderWhenAnotherEditorAutosavedOverItsTerrain)
{
    CrashState s;
    MakeCrashState(s, "strokes_replaced");
    ASSERT_NO_FATAL_FAILURE(OpenAndAutosaveAStroke(s, 3.0f));
    const auto tick = [&s] { return s.doc.SaveBackupCopy(Editor::SceneBackupRequest::WriteIfChanged); };
    ASSERT_EQ(tick(), Editor::SceneBackupWrite::UpToDate);
    ASSERT_FALSE(Editor::ScanForSceneRecovery(s.scenePath).OlderThanLastChanges);
    WriteBytes(s.stagedTzone, "the stroke of the other editor");
    std::filesystem::last_write_time(s.stagedTzone,
                                     std::filesystem::file_time_type::clock::now() + std::chrono::seconds(1));

    EXPECT_EQ(tick(), Editor::SceneBackupWrite::Written);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(s.scenePath).OlderThanLastChanges);
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::UpToDate) << "the backup misses the same strokes";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(s.scenePath).OlderThanLastChanges);
}

// Explicit Save writes the live file and deletes the staged sibling: a stale
// staged file left behind would be offered as "newer" recovery after a crash
// that happened AFTER the save.
TEST_F(SceneBackupRecoveryTests, ExplicitSaveWritesLiveAndRemovesStagedSibling)
{
    CrashState s;
    MakeCrashState(s, "save_supersedes_staging");

    ASSERT_TRUE(s.doc.Save());

    EXPECT_FALSE(std::filesystem::exists(s.stagedTzone))
        << "Save must delete the staged sibling it supersedes";
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash)
        << "the live file now holds the stroked payload (same bytes staging captured)";
    EXPECT_FALSE(TerrainService::Get().GetZonePayload(s.payloadGuid)->NeedsSave);
}

// ExplicitSaveWritesLiveAndRemovesStagedSibling in a project whose staged payload path passes the 260 characters of a
// plain Windows path: a good save removes the staged payload, so the next open offers nothing and a Restore writes no
// older bytes over the saved file.
TEST_F(SceneBackupRecoveryTests, AGoodSaveInADeepProjectRemovesTheStagedZonePayload)
{
    const ScopedDeepProject project(200);
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const GUID authored = GUID::Generate();
    const ECS::EntityHandle zone = MakeDirtyZone(world, authored, 1.0f);
    ASSERT_TRUE(doc.SaveAs(project.ScenePath));
    const GUID payload = CurrentPayloadGuid(world, zone);
    const std::filesystem::path live =
        Editor::SceneZonesFolderFor(project.ScenePath) / (authored.ToString() + ".tzone");
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    AssetMetadata meta{};
    if (!registry.TryGetAssetMetadata(payload, meta) || meta.Path.empty())
    {
        meta.Guid = payload;
        meta.Path = live;
        registry.RegisterAssetMetadata(meta);
    }

    Stroke(payload, 2.0f);
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(project.ScenePath, payload, live);
    ASSERT_GE(staged.native().size(), kPlainPathLimit) << PathToUtf8(staged);
    ASSERT_TRUE(IsOnDisk(staged));
    const std::vector<char> stagedBytes = ReadAllBytes(FileSystem::ExtendedLengthPath(staged));

    Stroke(payload, 3.0f);
    ASSERT_TRUE(doc.Save());
    const std::vector<char> savedBytes = ReadAllBytes(FileSystem::ExtendedLengthPath(live));
    ASSERT_NE(savedBytes, stagedBytes) << "the save holds the stroke to 3.0, the staged payload the stroke to 2.0";

    EXPECT_FALSE(IsOnDisk(staged)) << "a good save removes the staged payload";
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(project.ScenePath);
    EXPECT_FALSE(scan.RecoveryPending()) << "the next open offers no autosaved changes";
    (void)Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(ReadAllBytes(FileSystem::ExtendedLengthPath(live)), savedBytes)
        << "the saved file keeps the stroke to 3.0";
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(live);
}

#if defined(_WIN32)
// A staged payload that a program holds open at a good save stays on disk. The save logs the file and removes its
// manifest entry, so the next open does not offer its older bytes.
TEST_F(SceneBackupRecoveryTests, AStagedPayloadHeldOpenAtAGoodSaveIsNotOfferedAtTheNextOpen)
{
    CrashState s;
    MakeCrashState(s, "held_at_save");
    Stroke(s.payloadGuid, 3.0f);
    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        std::ifstream held(s.stagedTzone, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        ASSERT_TRUE(s.doc.Save());
    }
    const std::vector<char> savedBytes = ReadAllBytes(s.liveTzone);
    ASSERT_NE(savedBytes, s.stagedBytesAtCrash);
    ASSERT_TRUE(std::filesystem::exists(s.stagedTzone)) << "the held staged payload stays";
    const std::string warning = TestLog::FirstLineContaining(warnings, "stays after the save of");
    EXPECT_NE(warning.find(PathToUtf8(s.stagedTzone.filename())), std::string::npos) << warning;

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_FALSE(scan.RecoveryPending()) << "the next open offers no autosaved changes";
    (void)Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(ReadAllBytes(s.liveTzone), savedBytes) << "the saved file keeps the stroke to 3.0";
}
#endif

// After a crash, the scan sees recovery pending: the staged payload is listed
// and the backup scene (newer than the scene) is usable.
TEST_F(SceneBackupRecoveryTests, ScanDetectsRecoveryPendingAfterCrash)
{
    CrashState s;
    MakeCrashState(s, "scan_detects");

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_TRUE(scan.RecoveryPending());
    EXPECT_TRUE(scan.BackupSceneUsable) << "the backup scene is newer than the scene";
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    EXPECT_EQ(scan.StagedPayloads[0], s.stagedTzone);
}

// A good save holds the work of the backup scene and of the staged payloads, so the next open offers nothing.
TEST_F(SceneBackupRecoveryTests, AGoodSaveLeavesNothingToOffer)
{
    CrashState s;
    MakeCrashState(s, "scan_stale");

    ASSERT_TRUE(s.doc.Save());

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_FALSE(scan.BackupSceneUsable) << "the save holds the work of the backup scene";
    EXPECT_TRUE(scan.StagedPayloads.empty());
    EXPECT_FALSE(scan.RecoveryPending());
}

// A backup scene that a good save cannot remove: another program holds it, or its folder takes no change. The next open
// does not offer its older work, and a clean close deletes it.
TEST_F(SceneBackupRecoveryTests, ABackupSceneThatAGoodSaveCannotRemoveIsNotOffered)
{
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.SaveAs(scenePath));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::filesystem::path backup = Editor::SceneBackupPathFor(scenePath);
    const auto allWrite = std::filesystem::perms::owner_write | std::filesystem::perms::group_write
                          | std::filesystem::perms::others_write;
    {
        std::ifstream held(backup, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        std::filesystem::permissions(backup.parent_path(), allWrite, std::filesystem::perm_options::remove);
        EXPECT_TRUE(doc.Save());
        std::filesystem::permissions(backup.parent_path(), std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::add);
    }
    ASSERT_TRUE(std::filesystem::exists(backup)) << "control: the save removed the backup scene";

    EXPECT_FALSE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending()) << "the next open offers older work";
    Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(scenePath));
    EXPECT_FALSE(std::filesystem::exists(backup));
}

// RESTORE: promotion is an atomic rename — the live .tzone becomes byte-identical
// to what was staged, the staged file is consumed, and the open is pointed at the
// backup scene content under the real scene's identity.
TEST_F(SceneBackupRecoveryTests, RestorePromotesStagedBytesAndOpensBackup)
{
    CrashState s;
    MakeCrashState(s, "restore");

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_TRUE(scan.RecoveryPending());

    const Editor::SceneRecoveryResolution r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);

    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash)
        << "promotion must land the exact staged bytes on the live path";
    EXPECT_FALSE(std::filesystem::exists(s.stagedTzone)) << "the staged file was consumed";
    EXPECT_TRUE(r.UnpromotedPayloads.empty()) << "a promoted payload is not listed";
    EXPECT_TRUE(r.OpenedFromBackup);
    EXPECT_EQ(r.ContentPathToOpen, scan.BackupScenePath);
    EXPECT_EQ(r.DocumentPath, s.scenePath);
    EXPECT_TRUE(std::filesystem::exists(scan.BackupScenePath))
        << "the backup scene stays until the recovered session closes cleanly";
}

// RESTORE over a live payload the user cannot write, beside one the user can write: the refused
// promotion keeps the saved and the staged bytes, and the resolution lists only that payload.
TEST_F(SceneBackupRecoveryTests, RestoreOverAReadOnlyLivePayloadKeepsTheStagedBytes)
{
    CrashState s;
    MakeCrashState(s, "restore_read_only");
    const std::filesystem::path writableLive = Editor::SceneZonesFolderFor(s.scenePath) / "Writable.tzone";
    const std::vector<char> writableStagedBytes{'s', 't', 'a', 'g', 'e', 'd'};
    {
        std::ofstream saved(writableLive, std::ios::binary);
        saved << "saved";
        const GUID writableGuid = GUID::Generate();
        ASSERT_TRUE(RecordStagedPayload(s.scenePath, writableGuid, writableLive));
        std::ofstream staged(Editor::StagedZonePayloadPathFor(s.scenePath, writableGuid, writableLive), std::ios::binary);
        staged.write(writableStagedBytes.data(), static_cast<std::streamsize>(writableStagedBytes.size()));
    }

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_EQ(scan.StagedPayloads.size(), 2u);
    const auto allWrite = std::filesystem::perms::owner_write | std::filesystem::perms::group_write
                          | std::filesystem::perms::others_write;
    std::filesystem::permissions(s.liveTzone, allWrite, std::filesystem::perm_options::remove);

    const Editor::SceneRecoveryResolution r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    std::filesystem::permissions(s.liveTzone, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);

    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.liveBytesAtSave) << "a refused promotion leaves the live payload as saved";
    EXPECT_EQ(ReadAllBytes(writableLive), writableStagedBytes) << "the writable payload is promoted";
    ASSERT_EQ(r.UnpromotedPayloads.size(), 1u) << "the resolution lists the refused payload, and only it";
    EXPECT_EQ(r.UnpromotedPayloads.front().filename(), s.stagedTzone.filename());
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(s.scenePath);
    ASSERT_EQ(kept.size(), 1u);
    ASSERT_EQ(kept.front().StagedPayloads.size(), 1u);
    EXPECT_EQ(ReadAllBytes(kept.front().StagedPayloads.front()), s.stagedBytesAtCrash)
        << "the staged file is the only copy of the recovered edits";

    Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(s.scenePath)); // the recovered scene closes
    ASSERT_TRUE(Editor::ReturnKeptSceneBackup(kept.front()));
    const Editor::SceneRecoveryResolution again =
        Editor::ResolveRecoveryDecision(Editor::ScanForSceneRecovery(s.scenePath), Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(again.UnpromotedPayloads.empty());
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash) << "the next open restores the refused payload";
}

// A zone copy that autosave cannot write leaves the backup without the last strokes, so the backup is marked as older,
// also when the scene itself is written. The next good copy takes the mark away.
TEST_F(SceneBackupRecoveryTests, AZoneThatAutosaveCannotStageMarksTheBackupOlder)
{
    CrashState s;
    ASSERT_NO_FATAL_FAILURE(MakeCrashState(s, "Blocked"));
    const auto isOlder = [&s] { return Editor::ScanForSceneRecovery(s.scenePath).OlderThanLastChanges; };
    ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Skipped);
    EXPECT_FALSE(isOlder()) << "the backup has the stroke, and the scene has no other change";

    // A file does not replace a folder, so the write of the staged copy fails.
    ASSERT_TRUE(std::filesystem::remove(s.stagedTzone));
    ASSERT_TRUE(std::filesystem::create_directory(s.stagedTzone));
    ASSERT_NO_FATAL_FAILURE(Stroke(s.payloadGuid, 3.0f));
    ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::MissesTerrain);
    EXPECT_TRUE(isOlder());
    s.doc.MarkDirty();
    ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::MissesTerrain);
    EXPECT_TRUE(isOlder()) << "the scene is written, the stroke is not";

    ASSERT_TRUE(std::filesystem::remove(s.stagedTzone));
    ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_FALSE(isOlder());
}

// Autosave cannot write its copy of a new zone. The notice does not name the file that a save makes later, because
// nobody can find that name in the project.
TEST_F(SceneBackupRecoveryTests, TheNoticeOfANewZoneThatAutosaveCannotStageNamesNoFile)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const std::filesystem::path scenePath = m_SceneFolder / "Fresh.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const GUID payload = GUID::Generate();
    MakeDirtyZone(world, payload, 2.0f);
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::vector<std::filesystem::path> staged = Editor::ScanForSceneRecovery(scenePath).StagedPayloads;
    ASSERT_EQ(staged.size(), 1u);

    // A file does not replace a folder, so the write of the staged copy fails.
    ASSERT_TRUE(std::filesystem::remove(staged.front()));
    ASSERT_TRUE(std::filesystem::create_directory(staged.front()));
    ASSERT_NO_FATAL_FAILURE(Stroke(payload, 3.0f));
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::MissesTerrain);

    const std::string notice = doc.GetLastSaveFailure().value_or("");
    EXPECT_NE(notice.find("terrain that has no file"), std::string::npos) << notice;
    EXPECT_EQ(notice.find(".tzone"), std::string::npos) << notice;
    ASSERT_TRUE(std::filesystem::remove(staged.front()));
}

// Autosave has nothing to write when an undo ends at the saved scene, so the backup from before the undo stays. It is
// marked as older until autosave writes the next one.
TEST_F(SceneBackupRecoveryTests, AnUndoToTheSavedSceneMarksTheBackupOlder)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle lamp = world.CreateEntity();
    world.AddComponentImmediate(lamp, Components::Transform{});
    const std::filesystem::path scenePath = m_SceneFolder / "Undone.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const auto isOlder = [&scenePath] { return Editor::ScanForSceneRecovery(scenePath).OlderThanLastChanges; };

    for (int round = 0; round < 2; ++round)
    {
        SCOPED_TRACE(round);
        world.DestroyEntityImmediatePreserveHandle(lamp);
        doc.MarkDirty();
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        EXPECT_FALSE(isOlder());

        ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(lamp));
        world.AddComponentImmediate(lamp, Components::Transform{});
        doc.MarkClean();
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Skipped);
        EXPECT_TRUE(isOlder());
    }
}

// The prompt asks the first time. After a Restore that left payloads staged, it counts them, names
// their folder and the folder of the backup, states the fix and says what Discard deletes.
TEST_F(SceneBackupRecoveryTests, RecoveryPromptCountsThePayloadsARestoreLeftStaged)
{
    const std::filesystem::path scenePath = AssetRootScratch() / "Level.scene";
    const std::filesystem::path zonesDir = Editor::SceneZonesFolderFor(scenePath);
    const std::filesystem::path stagedZone = Editor::StagedZonePayloadPathFor(scenePath, GUID::Generate(), zonesDir / "Zone_0_0.tzone");
    const std::filesystem::path stagedNeighbor = Editor::StagedZonePayloadPathFor(scenePath, GUID::Generate(), zonesDir / "Zone_0_1.tzone");
    const std::filesystem::path stagedHeights = Editor::StagedZonePayloadPathFor(scenePath, GUID::Generate(), zonesDir / "Planet.gepage");

    Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scenePath);
    EXPECT_EQ(Editor::SceneRecoveryPromptText(scan, {}),
              "\"Level.scene\" has autosaved changes from a session that did not close cleanly.\n"
              "Restore them, or discard them and open the last saved version?");
    scan.StagedPayloads = {stagedZone, stagedNeighbor, stagedHeights};
    scan.LivePayloads = {zonesDir / "Zone_0_0.tzone", zonesDir / "Zone_0_1.tzone", zonesDir / "Planet.gepage"};
    const std::string kept =
        "What was not restored is in the folder \"" + PathToUtf8(scan.Folder) + "\". Discard deletes it.";
    EXPECT_EQ(Editor::SceneRecoveryPromptText(scan, {stagedZone}),
              "The autosaved changes to 1 file in \"Level_Zones\" could not be restored. The log has the reason.\n"
              "If the file is read-only, make it writable, then choose Restore. " + kept);
    EXPECT_EQ(Editor::SceneRecoveryPromptText(scan, {stagedZone, stagedNeighbor, stagedHeights}),
              "The autosaved changes to 3 files in \"Level_Zones\" could not be restored. The log has the reasons.\n"
              "If the files are read-only, make them writable, then choose Restore. " + kept);
}

// A Restore that a read-only live payload refuses opens the scene again, and the prompt that comes
// back counts the payload. The open with the Restore policy queues the plain open that shows it.
TEST_F(SceneBackupRecoveryTests, ARefusedRestoreShowsThePromptThatCountsThePayload)
{
    CrashState s;
    MakeCrashState(s, "refused_restore_prompt");
    // Without a newer backup scene, the Restore queues a plain open, which scans again.
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(s.scenePath)));

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    {
        const TestUtils::ScopedReadOnlyFile readOnly(s.liveTzone);
        controller.RequestOpenScene(s.scenePath, /*additive*/ false,
                                    Editor::SceneEditorController::OpenRestorePolicy::Restore);
        controller.Update(nullptr); // the refused Restore queues a plain open with the list
        controller.Update(nullptr); // the open scans again and shows the prompt
    }

    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");
    const auto* message = dynamic_cast<const Label*>(root.FindById("restore-backup-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetText(), Editor::SceneRecoveryPromptText(Editor::ScanForSceneRecovery(s.scenePath), {s.stagedTzone}));
}

// The first open of a scene with a staged payload asks the first-time question. A Restore that a
// read-only live payload refuses brings the prompt back with the count.
TEST_F(SceneBackupRecoveryTests, AFirstOpenAsksTheFirstTimeQuestion)
{
    CrashState s;
    MakeCrashState(s, "first_open_prompt");
    // Without a newer backup scene, the Restore queues a plain open, which scans again.
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(s.scenePath)));

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    controller.RequestOpenScene(s.scenePath, /*additive*/ false);
    controller.Update(nullptr);
    ASSERT_EQ(controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(controller.RespondToActiveModal("dontSave", nullptr));
    controller.Update(nullptr);

    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");
    const auto* message = dynamic_cast<const Label*>(root.FindById("restore-backup-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetText(), Editor::SceneRecoveryPromptText(Editor::ScanForSceneRecovery(s.scenePath), {}));

    {
        const TestUtils::ScopedReadOnlyFile readOnly(s.liveTzone);
        ASSERT_TRUE(controller.RespondToActiveModal("restore", nullptr));
        controller.Update(nullptr);
    }
    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");
    EXPECT_EQ(message->GetText(), Editor::SceneRecoveryPromptText(Editor::ScanForSceneRecovery(s.scenePath), {s.stagedTzone}));
}

#if defined(_WIN32)
// A handle with no delete sharing (std::ifstream on MSVC) keeps the staged file after its
// promotion, and one warning names it. The next scan finds the file again.
TEST_F(SceneBackupRecoveryTests, AStagedFileHeldOpenAfterItsPromotionIsLogged)
{
    CrashState s;
    MakeCrashState(s, "held_open");
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    std::vector<std::string> warnings;
    Editor::SceneRecoveryResolution r;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        std::ifstream held(s.stagedTzone, std::ios::binary);
        EXPECT_TRUE(held.is_open());
        r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    }

    EXPECT_TRUE(r.UnpromotedPayloads.empty());
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash);
    EXPECT_TRUE(std::filesystem::exists(s.stagedTzone));
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "could not remove"), 1u);
}

// A staged payload held open through a good save and the next autosave of its zone. The autosave records the payload
// in the manifest again but does not write it, so it keeps the mark of the save: the next open does not offer its older
// bytes, and a clean close deletes it.
TEST_F(SceneBackupRecoveryTests, AStagedPayloadHeldThroughASaveAndTheNextAutosaveIsNotOffered)
{
    CrashState s;
    MakeCrashState(s, "held_twice");
    Stroke(s.payloadGuid, 3.0f);
    std::vector<char> savedBytes;
    {
        std::ifstream held(s.stagedTzone, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        ASSERT_TRUE(s.doc.Save());
        savedBytes = ReadAllBytes(s.liveTzone);
        Stroke(s.payloadGuid, 4.0f);
        (void)s.doc.SaveBackupCopy();
    }
    ASSERT_NE(savedBytes, s.stagedBytesAtCrash);
    ASSERT_EQ(ReadAllBytes(s.stagedTzone), s.stagedBytesAtCrash) << "the autosave did not write the held payload";

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_TRUE(scan.StagedPayloads.empty()) << "the next open offers no staged payload";
    (void)Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(ReadAllBytes(s.liveTzone), savedBytes) << "the saved file keeps the stroke to 3.0";
    Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(s.scenePath));
    EXPECT_FALSE(std::filesystem::exists(s.stagedTzone)) << "a clean close deletes the superseded payload";
}

// A staged payload and its manifest held open at a good save. The manifest entry stays, but the save marks the payload,
// so the next open does not offer it and the log does not tell the user to answer Discard.
TEST_F(SceneBackupRecoveryTests, AStagedPayloadAndItsManifestHeldAtASaveAreNotOffered)
{
    CrashState s;
    MakeCrashState(s, "held_manifest");
    Stroke(s.payloadGuid, 3.0f);
    const std::filesystem::path manifest = Editor::SceneBackupFolderFor(s.scenePath) / "Manifest.json";
    std::vector<std::string> warnings;
    {
        std::ifstream held(s.stagedTzone, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        const ScopedUnreadableFile heldManifest(manifest);
        ASSERT_TRUE(heldManifest.Holds());
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        ASSERT_TRUE(s.doc.Save());
    }
    const std::vector<char> savedBytes = ReadAllBytes(s.liveTzone);
    ASSERT_NE(savedBytes, s.stagedBytesAtCrash);
    const std::string warning = TestLog::FirstLineContaining(warnings, "stays after the save of");
    EXPECT_NE(warning.find("The next open does not offer it"), std::string::npos) << warning;

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_FALSE(scan.RecoveryPending()) << "the next open offers no autosaved changes";
    (void)Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(ReadAllBytes(s.liveTzone), savedBytes) << "the saved file keeps the stroke to 3.0";
}

// After the program lets go of a marked staged payload, the next autosave writes the new stroke over it. The write
// clears the mark, so the next open offers the new bytes and Restore writes them.
TEST_F(SceneBackupRecoveryTests, AnAutosaveOverAMarkedStagedPayloadClearsTheMarkAndIsOffered)
{
    CrashState s;
    MakeCrashState(s, "autosave_after_mark");
    Stroke(s.payloadGuid, 3.0f);
    {
        std::ifstream held(s.stagedTzone, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        ASSERT_TRUE(s.doc.Save());
    }
    ASSERT_TRUE(Editor::ScanForSceneRecovery(s.scenePath).StagedPayloads.empty()) << "the save marked the held payload";
    const std::filesystem::file_time_type markTime = std::filesystem::last_write_time(s.stagedTzone);

    Stroke(s.payloadGuid, 4.0f);
    ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::vector<char> newStaged = ReadAllBytes(s.stagedTzone);
    ASSERT_NE(newStaged, s.stagedBytesAtCrash) << "the autosave wrote the stroke to 4.0";
    EXPECT_NE(std::filesystem::last_write_time(s.stagedTzone), markTime) << "the new write clears the mark";
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u) << "the next open offers the stroke to 4.0";
    (void)Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(ReadAllBytes(s.liveTzone), newStaged) << "Restore writes the stroke to 4.0";
}

// The mark is one exact write time with a part below one second. A whole second near the epoch of a file clock, as an
// archive or build tool writes, is no mark, and neither is the mark without its part below one second.
TEST_F(SceneBackupRecoveryTests, OnlyTheExactMarkKeepsAStagedPayloadFromTheScan)
{
    CrashState s;
    MakeCrashState(s, "exact_mark");
    Stroke(s.payloadGuid, 3.0f);
    {
        std::ifstream held(s.stagedTzone, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        ASSERT_TRUE(s.doc.Save());
    }
    // The entry that the next autosave writes again before its write of the held payload fails.
    ASSERT_TRUE(RecordStagedPayload(s.scenePath, s.payloadGuid, s.liveTzone));
    const std::filesystem::file_time_type mark = std::filesystem::last_write_time(s.stagedTzone);
    const std::filesystem::file_time_type markSecond = std::chrono::floor<std::chrono::seconds>(mark);
    ASSERT_NE(mark, markSecond) << "the mark has a part below one second";
    ASSERT_TRUE(Editor::ScanForSceneRecovery(s.scenePath).StagedPayloads.empty()) << "the save marked the payload";

    using namespace std::chrono_literals;
    const auto fileTimeOf = [](std::chrono::sys_seconds time)
    { return std::chrono::clock_cast<std::chrono::file_clock>(time); };
    // The second after the epoch of each standard library's file clock: 1601 (MSVC), 1970 (libc++), 2174 (libstdc++).
    const std::filesystem::file_time_type notMarks[] = {
        markSecond, std::filesystem::file_time_type{} + 1s,
        fileTimeOf(std::chrono::sys_days{std::chrono::year{1970} / 1 / 1} + 1s),
        fileTimeOf(std::chrono::sys_days{std::chrono::year{2174} / 1 / 1} + 1s)};
    for (const std::filesystem::file_time_type time : notMarks)
    {
        std::filesystem::last_write_time(s.stagedTzone, time);
        EXPECT_EQ(Editor::ScanForSceneRecovery(s.scenePath).StagedPayloads.size(), 1u)
            << "a whole-second time is no mark: " << time.time_since_epoch().count();
    }
    std::filesystem::last_write_time(s.stagedTzone, mark);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(s.scenePath).StagedPayloads.empty()) << "the exact mark hides the payload";
}

// The save that marks a held staged payload also removes its manifest entry. A discard after the program lets go
// deletes the payload, so the backup folder goes too.
TEST_F(SceneBackupRecoveryTests, ADiscardDeletesAMarkedStagedPayloadThatTheManifestNoLongerLists)
{
    CrashState s;
    MakeCrashState(s, "held_then_discarded");
    Stroke(s.payloadGuid, 3.0f);
    {
        std::ifstream held(s.stagedTzone, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        ASSERT_TRUE(s.doc.Save());
    }
    ASSERT_TRUE(std::filesystem::exists(s.stagedTzone)) << "the held staged payload stayed at the save";

    Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(s.scenePath));
    EXPECT_FALSE(std::filesystem::exists(s.stagedTzone)) << "the discard deletes the marked payload";
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneBackupFolderFor(s.scenePath))) << "the backup folder goes";
}

// A discard names each superseded payload that it deletes. A warning names one that a program still holds and gives the
// fix, and the next discard tries again.
TEST_F(SceneBackupRecoveryTests, ADiscardNamesTheSupersededPayloadsThatItDeletesAndTriesAHeldOneAgain)
{
    CrashState s;
    MakeCrashState(s, "superseded_logged");
    Stroke(s.payloadGuid, 3.0f);
    {
        std::ifstream held(s.stagedTzone, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        ASSERT_TRUE(s.doc.Save());
    }
    const std::string name = PathToUtf8(s.stagedTzone.filename());
    std::vector<std::string> lines;
    {
        std::ifstream held(s.stagedTzone, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(s.scenePath));
    }
    ASSERT_TRUE(std::filesystem::exists(s.stagedTzone)) << "the held payload stays";
    const std::string warning = TestLog::FirstLineContaining(lines, "was not deleted");
    EXPECT_NE(warning.find(name), std::string::npos) << warning;
    EXPECT_NE(warning.find("Delete it when"), std::string::npos) << warning;

    lines.clear();
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(s.scenePath));
    }
    EXPECT_FALSE(std::filesystem::exists(s.stagedTzone)) << "the next discard deletes the payload";
    const std::string deleted = TestLog::FirstLineContaining(lines, "Scene recovery: deleted");
    EXPECT_NE(deleted.find(name), std::string::npos) << deleted;
}
#endif

// A save that does not write the live zone file keeps the staged payload, the only copy of the autosaved stroke, and
// the next open offers it.
TEST_F(SceneBackupRecoveryTests, ASaveThatDoesNotWriteTheLiveZoneKeepsItsStagedPayload)
{
    CrashState s;
    MakeCrashState(s, "live_write_fails");
    {
        const TestUtils::ScopedReadOnlyFile readOnly(s.liveTzone);
        (void)s.doc.Save();
    }
    ASSERT_EQ(ReadAllBytes(s.liveTzone), s.liveBytesAtSave) << "the read-only live file keeps the saved bytes";

    EXPECT_EQ(ReadAllBytes(s.stagedTzone), s.stagedBytesAtCrash) << "the staged payload stays";
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u) << "the next open offers the staged payload";
    EXPECT_EQ(scan.StagedPayloads.front(), s.stagedTzone);
}

// A staged file without the mark that the manifest does not list is neither offered nor deleted: nothing tells what it
// holds.
TEST_F(SceneBackupRecoveryTests, AnUnmarkedStagedFileThatTheManifestDoesNotListIsKept)
{
    CrashState s;
    MakeCrashState(s, "unlisted_unmarked");
    const std::filesystem::path unlisted =
        Editor::SceneBackupFolderFor(s.scenePath) / (GUID::Generate().ToString() + ".tzone.backup");
    {
        std::ofstream file(unlisted, std::ios::binary);
        file << "unlisted";
    }

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    EXPECT_EQ(scan.StagedPayloads.front(), s.stagedTzone) << "the scan offers only the listed payload";
    EXPECT_TRUE(scan.SupersededPayloads.empty());
    Editor::DiscardSceneBackups(scan);
    EXPECT_TRUE(std::filesystem::exists(unlisted)) << "the discard keeps the unlisted file";
}

// Only the mark of a save keeps a staged payload from the scan. A live file that is newer because another program wrote
// it after the autosave, or because the clock changed, does not hide the staged payload, which can be the only copy of
// the user's work.
TEST_F(SceneBackupRecoveryTests, AStagedPayloadOlderThanALiveFileThatNoSaveWroteIsOffered)
{
    CrashState s;
    MakeCrashState(s, "live_newer");
    std::filesystem::last_write_time(s.liveTzone,
                                     std::filesystem::file_time_type::clock::now() + std::chrono::hours(1));

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u) << "the next open offers the staged payload";
    EXPECT_EQ(scan.StagedPayloads.front(), s.stagedTzone);
}

// DECLINE: all staging is deleted, the live .tzone keeps the last-saved bytes,
// and the open is pointed at the last saved scene.
TEST_F(SceneBackupRecoveryTests, DiscardDeletesStagingAndKeepsLastSavedBytes)
{
    CrashState s;
    MakeCrashState(s, "discard");

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_TRUE(scan.RecoveryPending());

    const Editor::SceneRecoveryResolution r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Discard);

    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.liveBytesAtSave)
        << "decline must leave the last explicit Save untouched";
    EXPECT_FALSE(std::filesystem::exists(s.stagedTzone));
    EXPECT_FALSE(std::filesystem::exists(scan.BackupScenePath));
    EXPECT_FALSE(r.OpenedFromBackup);
    EXPECT_EQ(r.ContentPathToOpen, s.scenePath);
    EXPECT_FALSE(Editor::ScanForSceneRecovery(s.scenePath).RecoveryPending())
        << "no prompt on the next open";
}

// The path of an [include] is relative to the scene, and the backup is in the editor folder. The backup has the line of
// the scene, because the restore of a deleted scene copies the text back to the scene's folder.
TEST_F(SceneBackupRecoveryTests, TheBackupOfASceneWithAnIncludeIsRestored)
{
    constexpr std::string_view kIncludeLine = "[include path=\"Shared/Parts.scene\"]\n";
    m_SceneFolder = AssetRootScratch() / "Scenes";
    std::filesystem::create_directories(m_SceneFolder / "Shared");
    WriteBytes(m_SceneFolder / "Shared" / "Parts.scene",
               "[scene name=\"Parts\" version=1]\n\n[embed id=\"red_paint\" type=\"Material\"]\nroughness = 0.25\n");
    const std::filesystem::path scene = m_SceneFolder / "Yard.scene";
    WriteBytes(scene, "[scene name=\"Yard\" version=1]\n\n" + std::string(kIncludeLine) + "\n[entity id=\"shed\"]\n");
    const auto hasTheLine = [&](const std::filesystem::path& file)
    {
        const std::vector<char> bytes = ReadAllBytes(file);
        return std::string_view(bytes.data(), bytes.size()).find(kIncludeLine) != std::string_view::npos;
    };
    {
        World world;
        Editor::SceneDocumentManager crashed;
        crashed.SetWorld(&world);
        ASSERT_TRUE(crashed.OpenSceneReplace(scene));
        crashed.MarkDirty();
        ASSERT_EQ(crashed.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    }
    std::filesystem::last_write_time(scene, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scene);
    ASSERT_TRUE(scan.BackupSceneUsable);
    EXPECT_TRUE(hasTheLine(scan.BackupScenePath));

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneRecovered(scan.BackupScenePath, scene));
    while (doc.IsSceneBuildInProgress())
        doc.PumpSceneBuild(std::chrono::milliseconds(100));
    // With the scene gone, the save has only the line of the backup. Its path starts at the folder of the scene.
    ASSERT_TRUE(std::filesystem::remove(scene));
    ASSERT_TRUE(doc.Save(Editor::DegradedSavePolicy::SaveAnyway));
    EXPECT_TRUE(hasTheLine(scene));
}

// The registry gives a file outside the asset folders a GUID for this process only. The next start does not know it.
// So the backup of such a scene is found by the path of the file, also after a save has listed the file.
TEST_F(SceneBackupRecoveryTests, TheBackupOfASceneOutsideTheAssetFoldersIsOfferedAfterARestart)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    for (const bool saves : {false, true})
    {
        SCOPED_TRACE(saves ? "after a save" : "after an open");
        const std::filesystem::path scene = m_Dir / (saves ? "Saved.scene" : "Opened.scene");
        std::ofstream(scene, std::ios::binary) << "[scene name=\"Level\" version=1]\n\n[entity id=\"a\"]\n";
        std::filesystem::path backup;
        {
            World world;
            Editor::SceneDocumentManager crashed;
            crashed.SetWorld(&world);
            ASSERT_TRUE(crashed.OpenSceneReplace(scene));
            if (saves)
            {
                ASSERT_TRUE(crashed.Save());
            }
            crashed.MarkDirty();
            ASSERT_EQ(crashed.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
            backup = Editor::SceneBackupPathFor(scene);
            ASSERT_TRUE(std::filesystem::exists(backup));
        }
        std::filesystem::last_write_time(scene, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));

        assets.UnregisterAssetPath(scene); // The registry of the next start does not list the file.
        const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scene);
        EXPECT_TRUE(scan.RecoveryPending()) << PathToUtf8(backup);
        EXPECT_EQ(scan.BackupScenePath, backup);
        std::error_code ec;
        std::filesystem::remove_all(backup.parent_path(), ec);
    }
}

// The path keys the backup, not the name of the file: the editor never offers the backup of another scene.
TEST_F(SceneBackupRecoveryTests, TwoScenesOfOneNameOutsideTheAssetFoldersHaveABackupEach)
{
    const std::filesystem::path north = m_Dir / "North" / "Level.scene";
    const std::filesystem::path south = m_Dir / "South" / "Level.scene";
    for (const std::filesystem::path& scene : {north, south})
    {
        std::filesystem::create_directories(scene.parent_path());
        std::ofstream(scene, std::ios::binary) << "[scene name=\"Level\" version=1]\n\n[entity id=\"a\"]\n";
        std::filesystem::last_write_time(scene, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    }
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(north));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);

    EXPECT_NE(Editor::SceneBackupFolderFor(north), Editor::SceneBackupFolderFor(south));
    EXPECT_TRUE(Editor::ScanForSceneRecovery(north).RecoveryPending());
    EXPECT_FALSE(Editor::ScanForSceneRecovery(south).RecoveryPending());
}

// Clean close (what SceneEditorController::CleanupBackupsForCleanClose runs on
// scene switch and quit): no backup litter survives — no staged payloads,
// no leftover atomic-write temps, no backup scene — so the next open of this
// scene sees no recovery prompt.
TEST_F(SceneBackupRecoveryTests, CleanCloseLeavesNoBackupLitter)
{
    CrashState s;
    MakeCrashState(s, "clean_close");

    // A crashed staging write can also leave the temporary sibling of a process that ended (99999999 is no pid).
    const std::filesystem::path stagedTemp = PathFromUtf8(PathToUtf8(s.stagedTzone) + ".ge-99999999-1-1.tmp");
    WriteBytes(stagedTemp, "garbage");

    Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(s.scenePath));

    EXPECT_FALSE(std::filesystem::exists(s.stagedTzone));
    EXPECT_FALSE(std::filesystem::exists(stagedTemp));
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneBackupPathFor(s.scenePath)));
    EXPECT_TRUE(std::filesystem::exists(s.liveTzone)) << "the live payload is never touched";
    EXPECT_FALSE(Editor::ScanForSceneRecovery(s.scenePath).RecoveryPending());
}

// A scene name that the active code page cannot hold: the writers' staged name is the scan's, the scan
// finds the backup scene and the staged payload and skips another file, and a Restore promotes the bytes.
TEST_F(SceneBackupRecoveryTests, ARestoreRecoversASceneNamedOutsideTheCodePage)
{
    const CrashLeftovers leftovers = WriteCrashLeftovers(m_Dir, NameOutsideTheCodePage());
    std::filesystem::path otherFileName = NameOutsideTheCodePage();
    otherFileName += ".txt";
    WriteBytes(leftovers.LivePayload.parent_path() / otherFileName, "not a payload");
    EXPECT_EQ(Editor::StagedZonePayloadPathFor(leftovers.ScenePath, leftovers.PayloadGuid, leftovers.LivePayload),
              leftovers.StagedPayload);

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(leftovers.ScenePath);
    EXPECT_EQ(scan.BackupScenePath, leftovers.BackupScenePath);
    EXPECT_TRUE(scan.BackupSceneUsable);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    EXPECT_EQ(scan.StagedPayloads.front(), leftovers.StagedPayload);

    const Editor::SceneRecoveryResolution r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(r.UnpromotedPayloads.empty());
    const std::string staged = "staged payload";
    EXPECT_EQ(ReadAllBytes(leftovers.LivePayload), std::vector<char>(staged.begin(), staged.end()));
    EXPECT_FALSE(std::filesystem::exists(leftovers.StagedPayload));
    EXPECT_EQ(r.ContentPathToOpen, leftovers.BackupScenePath);
}

// A scene name that the active code page cannot hold: a Discard deletes the backup scene, the staged
// payload and its atomic-write temp, and keeps the live payload.
TEST_F(SceneBackupRecoveryTests, ADiscardClearsTheBackupsOfASceneNamedOutsideTheCodePage)
{
    const CrashLeftovers leftovers = WriteCrashLeftovers(m_Dir, NameOutsideTheCodePage());
    std::filesystem::path stagedTemp = leftovers.StagedPayload;
    stagedTemp += ".ge-99999999-1-1.tmp";
    WriteBytes(stagedTemp, "partial write");

    Editor::ResolveRecoveryDecision(Editor::ScanForSceneRecovery(leftovers.ScenePath), Editor::SceneBackupChoice::Discard);

    EXPECT_FALSE(std::filesystem::exists(leftovers.BackupScenePath));
    EXPECT_FALSE(std::filesystem::exists(leftovers.StagedPayload));
    EXPECT_FALSE(std::filesystem::exists(stagedTemp));
    EXPECT_TRUE(std::filesystem::exists(leftovers.LivePayload));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(leftovers.ScenePath).RecoveryPending());
}

// A discard of a scene outside the asset root leaves no empty folder of the scene's path in the editor folder.
TEST_F(SceneBackupRecoveryTests, ADiscardOutsideTheAssetRootLeavesNoEmptyFolderOfTheScenesPath)
{
    const CrashLeftovers leftovers = WriteCrashLeftovers(m_Dir, "Level");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(leftovers.ScenePath);
    ASSERT_TRUE(std::filesystem::is_directory(folder));

    Editor::ResolveRecoveryDecision(Editor::ScanForSceneRecovery(leftovers.ScenePath), Editor::SceneBackupChoice::Discard);

    EXPECT_FALSE(std::filesystem::exists(folder)) << PathToUtf8(folder);
}

// An autosave tick of a dirty scene with a terrain zone under the asset root adds no file beside the scene.
// It writes the backup scene and the staged payload in the editor folder, at the scene's path under the
// asset root. After a crash the scan offers them from there, and a Restore promotes the payload.
TEST_F(SceneBackupRecoveryTests, AnAutosaveWritesItsBackupsInTheEditorFolderAndARestoreReadsThem)
{
    m_SceneFolder = AssetRootScratch() / "Scenes";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");

    EXPECT_EQ(FilesUnder(m_SceneFolder), s.filesBeforeTick) << "autosave must write nothing beside the scene";
    const std::filesystem::path backups = Editor::SceneBackupFolderFor(s.scenePath);
    EXPECT_EQ(backups.parent_path(), Editor::GetCurrentEditorProjectPaths().projectEditorRoot / "Backups");
    const std::filesystem::path backupScene = backups / "Scene.backup.scene";
    EXPECT_EQ(Editor::ReadSceneBackupFile(s.scenePath), Editor::SceneBackupFile::Backup);
    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(s.scenePath, s.payloadGuid, s.liveTzone);
    EXPECT_EQ(staged.parent_path(), backups);
    EXPECT_EQ(ReadAllBytes(staged), s.stagedBytesAtCrash);

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_TRUE(scan.RecoveryPending());
    EXPECT_EQ(scan.BackupScenePath, backupScene);
    const Editor::SceneRecoveryResolution r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(r.UnpromotedPayloads.empty());
    EXPECT_TRUE(r.OpenedFromBackup);
    EXPECT_EQ(r.ContentPathToOpen, backupScene);
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash);
    EXPECT_FALSE(std::filesystem::exists(staged));
}

// A good Save removes the scene's backup scene and its staged payload from the editor folder.
TEST_F(SceneBackupRecoveryTests, AGoodSaveRemovesTheBackupsFromTheEditorFolder)
{
    m_SceneFolder = AssetRootScratch() / "Scenes";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path backupScene = Editor::SceneBackupPathFor(s.scenePath);
    ASSERT_EQ(Editor::ReadSceneBackupFile(s.scenePath), Editor::SceneBackupFile::Backup);

    ASSERT_TRUE(s.doc.Save());

    EXPECT_FALSE(std::filesystem::exists(backupScene));
    EXPECT_FALSE(std::filesystem::exists(s.stagedTzone));
    EXPECT_EQ(FilesUnder(m_SceneFolder), s.filesBeforeTick);
}

// A Save As to a new path removes the backups of the scene the document came from: the new file holds that
// work, and that scene, which is still unchanged, must not offer it again as unsaved after a clean close.
TEST_F(SceneBackupRecoveryTests, ASaveAsToANewPathRemovesTheBackupsOfThePreviousScene)
{
    m_SceneFolder = AssetRootScratch() / "Scenes";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path backupScene = Editor::SceneBackupPathFor(s.scenePath);
    ASSERT_EQ(Editor::ReadSceneBackupFile(s.scenePath), Editor::SceneBackupFile::Backup);
    ASSERT_TRUE(std::filesystem::exists(s.stagedTzone));

    ASSERT_TRUE(s.doc.SaveAs(m_SceneFolder / "Copy.scene"));

    EXPECT_FALSE(std::filesystem::exists(backupScene));
    EXPECT_FALSE(std::filesystem::exists(s.stagedTzone));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(s.scenePath).RecoveryPending());
}

// A Save whose scene write fails keeps the autosave backup, and the next open still offers it.
TEST_F(SceneBackupRecoveryTests, AFailedSaveKeepsTheBackupAndTheNextOpenOffersIt)
{
    m_SceneFolder = AssetRootScratch() / "Scenes";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    // No save wrote this zone, so the staged copy is the only file that has its strokes.
    MakeDirtyZone(s.world, GUID::Generate(), 5.0f);
    ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::filesystem::path backupScene = Editor::SceneBackupPathFor(s.scenePath);
    ASSERT_EQ(Editor::ReadSceneBackupFile(s.scenePath), Editor::SceneBackupFile::Backup);
    const std::vector<char> backupBytes = ReadAllBytes(backupScene);

    // A read-only scene file in a read-only folder refuses a write in place and a replace.
    const auto allWrite = std::filesystem::perms::owner_write | std::filesystem::perms::group_write
                          | std::filesystem::perms::others_write;
    std::filesystem::permissions(s.scenePath, allWrite, std::filesystem::perm_options::remove);
    std::filesystem::permissions(m_SceneFolder, allWrite, std::filesystem::perm_options::remove);
    const bool saved = s.doc.Save();
    std::filesystem::permissions(m_SceneFolder, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    std::filesystem::permissions(s.scenePath, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);

    ASSERT_FALSE(saved) << "the test needs a scene write that fails";
    EXPECT_EQ(ReadAllBytes(backupScene), backupBytes) << "a failed Save keeps the backup scene";
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_EQ(scan.BackupScenePath, backupScene);
    EXPECT_EQ(scan.StagedPayloads.size(), 1u) << "the backup scene names a zone that no file has";
    EXPECT_TRUE(scan.BackupSceneUsable) << "the next open offers the backup";
}

// A scene in a copied folder can use the zone file of the first folder, beside an unused copy of that file.
// Autosave does not stage such a zone, so a restore does not write the copy that the scene does not use.
TEST_F(SceneBackupRecoveryTests, ARestoreWritesNoZoneFileThatTheSceneDoesNotUse)
{
    m_SceneFolder = AssetRootScratch() / "Scenes" / "A";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path copiedScene = AssetRootScratch() / "Scenes" / "B" / "Level.scene";
    const std::filesystem::path unusedCopy = Editor::SceneZonesFolderFor(copiedScene) / s.liveTzone.filename();
    std::filesystem::create_directories(unusedCopy.parent_path());
    std::filesystem::copy_file(s.liveTzone, unusedCopy);
    const std::vector<char> unusedCopyBytes = ReadAllBytes(unusedCopy);

    OpenCopiedScene(s, copiedScene);
    const std::vector<char> liveBytesAtOpen = ReadAllBytes(s.liveTzone);
    Stroke(s.payloadGuid, 3.0f);
    EXPECT_NE(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Failed); // the autosave tick

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(copiedScene);
    const Editor::SceneRecoveryResolution r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(r.UnpromotedPayloads.empty());
    EXPECT_EQ(ReadAllBytes(unusedCopy), unusedCopyBytes) << "a restore writes no file that the scene does not use";
    EXPECT_NE(ReadAllBytes(s.liveTzone), liveBytesAtOpen) << "the restore writes the zone file that the scene uses";
}

// A zone whose file is in another folder than the scene's zones folder is backed up, and a restore writes its file.
TEST_F(SceneBackupRecoveryTests, AZoneFileInAnotherFolderIsBackedUpAndRestoredOntoThatFile)
{
    m_SceneFolder = AssetRootScratch() / "Scenes" / "A";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path otherScene = AssetRootScratch() / "Scenes" / "B" / "Level.scene";
    OpenCopiedScene(s, otherScene);
    const std::vector<char> liveBytesAtOpen = ReadAllBytes(s.liveTzone);
    Stroke(s.payloadGuid, 3.0f);
    ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written); // the autosave tick

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(otherScene);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u) << "the zone file in the first folder is backed up";
    const std::vector<char> stagedBytes = ReadAllBytes(scan.StagedPayloads.front());
    ASSERT_NE(stagedBytes, liveBytesAtOpen);
    const Editor::SceneRecoveryResolution r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(r.UnpromotedPayloads.empty());
    EXPECT_EQ(ReadAllBytes(s.liveTzone), stagedBytes) << "the restore writes the zone file that the scene uses";
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneZonesFolderFor(otherScene) / s.liveTzone.filename()));
}

// A scene renamed and moved in the project keeps its backup: the next open of the new path offers it.
TEST_F(SceneBackupRecoveryTests, ASceneRenamedAndMovedInTheProjectIsOfferedItsBackup)
{
    m_SceneFolder = AssetRootScratch() / "Scenes";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path moved = AssetRootScratch() / "Moved" / "Renamed.scene";
    std::filesystem::create_directories(moved.parent_path());
    std::filesystem::rename(s.scenePath, moved);
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RenameAssetPath(s.scenePath, moved));

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(moved);
    EXPECT_TRUE(scan.BackupSceneUsable) << "the backup scene is offered at the new path";
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    EXPECT_EQ(ReadAllBytes(scan.StagedPayloads.front()), s.stagedBytesAtCrash);
    EXPECT_FALSE(Editor::ScanForSceneRecovery(s.scenePath).RecoveryPending()) << "the old path has no backup";
}

// The orphan backup of a scene in this test's asset root folder that `recordedPath` names, or null.
const Editor::OrphanSceneBackup* FindOrphan(const std::vector<Editor::OrphanSceneBackup>& orphans,
                                            const std::string& recordedPath)
{
    const auto it = std::ranges::find(orphans, recordedPath, &Editor::OrphanSceneBackup::RecordedScenePath);
    return it != orphans.end() ? &*it : nullptr;
}

// Saves the scene of `project` and writes its autosave backup, as a session does before it crashes. The saved scene is
// an hour older than its backup.
void SaveAndAutosaveDeepScene(Editor::SceneDocumentManager& doc, World& world, const ScopedDeepProject& project)
{
    doc.SetWorld(&world);
    doc.NewSceneUntitled(nullptr);
    ASSERT_TRUE(doc.SaveAs(project.ScenePath));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::filesystem::path backup = Editor::SceneBackupPathFor(project.ScenePath);
    ASSERT_GE(backup.native().size(), kPlainPathLimit) << PathToUtf8(backup);
    ASSERT_EQ(PathToUtf8(backup.parent_path().filename()),
              EngineCore::GetInstance().GetAssetManager().GetRegistry().GetAssetGUID(project.ScenePath).ToString());
    std::filesystem::path extended;
    std::filesystem::last_write_time(FileSystem::SystemPathOf(project.ScenePath, extended),
                                     std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
}

// In a project whose root makes the backup paths pass the 260 characters of a plain Windows path, the autosave writes
// the backup, the next open offers it and a Restore opens it, and a good save removes it. The root lengths cover the
// band where the backup folder has a plain path and its scene file does not, the band where neither has one, and a
// scene path past the limit too.
TEST_F(SceneBackupRecoveryTests, AnAutosaveInADeepProjectIsOfferedAtTheNextOpenAndAGoodSaveRemovesIt)
{
    for (const std::size_t rootLength : {std::size_t{190}, std::size_t{240}, std::size_t{300}})
    {
        SCOPED_TRACE("project root of " + std::to_string(rootLength) + " characters");
        const ScopedDeepProject project(rootLength);
        World crashedWorld;
        Editor::SceneDocumentManager crashed;
        ASSERT_NO_FATAL_FAILURE(SaveAndAutosaveDeepScene(crashed, crashedWorld, project));
        const std::filesystem::path backup = Editor::SceneBackupPathFor(project.ScenePath);

        World world;
        Editor::EditorChangeNotifications notifications;
        UIElement root("TestRoot");
        Editor::SceneEditorController controller;
        controller.AttachToRoot(root, world, notifications, nullptr);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(controller, project.ScenePath));
        ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup") << "the next open offers the backup";
        ASSERT_TRUE(controller.RespondToActiveModal("restore", nullptr));
        controller.Update(nullptr); // the queued open of the autosaved scene
        ASSERT_TRUE(controller.IsSceneDirty()) << "the Restore opens the autosaved scene";

        std::string error;
        ASSERT_TRUE(controller.SaveActiveScene(&error)) << error;
        EXPECT_FALSE(IsOnDisk(backup)) << "a good save removes the backup";
        EXPECT_FALSE(Editor::ScanForSceneRecovery(project.ScenePath).RecoveryPending());
    }
}

// In a deep project, a file at the backup name that is not the scene's backup is kept, and the autosave says so.
TEST_F(SceneBackupRecoveryTests, AnAutosaveInADeepProjectKeepsAFileAtTheBackupNameThatIsNotItsBackup)
{
    const ScopedDeepProject project(240);
    World world;
    Editor::SceneDocumentManager doc;
    ASSERT_NO_FATAL_FAILURE(SaveAndAutosaveDeepScene(doc, world, project));
    const std::filesystem::path backup = Editor::SceneBackupPathFor(project.ScenePath);
    const std::string otherFile = "[scene version=1]\n";
    ASSERT_TRUE(FileSystem::ReplaceFileContents(backup, otherFile));

    doc.MarkDirty();
    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::RefusedNameTaken);
    String text;
    ASSERT_TRUE(ReadFileTextShared(backup, text));
    EXPECT_EQ(static_cast<std::string>(text), otherFile) << "the autosave wrote over another file";
}

// In a deep project, the backup of a scene deleted outside the Editor is offered as an orphan, and a Discard removes
// its folder.
TEST_F(SceneBackupRecoveryTests, TheBackupOfASceneDeletedInADeepProjectIsOfferedAndADiscardRemovesIt)
{
    const ScopedDeepProject project(240);
    World world;
    Editor::SceneDocumentManager doc;
    ASSERT_NO_FATAL_FAILURE(SaveAndAutosaveDeepScene(doc, world, project));
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(project.ScenePath);
    std::filesystem::path extendedScene;
    ASSERT_TRUE(std::filesystem::remove(FileSystem::SystemPathOf(project.ScenePath, extendedScene)));

    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, "Deep.scene");
    ASSERT_NE(orphan, nullptr) << "the deleted scene's backup is offered";
    EXPECT_TRUE(orphan->Scan.BackupSceneUsable);
    Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Discard);
    EXPECT_FALSE(IsOnDisk(folder)) << "a Discard removes the backup folder";
}

// A scene deleted from the project with its zone folder leaves an orphan backup. The scan lists it with its
// recorded path in UTF-8, relative to the project with '/' separators. A restore writes the scene and its zone there.
TEST_F(SceneBackupRecoveryTests, ADeletedScenesBackupIsAnOrphanThatARestoreWritesAtItsRecordedPath)
{
#if defined(_WIN32)
    // The scene write and asset registration convert paths through the code page (#4246).
    m_SceneFolder = AssetRootScratch() / "Scenes";
#else
    m_SceneFolder = AssetRootScratch() / NameOutsideTheCodePage();
#endif
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(s.scenePath);
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(s.liveTzone);
    ASSERT_TRUE(std::filesystem::remove(s.scenePath));
    ASSERT_TRUE(std::filesystem::remove_all(Editor::SceneZonesFolderFor(s.scenePath)) > 0);

    const std::string recorded =
        PathToUtf8(AssetRootScratch().filename()) + "/" + PathToUtf8(m_SceneFolder.filename()) + "/Level.scene";
    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, recorded);
    ASSERT_NE(orphan, nullptr) << "the scan lists the backup with its recorded path";
    EXPECT_EQ(Editor::OrphanSceneBackupPromptText(*orphan),
              "\"" + recorded + "\" is no longer in the project, and it has autosaved changes"
                  + PromptTimeOf(orphan->Scan)
                  + " from a session that did not close cleanly.\nRestore them as a new scene at that path, or discard "
                    "them?");
    EXPECT_TRUE(orphan->Scan.BackupSceneUsable);
    ASSERT_EQ(orphan->Scan.StagedPayloads.size(), 1u);
    // One notice for every failure: of the scene, of a zone, or of both.
    EXPECT_EQ(Editor::OrphanSceneBackupNotRestoredText(*orphan),
              "Not all autosaved changes for \"" + recorded + "\" could be restored. The log has the reason. What was "
              "not restored is kept in the folder \"" + PathToUtf8(orphan->Scan.Folder) +
              "\", and the editor offers it again when you next open a scene.");

    EXPECT_TRUE(Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Restore).NotRestored.empty());
    EXPECT_TRUE(std::filesystem::exists(s.scenePath)) << "the restore writes the scene at its recorded path";
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash);
    EXPECT_EQ(FindOrphan(Editor::ScanForOrphanSceneBackups(), recorded), nullptr) << "it is offered once";
}

// A scene file deleted outside the editor keeps its record in the registry. Its backup is still offered once.
TEST_F(SceneBackupRecoveryTests, TheBackupOfASceneDeletedOutsideTheEditorIsOfferedOnce)
{
    m_SceneFolder = AssetRootScratch() / "DeletedOutside";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    ASSERT_TRUE(std::filesystem::remove(s.scenePath));
    AssetMetadata meta{};
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(
        GUID(Editor::SceneBackupIdentityFor(s.scenePath)), meta))
        << "the registry keeps the deleted scene's record";

    const std::string recorded = PathToUtf8(AssetRootScratch().filename()) + "/DeletedOutside/Level.scene";
    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, recorded);
    ASSERT_NE(orphan, nullptr) << "the backup is offered";
    EXPECT_FALSE(orphan->PathTaken);
    EXPECT_TRUE(Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Restore).NotRestored.empty());
    EXPECT_TRUE(std::filesystem::exists(s.scenePath));
    EXPECT_EQ(FindOrphan(Editor::ScanForOrphanSceneBackups(), recorded), nullptr) << "it is offered once";
}

// A backup whose recorded path is not a scene file name is not offered, so a restore writes no other kind of file.
TEST_F(SceneBackupRecoveryTests, ABackupWhoseRecordedPathIsNotASceneFileIsNotOffered)
{
    m_SceneFolder = AssetRootScratch() / "NotAScene";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    // The folder is named by the scene's GUID, which the registry forgets below.
    const std::filesystem::path manifestPath = Editor::SceneBackupFolderFor(s.scenePath) / "Manifest.json";
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(s.scenePath);
    ASSERT_TRUE(std::filesystem::remove(s.scenePath));
    const std::string recorded = PathToUtf8(AssetRootScratch().filename()) + "/NotAScene/Level";
    ASSERT_NE(FindOrphan(Editor::ScanForOrphanSceneBackups(), recorded + ".scene"), nullptr);

    const std::vector<char> bytes = ReadAllBytes(manifestPath);
    std::string manifest(bytes.begin(), bytes.end());
    const size_t at = manifest.find("/NotAScene/Level.scene\"");
    ASSERT_NE(at, std::string::npos);
    manifest.replace(at, std::string("/NotAScene/Level.scene\"").size(), "/NotAScene/Level.txt\"");
    WriteBytes(manifestPath, manifest);
    EXPECT_EQ(FindOrphan(Editor::ScanForOrphanSceneBackups(), recorded + ".txt"), nullptr);
}

// The orphan scan reads only the backup folders, which have a fixed depth. A backup folder copied into another
// folder under Backups is not offered.
TEST_F(SceneBackupRecoveryTests, ABackupFolderBelowTheBackupFoldersIsNotOffered)
{
    m_SceneFolder = AssetRootScratch() / "Nested";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(s.scenePath);
    ASSERT_TRUE(std::filesystem::remove(s.scenePath));
    const std::string recorded = PathToUtf8(AssetRootScratch().filename()) + "/Nested/Level.scene";
    ASSERT_NE(FindOrphan(Editor::ScanForOrphanSceneBackups(), recorded), nullptr);

    const std::filesystem::path wrapper = folder.parent_path() / (PathToUtf8(ProcessScratchRoot().filename()) + "-kept");
    std::filesystem::create_directories(wrapper);
    std::filesystem::rename(folder, wrapper / folder.filename());
    const bool offered = FindOrphan(Editor::ScanForOrphanSceneBackups(), recorded) != nullptr;
    std::error_code ec;
    std::filesystem::remove_all(wrapper, ec);
    EXPECT_FALSE(offered);
}

// An orphan backup does not replace the restore prompt of the scene that opens. It is offered once, after the open.
TEST_F(SceneBackupRecoveryTests, AnOrphanBackupIsOfferedAfterTheOpenedScenesRestorePrompt)
{
    m_SceneFolder = AssetRootScratch() / "Gone";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState gone;
    MakeCrashState(gone, "Level");
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(gone.scenePath);
    ASSERT_TRUE(std::filesystem::remove(gone.scenePath));
    const std::string recorded = PathToUtf8(AssetRootScratch().filename()) + "/Gone/Level.scene";
    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, recorded);
    ASSERT_NE(orphan, nullptr);
    const std::string orphanText = Editor::OrphanSceneBackupPromptText(*orphan);
    m_SceneFolder = m_Dir;
    CrashState s;
    MakeCrashState(s, "opened_with_orphan");

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    controller.RequestOpenScene(s.scenePath, /*additive*/ false);
    controller.Update(nullptr);
    if (controller.GetActiveModalKind() == "saveChanges")
    {
        ASSERT_TRUE(controller.RespondToActiveModal("dontSave", nullptr));
        controller.Update(nullptr);
    }
    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");
    const auto* message = dynamic_cast<const Label*>(root.FindById("restore-backup-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetText(), Editor::SceneRecoveryPromptText(Editor::ScanForSceneRecovery(s.scenePath), {}));

    ASSERT_TRUE(controller.RespondToActiveModal("discard", nullptr));
    controller.Update(nullptr);
    EXPECT_EQ(controller.GetActiveScenePath(), std::optional<std::filesystem::path>(s.scenePath));
    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");
    EXPECT_EQ(message->GetText(), orphanText);

    ASSERT_TRUE(controller.RespondToActiveModal("discard", nullptr));
    controller.RequestOpenScene(s.scenePath, /*additive*/ false);
    controller.Update(nullptr);
    EXPECT_EQ(controller.GetActiveModalKind(), "") << "the orphan is offered once";
}

// The open of a scene with autosaved changes waits for the "Restore unsaved changes?" dialog. One log line names the
// scene and the wait, and one line records the answer.
TEST_F(SceneBackupRecoveryTests, TheLogNamesTheOpenThatWaitsForTheRestoreDialogAndItsAnswer)
{
    const CrashLeftovers leftovers = WriteCrashLeftovers(m_Dir, "waiting_open");
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);

    std::vector<std::string> lines;
    std::string modalKind;
    {
        const TestLog::ScopedLogCapture capture(&lines);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(controller, leftovers.ScenePath));
        modalKind = controller.GetActiveModalKind();
        ASSERT_EQ(modalKind, "restoreBackup");
        ASSERT_TRUE(controller.RespondToActiveModal("discard", nullptr));
    }

    const std::string scene = PathToUtf8(leftovers.ScenePath);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the open of '" + scene + "' waits for an answer"), 1u);
    // An Editor driven through the debug port reads the modal kind and the respond_modal choices in the same line.
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "get_editor_state reports the modal '" + modalKind +
                                                       "'; answer it with respond_modal and the choice 'restore' or "
                                                       "'discard'"),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "dialog for '" + scene + "' was answered with Discard"), 1u);
}

// Another program takes the backup scene while the question waits. The answer Restore changes no terrain file, and the
// question comes again until the file opens.
TEST_F(SceneBackupRecoveryTests, ARestoreOfABackupSceneThatDoesNotOpenNowChangesNothingAndAsksAgain)
{
    const CrashLeftovers leftovers = WriteCrashLeftovers(m_Dir, "held_backup");
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(controller, leftovers.ScenePath));
    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");
    const std::vector<char> savedPayload = ReadAllBytes(leftovers.LivePayload);
    const std::vector<char> stagedPayload = ReadAllBytes(leftovers.StagedPayload);
    {
        const ScopedUnreadableFile held(leftovers.BackupScenePath);
        ASSERT_TRUE(held.Holds());
        ASSERT_TRUE(controller.RespondToActiveModal("restore", nullptr));
        controller.Update(nullptr);
        EXPECT_EQ(controller.GetActiveModalKind(), "restoreBackup") << "the scene opened without its autosaved changes";
        EXPECT_EQ(ReadAllBytes(leftovers.LivePayload), savedPayload);
    }
    ASSERT_TRUE(controller.RespondToActiveModal("restore", nullptr));
    EXPECT_EQ(ReadAllBytes(leftovers.LivePayload), stagedPayload);
}

// While a scene open waits for the "Restore unsaved changes?" dialog, the world is still the outgoing one, so Play
// Mode does not start. The refusal names the scene and states the fix.
TEST_F(SceneBackupRecoveryTests, PlayModeDoesNotStartWhileAnOpenWaitsForTheRestoreDialog)
{
    const CrashLeftovers leftovers = WriteCrashLeftovers(m_Dir, "play_while_waiting");
    World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::Transform{});
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::PlayModeManager playMode;
    playMode.SetWorld(&world);
    playMode.SetChangeNotifications(&notifications);
    playMode.SetSceneEditor(&controller);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(controller, leftovers.ScenePath));
    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");

    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        playMode.EnterPlayMode();
    }
    const Editor::PlayModeState state = playMode.GetState();
    if (state != Editor::PlayModeState::Edit)
        playMode.ExitPlayMode();

    EXPECT_EQ(state, Editor::PlayModeState::Edit) << "Play started on the world that the held open replaces";
    EXPECT_EQ(playMode.DescribeEntryNotStarted(),
              "The open of '" + PathToUtf8(leftovers.ScenePath) +
                  "' waits for an answer in the \"Restore unsaved changes?\" dialog. "
                  "Choose Restore or Discard in the dialog, then enter Play Mode.");
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "open of '" + PathToUtf8(leftovers.ScenePath) +
                                                          "' waits for an answer"),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "in the \"Restore unsaved changes?\" dialog. Choose Restore or "
                                                      "Discard in the dialog, then enter Play Mode."),
              1u);

    ASSERT_TRUE(controller.RespondToActiveModal("discard", nullptr));
    EXPECT_TRUE(controller.GetOpenHeldForRecovery().empty()) << "the answer did not end the hold";
}

// The Restore answer ends the hold of the open, so Play Mode starts on the restored scene.
TEST_F(SceneBackupRecoveryTests, PlayModeStartsAfterTheRestoreDialogIsAnsweredWithRestore)
{
    const CrashLeftovers leftovers = WriteCrashLeftovers(m_Dir, "play_after_restore");
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::PlayModeManager playMode;
    playMode.SetWorld(&world);
    playMode.SetChangeNotifications(&notifications);
    playMode.SetSceneEditor(&controller);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(controller, leftovers.ScenePath));
    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");
    ASSERT_TRUE(controller.RespondToActiveModal("restore", nullptr));
    controller.Update(nullptr); // the queued open of the autosaved scene

    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        playMode.EnterPlayMode();
    }
    const Editor::PlayModeState state = playMode.GetState();
    if (state != Editor::PlayModeState::Edit)
        playMode.ExitPlayMode();

    EXPECT_NE(state, Editor::PlayModeState::Edit) << "Play Mode stays refused after the Restore answer";
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "waits for an answer"), 0u);
}

// Presses Ctrl+P as the window does: the focused dialog hears the key first, and what it leaves goes to the editor's
// actions, where the Play shortcut (RegisterEditorInputActions) is. False when the dialog took it.
static bool PressPlayShortcut(UIManager& ui)
{
    Input::InputSystem input;
    Input::ActionBinding binding{Input::DeviceType::Keyboard, Input::kKeyCode_P, 1.0f};
    binding.requiredMods = Input::ModifierFlags::Control;
    input.RegisterAction(EditorInput::kEditorGlobalContext,
                         {EditorInput::kEditorTogglePlayMode, {binding}, false, /*hostReserved=*/true});
    WindowInputRouterConfig config;
    config.getUi = [&ui]() { return &ui; };
    config.getInput = [&input]() { return &input; };
    WindowInputRouter::RouteKey(config, Input::kKeyCode_P, Input::kKeyActionPress, Input::kModControl);
    input.Update(0.016f);
    return input.WasActionTriggered(EditorInput::kEditorTogglePlayMode);
}

// "Save changes?" lets Ctrl+P through. In Play, its answer would replace the world of the game, and Stop would put the
// outgoing world back under the name of the opened scene.
TEST_F(SceneBackupRecoveryTests, PlayModeDoesNotStartWhileAnOpenWaitsForTheSaveQuestion)
{
    World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::Transform{});
    Editor::EditorChangeNotifications notifications;
    UIManager ui{nullptr};
    ui.SetRoot(std::make_unique<UIElement>("TestRoot"));
    Editor::SceneEditorController controller;
    controller.AttachToRoot(*ui.GetRootElement(), world, notifications, nullptr);
    Editor::PlayModeManager playMode;
    playMode.SetWorld(&world);
    playMode.SetChangeNotifications(&notifications);
    playMode.SetSceneEditor(&controller);
    const std::filesystem::path other = m_Dir / "other.scene";
    const std::filesystem::path open = m_Dir / "open.scene";
    ASSERT_TRUE(controller.GetDocument()->SaveAs(other));
    ASSERT_TRUE(controller.GetDocument()->SaveAs(open));
    controller.MarkSceneDirty();
    ASSERT_TRUE(controller.RequestOpenScene(other, /*additive*/ false));
    controller.Update(nullptr);
    ASSERT_EQ(controller.GetActiveModalKind(), "saveChanges");
    ui.DrainDeferredActionsOnce(); // the dialog takes the focus

    ASSERT_TRUE(PressPlayShortcut(ui)) << "the dialog took the shortcut, so this test shows nothing";
    Editor::TestStubs::LastSceneViewNotice().clear();
    playMode.EnterPlayMode();
    const Editor::PlayModeState state = playMode.GetState();
    if (state != Editor::PlayModeState::Edit)
        playMode.ExitPlayMode();
    EXPECT_EQ(state, Editor::PlayModeState::Edit) << "Play started on the world that the answer replaces";
    EXPECT_EQ(playMode.DescribeEntryNotStarted(),
              "A scene change waits for an answer in the dialog on the screen. "
              "Answer the dialog, then enter Play Mode.");
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), playMode.DescribeEntryNotStarted())
        << "a person sees nothing after the key";

    // Escape reaches the dialog, so it had the focus. It cancels the open.
    ui.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0);
    ASSERT_EQ(controller.GetActiveModalKind(), "");
    controller.Update(nullptr);
    playMode.EnterPlayMode();
    EXPECT_EQ(playMode.GetState(), Editor::PlayModeState::Play) << playMode.DescribeEntryNotStarted();
    playMode.ExitPlayMode();
    EXPECT_EQ(controller.GetActiveScenePath(), open);
}

// Names the scene `assetRelative` ("Scenes/Start.scene") as the startup scene of `project`.
void NameStartupScene(const std::filesystem::path& project, const std::string& assetRelative)
{
    Editor::SettingsStore settings = Editor::OpenProjectSettings(project);
    settings.SetString(kProjectStartupSceneKey, assetRelative);
    ASSERT_TRUE(settings.Save());
}

// The open of the project's startup scene asks nobody about an autosave backup: often no person watches a start, and
// a dialog that nobody answers leaves the world without the scene. The saved scene opens and the backup is kept. The
// log, GetKeptStartupBackup and a Scene View notice report it, and the notice's Restore opens the autosaved changes.
TEST_F(SceneBackupRecoveryTests, AStartWithABackupOfTheStartupSceneOpensTheSavedSceneAndReportsTheBackup)
{
    const std::filesystem::path project = m_Dir / "StartProject";
    m_SceneFolder = project / "Assets" / "Scenes";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Start");
    ASSERT_NO_FATAL_FAILURE(NameStartupScene(project, "Scenes/Start.scene"));
    World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::Transform{}); // the interim scene of a start
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::TestStubs::SceneViewStandingNotice() = {};

    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        controller.OpenProjectStartupScene(project, /*outgoingChangesDiscarded*/ true);
        controller.Update(nullptr);
    }

    EXPECT_EQ(controller.GetActiveModalKind(), "") << "the start waits for an answer in a dialog";
    EXPECT_EQ(controller.GetActiveScenePath(), std::optional<std::filesystem::path>(s.scenePath));
    EXPECT_FALSE(controller.IsSceneDirty()) << "the start opened the autosaved changes without asking";
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.liveBytesAtSave) << "the start restored the autosaved payload";
    EXPECT_FALSE(Editor::ScanForSceneRecovery(s.scenePath).RecoveryPending()) << "the backup is where autosave writes";
    const std::vector<Editor::SceneRecoveryScan> keptScans = Editor::ScanKeptSceneBackups(s.scenePath);
    ASSERT_EQ(keptScans.size(), 1u) << "the start dropped the backup";
    const std::optional<Editor::SceneEditorController::KeptStartupBackup> kept = controller.GetKeptStartupBackup();
    ASSERT_TRUE(kept.has_value());
    EXPECT_EQ(kept->BackupFolder, keptScans.front().Folder);
    EXPECT_TRUE(kept->BackupTime.has_value());
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "that were not saved are kept in '" +
                                                          PathToNativeUtf8(keptScans.front().Folder) + "'"),
              1u);

    const Editor::TestStubs::RecordedNoticeAction notice = Editor::TestStubs::SceneViewStandingNotice().First;
    EXPECT_EQ(notice.Label, "Restore");
    ASSERT_TRUE(notice.OnInvoke);
    notice.OnInvoke();
    controller.Update(nullptr); // the open, which asks in the dialog: the zone file is outside the asset root
    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");
    ASSERT_TRUE(controller.RespondToActiveModal("restore", nullptr));
    controller.Update(nullptr); // the queued open of the autosaved scene
    EXPECT_TRUE(controller.IsSceneDirty()) << "Restore did not open the autosaved changes";
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash) << "Restore did not restore the autosaved payload";
}

// A startup open that Play refuses marks no other queued open as the start's: that open still asks about its backup.
TEST_F(SceneBackupRecoveryTests, ARefusedStartupOpenMarksNoOtherQueuedOpen)
{
    const CrashLeftovers other = WriteCrashLeftovers(m_Dir, "queued_before_play");
    const std::filesystem::path project = m_Dir / "RefusedProject";
    const std::filesystem::path startup = project / "Assets" / "Scenes" / "Start.scene";
    std::filesystem::create_directories(startup.parent_path());
    WriteBytes(startup, "[scene name=\"Start\" version=1]\n");
    ASSERT_NO_FATAL_FAILURE(NameStartupScene(project, "Scenes/Start.scene"));
    bool playing = false;
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    controller.SetPlayModeProbe([&playing]() { return playing; });

    ASSERT_TRUE(controller.RequestOpenScene(other.ScenePath, /*additive*/ false));
    playing = true;
    controller.OpenProjectStartupScene(project, /*outgoingChangesDiscarded*/ true);
    playing = false;
    controller.Update(nullptr);

    EXPECT_EQ(controller.GetActiveModalKind(), "restoreBackup") << "the queued open took the refused start's mark";
    EXPECT_TRUE(Editor::ScanKeptSceneBackups(other.ScenePath).empty());
    if (controller.GetActiveModalKind() == "restoreBackup")
        ASSERT_TRUE(controller.RespondToActiveModal("discard", nullptr));
}

// The notice's Restore of a backup that writes a live file outside the asset root asks in the "Restore unsaved
// changes?" dialog, whose text names that file, as the dialog of any other open does.
TEST_F(SceneBackupRecoveryTests, TheNoticesRestoreShowsTheDialogThatNamesTheLiveFilesItWrites)
{
    const std::filesystem::path project = m_Dir / "NamedProject";
    m_SceneFolder = project / "Assets" / "Scenes";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Start");
    ASSERT_NO_FATAL_FAILURE(NameStartupScene(project, "Scenes/Start.scene"));
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::TestStubs::SceneViewStandingNotice() = {};
    controller.OpenProjectStartupScene(project, /*outgoingChangesDiscarded*/ true);
    controller.Update(nullptr);
    const std::function<void()> restore = Editor::TestStubs::SceneViewStandingNotice().First.OnInvoke;
    ASSERT_TRUE(restore);

    restore();
    controller.Update(nullptr);

    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup") << "Restore wrote the live file without the warning";
    const auto* message = dynamic_cast<const Label*>(root.FindById("restore-backup-message"_sid));
    ASSERT_NE(message, nullptr);
    // The folder for temporary files can have other letters here than on the disk.
    EXPECT_TRUE(ContainsIgnoreCase(message->GetText(), "Restore also writes these files outside the project's assets: \"" +
                                                           PathToUtf8(s.liveTzone) + "\"."))
        << message->GetText();
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.liveBytesAtSave) << "the live file changed before an answer";
}

// The notice's Restore of a backup whose live files are in the project's assets, as the manifest records them,
// restores at once: no dialog asks.
TEST_F(SceneBackupRecoveryTests, TheNoticesRestoreOfABackupThatNamesNoLiveFileRestoresWithoutTheDialog)
{
    const std::filesystem::path project = AssetRootScratch() / "InsideProject";
    m_SceneFolder = project / "Assets" / "Scenes";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Start");
    ASSERT_NO_FATAL_FAILURE(NameStartupScene(project, "Scenes/Start.scene"));
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::TestStubs::SceneViewStandingNotice() = {};
    controller.OpenProjectStartupScene(project, /*outgoingChangesDiscarded*/ true);
    controller.Update(nullptr);
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(s.scenePath);
    ASSERT_EQ(kept.size(), 1u);
    ASSERT_FALSE(Editor::SceneRestoreNamesLiveFiles(kept.front())) << "control: the restore names a live file";
    const std::function<void()> restore = Editor::TestStubs::SceneViewStandingNotice().First.OnInvoke;
    ASSERT_TRUE(restore);

    restore();
    controller.Update(nullptr); // the open, which answers Restore
    EXPECT_EQ(controller.GetActiveModalKind(), "") << "a restore that names no live file asked in the dialog";
    controller.Update(nullptr); // the queued open of the autosaved scene

    EXPECT_TRUE(controller.IsSceneDirty()) << "Restore did not open the autosaved changes";
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash) << "Restore did not restore the autosaved payload";
}

// The bytes of each file under `folder`, by its path relative to the folder. Empty when the folder is gone.
std::vector<std::pair<std::filesystem::path, std::vector<char>>> BytesUnder(const std::filesystem::path& folder)
{
    std::vector<std::pair<std::filesystem::path, std::vector<char>>> files;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(folder, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
    {
        if (it->is_regular_file())
            files.emplace_back(it->path().lexically_relative(folder), ReadAllBytes(it->path()));
    }
    std::sort(files.begin(), files.end());
    return files;
}

// The files with the name `name` under `folder`.
std::vector<std::filesystem::path> FilesNamed(const std::filesystem::path& folder, const std::filesystem::path& name)
{
    std::vector<std::filesystem::path> files;
    for (const auto& [file, bytes] : BytesUnder(folder))
        if (file.filename() == name)
            files.push_back(folder / file);
    return files;
}

// The root of `ui`, which owns it: keys reach the dialogs through `ui`, as in the editor.
UIElement& AttachTestRoot(UIManager& ui)
{
    UIRegistration::RegisterBuiltInControls();
    auto root = std::make_unique<UIElement>("TestRoot");
    UIElement& attached = *root;
    ui.SetRoot(std::move(root));
    return attached;
}

// One editor process: a world and the scene editor of that world.
struct EditorSession
{
    World world; // must outlive controller
    Editor::EditorChangeNotifications notifications;
    UIManager ui{nullptr}; // must outlive controller: it owns the dialogs
    UIElement& root = AttachTestRoot(ui);
    Editor::SceneEditorController controller;

    // The start: the controller opens the startup scene of `project`.
    void Start(const std::filesystem::path& project)
    {
        controller.AttachToRoot(root, world, notifications, nullptr);
        controller.OpenProjectStartupScene(project, /*outgoingChangesDiscarded*/ true);
        controller.Update(nullptr);
    }
};

// The scene file that another program writes over a scene whose backup waits: a pull of a newer version.
constexpr const char* kPulledScene = "[scene name=\"Pulled\" version=1]\n";

// Earlier than each file that a test writes.
const std::filesystem::file_time_type kOldFileTime = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24);

void PullANewerScene(const std::filesystem::path& scenePath)
{
    WriteBytes(scenePath, kPulledScene);
    std::filesystem::last_write_time(scenePath,
                                     std::filesystem::file_time_type::clock::now() + std::chrono::hours(1));
}

// A start whose startup scene "Scenes/Start.scene" has the autosave backup of a session that crashed after an edit.
class SceneBackupKeptStartTests : public SceneBackupRecoveryTests
{
protected:
    void SetUp() override
    {
        SceneBackupRecoveryTests::SetUp();
        m_SceneFolder = Project() / "Assets" / "Scenes";
        std::filesystem::create_directories(m_SceneFolder);
        ASSERT_NO_FATAL_FAILURE(MakeCrashState(m_Crash, "Start"));
        ASSERT_NO_FATAL_FAILURE(NameStartupScene(Project(), "Scenes/Start.scene"));
    }

    std::filesystem::path Project() const { return m_Dir / "KeptProject"; }

    // Marks the crashed session's backup as RecordSceneBackupAge does.
    void MarkCrashBackupOlder() const
    {
        const std::filesystem::path manifest = Editor::SceneBackupFolderFor(m_Crash.scenePath) / "Manifest.json";
        const std::vector<char> bytes = ReadAllBytes(manifest);
        ASSERT_FALSE(bytes.empty());
        ASSERT_EQ(bytes.front(), '{');
        WriteBytes(manifest, "{\"olderThanLastChanges\": true," + std::string(bytes.begin() + 1, bytes.end()));
    }

    // Starts `session` and records the backup that the start kept and its bytes.
    void StartAndReadKeptBackup(EditorSession& session)
    {
        session.Start(Project());
        const auto kept = session.controller.GetKeptStartupBackup();
        ASSERT_TRUE(kept.has_value()) << "the start reported no kept backup";
        m_KeptFolder = kept->BackupFolder;
        m_KeptBytes = BytesUnder(m_KeptFolder);
        ASSERT_FALSE(m_KeptBytes.empty());
    }

    // The kept backup is on disk with the bytes that the start found, and the controller reports it.
    void ExpectKeptBackupUnchanged(const Editor::SceneEditorController& controller) const
    {
        EXPECT_EQ(BytesUnder(m_KeptFolder), m_KeptBytes) << "the kept backup changed before an answer";
        const auto kept = controller.GetKeptStartupBackup();
        ASSERT_TRUE(kept.has_value()) << "the kept backup is no longer reported";
        EXPECT_EQ(kept->BackupFolder, m_KeptFolder);
    }

    // Starts `session` after `count - 1` sessions that each started, edited, autosaved and quit without an answer, so
    // that this start keeps `count` backups, each an hour older than the next. m_KeptFolder and m_KeptBytes name the
    // oldest.
    void StartWithKeptBackups(EditorSession& session, std::size_t count)
    {
        for (std::size_t earlier = 1; earlier < count; ++earlier)
        {
            {
                EditorSession first;
                if (earlier == 1)
                {
                    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(first));
                }
                else
                {
                    first.Start(Project());
                }
                first.controller.MarkSceneDirty();
                first.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false);
                first.controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
            }
            for (const Editor::SceneRecoveryScan& kept : Editor::ScanKeptSceneBackups(m_Crash.scenePath))
            {
                for (const auto& entry : std::filesystem::recursive_directory_iterator(kept.Folder))
                {
                    if (entry.is_regular_file())
                        std::filesystem::last_write_time(
                            entry.path(), std::filesystem::last_write_time(entry.path()) - std::chrono::hours(1));
                }
            }
        }
        session.Start(Project());
        ASSERT_EQ(Editor::ScanKeptSceneBackups(m_Crash.scenePath).size(), count);
    }

    // A person's open of the scene shows the dialog about the newest kept backup. While the dialog waits, a tool's
    // open_scene with `restore` restores that backup.
    void RestoreByAToolWhileTheDialogWaits(EditorSession& session)
    {
        ASSERT_TRUE(session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false));
        session.controller.Update(nullptr);
        ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
        ASSERT_TRUE(session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false,
                                                        Editor::SceneEditorController::OpenRestorePolicy::Restore));
        session.controller.Update(nullptr); // the tool's open, which answers Restore
        session.controller.Update(nullptr); // the queued open of the autosaved scene
        ASSERT_TRUE(session.controller.IsSceneDirty()) << "control: the tool's restore opened no autosaved changes";
        ASSERT_TRUE(Editor::ScanForSceneRecovery(m_Crash.scenePath).RecoveryPending());
    }

    // Answers the dialog with Restore and then with Discard while it shows, as a person or a tool that sees it would.
    static void AnswerTheDialogBothWays(EditorSession& session)
    {
        for (const char* answer : {"restore", "discard"})
        {
            if (session.controller.GetActiveModalKind() == "restoreBackup")
                (void)session.controller.RespondToActiveModal(answer, nullptr);
            session.controller.Update(nullptr);
        }
    }

    // Restore in the notice, and in the dialog when it asks. The open that the answer asked for then waits for the next
    // frame.
    static void RestoreThroughTheNotice(EditorSession& session)
    {
        const std::function<void()> restore = Editor::TestStubs::SceneViewStandingNotice().First.OnInvoke;
        ASSERT_TRUE(restore);
        restore();
        session.controller.Update(nullptr);
        if (session.controller.GetActiveModalKind() == "restoreBackup")
        {
            ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
        }
    }

    static void RunWaitingOpens(EditorSession& session)
    {
        for (int frame = 0; frame < 3; ++frame)
            session.controller.Update(nullptr);
    }

    // The answer changes nothing, and the question comes again and says why.
    static void ExpectTheQuestionComesAgain(EditorSession& session, const char* answer)
    {
        ASSERT_TRUE(session.controller.RespondToActiveModal(answer, nullptr));
        RunWaitingOpens(session);
        ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup") << "the answer acted";
        const auto* message = dynamic_cast<const Label*>(session.root.FindById("restore-backup-message"_sid));
        ASSERT_NE(message, nullptr);
        EXPECT_NE(message->GetText().find("changed while the question waited. So nothing was restored and nothing was "
                                          "deleted."),
                  std::string::npos)
            << message->GetText();
    }

    // The scene is open with the changes of the kept backup, and its strokes are in the terrain file.
    void ExpectRestoredInPlace(const Editor::SceneEditorController& controller) const
    {
        EXPECT_EQ(controller.GetActiveModalKind(), "");
        EXPECT_EQ(controller.GetActiveScenePath(), std::optional(m_Crash.scenePath));
        EXPECT_TRUE(controller.IsSceneDirty()) << "the open did not restore the autosaved changes";
        EXPECT_EQ(ReadAllBytes(m_Crash.liveTzone), m_Crash.stagedBytesAtCrash);
    }

    // The next open of a scene offers the backup in `folder`, with its scene.
    static void ExpectOrphanIn(const std::filesystem::path& folder)
    {
        const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
        const auto orphan = std::ranges::find(orphans, folder, [](const auto& found) { return found.Scan.Folder; });
        ASSERT_NE(orphan, orphans.end());
        EXPECT_TRUE(orphan->Scan.BackupSceneUsable);
    }

    CrashState m_Crash;
    std::filesystem::path m_KeptFolder;
    std::vector<std::pair<std::filesystem::path, std::vector<char>>> m_KeptBytes;
};

// Revert reloads the saved scene. Its dialog names no kept backup, so it answers nothing about one: the kept backup
// and its notice stay.
TEST_F(SceneBackupKeptStartTests, ARevertKeepsTheKeptBackupAndItsNotice)
{
    Editor::TestStubs::SceneViewStandingNotice() = {};
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    session.controller.MarkSceneDirty();

    session.controller.RequestRevertScene();
    ASSERT_EQ(session.controller.GetActiveModalKind(), "revertScene");
    ASSERT_TRUE(session.controller.RespondToActiveModal("confirm", nullptr));
    for (int frame = 0; frame < 3; ++frame)
        session.controller.Update(nullptr);

    EXPECT_EQ(session.controller.GetActiveModalKind(), "");
    EXPECT_FALSE(session.controller.IsSceneDirty()) << "Revert did not reload the saved scene";
    ExpectKeptBackupUnchanged(session.controller);
    EXPECT_FALSE(Editor::TestStubs::SceneViewStandingNotice().Text.empty()) << "the notice went away after Revert";
}

// With two kept backups, the notice and GetKeptStartupBackup name the newer one first. Discard takes it, and the
// notice then names the older one, unchanged.
TEST_F(SceneBackupKeptStartTests, TwoKeptBackupsAreOfferedNewestFirst)
{
    Editor::TestStubs::SceneViewStandingNotice() = {};
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartWithKeptBackups(session, 2));
    const auto newer = session.controller.GetKeptStartupBackup();
    ASSERT_TRUE(newer.has_value());
    ASSERT_TRUE(newer->BackupTime.has_value());
    EXPECT_NE(newer->BackupFolder, m_KeptFolder) << "the older kept backup is offered first";
    EXPECT_NE(Editor::TestStubs::SceneViewStandingNotice().Text.find(
                  FileSystem::LocalFileTimeText(*newer->BackupTime)),
              std::string::npos);
    const std::function<void()> discard = Editor::TestStubs::SceneViewStandingNotice().Second.OnInvoke;
    ASSERT_TRUE(discard);

    discard();

    ExpectKeptBackupUnchanged(session.controller);
    const auto older = session.controller.GetKeptStartupBackup();
    ASSERT_TRUE(older.has_value());
    ASSERT_TRUE(older->BackupTime.has_value());
    EXPECT_LT(*older->BackupTime, *newer->BackupTime);
    EXPECT_NE(Editor::TestStubs::SceneViewStandingNotice().Text.find(
                  FileSystem::LocalFileTimeText(*older->BackupTime)),
              std::string::npos);
}

// A file keeps the scene's own backup folder on the disk, so the restored backup cannot have that folder. The scene
// opens with its changes, and the backup stays kept, also after a save.
TEST_F(SceneBackupKeptStartTests, ARestoreThatCannotMoveTheBackupBackOpensTheSceneAndKeepsTheBackup)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    std::filesystem::create_directories(folder);
    WriteBytes(folder / "Note.txt", "not a backup");

    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
        RunWaitingOpens(session);
    }

    ExpectRestoredInPlace(session.controller);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "Scene backup: the restored backup stays in '"), 1u);
    EXPECT_TRUE(session.controller.SaveActiveScene(nullptr));
    const auto kept = session.controller.GetKeptStartupBackup();
    ASSERT_TRUE(kept.has_value()) << "the backup is gone";
    EXPECT_EQ(kept->BackupFolder, m_KeptFolder);
    EXPECT_EQ(ReadAllBytes(folder / "Note.txt").size(), std::string_view("not a backup").size());
}

// A tool's Discard answers about one kept backup: the newest goes, the older one stays, and nothing asks.
TEST_F(SceneBackupKeptStartTests, AToolsDiscardTakesOneKeptBackupAndAsksNothing)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartWithKeptBackups(session, 2));

    ASSERT_TRUE(session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false,
                                                    Editor::SceneEditorController::OpenRestorePolicy::Discard));
    for (int frame = 0; frame < 3; ++frame)
        session.controller.Update(nullptr);

    EXPECT_EQ(session.controller.GetActiveModalKind(), "") << "the open after the Discard asked about the next backup";
    EXPECT_EQ(Editor::ScanKeptSceneBackups(m_Crash.scenePath).size(), 1u);
    ExpectKeptBackupUnchanged(session.controller);
}

// An edit and an autosave write this session's backup beside the kept one, never over it.
TEST_F(SceneBackupKeptStartTests, AnAutosaveAfterAnEditKeepsTheKeptBackup)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));

    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval

    ExpectKeptBackupUnchanged(session.controller);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Crash.scenePath).RecoveryPending())
        << "the autosave did not back up this session's edit";
}

// A save writes the scene and deletes only this session's backup.
TEST_F(SceneBackupKeptStartTests, ASaveKeepsTheKeptBackup)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));

    session.controller.MarkSceneDirty();
    ASSERT_TRUE(session.controller.SaveActiveScene(nullptr));

    ExpectKeptBackupUnchanged(session.controller);

    ASSERT_TRUE(session.controller.SaveActiveSceneAs(m_Crash.scenePath, nullptr));

    ExpectKeptBackupUnchanged(session.controller);
}

// A save leaves the folder of the scene's own backup with its manifest until the scene closes, and a crash comes before
// that. The next session has another scene, so its clean close does not free the folder. Restore still brings the kept
// backup back.
TEST_F(SceneBackupKeptStartTests, AKeptBackupIsRestoredAfterASaveAndASecondCrash)
{
    {
        EditorSession session;
        ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
        session.controller.MarkSceneDirty();
        session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
        ASSERT_TRUE(session.controller.SaveActiveScene(nullptr));
    } // the crash: no clean close
    const std::vector<std::pair<std::filesystem::path, std::vector<char>>> left =
        BytesUnder(Editor::SceneBackupFolderFor(m_Crash.scenePath));
    ASSERT_EQ(left.size(), 1u) << "control";
    ASSERT_EQ(left.front().first, "Manifest.json") << "control";

    EditorSession next;
    next.controller.AttachToRoot(next.root, next.world, next.notifications, nullptr);
    ASSERT_TRUE(next.controller.SaveActiveSceneAs(m_SceneFolder / "Other.scene", nullptr));
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(next.controller, m_Crash.scenePath));
    ASSERT_EQ(next.controller.GetActiveModalKind(), "restoreBackup");
    ASSERT_TRUE(next.controller.RespondToActiveModal("restore", nullptr));
    next.controller.Update(nullptr); // the queued open of the restored scene

    EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_Crash.scenePath).empty()) << "nothing was restored";
    EXPECT_EQ(next.controller.GetActiveScenePath(), std::optional(m_Crash.scenePath));
    EXPECT_TRUE(next.controller.IsSceneDirty()) << "the open did not restore the autosaved changes";
    EXPECT_EQ(ReadAllBytes(m_Crash.liveTzone), m_Crash.stagedBytesAtCrash);
}

// The tests below answer Restore while the scene of the backup is open, so each open closes that scene cleanly first. A
// backup ends only when all of it is in files, or when the person discards it.

// Another program wrote a newer scene file, and the terrain files of the new scene cannot be written.
TEST_F(SceneBackupKeptStartTests, ARestoreThatCannotWriteTheNewSceneKeepsTheWholeBackupAndAsksAgain)
{
    PullANewerScene(m_Crash.scenePath);
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    const std::filesystem::path recovered = m_SceneFolder / "Start (Recovered).scene";
    const std::filesystem::path terrainFolder = Editor::SceneZonesFolderFor(recovered);
    WriteBytes(terrainFolder, "a file has the name of the folder");

    ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
    RunWaitingOpens(session);

    ExpectKeptBackupUnchanged(session.controller);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup") << "the scene opened without its changes";
    ASSERT_TRUE(std::filesystem::remove(terrainFolder));
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);
    EXPECT_EQ(session.controller.GetActiveScenePath(), std::optional(recovered));
    EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_Crash.scenePath).empty()) << "the next open offers it again";
}

// The strokes are on a terrain file that the backup scene does not name, as the terrain of a subscene, and that file
// was saved later. The new scene cannot hold them.
TEST_F(SceneBackupKeptStartTests, StrokesThatARestoreBesideHoldsBackStayInAKeptBackup)
{
    const std::filesystem::path yard = m_SceneFolder / "Yard_Zones" / "Yard.tzone";
    std::filesystem::create_directories(yard.parent_path());
    WriteBytes(yard, "saved ground");
    const Editor::StagedZonePayload payload{GUID::Generate(), yard, std::filesystem::last_write_time(yard)};
    ASSERT_TRUE(Editor::RecordStagedZonePayloads(m_Crash.scenePath, std::span(&payload, 1)));
    WriteBytes(Editor::StagedZonePayloadPathFor(m_Crash.scenePath, payload.Guid, yard), "strokes");
    WriteBytes(yard, "later ground");
    std::filesystem::last_write_time(yard, *payload.LiveWriteTime + std::chrono::seconds(2));
    PullANewerScene(m_Crash.scenePath);
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    Editor::TestStubs::LastSceneViewNotice().clear();

    ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
    RunWaitingOpens(session);

    ASSERT_EQ(session.controller.GetActiveScenePath(), std::optional(m_SceneFolder / "Start (Recovered).scene"));
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Crash.scenePath);
    ASSERT_EQ(kept.size(), 1u) << "the open deleted the only copy of the strokes";
    ASSERT_EQ(kept.front().StagedPayloads.size(), 1u);
    const std::vector<char> strokes = ReadAllBytes(kept.front().StagedPayloads.front());
    EXPECT_EQ(std::string(strokes.begin(), strokes.end()), "strokes");
    EXPECT_FALSE(kept.front().BackupSceneUsable) << "the new scene has the other changes";
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("\"" + PathToUtf8(kept.front().Folder) + "\""),
              std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Crash.scenePath));
    EXPECT_EQ(session.controller.GetActiveModalKind(), "restoreBackup") << "the next open does not offer the strokes";
}

// Another program holds the backup scene at the answer.
TEST_F(SceneBackupKeptStartTests, ARestoreOfAKeptBackupThatDoesNotOpenNowChangesNothingAndAsksAgain)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    {
        const ScopedUnreadableFile held(m_KeptFolder / "Scene.backup.scene");
        ASSERT_TRUE(held.Holds());
        ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
        RunWaitingOpens(session);
        ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup") << "the scene opened without its changes";
        EXPECT_EQ(ReadAllBytes(m_Crash.liveTzone), m_Crash.liveBytesAtSave);
    }
    ExpectKeptBackupUnchanged(session.controller);
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);
    ExpectRestoredInPlace(session.controller);
}

// The backup has strokes and no scene, and the terrain file is read-only.
TEST_F(SceneBackupKeptStartTests, StrokesThatARestoreCannotWriteStayInTheKeptBackup)
{
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(m_Crash.scenePath)));
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    {
        const ScopedReadOnlyFile readOnly(m_Crash.liveTzone);
        ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
        RunWaitingOpens(session);
    }
    ExpectKeptBackupUnchanged(session.controller);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup") << "the scene opened without its strokes";
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);
    EXPECT_EQ(ReadAllBytes(m_Crash.liveTzone), m_Crash.stagedBytesAtCrash);
    EXPECT_FALSE(std::filesystem::exists(m_KeptFolder)) << "all strokes are in the terrain file";
}

TEST_F(SceneBackupKeptStartTests, AQuitWhileTheQuestionWaitsAgainKeepsTheBackup)
{
    PullANewerScene(m_Crash.scenePath);
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    WriteBytes(Editor::SceneZonesFolderFor(m_SceneFolder / "Start (Recovered).scene"), "no folder");
    ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
    RunWaitingOpens(session);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");

    session.controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);

    ExpectKeptBackupUnchanged(session.controller);
}

// The Restore wrote the strokes, and the open of the backup scene waits for the next frame. The scene that is still
// open closes cleanly.
TEST_F(SceneBackupKeptStartTests, AQuitBetweenTheAnswerAndTheOpenKeepsTheBackupScene)
{
    {
        EditorSession first;
        ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(first));
        ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(first));
        first.controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
    }
    EditorSession second;
    second.Start(Project());
    ASSERT_TRUE(second.controller.GetKeptStartupBackup().has_value()) << "the quit deleted the backup";
    EXPECT_FALSE(second.controller.GetKeptStartupBackup()->RestoresAsNewScene) << "nobody else changed a file";
    ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(second));
    RunWaitingOpens(second);
    ExpectRestoredInPlace(second.controller);
}

TEST_F(SceneBackupKeptStartTests, AnotherOpenOfTheSceneBetweenTheAnswerAndTheOpenAsksAgain)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));

    ASSERT_TRUE(session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false));
    session.controller.Update(nullptr);

    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup") << "the open deleted the backup";
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);
    ExpectRestoredInPlace(session.controller);
}

// The notice lets the person work on in the scene, and autosave backs that work up. Restore asks about it first: Cancel
// changes nothing, and Don't Save ends that work and its backup.
TEST_F(SceneBackupKeptStartTests, TheNoticesRestoreAsksAboutTheWorkSinceTheStart)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
    const std::filesystem::path ownFolder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const auto workSinceTheStart = BytesUnder(ownFolder);
    ASSERT_FALSE(workSinceTheStart.empty()) << "control: the autosave wrote no backup";
    const std::string notice = Editor::TestStubs::SceneViewStandingNotice().Text;

    ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
    ASSERT_EQ(session.controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(session.controller.RespondToActiveModal("cancel", nullptr));
    RunWaitingOpens(session);
    EXPECT_EQ(session.controller.GetActiveModalKind(), "");
    EXPECT_TRUE(session.controller.IsSceneDirty());
    EXPECT_EQ(BytesUnder(ownFolder), workSinceTheStart);
    EXPECT_EQ(Editor::TestStubs::SceneViewStandingNotice().Text, notice);
    ExpectKeptBackupUnchanged(session.controller);

    ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
    ASSERT_EQ(session.controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(session.controller.RespondToActiveModal("dontSave", nullptr));
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);
    ExpectRestoredInPlace(session.controller);
    EXPECT_FALSE(session.controller.GetKeptStartupBackup().has_value());
    EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_Crash.scenePath).empty());
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Crash.scenePath).BackupSceneUsable) << "a crash now loses the changes";
}

// The backup scene does not load, so the scene that is open stays open. Its autosave from the time of the question and
// the kept backup stay too.
TEST_F(SceneBackupKeptStartTests, AKeptBackupThatDoesNotLoadStaysWithTheBackupOfTheOpenScene)
{
    // One id for two entities: the open refuses this scene.
    std::ofstream(Editor::SceneBackupPathFor(m_Crash.scenePath), std::ios::binary | std::ios::app)
        << "\n[entity id=\"Twice\"]\n[entity id=\"Twice\"]\n";
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    const std::function<void()> restore = Editor::TestStubs::SceneViewStandingNotice().First.OnInvoke;
    ASSERT_TRUE(restore);
    restore();
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
    const std::filesystem::path ownFolder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const auto ownBackup = BytesUnder(ownFolder);
    ASSERT_FALSE(ownBackup.empty()) << "control: the autosave wrote no backup";

    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);

    ASSERT_EQ(session.controller.GetActiveModalKind(), "loadFailed") << "control: the backup scene loaded";
    EXPECT_EQ(session.controller.GetActiveScenePath(), std::optional(m_Crash.scenePath));
    EXPECT_EQ(BytesUnder(ownFolder), ownBackup) << "the open scene lost its backup";
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Crash.scenePath);
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_TRUE(kept.front().BackupSceneUsable);
}

// The strokes cannot go into the read-only terrain file, and no second kept folder can be made for them. The scene
// opens with its other changes, and a save of it deletes nothing of the kept backup.
TEST_F(SceneBackupKeptStartTests, AKeptBackupWhoseStrokesGetNoFolderOfTheirOwnStaysWhole)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    Editor::TestStubs::LastSceneViewNotice().clear();
    {
        const ScopedReadOnlyFile readOnly(m_Crash.liveTzone);
        {
            const ScopedNewFilesDenied denied(m_KeptFolder.parent_path());
            ASSERT_TRUE(denied.IsDenied());
            ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
        }
        // A folder can move again at the open, and the kept backup must not become the own backup of the scene.
        RunWaitingOpens(session);
    }
    EXPECT_EQ(session.controller.GetActiveModalKind(), "");
    ASSERT_TRUE(session.controller.IsSceneDirty()) << "the open did not restore the autosaved changes";
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("\"" + PathToUtf8(m_KeptFolder) + "\""), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
    ASSERT_TRUE(session.controller.SaveActiveScene(nullptr));

    ExpectKeptBackupUnchanged(session.controller);
}

// The same for the backup in the scene's own folder, which cannot move either. A save of the scene would delete the
// strokes, so the scene does not open: the question comes again, names the folder, and the next Restore has all.
TEST_F(SceneBackupKeptStartTests, ARestoreThatCanKeepItsStrokesNowhereAsksAgain)
{
    EditorSession session;
    session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Crash.scenePath));
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const auto backup = BytesUnder(folder);
    {
        const ScopedReadOnlyFile readOnly(m_Crash.liveTzone);
        const ScopedNewFilesDenied denied(folder.parent_path());
        ASSERT_TRUE(denied.IsDenied());
        ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
        RunWaitingOpens(session);
    }
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup") << "the scene opened";
    EXPECT_EQ(BytesUnder(folder), backup);
    const auto* message = dynamic_cast<const Label*>(session.root.FindById("restore-backup-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_NE(message->GetText().find("is in the folder \"" + PathToUtf8(folder) + "\""), std::string::npos)
        << message->GetText();

    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);
    ExpectRestoredInPlace(session.controller);
}

// A backup of the scene without its backup scene still has strokes, so a kept backup does not take its folder.
TEST_F(SceneBackupRecoveryTests, AKeptBackupDoesNotReplaceTheStrokesInTheFolderOfTheScene)
{
    CrashState s;
    MakeCrashState(s, "TwoBackups");
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(s.scenePath)));
    Stroke(s.payloadGuid, 3.0f);
    ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(s.scenePath)));
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
    const std::vector<std::pair<std::filesystem::path, std::vector<char>>> before = BytesUnder(folder);
    ASSERT_EQ(before.size(), 2u) << "control: the manifest and the strokes";
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(s.scenePath);
    ASSERT_EQ(kept.size(), 1u);

    EXPECT_FALSE(Editor::ReturnKeptSceneBackup(kept.front()));
    EXPECT_EQ(BytesUnder(folder), before);

    // The same for strokes that have no known file: the manifest does not read, and the project does not list the zone.
    WriteBytes(folder / "Manifest.json", "{");
    std::filesystem::rename(s.stagedTzone, folder / (GUID::Generate().ToString() + ".tzone.backup"));
    const std::vector<std::pair<std::filesystem::path, std::vector<char>>> unplaced = BytesUnder(folder);
    EXPECT_FALSE(Editor::ReturnKeptSceneBackup(kept.front()));
    EXPECT_EQ(BytesUnder(folder), unplaced);
}

// A program holds the backup scene of the folder: that is work which does not open now. The way back leaves the folder
// alone, also the manifest, which says which scene file that work began from.
TEST_F(SceneBackupRecoveryTests, AKeptBackupDoesNotReplaceABackupSceneThatDoesNotOpenNow)
{
    CrashState s;
    MakeCrashState(s, "HeldBackup");
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(s.scenePath)));
    Stroke(s.payloadGuid, 3.0f);
    ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_TRUE(std::filesystem::remove(s.stagedTzone));
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
    const std::vector<std::pair<std::filesystem::path, std::vector<char>>> before = BytesUnder(folder);
    ASSERT_EQ(before.size(), 2u) << "control: the manifest and the backup scene";
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(s.scenePath);
    ASSERT_EQ(kept.size(), 1u);

    {
        const ScopedUnreadableFile held(Editor::SceneBackupPathFor(s.scenePath));
        ASSERT_TRUE(held.Holds());
        EXPECT_FALSE(Editor::ReturnKeptSceneBackup(kept.front()));
    }
    EXPECT_EQ(BytesUnder(folder), before);
}

// The backup has only strokes, and their terrain file was saved later. No restore may write them, so the scene opens
// and the strokes stay.
TEST_F(SceneBackupKeptStartTests, ARestoreOfStrokesWhoseFileChangedOpensTheSceneAndKeepsThem)
{
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(m_Crash.scenePath)));
    std::filesystem::last_write_time(m_Crash.liveTzone,
                                     std::filesystem::last_write_time(m_Crash.liveTzone) + std::chrono::seconds(2));
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    Editor::TestStubs::LastSceneViewNotice().clear();

    ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
    RunWaitingOpens(session);

    EXPECT_EQ(session.controller.GetActiveModalKind(), "") << "a second Restore can bring back nothing more";
    EXPECT_EQ(session.controller.GetActiveScenePath(), std::optional(m_Crash.scenePath));
    EXPECT_EQ(ReadAllBytes(m_Crash.liveTzone), m_Crash.liveBytesAtSave);
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("\"" + PathToUtf8(m_KeptFolder) + "\""), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
    ExpectKeptBackupUnchanged(session.controller);
}

// The manifest says which files were saved later, so nothing is written while it does not open.
TEST_F(SceneBackupKeptStartTests, ARestoreWhoseManifestDoesNotOpenNowChangesNothingAndAsksAgain)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    {
        const ScopedUnreadableFile held(m_KeptFolder / "Manifest.json");
        ASSERT_TRUE(held.Holds());
        ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
        RunWaitingOpens(session);
        ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup") << "the scene opened without its changes";
        EXPECT_EQ(ReadAllBytes(m_Crash.liveTzone), m_Crash.liveBytesAtSave);
    }
    ExpectKeptBackupUnchanged(session.controller);
    // The question that came without the manifest could not say what a Restore does, so it comes once more.
    ASSERT_NO_FATAL_FAILURE(ExpectTheQuestionComesAgain(session, "restore"));
    ExpectKeptBackupUnchanged(session.controller);
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);
    ExpectRestoredInPlace(session.controller);
}

TEST_F(SceneBackupKeptStartTests, ARestoreInPlaceMakesTheFilesOfTwoNewTerrains)
{
    MakeDirtyZone(m_Crash.world, GUID::Generate(), 5.0f);
    MakeDirtyZone(m_Crash.world, GUID::Generate(), 6.0f);
    m_Crash.doc.MarkDirty();
    ASSERT_EQ(m_Crash.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));

    ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
    RunWaitingOpens(session);

    ExpectRestoredInPlace(session.controller);
    EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_Crash.scenePath).empty());
    const std::vector<char> sceneBytes = ReadAllBytes(Editor::SceneBackupPathFor(m_Crash.scenePath));
    const std::string scene(sceneBytes.begin(), sceneBytes.end());
    const AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    int terrainFiles = 0;
    for (const auto& entry :
         std::filesystem::directory_iterator(Editor::SceneZonesFolderFor(m_Crash.scenePath)))
    {
        if (entry.path().extension() != ".tzone")
            continue;
        ++terrainFiles;
        EXPECT_TRUE(ContainsIgnoreCase(scene, registry.GetAssetGUID(entry.path()).ToString()))
            << "the scene does not name " << PathToUtf8(entry.path());
    }
    EXPECT_EQ(terrainFiles, 3);
}

// Another scene is open, so its autosave writes while the question about this backup waits.
TEST_F(SceneBackupKeptStartTests, ARestoreEndsTheAutosaveOfTheOtherSceneThatCloses)
{
    EditorSession session;
    session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
    const std::filesystem::path other = m_SceneFolder / "Yard.scene";
    ASSERT_TRUE(session.controller.SaveActiveSceneAs(other, nullptr));
    session.controller.MarkSceneDirty();
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Crash.scenePath));
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
    ASSERT_TRUE(Editor::ScanForSceneRecovery(other).RecoveryPending()) << "control: the autosave wrote no backup";

    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);

    ExpectRestoredInPlace(session.controller);
    EXPECT_FALSE(Editor::ScanForSceneRecovery(other).RecoveryPending())
        << "the next open offers changes that the person did not save";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Crash.scenePath).BackupSceneUsable) << "a crash now loses the changes";
}

// The scene that is open gets an autosave of its own while the question waits. The question that comes again is still
// about the kept backup.
TEST_F(SceneBackupKeptStartTests, AnAutosaveWhileTheQuestionWaitsDoesNotTakeThePlaceOfTheKeptBackup)
{
    PullANewerScene(m_Crash.scenePath);
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    const std::filesystem::path recovered = m_SceneFolder / "Start (Recovered).scene";
    const std::filesystem::path terrainFolder = Editor::SceneZonesFolderFor(recovered);
    WriteBytes(terrainFolder, "a file has the name of the folder");
    ASSERT_TRUE(session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false));
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
    ASSERT_TRUE(Editor::ScanForSceneRecovery(m_Crash.scenePath).RecoveryPending())
        << "control: the autosave wrote no backup";

    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);
    ExpectKeptBackupUnchanged(session.controller);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    ASSERT_TRUE(std::filesystem::remove(terrainFolder));
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);

    EXPECT_EQ(session.controller.GetActiveScenePath(), std::optional(recovered));
    EXPECT_FALSE(std::filesystem::exists(m_KeptFolder));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Crash.scenePath).RecoveryPending());
}

// The first question is about the newer of two backups. Its Restore writes one of two strokes, and the stroke that is
// left is older than the other backup.
TEST_F(SceneBackupKeptStartTests, ARestoreThatWritesAPartAsksAboutTheRestOfTheSameBackup)
{
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_Crash.scenePath)));
    const std::vector<Editor::SceneRecoveryScan> older = Editor::ScanKeptSceneBackups(m_Crash.scenePath);
    ASSERT_EQ(older.size(), 1u);
    const auto olderBytes = BytesUnder(older.front().Folder);
    const auto anHourAgo = std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
    for (const auto& file : std::filesystem::directory_iterator(older.front().Folder))
        std::filesystem::last_write_time(file.path(), anHourAgo);
    Stroke(m_Crash.payloadGuid, 3.0f);
    ASSERT_EQ(m_Crash.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::filesystem::path yard = m_SceneFolder / "Yard_Zones" / "Yard.tzone";
    std::filesystem::create_directories(yard.parent_path());
    WriteBytes(yard, "saved ground");
    const Editor::StagedZonePayload payload{GUID::Generate(), yard, std::filesystem::last_write_time(yard)};
    ASSERT_TRUE(Editor::RecordStagedZonePayloads(m_Crash.scenePath, std::span(&payload, 1)));
    const std::filesystem::path strokes = Editor::StagedZonePayloadPathFor(m_Crash.scenePath, payload.Guid, yard);
    WriteBytes(strokes, "strokes");
    std::filesystem::last_write_time(strokes, anHourAgo - std::chrono::hours(1));
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(m_Crash.scenePath)));
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    ASSERT_NE(m_KeptFolder, older.front().Folder) << "control: the older backup is offered first";

    {
        const ScopedReadOnlyFile readOnly(yard);
        ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(session));
        RunWaitingOpens(session);
    }
    ASSERT_NE(ReadAllBytes(m_Crash.liveTzone), m_Crash.liveBytesAtSave) << "control: the Restore wrote no stroke";
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);

    const std::vector<char> ground = ReadAllBytes(yard);
    EXPECT_EQ(std::string(ground.begin(), ground.end()), "strokes") << "the second question was about another backup";
    EXPECT_EQ(BytesUnder(older.front().Folder), olderBytes);
}

// Without the dialog the open takes Restore by itself. A backup that it cannot finish must not start it again.
TEST_F(SceneBackupKeptStartTests, WithoutTheDialogARestoreOfAKeptBackupThatDoesNotFinishStops)
{
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(m_Crash.scenePath)));
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    ASSERT_NO_FATAL_FAILURE(DropRecoveryDialogLayout(session.root));

    std::vector<std::string> warnings;
    {
        const ScopedReadOnlyFile readOnly(m_Crash.liveTzone);
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Crash.scenePath));
        RunWaitingOpens(session);
    }

    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "Scene recovery: promote "), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "' does not open, because the"), 1u);
    ExpectKeptBackupUnchanged(session.controller);
}

// Another program saves the terrain file, or puts a deleted one back, while the question waits. The question comes again
// and says that a Restore makes a new scene now. The Restore writes over neither file.
TEST_F(SceneBackupKeptStartTests, ARestoreWritesOverNoTerrainFileThatCameAfterTheQuestion)
{
    for (const bool isDeletedFirst : {false, true})
    {
        SCOPED_TRACE(isDeletedFirst);
        CrashState crash;
        ASSERT_NO_FATAL_FAILURE(MakeCrashState(crash, isDeletedFirst ? "Deleted" : "Saved"));
        if (isDeletedFirst)
        {
            ASSERT_TRUE(std::filesystem::remove(crash.liveTzone));
        }
        EditorSession session;
        session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, crash.scenePath));
        ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
        WriteBytes(crash.liveTzone, std::string(crash.liveBytesAtSave.begin(), crash.liveBytesAtSave.end()));
        std::filesystem::last_write_time(crash.liveTzone,
                                         std::filesystem::file_time_type::clock::now() + std::chrono::seconds(2));

        ASSERT_NO_FATAL_FAILURE(ExpectTheQuestionComesAgain(session, "restore"));
        ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
        RunWaitingOpens(session);

        EXPECT_EQ(ReadAllBytes(crash.liveTzone), crash.liveBytesAtSave);
        EXPECT_EQ(session.controller.GetActiveScenePath(),
                  std::optional(m_SceneFolder / (isDeletedFirst ? "Deleted (Recovered).scene"
                                                                : "Saved (Recovered).scene")));
    }
}

// A question says what its answers do. When the backup or the scene file is another one at the answer, both answers
// change nothing, and the question comes again about what is there now. The next answer acts.
TEST_F(SceneBackupKeptStartTests, AnAnswerAboutABackupThatChangedSinceTheQuestionChangesNothingAndAsksAgain)
{
    using std::filesystem::path;
    const auto addStroke = [](const CrashState& crash)
    {
        const GUID added = GUID::Generate();
        const path file = crash.liveTzone.parent_path() / "Added.tzone";
        ASSERT_TRUE(RecordStagedPayload(crash.scenePath, added, file));
        const path staged = Editor::StagedZonePayloadPathFor(crash.scenePath, added, file);
        WriteBytes(staged, "one more stroke");
        std::filesystem::last_write_time(staged, kOldFileTime);
    };
    const auto manifestOf = [](const CrashState& crash)
    { return Editor::SceneBackupFolderFor(crash.scenePath) / "Manifest.json"; };
    const std::pair<const char*, std::function<void(const CrashState&)>> changes[] = {
        {"a stroke file goes away",
         [](const CrashState& crash) { ASSERT_TRUE(std::filesystem::remove(crash.stagedTzone)); }},
        {"one more stroke file comes", addStroke},
        {"the strokes are written again",
         [](const CrashState& crash)
         {
             std::filesystem::last_write_time(
                 crash.stagedTzone, std::filesystem::last_write_time(crash.stagedTzone) + std::chrono::seconds(1));
         }},
        {"a save ends the backup scene",
         [](const CrashState& crash) { Editor::RemoveSupersededSceneBackup(crash.scenePath, std::nullopt); }},
        {"another editor takes the backup",
         [](const CrashState& crash)
         {
             ASSERT_TRUE(Editor::RecordSceneInBackupManifest(crash.scenePath, GUID::Generate().ToString(), {}, false, {}));
         }},
        {"the manifest goes away",
         [&](const CrashState& crash) { ASSERT_TRUE(std::filesystem::remove(manifestOf(crash))); }},
        {"the manifest is damaged", [&](const CrashState& crash) { WriteBytes(manifestOf(crash), "{"); }},
        {"an older copy of the backup scene comes",
         [](const CrashState& crash)
         { std::filesystem::last_write_time(Editor::SceneBackupPathFor(crash.scenePath), kOldFileTime); }},
        {"the terrain file goes away",
         [](const CrashState& crash) { ASSERT_TRUE(std::filesystem::remove(crash.liveTzone)); }},
        {"another program writes the scene file",
         [](const CrashState& crash)
         {
             WriteBytes(crash.scenePath, kPulledScene);
             std::filesystem::last_write_time(crash.scenePath, kOldFileTime);
         }},
    };
    int number = 0;
    for (const auto& [what, change] : changes)
        for (const char* answer : {"restore", "discard"})
        {
            SCOPED_TRACE(std::string(what) + ", " + answer);
            CrashState crash;
            ASSERT_NO_FATAL_FAILURE(MakeCrashState(crash, "Changed" + std::to_string(++number)));
            EditorSession session;
            session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
            ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, crash.scenePath));
            ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
            ASSERT_NO_FATAL_FAILURE(change(crash));
            const std::filesystem::path folder = Editor::SceneBackupFolderFor(crash.scenePath);
            const auto backup = BytesUnder(folder);
            const auto files = BytesUnder(m_SceneFolder);

            ASSERT_NO_FATAL_FAILURE(ExpectTheQuestionComesAgain(session, answer));
            EXPECT_EQ(BytesUnder(folder), backup);
            EXPECT_EQ(BytesUnder(m_SceneFolder), files);

            ASSERT_TRUE(session.controller.RespondToActiveModal(answer, nullptr));
            RunWaitingOpens(session);
            EXPECT_EQ(session.controller.GetActiveModalKind(), "");
        }
}

// Without the manifest, the registry still says which terrain file each stroke is for.
TEST_F(SceneBackupKeptStartTests, ABackupWithoutItsManifestOffersItsStrokes)
{
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupFolderFor(m_Crash.scenePath) / "Manifest.json"));
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Crash.scenePath);
    EXPECT_EQ(scan.StagedPayloads, std::vector{m_Crash.stagedTzone});

    const Editor::SceneRecoveryResolution restored =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(restored.OpenedFromBackup);
    EXPECT_EQ(ReadAllBytes(m_Crash.liveTzone), m_Crash.stagedBytesAtCrash);
}

// Without the manifest, only the write times tell of a save after the autosaved strokes. No restore writes over it.
TEST_F(SceneBackupKeptStartTests, ARestoreWithoutAManifestWritesOverNoTerrainFileThatWasSavedLater)
{
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupFolderFor(m_Crash.scenePath) / "Manifest.json"));
    std::filesystem::last_write_time(m_Crash.liveTzone,
                                     std::filesystem::last_write_time(m_Crash.stagedTzone) + std::chrono::seconds(2));

    const Editor::SceneRecoveryResolution restored = Editor::ResolveRecoveryDecision(
        Editor::ScanForSceneRecovery(m_Crash.scenePath), Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(ReadAllBytes(m_Crash.liveTzone), m_Crash.liveBytesAtSave);
    EXPECT_EQ(restored.DocumentPath, m_SceneFolder / "Start (Recovered).scene");
}

// No manifest says whose the strokes are, and the project lists no file for them. No question offers them, so no close
// deletes them.
TEST_F(SceneBackupKeptStartTests, ACleanCloseKeepsAStrokeThatNoQuestionOffers)
{
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const std::filesystem::path stroke = folder / (GUID::Generate().ToString() + ".tzone.backup");
    std::filesystem::rename(m_Crash.stagedTzone, stroke);
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(m_Crash.scenePath)));
    for (const bool isDamaged : {false, true})
    {
        SCOPED_TRACE(isDamaged ? "the manifest is damaged" : "no manifest");
        if (isDamaged)
            WriteBytes(folder / "Manifest.json", "{");
        else
            ASSERT_TRUE(std::filesystem::remove(folder / "Manifest.json"));
        EditorSession session;
        session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Crash.scenePath));
        RunWaitingOpens(session);
        ASSERT_EQ(session.controller.GetActiveModalKind(), "") << "control: a question offers the strokes";
        ASSERT_EQ(session.controller.GetActiveScenePath(), std::optional(m_Crash.scenePath));

        session.controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
        EXPECT_EQ(ReadAllBytes(stroke), m_Crash.stagedBytesAtCrash);
    }
}

// A save to a new path ends the backup of the scene that the document came from, but no stroke that was not offered.
TEST_F(SceneBackupKeptStartTests, ASaveAsKeepsAStrokeOfTheFormerSceneThatNoQuestionOffers)
{
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const std::filesystem::path stroke = folder / (GUID::Generate().ToString() + ".tzone.backup");
    std::filesystem::rename(m_Crash.stagedTzone, stroke);
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(m_Crash.scenePath)));
    ASSERT_TRUE(std::filesystem::remove(folder / "Manifest.json"));
    EditorSession session;
    session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Crash.scenePath));
    RunWaitingOpens(session);
    ASSERT_EQ(session.controller.GetActiveScenePath(), std::optional(m_Crash.scenePath));

    ASSERT_TRUE(session.controller.SaveActiveSceneAs(m_SceneFolder / "Elsewhere.scene", nullptr));
    EXPECT_EQ(ReadAllBytes(stroke), m_Crash.stagedBytesAtCrash);
}

// The question about the backup does not name the stroke that has no terrain file, so its Restore does not end it.
TEST_F(SceneBackupKeptStartTests, ARestoreOfAKeptBackupKeepsAStrokeThatNoQuestionOffers)
{
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const std::filesystem::path name = GUID::Generate().ToString() + ".tzone.backup";
    WriteBytes(folder / name, "one more stroke");
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(m_Crash.scenePath)));
    WriteBytes(folder / "Manifest.json", "{");
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_Crash.scenePath)));
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Crash.scenePath);
    ASSERT_EQ(kept.size(), 1u);

    (void)Editor::ResolveRecoveryDecision(kept.front(), Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(ReadAllBytes(m_Crash.liveTzone), m_Crash.stagedBytesAtCrash);
    ASSERT_EQ(BytesUnder(kept.front().Folder).size(), 1u);
    EXPECT_EQ(BytesUnder(kept.front().Folder).front().first, name);
}

// Neither the project nor the backup scene says where the stroke belongs, so no restore can place it. It stays, and no
// question comes again for it.
TEST_F(SceneBackupKeptStartTests, ARestoreAsANewSceneKeepsAStrokeThatNothingNames)
{
    for (const bool isDamaged : {false, true})
    {
        for (const bool isGone : {false, true})
        {
            SCOPED_TRACE(isDamaged ? "the manifest is damaged" : "no manifest");
            SCOPED_TRACE(isGone ? "the scene file is gone" : "the scene file is newer");
            CrashState crash;
            ASSERT_NO_FATAL_FAILURE(MakeCrashState(
                crash, std::string(isDamaged ? "Damaged" : "Missing") + (isGone ? "Gone" : "Newer")));
            const std::filesystem::path folder = Editor::SceneBackupFolderFor(crash.scenePath);
            const std::filesystem::path stroke = GUID::Generate().ToString() + ".tzone.backup";
            WriteBytes(folder / stroke, "one more stroke");
            if (isDamaged)
                WriteBytes(folder / "Manifest.json", "{");
            else
                ASSERT_TRUE(std::filesystem::remove(folder / "Manifest.json"));
            if (isGone)
            {
                ASSERT_TRUE(std::filesystem::remove(crash.scenePath));
                const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
                const auto orphan =
                    std::ranges::find(orphans, folder, [](const auto& found) { return found.Scan.Folder; });
                ASSERT_NE(orphan, orphans.end());
                EXPECT_EQ(Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Restore).ScenePath,
                          orphan->Scan.ScenePath);
            }
            else
            {
                std::filesystem::last_write_time(crash.scenePath, std::filesystem::file_time_type::clock::now() +
                                                                      std::chrono::hours(1));
                const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
                    Editor::ScanForSceneRecovery(crash.scenePath), Editor::SceneBackupChoice::Restore);
                EXPECT_NE(restore.DocumentPath, crash.scenePath) << "control: the restore makes a new scene";
            }

            const std::vector<std::filesystem::path> kept = FilesNamed(folder.parent_path(), stroke);
            ASSERT_EQ(kept.size(), 1u) << "the restore deleted a stroke that it did not place";
            const std::vector<char> bytes = ReadAllBytes(kept.front());
            EXPECT_EQ(std::string(bytes.begin(), bytes.end()), "one more stroke");
            EXPECT_TRUE(Editor::IsKeptBackupFolder(kept.front().parent_path()));
            EXPECT_EQ(BytesUnder(kept.front().parent_path()).size(), 1u) << "work that the restore wrote stayed too";
            EXPECT_FALSE(Editor::ScanForSceneRecovery(crash.scenePath).RecoveryPending());
            EXPECT_TRUE(Editor::ScanKeptSceneBackups(crash.scenePath).empty());
            const std::vector<Editor::OrphanSceneBackup> later = Editor::ScanForOrphanSceneBackups();
            EXPECT_EQ(std::ranges::find(later, kept.front().parent_path(),
                                        [](const auto& found) { return found.Scan.Folder; }),
                      later.end());
        }
    }
}

// The terrain file is read-only, and no manifest says which files the strokes belong to. The scene opens with its other
// changes, and the next open offers the strokes.
TEST_F(SceneBackupKeptStartTests, ARestoreWithoutAManifestOffersTheStrokesThatItCannotWriteAgain)
{
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupFolderFor(m_Crash.scenePath) / "Manifest.json"));
    EditorSession session;
    session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Crash.scenePath));
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    {
        const ScopedReadOnlyFile readOnly(m_Crash.liveTzone);
        ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
        RunWaitingOpens(session);
    }
    EXPECT_TRUE(session.controller.IsSceneDirty()) << "the open did not restore the autosaved changes";
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Crash.scenePath);
    ASSERT_EQ(kept.size(), 1u) << "no question offers the strokes";
    ASSERT_EQ(kept.front().StagedPayloads.size(), 1u);
    EXPECT_EQ(ReadAllBytes(kept.front().StagedPayloads.front()), m_Crash.stagedBytesAtCrash);
}

// The backup without a manifest moved aside, and a terrain file of a subscene is read-only. The Restore writes the
// scene without those strokes, and the next open offers them.
TEST_F(SceneBackupKeptStartTests, ARestoreOfABackupThatMovedAsideWithoutAManifestOffersTheRestAgain)
{
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const std::filesystem::path yard = m_SceneFolder / "Yard_Zones" / "Yard.tzone";
    std::filesystem::create_directories(yard.parent_path());
    WriteBytes(yard, "saved ground");
    AssetMetadata listed{};
    listed.Guid = GUID::Generate();
    listed.Path = yard;
    EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetMetadata(listed);
    const std::filesystem::path strokes = listed.Guid.ToString() + ".tzone.backup";
    WriteBytes(folder / strokes, "strokes");
    ASSERT_TRUE(std::filesystem::remove(folder / "Manifest.json"));
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.NewSceneUntitled(nullptr);
    ASSERT_TRUE(doc.SaveAs(m_Crash.scenePath));
    const auto findOrphan = [&](const std::vector<Editor::OrphanSceneBackup>& orphans)
    {
        return std::ranges::find_if(orphans, [&](const Editor::OrphanSceneBackup& found)
                                    { return std::filesystem::exists(found.Scan.Folder / strokes); });
    };
    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const auto orphan = findOrphan(orphans);
    ASSERT_NE(orphan, orphans.end()) << "control: the save moved the backup aside";
    {
        const ScopedReadOnlyFile readOnly(yard);
        const Editor::OrphanSceneBackupRestore restore =
            Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Restore);
        EXPECT_FALSE(restore.ScenePath.empty());
        ASSERT_EQ(restore.NotRestored, std::vector<std::filesystem::path>{orphan->Scan.Folder / strokes});
    }

    const std::vector<Editor::OrphanSceneBackup> later = Editor::ScanForOrphanSceneBackups();
    const auto again = findOrphan(later);
    ASSERT_NE(again, later.end()) << "no question offers the strokes that are left";
    EXPECT_FALSE(Editor::ResolveOrphanSceneBackup(*again, Editor::SceneBackupChoice::Restore).ScenePath.empty());
    const std::vector<char> ground = ReadAllBytes(yard);
    EXPECT_EQ(std::string(ground.begin(), ground.end()), "strokes");
    EXPECT_FALSE(std::filesystem::exists(orphan->Scan.Folder)) << "all of it is in files";
}

// Another document is saved at the path of the crashed scene. Without a manifest nothing says whose the backup is, so
// it moves aside.
TEST_F(SceneBackupKeptStartTests, ASaveOverACrashedSceneWithoutAManifestKeepsItsBackup)
{
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    ASSERT_TRUE(std::filesystem::remove(folder / "Manifest.json"));
    const auto backup = BytesUnder(folder);
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.NewSceneUntitled(nullptr);
    ASSERT_TRUE(doc.SaveAs(m_Crash.scenePath));
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Crash.scenePath).WorkFiles.empty());

    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const auto orphan = std::ranges::find_if(orphans,
                                             [&](const Editor::OrphanSceneBackup& found)
                                             {
                                                 std::error_code ec;
                                                 return std::filesystem::equivalent(found.Scan.ScenePath,
                                                                                    m_Crash.scenePath, ec);
                                             });
    ASSERT_NE(orphan, orphans.end()) << "no question offers the backup";
    EXPECT_EQ(BytesUnder(orphan->Scan.Folder), backup);
    EXPECT_EQ(orphan->Scan.StagedPayloads.size(), 1u);
}

// The save over the crashed scene cannot move its backup aside. The document that saved there did not write the backup
// and no open asked about it, so its close does not end it.
TEST_F(SceneBackupKeptStartTests, ACleanCloseLeavesTheBackupOfAnotherDocumentThatDidNotMoveAside)
{
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const auto backup = BytesUnder(folder);
    TerrainService::Get().ClearZonePayloads(); // the strokes in memory went away with the crashed editor
    EditorSession session;
    session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
    {
        const ScopedReadOnlyFile held(folder.parent_path());
        ASSERT_TRUE(session.controller.SaveActiveSceneAs(m_Crash.scenePath, nullptr));
    }
    if (!std::filesystem::exists(folder))
        GTEST_SKIP() << "this platform renames a folder in a read-only folder";
    ASSERT_FALSE(session.controller.IsSceneDirty()) << "a quit with unsaved changes ends no backup";
    session.controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
    EXPECT_EQ(BytesUnder(folder), backup);
}

// Each word of the manifest that decides what a Restore does, or that the question says, is a part of the offer.
TEST_F(SceneBackupKeptStartTests, AnAnswerWhoseManifestSaysOtherWordsAsksAgain)
{
    const std::filesystem::path file = Editor::SceneBackupFolderFor(m_Crash.scenePath) / "Manifest.json";
    const nlohmann::json written = nlohmann::json::parse(std::ifstream(file, std::ios::binary));
    ASSERT_TRUE(written.contains("sceneFile"));
    const Editor::SceneRecoveryScan offered = Editor::ScanForSceneRecovery(m_Crash.scenePath);
    const std::pair<const char*, nlohmann::json> changes[] = {{"document", GUID::Generate().ToString()},
                                                              {"anotherSceneAtPath", true},
                                                              {"olderThanLastChanges", true},
                                                              {"sceneFile", nullptr}};
    for (const auto& [word, value] : changes)
    {
        SCOPED_TRACE(word);
        nlohmann::json changed = written;
        changed[word] = value;
        WriteBytes(file, changed.dump());
        for (const auto choice : {Editor::SceneBackupChoice::Restore, Editor::SceneBackupChoice::Discard})
            EXPECT_TRUE(Editor::ResolveRecoveryDecision(offered, choice).AsksAgain);
    }
}

// The manifest does not read, so the stroke file that comes has no known terrain file. A Discard would delete it.
TEST_F(SceneBackupKeptStartTests, ADiscardDeletesNoStrokeWithoutATerrainFileThatCameAfterTheQuestion)
{
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    WriteBytes(folder / "Manifest.json", "{");
    const Editor::SceneRecoveryScan offered = Editor::ScanForSceneRecovery(m_Crash.scenePath);
    const std::filesystem::path stroke = folder / (GUID::Generate().ToString() + ".tzone.backup");
    WriteBytes(stroke, "one more stroke");

    EXPECT_TRUE(Editor::ResolveRecoveryDecision(offered, Editor::SceneBackupChoice::Discard).AsksAgain);
    EXPECT_TRUE(std::filesystem::exists(stroke));
}

// Another editor saves the scene while the question waits, so the backup has no work. The question does not come again.
TEST_F(SceneBackupKeptStartTests, AnAnswerAfterASaveOfAnotherEditorOpensTheSavedScene)
{
    for (const char* answer : {"restore", "discard"})
    {
        SCOPED_TRACE(answer);
        CrashState crash;
        ASSERT_NO_FATAL_FAILURE(MakeCrashState(crash, std::string("Saved_") + answer));
        TerrainService::Get().ClearZonePayloads(); // the strokes in memory went away with the crashed editor
        EditorSession session;
        session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, crash.scenePath));
        ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
        Editor::RemoveSupersededSceneBackup(crash.scenePath, std::nullopt);
        Editor::RemoveSupersededStagedPayloads(crash.scenePath, {});
        const auto files = BytesUnder(m_SceneFolder);

        std::vector<std::string> lines;
        {
            const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
            ASSERT_TRUE(session.controller.RespondToActiveModal(answer, nullptr));
            RunWaitingOpens(session);
        }
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "has no work now"), 1u);
        EXPECT_EQ(session.controller.GetActiveModalKind(), "");
        EXPECT_EQ(session.controller.GetActiveScenePath(), std::optional(crash.scenePath));
        EXPECT_FALSE(session.controller.IsSceneDirty());
        EXPECT_EQ(BytesUnder(m_SceneFolder), files);
    }
}

// The notice about a kept backup is a question too. Another program writes the backup after the notice, so its Discard
// deletes nothing. Then the notice shows the backup that is there now, and its Discard ends that one.
TEST_F(SceneBackupKeptStartTests, ADiscardInTheNoticeDeletesOnlyTheBackupThatTheNoticeShows)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    const std::filesystem::path scene = m_KeptFolder / "Scene.backup.scene";
    std::filesystem::last_write_time(scene, std::filesystem::last_write_time(scene) + std::chrono::hours(1));

    const auto discard = []
    {
        // The answer shows the notice again, which replaces its buttons.
        const std::function<void()> press = Editor::TestStubs::SceneViewStandingNotice().Second.OnInvoke;
        press();
    };
    ASSERT_NO_FATAL_FAILURE(discard());
    ExpectKeptBackupUnchanged(session.controller);
    ASSERT_NO_FATAL_FAILURE(discard());
    EXPECT_FALSE(std::filesystem::exists(m_KeptFolder));
}

// The backup is the only copy of a scene that is gone, so the Discard in the notice keeps it, as the dialog does.
TEST_F(SceneBackupKeptStartTests, ADiscardInTheNoticeKeepsTheBackupOfASceneThatIsGone)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    ASSERT_TRUE(std::filesystem::remove(m_Crash.scenePath));
    const std::function<void()> discard = Editor::TestStubs::SceneViewStandingNotice().Second.OnInvoke;
    ASSERT_TRUE(discard);
    discard();
    ExpectKeptBackupUnchanged(session.controller);
}

// A pull deletes the scene file while the question about it waits. Its backup is the only copy of the scene then.
TEST_F(SceneBackupKeptStartTests, ARestoreOpensTheBackupOfASceneThatWentAwayAfterTheQuestion)
{
    EditorSession session;
    session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Crash.scenePath));
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    ASSERT_TRUE(std::filesystem::remove(m_Crash.scenePath));

    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);

    ExpectRestoredInPlace(session.controller);
    EXPECT_TRUE(session.controller.GetDocument()->Save());
    EXPECT_TRUE(std::filesystem::exists(m_Crash.scenePath));
}

// The pull also writes the terrain file. The backup takes the path of the scene, with terrain files of its own, and the
// notice names the file with the later ground, because no scene shows it.
TEST_F(SceneBackupKeptStartTests, ARestoreOfASceneThatWentAwayNamesTheTerrainFileThatWasSavedLater)
{
    EditorSession session;
    session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Crash.scenePath));
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    const std::vector<char> backupBytes = ReadAllBytes(Editor::SceneBackupPathFor(m_Crash.scenePath));
    ASSERT_TRUE(std::filesystem::remove(m_Crash.scenePath));
    std::filesystem::last_write_time(m_Crash.liveTzone,
                                     std::filesystem::file_time_type::clock::now() + std::chrono::seconds(2));

    ASSERT_NO_FATAL_FAILURE(ExpectTheQuestionComesAgain(session, "restore"));
    const auto* message = dynamic_cast<const Label*>(session.root.FindById("restore-backup-message"_sid));
    EXPECT_NE(message->GetText().find("The file of \"Start.scene\" is gone. Restore writes the autosaved changes as the "
                                      "scene at that path, with terrain files of its own."),
              std::string::npos)
        << message->GetText();
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);

    EXPECT_EQ(session.controller.GetActiveScenePath(), std::optional(m_Crash.scenePath));
    ExpectBackupWithTerrainOfItsOwn(m_Crash.scenePath, backupBytes, m_Crash);
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(notice.starts_with("The file of \"Start.scene\" was gone. The autosaved changes are now the scene at "
                                   "that path, with terrain files of its own. The ground that was saved later stays in "))
        << notice;
    EXPECT_NE(notice.find(PathToUtf8(m_Crash.liveTzone.filename())), std::string::npos) << notice;
}

TEST_F(SceneBackupKeptStartTests, ADiscardKeepsTheBackupOfASceneThatWentAwayAfterTheQuestion)
{
    EditorSession session;
    session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Crash.scenePath));
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const auto backup = BytesUnder(folder);
    ASSERT_TRUE(std::filesystem::remove(m_Crash.scenePath));

    ASSERT_TRUE(session.controller.RespondToActiveModal("discard", nullptr));
    RunWaitingOpens(session);

    EXPECT_NE(session.controller.GetActiveModalKind(), "restoreBackup") << "the question came again";
    EXPECT_EQ(BytesUnder(folder), backup);
    ExpectOrphanIn(folder);
}

// The system gives no facts of the scene file, so the backup can be the only copy. The folder at its path stands for that:
// it gives a name on the disk and no facts on every platform.
TEST_F(SceneBackupKeptStartTests, ADiscardKeepsTheBackupWhenTheSceneFileCannotBeLookedAt)
{
    const Editor::SceneRecoveryScan offered = Editor::ScanForSceneRecovery(m_Crash.scenePath);
    ASSERT_TRUE(offered.RecoveryPending());
    const auto backup = BytesUnder(offered.Folder);
    ASSERT_TRUE(std::filesystem::remove(m_Crash.scenePath));
    ASSERT_TRUE(std::filesystem::create_directory(m_Crash.scenePath));

    const Editor::SceneRecoveryResolution answer =
        Editor::ResolveRecoveryDecision(offered, Editor::SceneBackupChoice::Discard);
    EXPECT_FALSE(answer.AsksAgain) << "the answer did not reach the discard";
    EXPECT_EQ(BytesUnder(offered.Folder), backup);
}

// The scene file goes away while the "Save changes?" question of the scene before it waits. A question about its strokes
// alone would advise to discard the backup.
TEST_F(SceneBackupKeptStartTests, AnOpenOfASceneThatWentAwayAsksNothingAboutItsBackup)
{
    EditorSession session;
    session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
    session.controller.MarkSceneDirty();
    session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false);
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "saveChanges");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const auto backup = BytesUnder(folder);
    ASSERT_TRUE(std::filesystem::remove(m_Crash.scenePath));

    ASSERT_TRUE(session.controller.RespondToActiveModal("dontSave", nullptr));
    RunWaitingOpens(session);

    EXPECT_NE(session.controller.GetActiveModalKind(), "restoreBackup");
    EXPECT_EQ(BytesUnder(folder), backup);
    ExpectOrphanIn(folder);
}

// A question about the backup of a scene that is gone: another scene opened, and the dialog names `gone`.
class SceneBackupGoneSceneTests : public SceneBackupKeptStartTests
{
protected:
    void SetUp() override
    {
        SceneBackupKeptStartTests::SetUp();
        WriteBytes(OtherScene(), "[scene name=\"Other\" version=1]\n");
    }

    std::filesystem::path OtherScene() const { return m_SceneFolder / "Other.scene"; }

    static void AskAbout(const CrashState& gone, EditorSession& session, const std::filesystem::path& otherScene)
    {
        session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, otherScene));
        ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
        const auto* message = dynamic_cast<const Label*>(session.root.FindById("restore-backup-message"_sid));
        ASSERT_NE(message, nullptr);
        ASSERT_NE(message->GetText().find(PathToUtf8(gone.scenePath.filename())), std::string::npos)
            << message->GetText();
    }
};

// While the question about a scene that is gone waits, a pull writes its terrain file, or brings back one that was
// deleted. The question comes again at once.
TEST_F(SceneBackupGoneSceneTests, ARestoreWritesOverNoTerrainFileThatCameAfterTheQuestion)
{
    for (const bool isDeletedFirst : {false, true})
    {
        SCOPED_TRACE(isDeletedFirst);
        CrashState gone;
        ASSERT_NO_FATAL_FAILURE(MakeCrashState(gone, isDeletedFirst ? "Deleted" : "Saved"));
        const std::vector<char> backupBytes = ReadAllBytes(Editor::SceneBackupPathFor(gone.scenePath));
        ASSERT_TRUE(std::filesystem::remove(gone.scenePath));
        if (isDeletedFirst)
        {
            ASSERT_TRUE(std::filesystem::remove(gone.liveTzone));
        }
        EditorSession session;
        ASSERT_NO_FATAL_FAILURE(AskAbout(gone, session, OtherScene()));
        WriteBytes(gone.liveTzone, std::string(gone.liveBytesAtSave.begin(), gone.liveBytesAtSave.end()));
        std::filesystem::last_write_time(gone.liveTzone,
                                         std::filesystem::file_time_type::clock::now() + std::chrono::seconds(2));

        ASSERT_NO_FATAL_FAILURE(ExpectTheQuestionComesAgain(session, "restore"));
        ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
        RunWaitingOpens(session);

        ExpectBackupWithTerrainOfItsOwn(gone.scenePath, backupBytes, gone);
        EXPECT_FALSE(Editor::ScanForSceneRecovery(gone.scenePath).RecoveryPending()) << "the next open asks again";
    }
}

// While the question waits, a pull brings the scene file back, or the files that name the scene go away. No question
// about a scene that is gone can offer the backup then, so a dialog names its folder.
TEST_F(SceneBackupGoneSceneTests, AnAnswerAboutABackupThatNoQuestionOffersNowChangesNothingAndSaysWhereItIs)
{
    int number = 0;
    for (const bool isSceneBack : {true, false})
        for (const char* answer : {"restore", "discard"})
        {
            SCOPED_TRACE(std::string(isSceneBack ? "the scene is back, " : "only strokes are left, ") + answer);
            CrashState gone;
            ASSERT_NO_FATAL_FAILURE(MakeCrashState(gone, "Gone" + std::to_string(++number)));
            const std::filesystem::path folder = Editor::SceneBackupFolderFor(gone.scenePath);
            const std::vector<char> scene = ReadAllBytes(gone.scenePath);
            ASSERT_TRUE(std::filesystem::remove(gone.scenePath));
            EditorSession session;
            ASSERT_NO_FATAL_FAILURE(AskAbout(gone, session, OtherScene()));
            // The backup of another scene that is gone. The answer does not lead to a question about it.
            CrashState other;
            ASSERT_NO_FATAL_FAILURE(MakeCrashState(other, "Later" + std::to_string(number)));
            const std::filesystem::path otherFolder = Editor::SceneBackupFolderFor(other.scenePath);
            ASSERT_TRUE(std::filesystem::remove(other.scenePath));
            if (isSceneBack)
                WriteBytes(gone.scenePath, std::string(scene.begin(), scene.end()));
            else
                ASSERT_TRUE(std::filesystem::remove(folder / "Manifest.json") &&
                            std::filesystem::remove(folder / "Scene.backup.scene"));
            const auto files = BytesUnder(m_SceneFolder);
            const auto backup = BytesUnder(folder);

            ASSERT_TRUE(session.controller.RespondToActiveModal(answer, nullptr));
            RunWaitingOpens(session);

            ASSERT_EQ(session.controller.GetActiveModalKind(), "notice");
            const auto* message = dynamic_cast<const Label*>(session.root.FindById("confirm-action-message"_sid));
            ASSERT_NE(message, nullptr);
            EXPECT_NE(message->GetText().find("The changes stay in the folder \"" + PathToUtf8(folder) + "\"."),
                      std::string::npos)
                << message->GetText();
            ASSERT_TRUE(session.controller.RespondToActiveModal("ok", nullptr));
            EXPECT_EQ(BytesUnder(m_SceneFolder), files);
            EXPECT_EQ(BytesUnder(folder), backup);
            std::filesystem::remove_all(otherFolder);
            if (isSceneBack)
            {
                ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, gone.scenePath));
                EXPECT_EQ(session.controller.GetActiveModalKind(), "restoreBackup") << "nothing offers the changes";
            }
            std::filesystem::remove_all(folder);
        }
}

// The backup scene names the scene that is gone, so a question also offers a backup without a manifest.
TEST_F(SceneBackupGoneSceneTests, ABackupWhoseManifestGoesAwayDuringTheQuestionIsOfferedAgain)
{
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const std::vector<char> backupBytes = ReadAllBytes(folder / "Scene.backup.scene");
    ASSERT_TRUE(std::filesystem::remove(m_Crash.scenePath));
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(AskAbout(m_Crash, session, OtherScene()));
    ASSERT_TRUE(std::filesystem::remove(folder / "Manifest.json"));

    ASSERT_NO_FATAL_FAILURE(ExpectTheQuestionComesAgain(session, "discard"));
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);
    EXPECT_EQ(ReadAllBytes(m_Crash.scenePath), backupBytes);
    EXPECT_EQ(ReadAllBytes(m_Crash.liveTzone), m_Crash.stagedBytesAtCrash);
}

// While the question waits, another editor answers it, so the folder of the backup is gone.
TEST_F(SceneBackupGoneSceneTests, ARestoreWhoseBackupIsGoneAtTheAnswerSaysSo)
{
    CrashState gone;
    ASSERT_NO_FATAL_FAILURE(MakeCrashState(gone, "Answered"));
    ASSERT_TRUE(std::filesystem::remove(gone.scenePath));
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(AskAbout(gone, session, OtherScene()));
    std::filesystem::remove_all(Editor::SceneBackupFolderFor(gone.scenePath));

    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    RunWaitingOpens(session);

    EXPECT_FALSE(std::filesystem::exists(gone.scenePath));
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("Nothing was restored: \"Answered.scene\""),
              std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
}

TEST_F(SceneBackupRecoveryTests, ARestoreOfASceneThatIsRenamedWhileTheQuestionWaitsKeepsTheBackup)
{
    const std::filesystem::path project = AssetRootScratch() / "RenamedProject";
    m_SceneFolder = project / "Assets" / "Scenes";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Start");
    ASSERT_NO_FATAL_FAILURE(NameStartupScene(project, "Scenes/Start.scene"));
    EditorSession session;
    session.Start(project);
    ASSERT_TRUE(session.controller.RequestOpenScene(s.scenePath, /*additive*/ false));
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    const std::filesystem::path renamed = m_SceneFolder / "Renamed.scene";
    std::filesystem::rename(s.scenePath, renamed);
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RenameAssetPath(s.scenePath, renamed));
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(renamed);
    ASSERT_EQ(kept.size(), 1u);
    const auto keptBytes = BytesUnder(kept.front().Folder);
    Editor::TestStubs::LastSceneViewNotice().clear();

    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    for (int frame = 0; frame < 3; ++frame)
        session.controller.Update(nullptr);

    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("Nothing was restored"), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
    EXPECT_EQ(BytesUnder(kept.front().Folder), keptBytes);
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.liveBytesAtSave);
    EXPECT_EQ(Editor::ScanKeptSceneBackups(renamed).size(), 1u) << "the open of the new name does not offer it";
}

// The person did not save the changes, so the next open must not offer them, also when their backup scene is held.
TEST_F(SceneBackupKeptStartTests, ACleanCloseEndsItsBackupSceneThatDoesNotOpenNow)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
    ASSERT_TRUE(Editor::ScanForSceneRecovery(m_Crash.scenePath).RecoveryPending());
    {
        const ScopedUnreadableFile held(Editor::SceneBackupPathFor(m_Crash.scenePath));
        ASSERT_TRUE(held.Holds());
        session.controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
    }
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Crash.scenePath).RecoveryPending());
}

// Without its manifest nobody knows whose the folder is, so the close deletes no file. The backup scene is the one that
// this document wrote, so the next open does not offer the changes that the person gave up.
TEST_F(SceneBackupKeptStartTests, ACleanCloseDeletesNoBackupWhoseManifestDoesNotOpenNow)
{
    TerrainService::Get().ClearZonePayloads(); // the strokes in memory went away with the crashed editor
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const auto before = BytesUnder(folder);
    ASSERT_EQ(before.size(), 2u) << "control: the manifest and the backup scene";
    {
        const ScopedUnreadableFile held(folder / "Manifest.json");
        ASSERT_TRUE(held.Holds());
        session.controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
    }
    EXPECT_EQ(BytesUnder(folder), before);
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Crash.scenePath).RecoveryPending());
}

// Another editor staged its strokes beside the backup scene of this document and could not write its own scene. The
// manifest names that editor.
TEST_F(SceneBackupRecoveryTests, ACleanCloseLeavesTheStrokesOfAnotherEditorBesideABackupThatDoesNotOpenNow)
{
    CrashState other;
    MakeCrashState(other, "Level");
    const std::filesystem::path manifest = Editor::SceneBackupFolderFor(other.scenePath) / "Manifest.json";
    const std::vector<char> manifestOfOther = ReadAllBytes(manifest);
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(other.scenePath));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    WriteBytes(manifest, std::string(manifestOfOther.begin(), manifestOfOther.end()));
    WriteBytes(other.stagedTzone, std::string(other.stagedBytesAtCrash.begin(), other.stagedBytesAtCrash.end()));
    const auto before = BytesUnder(manifest.parent_path());
    ASSERT_EQ(before.size(), 3u) << "control: the manifest, the backup scene and the strokes";
    {
        const ScopedUnreadableFile held(Editor::SceneBackupPathFor(other.scenePath));
        ASSERT_TRUE(held.Holds());
        doc.EndBackupsAtCleanClose();
    }
    EXPECT_EQ(BytesUnder(manifest.parent_path()), before);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(other.scenePath).RecoveryPending());
}

// A person chose Restore for the kept backup, and autosave wrote the work of the scene that closes while the question
// waited. The program stops in the open that follows. The open first ends the backup of the closed scene (strokes,
// backup scene, manifest, folder), then the kept backup gets that folder, then the manifest gets the new document. Each
// test stops one file call later than the test before it.
class SceneBackupStopInTheOpenTests : public SceneBackupKeptStartTests
{
protected:
    void SetUp() override
    {
        SceneBackupKeptStartTests::SetUp();
        EditorSession session;
        ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
        m_KeptScene = ReadAllBytes(m_KeptFolder / "Scene.backup.scene");
        ASSERT_FALSE(m_KeptScene.empty());
        ASSERT_TRUE(session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false));
        session.controller.Update(nullptr);
        ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
        session.world.AddComponentImmediate(session.world.CreateEntity(), Components::Name{"Work since the start"});
        session.controller.MarkSceneDirty();
        session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
        const std::filesystem::path yard = m_SceneFolder / "Yard_Zones" / "Yard.tzone";
        std::filesystem::create_directories(yard.parent_path());
        WriteBytes(yard, "saved ground");
        const Editor::StagedZonePayload payload{GUID::Generate(), yard, std::filesystem::last_write_time(yard)};
        ASSERT_TRUE(Editor::RecordStagedZonePayloads(m_Crash.scenePath, std::span(&payload, 1)));
        m_ClosedFolder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
        m_ClosedStrokes = Editor::StagedZonePayloadPathFor(m_Crash.scenePath, payload.Guid, yard);
        WriteBytes(m_ClosedStrokes, "strokes of the closed scene");
        m_ClosedDocument = Editor::ScanForSceneRecovery(m_Crash.scenePath).DocumentId;
        ASSERT_FALSE(m_ClosedDocument.empty());
        ASSERT_NE(ReadAllBytes(m_ClosedFolder / "Scene.backup.scene"), m_KeptScene);

        ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    } // the stop: no clean close, and the open that the answer asked for did not run

    // The next start keeps `count` backups. The one that the person restored is among them, and a Restore brings all of
    // it back.
    void ExpectTheNextStartRestoresIt(std::size_t count)
    {
        EditorSession next;
        next.Start(Project());
        ASSERT_EQ(Editor::ScanKeptSceneBackups(m_Crash.scenePath).size(), count);
        for (std::size_t newer = 1; newer < count; ++newer)
        {
            const std::function<void()> discard = Editor::TestStubs::SceneViewStandingNotice().Second.OnInvoke;
            ASSERT_TRUE(discard);
            discard();
            next.controller.Update(nullptr);
        }
        const auto kept = next.controller.GetKeptStartupBackup();
        ASSERT_TRUE(kept.has_value()) << "the stop lost the backup";
        EXPECT_EQ(ReadAllBytes(kept->BackupFolder / "Scene.backup.scene"), m_KeptScene);
        EXPECT_FALSE(kept->RestoresAsNewScene) << "nobody else changed a file";

        ASSERT_NO_FATAL_FAILURE(RestoreThroughTheNotice(next));
        RunWaitingOpens(next);

        ExpectRestoredInPlace(next.controller);
        EXPECT_EQ(ReadAllBytes(Editor::SceneBackupPathFor(m_Crash.scenePath)), m_KeptScene);
        EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_Crash.scenePath).empty());
    }

    void EndTheBackupOfTheClosedScene() const { Editor::DiscardBackupsOfDocument(m_ClosedDocument, m_KeptFolder); }

    void GiveTheKeptBackupItsFolder() const
    {
        const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Crash.scenePath);
        ASSERT_EQ(kept.size(), 1u);
        ASSERT_TRUE(Editor::ReturnKeptSceneBackup(kept.front()));
    }

    std::vector<char> m_KeptScene;
    std::filesystem::path m_ClosedFolder;
    std::filesystem::path m_ClosedStrokes;
    std::string m_ClosedDocument;
};

TEST_F(SceneBackupStopInTheOpenTests, AStopWhenTheOpenBeginsLosesNoBackup)
{
    ASSERT_NO_FATAL_FAILURE(ExpectTheNextStartRestoresIt(2));
}

TEST_F(SceneBackupStopInTheOpenTests, AStopAfterTheStrokesOfTheClosedSceneAreDeletedLosesNoBackup)
{
    ASSERT_TRUE(std::filesystem::remove(m_ClosedStrokes));
    ASSERT_NO_FATAL_FAILURE(ExpectTheNextStartRestoresIt(2));
}

TEST_F(SceneBackupStopInTheOpenTests, AStopAfterTheBackupSceneOfTheClosedSceneIsDeletedKeepsTheRestoredOne)
{
    ASSERT_TRUE(std::filesystem::remove(m_ClosedStrokes));
    ASSERT_TRUE(std::filesystem::remove(m_ClosedFolder / "Scene.backup.scene"));
    ASSERT_NO_FATAL_FAILURE(ExpectTheNextStartRestoresIt(1));
}

TEST_F(SceneBackupStopInTheOpenTests, AStopAfterTheManifestOfTheClosedSceneIsDeletedKeepsTheRestoredOne)
{
    for (const auto& [file, bytes] : BytesUnder(m_ClosedFolder))
        ASSERT_TRUE(std::filesystem::remove(m_ClosedFolder / file));
    ASSERT_TRUE(std::filesystem::is_empty(m_ClosedFolder));
    ASSERT_NO_FATAL_FAILURE(ExpectTheNextStartRestoresIt(1));
}

TEST_F(SceneBackupStopInTheOpenTests, AStopAfterTheBackupOfTheClosedSceneEndedKeepsTheRestoredOne)
{
    EndTheBackupOfTheClosedScene();
    ASSERT_FALSE(std::filesystem::exists(m_ClosedFolder)) << "control: the backup of the closed scene did not end";
    ASSERT_NO_FATAL_FAILURE(ExpectTheNextStartRestoresIt(1));
}

TEST_F(SceneBackupStopInTheOpenTests, AStopAfterTheRestoredBackupGotItsFolderKeepsIt)
{
    EndTheBackupOfTheClosedScene();
    ASSERT_NO_FATAL_FAILURE(GiveTheKeptBackupItsFolder());
    ASSERT_NO_FATAL_FAILURE(ExpectTheNextStartRestoresIt(1));
}

TEST_F(SceneBackupStopInTheOpenTests, AStopAfterTheManifestGotTheNewDocumentKeepsTheRestoredBackup)
{
    EndTheBackupOfTheClosedScene();
    ASSERT_NO_FATAL_FAILURE(GiveTheKeptBackupItsFolder());
    ASSERT_TRUE(Editor::RecordSceneInBackupManifest(m_Crash.scenePath, GUID::Generate().ToString(), std::nullopt,
                                                    /*anotherSceneAtPath*/ false, std::nullopt));
    ASSERT_NO_FATAL_FAILURE(ExpectTheNextStartRestoresIt(1));
}

// A save cannot delete the backup scene that a program holds, so it marks the file, and a crash comes before the close.
// The file is no work any more, so the kept backup takes its folder.
TEST_F(SceneBackupKeptStartTests, AKeptBackupReplacesABackupSceneThatASaveCouldNotDelete)
{
    std::filesystem::path backupScene;
    {
        EditorSession session;
        ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
        session.controller.MarkSceneDirty();
        session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
        backupScene = Editor::SceneBackupPathFor(m_Crash.scenePath);
        std::ifstream held(backupScene, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        const auto allWrite = std::filesystem::perms::owner_write | std::filesystem::perms::group_write
                              | std::filesystem::perms::others_write;
        std::filesystem::permissions(backupScene.parent_path(), allWrite, std::filesystem::perm_options::remove);
        EXPECT_TRUE(session.controller.SaveActiveScene(nullptr));
        std::filesystem::permissions(backupScene.parent_path(), std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::add);
    } // the crash: no clean close
    ASSERT_TRUE(std::filesystem::exists(backupScene)) << "control: the save removed the backup scene";
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Crash.scenePath);
    ASSERT_EQ(kept.size(), 1u);

    EXPECT_TRUE(Editor::ReturnKeptSceneBackup(kept.front()));
    EXPECT_EQ(BytesUnder(backupScene.parent_path()), m_KeptBytes);
}

// A Save As to another path with no edit deletes no backup of the scene it came from.
TEST_F(SceneBackupKeptStartTests, ASaveAsToAnotherPathKeepsTheKeptBackup)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));

    ASSERT_TRUE(session.controller.SaveActiveSceneAs(m_SceneFolder / "Other.scene", nullptr));

    ExpectKeptBackupUnchanged(session.controller);
}

// The scene that crashed is gone after this Save As, and its autosaved changes are not of the new scene.
TEST_F(SceneBackupKeptStartTests, ANewSceneSavedAtThePathOfTheStartupSceneGetsNoKeptBackup)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    session.controller.RequestNewScene();
    session.controller.Update(nullptr);

    ASSERT_TRUE(session.controller.SaveActiveSceneAs(m_Crash.scenePath, nullptr));

    EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_Crash.scenePath).empty()) << "an open offers them for the new scene";
    EXPECT_FALSE(session.controller.GetKeptStartupBackup().has_value());
    EXPECT_FALSE(Editor::TestStubs::SceneViewStandingNotice().First.OnInvoke) << "the notice still offers them";
    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    ASSERT_EQ(orphans.size(), 1u) << "the changes of the scene that is gone are lost";
    EXPECT_EQ(BytesUnder(orphans.front().Scan.Folder), m_KeptBytes);
    const std::string prompt = Editor::OrphanSceneBackupPromptText(orphans.front());
    EXPECT_NE(prompt.find("Start.scene\" is now a new scene, and the scene that had this path before has autosaved "
                          "changes (" +
                          FileSystem::LocalFileTimeText(orphans.front().Scan.BackupTime.value()) + ")"),
              std::string::npos)
        << prompt;
}

// The same for a Save As that writes the scene and cannot write the sculpt of its subscene, and so did not finish.
TEST_F(SceneBackupKeptStartTests, ASaveAsThereThatDoesNotFinishEndsTheNoticeToo)
{
    const std::filesystem::path yard = m_SceneFolder / "Yard.scene";
    const std::filesystem::path outer = m_SceneFolder / "Outer.scene";
    const TerrainECS::PlanetSculptDab dab({0.2f, 1.0f, 0.1f}, 0.05f, 2.0f);
    constexpr uint32 kFaceSamples = 1025;
    {
        World world;
        Editor::SceneDocumentManager document;
        document.SetWorld(&world);
        const ECS::EntityHandle planet = world.CreateEntity();
        Components::Terrain terrain{};
        terrain.Domain = Components::TerrainDomain::Spherical;
        terrain.TerrainDataGeneration = 1; // the saver finds a provisioned terrain only
        world.AddComponentImmediate(planet, Components::Transform{});
        world.AddComponentImmediate(planet, terrain);
        TerrainService::Get().ApplyPlanetSculptDab(planet, kFaceSamples, dab);
        ASSERT_TRUE(document.SaveAs(yard)) << document.GetLastSaveFailure().value_or("");
    }
    WriteBytes(outer, "[scene name=\"Outer\" version=1]\n[resource id=\"yard\" path=\"" + PathToUtf8(yard)
                          + "\"]\n[subscene id=\"yard0\" source=\"yard\"]\nenabled = true\n");
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    session.controller.RequestOpenScene(outer, /*additive*/ false);
    session.controller.Update(nullptr);
    ECS::EntityHandle planet;
    GUID layer;
    session.world.Query<ECS::Read<Components::Terrain>>().Each(
        [&](ECS::EntityHandle entity, const Components::Terrain& terrain)
        {
            planet = entity;
            layer = terrain.HeightLayerGuid.ToGuid();
        });
    AssetMetadata file{};
    ASSERT_TRUE(EngineCore::GetInstance().TryGetAssetManager()->GetRegistry().TryGetAssetMetadata(layer, file));
    TerrainService::Get().EnsurePlanetHeightLayerLoaded(planet, "Planet", kFaceSamples, 1.0f, layer);
    TerrainService::Get().ApplyPlanetSculptDab(planet, kFaceSamples, dab);

    {
        const ScopedReadOnlyFile readOnly(file.Path);
        EXPECT_FALSE(session.controller.SaveActiveSceneAs(m_Crash.scenePath, nullptr));
    }
    TerrainService::Get().DropPlanetSculpt(planet); // no unsaved sculpt for a later test

    EXPECT_TRUE(Editor::ScanKeptSceneBackups(m_Crash.scenePath).empty()) << "control: the scene file is the new scene";
    EXPECT_FALSE(session.controller.GetKeptStartupBackup().has_value());
    EXPECT_FALSE(Editor::TestStubs::SceneViewStandingNotice().First.OnInvoke) << "the notice still offers them";
}

// Another scene file goes over the open startup scene, for example in a file manager. The notice is older than that.
TEST_F(SceneBackupKeptStartTests, TheNoticesRestoreOpensNoSceneThatTookThePlaceOfTheStartupScene)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    Editor::MoveKeptSceneBackupsAside(m_Crash.scenePath);
    const std::function<void()> restore = Editor::TestStubs::SceneViewStandingNotice().First.OnInvoke;
    ASSERT_TRUE(restore);

    restore();
    session.controller.Update(nullptr);

    EXPECT_FALSE(session.controller.GetKeptStartupBackup().has_value());
    EXPECT_FALSE(Editor::TestStubs::SceneViewStandingNotice().First.OnInvoke) << "the notice still offers them";
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("Nothing was restored: \"Start.scene\" has no autosaved "
                                                           "changes now."),
              std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
    EXPECT_EQ(Editor::ScanForOrphanSceneBackups().size(), 1u);
}

// The notice's Restore waits for the answer about the unsaved changes. Meanwhile the kept backup moves aside, as a Save
// As over the startup scene does.
TEST_F(SceneBackupKeptStartTests, ARestoreWhoseBackupMovedAsideWhileItWaitedSaysSo)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    session.controller.MarkSceneDirty();
    const std::function<void()> restore = Editor::TestStubs::SceneViewStandingNotice().First.OnInvoke;
    ASSERT_TRUE(restore);
    restore();
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "saveChanges");
    Editor::MoveKeptSceneBackupsAside(m_Crash.scenePath);
    Editor::TestStubs::LastSceneViewNotice().clear();

    ASSERT_TRUE(session.controller.RespondToActiveModal("dontSave", nullptr));
    session.controller.Update(nullptr);

    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("Nothing was restored"), std::string::npos);
    EXPECT_FALSE(session.controller.IsSceneDirty());
}

// The notice's Restore on a scene with unsaved changes asks about them first. Save in that prompt saves this
// session's changes, and the open that follows still restores the kept backup.
TEST_F(SceneBackupKeptStartTests, ARestoreThatSavesTheUnsavedChangesFirstRestoresTheKeptBackup)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    const Editor::TestStubs::RecordedNoticeAction notice = Editor::TestStubs::SceneViewStandingNotice().First;
    ASSERT_EQ(notice.Label, "Restore");
    ASSERT_TRUE(notice.OnInvoke);

    session.controller.MarkSceneDirty();
    notice.OnInvoke();
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(session.controller.RespondToActiveModal("save", nullptr));
    for (int frame = 0; frame < 3 && session.controller.GetActiveModalKind().empty(); ++frame)
        session.controller.Update(nullptr); // the open, then the queued open of the autosaved scene
    // The zone file is outside the asset root, so the dialog that names it asks before the restore.
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    session.controller.Update(nullptr); // the queued open of the autosaved scene

    EXPECT_EQ(session.controller.GetActiveModalKind(), "");
    EXPECT_TRUE(session.controller.IsSceneDirty()) << "the open did not restore the autosaved changes";
    EXPECT_FALSE(session.controller.GetKeptStartupBackup().has_value()) << "the restored backup is still reported";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Crash.scenePath).RecoveryPending())
        << "the restored backup is gone before a save of the restored scene";
}

// A quit before an answer keeps the kept backup, also after this session's autosave and a Don't Save, and the next
// start reports it again.
TEST_F(SceneBackupKeptStartTests, AQuitBeforeAnAnswerKeepsTheBackupForTheNextStart)
{
    {
        EditorSession first;
        ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(first));
        first.controller.MarkSceneDirty();
        first.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false);
        first.controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
    }

    EditorSession second;
    Editor::TestStubs::SceneViewStandingNotice() = {};
    second.Start(Project());

    ExpectKeptBackupUnchanged(second.controller);
    EXPECT_EQ(Editor::TestStubs::SceneViewStandingNotice().First.Label, "Restore") << "the second start showed no notice";
}

// The notice names the kept backup's time in local time, as the editor shows a file's time, with Restore and Discard.
// The status bar shows it too, for a user who has no Scene View on screen.
TEST_F(SceneBackupKeptStartTests, TheNoticeAndTheStatusBarShowTheKeptBackupInLocalTime)
{
    Editor::TestStubs::SceneViewStandingNotice() = {};
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    const auto kept = session.controller.GetKeptStartupBackup();
    ASSERT_TRUE(kept->BackupTime.has_value());
    const std::string localTime = FileSystem::LocalFileTimeText(*kept->BackupTime);
    ASSERT_FALSE(localTime.empty());

    const Editor::TestStubs::RecordedStandingNotice& notice = Editor::TestStubs::SceneViewStandingNotice();
    EXPECT_NE(notice.Text.find("\"Start.scene\" has autosaved changes from " + localTime), std::string::npos)
        << notice.Text;
    EXPECT_EQ(notice.First.Label, "Restore");
    EXPECT_EQ(notice.Second.Label, "Discard");
    const Editor::StatusBarItemDisplay status = session.controller.DescribeKeptStartupBackupStatus();
    EXPECT_EQ(status.Text, "Start.scene: autosaved changes to restore or discard");
    EXPECT_NE(status.Tooltip.find(localTime), std::string::npos) << status.Tooltip;
}

// Autosave could not write the last changes before the crash. The notice about the kept backup says that it is older,
// and so does the prompt for a backup whose scene is gone.
TEST_F(SceneBackupKeptStartTests, TheNoticeAndTheOrphanPromptSayThatTheBackupIsOlder)
{
    ASSERT_NO_FATAL_FAILURE(MarkCrashBackupOlder());
    Editor::TestStubs::SceneViewStandingNotice() = {};
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));

    constexpr std::string_view older = "older than your last changes";
    EXPECT_TRUE(session.controller.GetKeptStartupBackup()->OlderThanLastChanges);
    const std::string& notice = Editor::TestStubs::SceneViewStandingNotice().Text;
    EXPECT_NE(notice.find(older), std::string::npos) << notice;
    EXPECT_NE(notice.find("last sculpt strokes of a planet can be missing"), std::string::npos) << notice;
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Crash.scenePath);
    ASSERT_EQ(kept.size(), 1u);
    for (const bool pathTaken : {false, true})
    {
        const std::string orphan = Editor::OrphanSceneBackupPromptText(
            {.RecordedScenePath = "Start.scene", .Scan = kept[0], .PathTaken = pathTaken});
        EXPECT_NE(orphan.find(older), std::string::npos) << orphan;
    }
}

// A tool that answers a backup reads the log, not the dialog. The line about the kept backup and the line about the
// dialog that waits say that the backup is older.
TEST_F(SceneBackupKeptStartTests, TheLogLinesForAToolSayThatTheBackupIsOlder)
{
    ASSERT_NO_FATAL_FAILURE(MarkCrashBackupOlder());
    std::vector<std::string> lines;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        EditorSession session;
        ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
        RequestOpenUpToTheScan(session.controller, m_Crash.scenePath);
        ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    }
    for (const char* line : {"opened its saved version", "waits for an answer"})
    {
        const std::string text = TestLog::FirstLineContaining(lines, line);
        EXPECT_NE(text.find("older than your last changes"), std::string::npos) << line << ": " << text;
    }
}

// The bar's item shows the kept backup until Discard ends it. The bar keeps an item's display from poll to poll, so the
// item empties it itself, and a poll with the same backup kept asks the heap for nothing.
TEST_F(SceneBackupKeptStartTests, TheStatusBarItemShowsTheKeptBackupUntilItIsDiscarded)
{
    Editor::TestStubs::SceneViewStandingNotice() = {};
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    Editor::StatusBarItemRegistry registry;
    Editor::RegisterKeptStartupBackupStatusItem(registry, [&session]() { return &session.controller; });
    auto bar = std::make_unique<UIElement>();
    auto container = std::make_unique<UIElement>();
    container->SetId("StatusBarItems");
    bar->AddChild(std::move(container));
    const auto label = [&bar]() {
        return dynamic_cast<Label*>(bar->FindById(HashStringId("StatusBarItem.KeptSceneBackup")));
    };

    registry.Update(std::chrono::milliseconds(0), bar.get());
    ASSERT_NE(label(), nullptr) << "the bar has no label for the item";
    EXPECT_FALSE(label()->HasClass("hidden")) << "the bar hides the kept backup";
    EXPECT_EQ(label()->GetText(), "Start.scene: autosaved changes to restore or discard");
    EXPECT_EQ(label()->GetTooltip(), session.controller.DescribeKeptStartupBackupStatus().Tooltip);

    std::uint64_t requests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        registry.Update(Editor::StatusBarItemRegistry::kPollInterval, bar.get());
        requests = scope.Count();
    }
    EXPECT_EQ(label()->GetText(), "Start.scene: autosaved changes to restore or discard");

    const std::function<void()> discard = Editor::TestStubs::SceneViewStandingNotice().Second.OnInvoke;
    ASSERT_TRUE(discard) << "the notice has no Discard";
    discard();
    registry.Update(Editor::StatusBarItemRegistry::kPollInterval, bar.get());
    EXPECT_TRUE(label()->HasClass("hidden")) << "the bar still shows the discarded backup";
    EXPECT_EQ(label()->GetText(), "");
    EXPECT_EQ(label()->GetTooltip(), "");

    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u) << "a poll with the same backup kept";
}

// The notice's Discard deletes the kept backup and only it: this session's own backup stays, and nothing waits after.
TEST_F(SceneBackupKeptStartTests, TheNoticesDiscardDeletesOnlyTheKeptBackup)
{
    Editor::TestStubs::SceneViewStandingNotice() = {};
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false);
    const std::function<void()> discard = Editor::TestStubs::SceneViewStandingNotice().Second.OnInvoke;
    ASSERT_TRUE(discard) << "the notice has no Discard";

    discard();

    EXPECT_TRUE(BytesUnder(m_KeptFolder).empty()) << "Discard left the kept backup";
    EXPECT_FALSE(session.controller.GetKeptStartupBackup().has_value());
    EXPECT_TRUE(Editor::TestStubs::SceneViewStandingNotice().Text.empty()) << "the notice stays after Discard";
    EXPECT_TRUE(session.controller.DescribeKeptStartupBackupStatus().Text.empty()) << "the status bar still shows it";
    EXPECT_TRUE(session.controller.IsSceneDirty()) << "Discard changed this session's scene";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Crash.scenePath).RecoveryPending()) << "Discard deleted this session's backup";
}

// A quit while the notice's Restore waits in the dialog keeps the kept backup: only an answer ends it.
TEST_F(SceneBackupKeptStartTests, AQuitWhileTheNoticesRestoreWaitsInTheDialogKeepsTheBackup)
{
    Editor::TestStubs::SceneViewStandingNotice() = {};
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    const std::function<void()> restore = Editor::TestStubs::SceneViewStandingNotice().First.OnInvoke;
    ASSERT_TRUE(restore);
    restore();
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");

    session.controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);

    ExpectKeptBackupUnchanged(session.controller);
}

// A quit while a person's open of the scene waits in the dialog keeps the kept backup.
TEST_F(SceneBackupKeptStartTests, AQuitWhileAPersonsOpenWaitsInTheDialogKeepsTheBackup)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    ASSERT_TRUE(session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false));
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");

    session.controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);

    ExpectKeptBackupUnchanged(session.controller);
}

// A tool's open of another scene while the dialog waits ends the dialog's question. No later answer of that dialog
// reaches the other scene or its backup, and the kept backup stays for the notice.
TEST_F(SceneBackupKeptStartTests, AnotherOpenWhileTheDialogWaitsEndsItsQuestionAndKeepsTheBackup)
{
    const std::filesystem::path other = m_SceneFolder / "Other.scene";
    WriteBytes(other, "[scene name=\"Other\" version=1]\n");
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    ASSERT_TRUE(session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false));
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");

    ASSERT_TRUE(session.controller.RequestOpenScene(other, /*additive*/ false));
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveScenePath(), std::optional<std::filesystem::path>(other));
    EXPECT_EQ(session.controller.GetActiveModalKind(), "") << "the dialog still asks after another open ran";
    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
    const auto otherBackup = BytesUnder(Editor::SceneBackupFolderFor(other));
    ASSERT_FALSE(otherBackup.empty()) << "control: the autosave wrote no backup of the other scene";
    AnswerTheDialogBothWays(session);

    EXPECT_EQ(session.controller.GetActiveScenePath(), std::optional<std::filesystem::path>(other));
    EXPECT_TRUE(session.controller.IsSceneDirty()) << "the dialog's answer replaced the other scene";
    EXPECT_EQ(BytesUnder(Editor::SceneBackupFolderFor(other)), otherBackup) << "the dialog's answer changed its backup";
    ExpectKeptBackupUnchanged(session.controller);
}

// A key on a focused button of the dialog that another open closed answers nothing: the kept backup, the other scene
// and its backup stay, and nothing asks.
TEST_F(SceneBackupKeptStartTests, AKeyOnAButtonOfTheDialogThatAnotherOpenClosedAnswersNothing)
{
    const std::filesystem::path other = m_SceneFolder / "Other.scene";
    WriteBytes(other, "[scene name=\"Other\" version=1]\n");
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    ASSERT_TRUE(session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false));
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    session.ui.SetFocusById("restore-backup-discard");
    ASSERT_TRUE(session.controller.RequestOpenScene(other, /*additive*/ false));
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveScenePath(), std::optional<std::filesystem::path>(other));
    ASSERT_EQ(session.controller.GetActiveModalKind(), "");
    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
    const auto otherBackup = BytesUnder(Editor::SceneBackupFolderFor(other));
    ASSERT_FALSE(otherBackup.empty()) << "control: the autosave wrote no backup of the other scene";

    session.ui.OnKey(Input::kKeyCode_Space, Input::kKeyActionPress, 0);
    for (int frame = 0; frame < 2; ++frame)
        session.controller.Update(nullptr);

    ExpectKeptBackupUnchanged(session.controller);
    EXPECT_EQ(session.controller.GetActiveScenePath(), std::optional<std::filesystem::path>(other))
        << "the key replaced the other scene";
    EXPECT_TRUE(session.controller.IsSceneDirty()) << "the other scene's unsaved changes are gone";
    EXPECT_EQ(BytesUnder(Editor::SceneBackupFolderFor(other)), otherBackup) << "the key changed its backup";
    EXPECT_EQ(session.controller.GetActiveModalKind(), "");
}

// A key on the focused Restore button after the dialog's own Restore answers nothing: no second Restore, no notice,
// and no save prompt for the restored scene.
TEST_F(SceneBackupKeptStartTests, AKeyOnAButtonOfTheAnsweredDialogAnswersNothing)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    ASSERT_TRUE(session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false));
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    session.ui.SetFocusById("restore-backup-restore");
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    session.controller.Update(nullptr); // the queued open of the autosaved scene
    ASSERT_TRUE(session.controller.IsSceneDirty()) << "control: the Restore opened no autosaved changes";
    const auto restored = BytesUnder(Editor::SceneBackupFolderFor(m_Crash.scenePath));
    Editor::TestStubs::LastSceneViewNotice().clear();

    session.ui.OnKey(Input::kKeyCode_Space, Input::kKeyActionPress, 0);
    for (int frame = 0; frame < 2; ++frame)
        session.controller.Update(nullptr);

    EXPECT_EQ(session.controller.GetActiveModalKind(), "") << "the key asked again";
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "") << "the key ran the Restore again";
    EXPECT_TRUE(session.controller.IsSceneDirty());
    EXPECT_EQ(BytesUnder(Editor::SceneBackupFolderFor(m_Crash.scenePath)), restored);
}

// A tool's Restore while the dialog waits answers the dialog's question, so the dialog closes. Its Restore and its
// Discard then reach nothing: the restored backup stays in the scene's own folder, and the restored scene stays open.
TEST_F(SceneBackupKeptStartTests, AToolsRestoreWhileTheDialogWaitsEndsItsQuestion)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    ASSERT_NO_FATAL_FAILURE(RestoreByAToolWhileTheDialogWaits(session));
    const auto restored = BytesUnder(Editor::SceneBackupFolderFor(m_Crash.scenePath));
    EXPECT_EQ(session.controller.GetActiveModalKind(), "") << "the dialog still asks after the tool's Restore";

    AnswerTheDialogBothWays(session);

    EXPECT_TRUE(session.controller.IsSceneDirty()) << "the dialog's answer replaced the restored scene";
    EXPECT_EQ(BytesUnder(Editor::SceneBackupFolderFor(m_Crash.scenePath)), restored)
        << "the dialog's answer changed the restored backup";
    EXPECT_FALSE(session.controller.GetKeptStartupBackup().has_value()) << "the restored backup is still reported";
}

// With three kept backups, a tool's Restore while the dialog waits takes the newest. The dialog's answers after it
// reach nothing: the restored backup stays, and the two older ones stay unchanged and offered by the notice.
TEST_F(SceneBackupKeptStartTests, AToolsRestoreWhileTheDialogWaitsKeepsTheOlderKeptBackups)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartWithKeptBackups(session, 3));
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Crash.scenePath);
    ASSERT_EQ(kept.size(), 3u);
    std::vector<std::pair<std::filesystem::path, decltype(m_KeptBytes)>> older;
    for (std::size_t i = 1; i < kept.size(); ++i)
        older.emplace_back(kept[i].Folder, BytesUnder(kept[i].Folder));
    ASSERT_NO_FATAL_FAILURE(RestoreByAToolWhileTheDialogWaits(session));
    const auto restored = BytesUnder(Editor::SceneBackupFolderFor(m_Crash.scenePath));

    AnswerTheDialogBothWays(session);

    EXPECT_TRUE(session.controller.IsSceneDirty()) << "the dialog's answer replaced the restored scene";
    EXPECT_EQ(BytesUnder(Editor::SceneBackupFolderFor(m_Crash.scenePath)), restored)
        << "the dialog's answer changed the restored backup";
    for (const auto& [folder, bytes] : older)
        EXPECT_EQ(BytesUnder(folder), bytes) << PathToUtf8(folder);
    EXPECT_EQ(Editor::ScanKeptSceneBackups(m_Crash.scenePath).size(), 2u);
    const auto offered = session.controller.GetKeptStartupBackup();
    ASSERT_TRUE(offered.has_value()) << "the notice offers no older kept backup";
    EXPECT_EQ(offered->BackupFolder, older.front().first);
}

// The dialog's Restore of a kept backup that is no longer on disk deletes nothing and says that nothing was restored.
// The scene's own backup stays, and the open asks about the unsaved changes before it replaces the scene.
TEST_F(SceneBackupKeptStartTests, ARestoreOfAKeptBackupThatIsGoneDeletesNothing)
{
    Editor::TestStubs::SceneViewStandingNotice() = {};
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    const std::function<void()> discard = Editor::TestStubs::SceneViewStandingNotice().Second.OnInvoke;
    ASSERT_TRUE(discard);
    ASSERT_TRUE(session.controller.RequestOpenScene(m_Crash.scenePath, /*additive*/ false));
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
    const std::filesystem::path ownFolder = Editor::SceneBackupFolderFor(m_Crash.scenePath);
    const auto ownBackup = BytesUnder(ownFolder);
    ASSERT_FALSE(ownBackup.empty()) << "control: the autosave wrote no backup";
    discard(); // the notice's Discard deletes the kept backup that the dialog asks about
    ASSERT_TRUE(BytesUnder(m_KeptFolder).empty());
    Editor::TestStubs::LastSceneViewNotice().clear();

    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    session.controller.Update(nullptr);

    EXPECT_EQ(BytesUnder(ownFolder), ownBackup) << "the Restore deleted the scene's own backup";
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "Nothing was restored: \"Start.scene\" has no autosaved changes now. If the scene has another name now, "
              "open it to get them. If another scene took its place, the next open of a scene offers them.");
    EXPECT_EQ(session.controller.GetActiveModalKind(), "saveChanges")
        << "the open replaces the unsaved scene without the save prompt";
    EXPECT_TRUE(session.controller.IsSceneDirty());
}

// An autosave while the notice's Restore waits in the dialog writes this session's backup into the scene's own
// folder. Restore deletes that stale backup, then moves the kept backup back and restores it.
TEST_F(SceneBackupKeptStartTests, ARestoreAfterAnAutosaveWhileTheDialogWaitsRestoresTheKeptBackup)
{
    Editor::TestStubs::SceneViewStandingNotice() = {};
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    const std::function<void()> restore = Editor::TestStubs::SceneViewStandingNotice().First.OnInvoke;
    ASSERT_TRUE(restore);
    session.controller.MarkSceneDirty();
    restore();
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(session.controller.RespondToActiveModal("dontSave", nullptr));
    session.controller.Update(nullptr);
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    session.controller.MarkSceneDirty();
    session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
    ASSERT_FALSE(BytesUnder(Editor::SceneBackupFolderFor(m_Crash.scenePath)).empty())
        << "control: the autosave wrote no backup while the dialog waits";

    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    session.controller.Update(nullptr); // the queued open of the autosaved scene

    EXPECT_EQ(session.controller.GetActiveModalKind(), "");
    EXPECT_TRUE(session.controller.IsSceneDirty()) << "the open did not restore the autosaved changes";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Crash.scenePath).RecoveryPending()) << "the restored backup is gone";
    EXPECT_FALSE(session.controller.GetKeptStartupBackup().has_value()) << "the kept backup was not restored";
}

// After a rename and a start, the folder with the GUID of the open scene can hold the backup of another scene. The
// autosave of the open scene moves that backup while the dialog about it waits, and the answer goes to the moved one.
TEST_F(SceneBackupRecoveryTests, AnAnswerGoesToTheOfferedBackupThatAnAutosaveMovedWhileTheDialogWaited)
{
    for (const char* answer : {"restore", "discard"})
    {
        SCOPED_TRACE(answer);
        const std::filesystem::path folder = AssetRootScratch() / answer;
        const std::filesystem::path house = folder / "House.scene";
        const std::filesystem::path barn = folder / "Barn.scene";
        std::filesystem::create_directories(folder);
        {
            World world;
            Editor::SceneDocumentManager crashed;
            crashed.SetWorld(&world);
            ASSERT_TRUE(crashed.SaveAs(house));
            crashed.NewSceneUntitled(nullptr);
            ASSERT_TRUE(crashed.SaveAs(barn));
            crashed.MarkDirty();
            ASSERT_EQ(crashed.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        }
        std::filesystem::last_write_time(barn, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
        const std::filesystem::path offered = Editor::SceneBackupFolderFor(house);
        std::filesystem::rename(Editor::SceneBackupFolderFor(barn), offered);
        ASSERT_EQ(Editor::SceneBackupFolderFor(barn), offered);

        EditorSession session;
        session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
        ASSERT_TRUE(session.controller.RequestOpenScene(house, /*additive*/ false));
        session.controller.Update(nullptr);
        ASSERT_TRUE(session.controller.RequestOpenScene(barn, /*additive*/ false));
        session.controller.Update(nullptr);
        ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
        session.controller.MarkSceneDirty();
        session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
        ASSERT_NE(Editor::SceneBackupFolderFor(barn), offered) << "control: the autosave did not move the backup";

        ASSERT_TRUE(session.controller.RespondToActiveModal(answer, nullptr));
        session.controller.Update(nullptr); // the queued open of the scene

        const bool restores = std::string_view(answer) == "restore";
        EXPECT_EQ(session.controller.GetActiveModalKind(), "");
        EXPECT_EQ(session.controller.GetDocument()->GetScenePath(), std::optional<std::filesystem::path>(barn));
        EXPECT_EQ(session.controller.IsSceneDirty(), restores);
        EXPECT_EQ(Editor::ScanForSceneRecovery(barn).RecoveryPending(), restores);
    }
}

// The open scene loses its backup folder: another program holds the manifest while the scene is renamed, or another
// scene is moved over it. The folder then holds older work of the open document, and no scene of the project names it.
class SceneBackupLeftFolderTests : public SceneBackupRecoveryTests
{
protected:
    void SetUp() override
    {
        SceneBackupRecoveryTests::SetUp();
        m_SceneFolder = AssetRootScratch() / "LeftFolder";
        std::filesystem::create_directories(m_SceneFolder / "Held");
        std::filesystem::create_directories(m_SceneFolder / "Replaced");
    }

    // The scene is renamed, and its manifest keeps the old path. Gives the new path.
    static std::filesystem::path RenameWithAHeldManifest(const std::filesystem::path& scene)
    {
        const std::filesystem::path manifest = Editor::SceneBackupFolderFor(scene) / "Manifest.json";
        const std::vector<char> before = ReadAllBytes(manifest);
        const std::filesystem::path moved = scene.parent_path() / "Moved.scene";
        std::filesystem::rename(scene, moved);
        EXPECT_TRUE(EngineCore::GetInstance().GetAssetManager().RenameAssetPath(scene, moved));
        WriteBytes(manifest, std::string(before.begin(), before.end()));
        return moved;
    }

    static void MoveAnotherSceneOver(const std::filesystem::path& scene)
    {
        const std::filesystem::path other = scene.parent_path() / "Other.scene";
        WriteBytes(other, "[scene name=\"Other\" version=1]\n");
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(other).IsOk());
        std::filesystem::rename(other, scene);
        ASSERT_TRUE(assets.RenameAssetPath(other, scene));
    }

    // `scene` as the manifest of its backup records it.
    static std::string RecordedPath(const std::filesystem::path& scene)
    {
        return PathToUtf8(scene.lexically_relative(EngineCore::GetInstance().GetResolvedAssetRoot()));
    }

    // Takes the folder away from the document that has `scene` open. Gives the path of its scene after that.
    static std::filesystem::path LeaveTheBackupFolder(const std::filesystem::path& scene, bool isReplaced)
    {
        std::filesystem::path after = scene;
        if (isReplaced)
            MoveAnotherSceneOver(scene);
        else
            after = RenameWithAHeldManifest(scene);
        EXPECT_NE(FindOrphan(Editor::ScanForOrphanSceneBackups(), RecordedPath(scene)), nullptr)
            << "control: the backup did not leave its scene";
        return after;
    }

    void ExpectTheNextOpenAsksNothing(const std::filesystem::path& before, const std::filesystem::path& scene)
    {
        EXPECT_EQ(FindOrphan(Editor::ScanForOrphanSceneBackups(), RecordedPath(before)), nullptr)
            << "the older work is offered as that of a lost scene";
        EditorSession session;
        session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, scene));
        session.controller.Update(nullptr);
        EXPECT_EQ(session.controller.GetActiveModalKind(), "");
    }
};

TEST_F(SceneBackupLeftFolderTests, TheNextAutosaveStagesTheTerrainAgain)
{
    for (const bool isReplaced : {false, true})
    {
        SCOPED_TRACE(isReplaced ? "Replaced" : "Held");
        CrashState s;
        MakeCrashState(s, isReplaced ? "Replaced/Level" : "Held/Level");
        const std::filesystem::path scene = LeaveTheBackupFolder(s.scenePath, isReplaced);
        ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        const std::vector<std::filesystem::path> staged = Editor::ScanForSceneRecovery(scene).StagedPayloads;
        ASSERT_EQ(staged.size(), 1u) << "the backup misses the terrain";
        EXPECT_EQ(ReadAllBytes(staged.front()), s.stagedBytesAtCrash);
        ASSERT_TRUE(s.doc.Save(Editor::DegradedSavePolicy::SaveAnyway));
    }
}

TEST_F(SceneBackupLeftFolderTests, ASaveDeletesTheFolder)
{
    for (const bool isReplaced : {false, true})
    {
        SCOPED_TRACE(isReplaced ? "Replaced" : "Held");
        CrashState s;
        MakeCrashState(s, isReplaced ? "Replaced/Level" : "Held/Level");
        const std::filesystem::path scene = LeaveTheBackupFolder(s.scenePath, isReplaced);
        Stroke(s.payloadGuid, 3.0f);
        ASSERT_TRUE(s.doc.Save(Editor::DegradedSavePolicy::SaveAnyway));
        const std::vector<char> saved = ReadAllBytes(s.liveTzone);
        ASSERT_NE(saved, s.stagedBytesAtCrash) << "control: the save did not write the last stroke";

        ASSERT_NO_FATAL_FAILURE(ExpectTheNextOpenAsksNothing(s.scenePath, scene));
        EXPECT_EQ(ReadAllBytes(s.liveTzone), saved);
    }
}

TEST_F(SceneBackupLeftFolderTests, ASaveAsDeletesTheFolder)
{
    for (const bool isReplaced : {false, true})
    {
        SCOPED_TRACE(isReplaced ? "Replaced" : "Held");
        CrashState s;
        MakeCrashState(s, isReplaced ? "Replaced/Level" : "Held/Level");
        LeaveTheBackupFolder(s.scenePath, isReplaced);
        const std::filesystem::path copy = s.scenePath.parent_path() / "Copy.scene";
        ASSERT_TRUE(s.doc.SaveAs(copy, Editor::DegradedSavePolicy::SaveAnyway));
        ASSERT_NO_FATAL_FAILURE(ExpectTheNextOpenAsksNothing(s.scenePath, copy));
    }
}

TEST_F(SceneBackupLeftFolderTests, ACleanCloseDeletesTheFolder)
{
    for (const bool isReplaced : {false, true})
    {
        SCOPED_TRACE(isReplaced ? "Replaced" : "Held");
        const std::filesystem::path scene = m_SceneFolder / (isReplaced ? "Replaced/Level.scene" : "Held/Level.scene");
        const std::filesystem::path next = m_SceneFolder / "Next.scene";
        WriteBytes(next, "[scene name=\"Next\" version=1]\n");
        EditorSession session;
        session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
        ASSERT_TRUE(session.controller.GetDocument()->SaveAs(scene));
        session.controller.MarkSceneDirty();
        session.controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval
        const std::filesystem::path after = LeaveTheBackupFolder(scene, isReplaced);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, next)); // with the answer Don't Save
        ASSERT_NO_FATAL_FAILURE(ExpectTheNextOpenAsksNothing(scene, after));
    }
}

// Only the document that the manifest names decides. A folder of another document and one whose manifest does not read
// can hold the only copy of its work.
TEST_F(SceneBackupLeftFolderTests, ASaveKeepsTheFolderThatDoesNotNameItsDocument)
{
    for (const char* manifest : {"{\"document\": \"another\"}", "{}", "{"})
    {
        SCOPED_TRACE(manifest);
        CrashState s;
        MakeCrashState(s, "Replaced/Level" + std::to_string(std::string_view(manifest).size()));
        ASSERT_NO_FATAL_FAILURE(MoveAnotherSceneOver(s.scenePath));
        const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
        const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, RecordedPath(s.scenePath));
        ASSERT_NE(orphan, nullptr) << "control";
        const std::filesystem::path folder = orphan->Scan.Folder;
        WriteBytes(folder / "Manifest.json", manifest);
        const auto before = BytesUnder(folder);
        ASSERT_TRUE(s.doc.Save(Editor::DegradedSavePolicy::SaveAnyway));
        EXPECT_EQ(BytesUnder(folder), before);
    }
}

// A session autosaved "Level.scene" and crashed. Then a pull wrote a newer scene file.
class SceneBackupAfterAPullTests : public SceneBackupRecoveryTests
{
protected:
    void SetUp() override
    {
        SceneBackupRecoveryTests::SetUp();
        m_Scene = m_Dir / "Level.scene";
        m_Recovered = m_Dir / "Level (Recovered).scene";
        World world;
        Editor::SceneDocumentManager crashed;
        crashed.SetWorld(&world);
        ASSERT_TRUE(crashed.SaveAs(m_Scene));
        crashed.MarkDirty();
        ASSERT_EQ(crashed.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        m_Backup = Editor::SceneBackupPathFor(m_Scene);
        PullANewerScene(m_Scene);
    }

    // The next session opens the scene, and the dialog asks about the backup.
    void OpenUpToTheDialog(EditorSession& session)
    {
        session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Scene));
        ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup") << "the open does not offer the backup";
    }

    void ExpectThePulledSceneOnDisk() const
    {
        const std::vector<char> bytes = ReadAllBytes(m_Scene);
        EXPECT_EQ(std::string(bytes.begin(), bytes.end()), kPulledScene);
    }

    std::filesystem::path m_Scene;
    std::filesystem::path m_Recovered;
    std::filesystem::path m_Backup;
};

// Sends Enter to the dialog under `session`, which has the focus when it shows.
void PressEnterInTheDialog(EditorSession& session, RestoreSceneBackupModal& dialog)
{
    session.ui.FocusElement(dialog.GetChildren().front().get());
    session.ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0);
}

// Enter answers Restore only when the Restore writes over no saved file.
TEST_F(SceneBackupRecoveryTests, EnterAnswersNothingWhenARestoreWritesOverATerrainFile)
{
    CrashState s;
    MakeCrashState(s, "enter");
    EditorSession session;
    session.controller.AttachToRoot(session.root, session.world, session.notifications, nullptr);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, s.scenePath));
    ASSERT_EQ(session.controller.GetActiveModalKind(), "restoreBackup");
    PressEnterInTheDialog(session, *FindRecoveryDialog(session.root));
    EXPECT_EQ(session.controller.GetActiveModalKind(), "restoreBackup") << "Enter answered the dialog";
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.liveBytesAtSave);
}

// The dialog gives the time of the backup and of the file. A Restore changes neither of the scenes.
TEST_F(SceneBackupAfterAPullTests, TheOpenAsksAboutTheOlderBackupAndEnterRestoresIt)
{
    const std::string prompt = Editor::SceneRecoveryPromptText(Editor::ScanForSceneRecovery(m_Scene), {});
    EXPECT_NE(prompt.find("The scene file is newer ("
                          + FileSystem::LocalFileTimeText(std::filesystem::last_write_time(m_Scene)) + ")"),
              std::string::npos)
        << prompt;
    EXPECT_NE(prompt.find(FileSystem::LocalFileTimeText(std::filesystem::last_write_time(m_Backup))),
              std::string::npos)
        << prompt;

    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(OpenUpToTheDialog(session));
    PressEnterInTheDialog(session, *FindRecoveryDialog(session.root));
    session.controller.Update(nullptr); // the queued open of the new scene
    EXPECT_EQ(session.controller.GetActiveScenePath(), std::optional(m_Recovered)) << "Enter did not restore";
    ExpectThePulledSceneOnDisk();
}

TEST_F(SceneBackupAfterAPullTests, ADiscardOpensThePulledSceneAndTheNextOpenDoesNotAskAgain)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(OpenUpToTheDialog(session));
    ASSERT_TRUE(session.controller.RespondToActiveModal("discard", nullptr));
    session.controller.Update(nullptr); // the queued open of the scene

    EXPECT_FALSE(session.controller.IsSceneDirty());
    EXPECT_FALSE(std::filesystem::exists(m_Backup));
    ExpectThePulledSceneOnDisk();
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Scene));
    EXPECT_EQ(session.controller.GetActiveModalKind(), "") << "the dialog asks again";
}

// A program holds the backup, or its folder takes no change.
TEST_F(SceneBackupAfterAPullTests, ADiscardThatCannotDeleteTheBackupOpensThePulledSceneAndNamesTheFile)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(OpenUpToTheDialog(session));
    std::vector<std::string> warnings;
    {
        std::ifstream held(m_Backup, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        const auto allWrite = std::filesystem::perms::owner_write | std::filesystem::perms::group_write
                              | std::filesystem::perms::others_write;
        std::filesystem::permissions(m_Backup.parent_path(), allWrite, std::filesystem::perm_options::remove);
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        EXPECT_TRUE(session.controller.RespondToActiveModal("discard", nullptr));
        session.controller.Update(nullptr); // the queued open of the scene
        std::filesystem::permissions(m_Backup.parent_path(), std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::add);
    }
    ASSERT_TRUE(std::filesystem::exists(m_Backup)) << "control: the discard deleted the backup";

    EXPECT_EQ(session.controller.GetActiveModalKind(), "") << "the dialog asks again";
    EXPECT_EQ(session.controller.GetActiveScenePath(), std::optional<std::filesystem::path>(m_Scene));
    EXPECT_FALSE(session.controller.IsSceneDirty());
    ExpectThePulledSceneOnDisk();
    const std::string warning = TestLog::FirstLineContaining(warnings, "was not deleted");
    EXPECT_NE(warning.find(PathToUtf8(m_Backup)), std::string::npos) << warning;

    Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(m_Scene));
    EXPECT_FALSE(std::filesystem::exists(m_Backup)) << "the next discard deletes the backup";
}

// The new scene is on the disk, so it opens without unsaved changes, and nothing asks again.
TEST_F(SceneBackupAfterAPullTests, ARestoreOpensTheAutosavedChangesAsASceneBesideThePulledOne)
{
    EditorSession session;
    ASSERT_NO_FATAL_FAILURE(OpenUpToTheDialog(session));
    const std::vector<char> autosaved = ReadAllBytes(m_Backup);
    Editor::TestStubs::LastSceneViewNotice().clear();
    ASSERT_TRUE(session.controller.RespondToActiveModal("restore", nullptr));
    session.controller.Update(nullptr); // the queued open of the new scene

    EXPECT_EQ(session.controller.GetActiveScenePath(), std::optional(m_Recovered));
    EXPECT_FALSE(session.controller.IsSceneDirty());
    EXPECT_EQ(ReadAllBytes(m_Recovered), autosaved);
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("are now the scene \"Level (Recovered).scene\", in the folder of \"Level.scene\""),
              std::string::npos)
        << notice;
    ASSERT_TRUE(session.controller.GetDocument()->Save());
    ExpectThePulledSceneOnDisk();
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(session.controller, m_Scene));
    EXPECT_EQ(session.controller.GetActiveModalKind(), "") << "the dialog asks again";
}

// A backup from before the manifest named the scene file: only the write times of the files tell which one is newer.
TEST_F(SceneBackupAfterAPullTests, ABackupThatDoesNotNameItsSceneFileUsesTheWriteTimes)
{
    const std::filesystem::path manifestFile = Editor::SceneBackupFolderFor(m_Scene) / "Manifest.json";
    nlohmann::json manifest = nlohmann::json::parse(std::ifstream(manifestFile, std::ios::binary));
    ASSERT_EQ(manifest.erase("sceneFile"), 1u) << "control: the manifest names the scene file";
    WriteBytes(manifestFile, manifest.dump());
    EXPECT_TRUE(Editor::RestoresAsNewScene(Editor::ScanForSceneRecovery(m_Scene)));

    std::filesystem::last_write_time(m_Scene, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    EXPECT_FALSE(Editor::RestoresAsNewScene(Editor::ScanForSceneRecovery(m_Scene)));
}

// The start asks nobody: it keeps the older backup, and each report of it says what a Restore does now.
TEST_F(SceneBackupKeptStartTests, AStartAfterAPullSaysThatARestoreMakesANewScene)
{
    PullANewerScene(m_Crash.scenePath);
    Editor::TestStubs::SceneViewStandingNotice() = {};
    std::vector<std::string> lines;
    EditorSession session;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_NO_FATAL_FAILURE(StartAndReadKeptBackup(session));
    }
    const std::string& notice = Editor::TestStubs::SceneViewStandingNotice().Text;
    EXPECT_NE(notice.find("The scene file is newer"), std::string::npos) << notice;
    EXPECT_NE(notice.find("Restore writes the autosaved changes as a new scene"), std::string::npos) << notice;
    EXPECT_EQ(notice.find("as unsaved changes of the scene"), std::string::npos) << notice;
    const std::string line = TestLog::FirstLineContaining(lines, "opened its saved version");
    EXPECT_NE(line.find("a Restore writes the backup as a new scene"), std::string::npos) << line;
    ASSERT_TRUE(session.controller.GetKeptStartupBackup().has_value());
    EXPECT_EQ(session.controller.GetKeptStartupBackup()->NewerSceneTime,
              std::filesystem::last_write_time(m_Crash.scenePath));
    EXPECT_TRUE(session.controller.GetKeptStartupBackup()->RestoresAsNewScene);
}

// Play Mode does not start while the open of the startup scene waits for the next frame. Started then, the open runs
// in Play, Stop puts back the world from before the open under the scene's name, and autosave writes that world as
// the scene's backup.
TEST_F(SceneBackupRecoveryTests, PlayBeforeTheStartupSceneLoadsWritesNoBackupOfAnotherWorld)
{
    const std::filesystem::path project = m_Dir / "PlayProject";
    const std::filesystem::path scenePath = project / "Assets" / "Scenes" / "Start.scene";
    std::filesystem::create_directories(scenePath.parent_path());
    std::size_t sceneEntityCount = 0;
    {
        World authored;
        for (int index = 0; index < 3; ++index)
            authored.AddComponentImmediate(authored.CreateEntity(), Components::Transform{});
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&authored);
        ASSERT_TRUE(doc.SaveAs(scenePath));
        sceneEntityCount = authored.GetEntityCount();
    }
    ASSERT_NO_FATAL_FAILURE(NameStartupScene(project, "Scenes/Start.scene"));
    World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::Transform{}); // the interim scene of a start
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::PlayModeManager playMode;
    playMode.SetWorld(&world);
    playMode.SetChangeNotifications(&notifications);
    playMode.SetSceneEditor(&controller);

    controller.OpenProjectStartupScene(project, /*outgoingChangesDiscarded*/ true);
    playMode.EnterPlayMode();
    const Editor::PlayModeState stateAtEntry = playMode.GetState();
    controller.Update(nullptr); // the open
    for (int exits = 0; exits < 2 && playMode.GetState() != Editor::PlayModeState::Edit; ++exits)
        playMode.ExitPlayMode();
    controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval

    EXPECT_EQ(stateAtEntry, Editor::PlayModeState::Edit) << "Play started before the startup scene replaced the world";
    EXPECT_EQ(playMode.DescribeEntryNotStarted(), "The scene is still loading. Enter Play Mode when the load ends.");
    EXPECT_EQ(world.GetEntityCount(), sceneEntityCount) << "the world is not the startup scene";
    EXPECT_FALSE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending())
        << "autosave wrote a world that is not the scene as the scene's backup";
}

// A scene open that is asked for during Play Mode does not run, and the refusal states the fix. Run in Play, Stop
// puts back the world from before Play under the opened scene's name, and autosave writes it as that scene's backup.
TEST_F(SceneBackupRecoveryTests, AnOpenAskedForDuringPlayIsRefusedWithTheFix)
{
    const std::filesystem::path first = m_Dir / "PlayFirst.scene";
    const std::filesystem::path second = m_Dir / "PlaySecond.scene";
    for (const auto& [scenePath, entityCount] : {std::pair{first, 3}, std::pair{second, 1}})
    {
        World authored;
        for (int index = 0; index < entityCount; ++index)
            authored.AddComponentImmediate(authored.CreateEntity(), Components::Transform{});
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&authored);
        ASSERT_TRUE(doc.SaveAs(scenePath));
    }
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::PlayModeManager playMode;
    playMode.SetWorld(&world);
    playMode.SetChangeNotifications(&notifications);
    playMode.SetSceneEditor(&controller);
    controller.SetPlayModeProbe([&playMode]() { return playMode.GetState() != Editor::PlayModeState::Edit; });
    controller.RequestOpenScene(first, /*additive*/ false);
    controller.Update(nullptr);
    controller.DrainSceneBuild();
    playMode.EnterPlayMode();
    ASSERT_NE(playMode.GetState(), Editor::PlayModeState::Edit);
    Editor::TestStubs::LastSceneViewNotice().clear();

    std::string refusal;
    const bool queued = controller.RequestOpenScene(
        second, /*additive*/ false, Editor::SceneEditorController::OpenRestorePolicy::Discard, &refusal);
    controller.Update(nullptr);
    controller.DrainSceneBuild();
    playMode.ExitPlayMode();
    controller.TickAutoSave(1.0e6f, /*inhibitWhileNotEditing*/ false); // one autosave interval

    const std::string fix = "\"PlaySecond.scene\" did not open: Play Mode is running. Stop Play Mode, then open the scene.";
    EXPECT_FALSE(queued) << "the open was queued during Play";
    EXPECT_EQ(refusal, fix);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), fix);
    EXPECT_EQ(controller.GetActiveScenePath(), std::optional<std::filesystem::path>(first));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(second).RecoveryPending())
        << "autosave wrote the world from before Play as the opened scene's backup";
}

// A "Restore unsaved changes?" dialog whose layout did not load cannot ask, so the open takes Restore, the dialog's
// default answer. The autosaved changes open as unsaved changes, and a quit without an edit keeps the backup.
TEST_F(SceneBackupRecoveryTests, AnOpenWhoseRestoreDialogCannotShowRestoresTheAutosavedChanges)
{
    CrashState s;
    MakeCrashState(s, "no_dialog");
    const std::filesystem::path backupScene = Editor::SceneBackupPathFor(s.scenePath);
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    ASSERT_NO_FATAL_FAILURE(DropRecoveryDialogLayout(root));

    std::vector<std::string> lines;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(controller, s.scenePath));
        controller.Update(nullptr); // the queued open of the autosaved scene
    }

    EXPECT_EQ(controller.GetActiveScenePath(), std::optional<std::filesystem::path>(s.scenePath))
        << "the open was dropped";
    EXPECT_TRUE(controller.IsSceneDirty()) << "the autosaved changes did not open as unsaved changes";
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash) << "the autosaved payload was not restored";
    EXPECT_EQ(controller.GetActiveModalKind(), "");
    EXPECT_TRUE(controller.GetOpenHeldForRecovery().empty());
    EXPECT_GE(TestLog::CountLinesContaining(lines, "RestoreSceneBackupModal.uxml"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "opens with its autosaved changes as unsaved changes. The restore "
                                                   "replaced the saved version of 1 zone file with the autosaved "
                                                   "version. Save the scene to keep the restored scene. Open it again "
                                                   "and choose Don't Save to drop only the changes to the scene file: "
                                                   "the zone files keep the autosaved version."),
              1u)
        << "the warning does not say that Don't Save keeps the restored zone file";

    controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
    EXPECT_TRUE(std::filesystem::exists(backupScene)) << "the quit deleted the only copy of the autosaved work";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(s.scenePath).RecoveryPending()) << "the next open offers the restore";
}

// Without the dialog, the Log says what the Restore did to a new zone: it made a file, and it replaced none. When the
// backup scene is gone, a Restore cannot bring the zone back, so the open stops, and the line says that only a discard
// opens the scene.
TEST_F(SceneBackupRecoveryTests, AnOpenWhoseRestoreDialogCannotShowSaysWhatHappensToANewZone)
{
    for (const bool backupSceneIsGone : {false, true})
    {
        SCOPED_TRACE(backupSceneIsGone);
        const std::filesystem::path scenePath =
            m_SceneFolder / (backupSceneIsGone ? "no_dialog_no_scene.scene" : "no_dialog_new_zone.scene");
        World edited;
        Editor::SceneDocumentManager document;
        document.SetWorld(&edited);
        ASSERT_TRUE(document.SaveAs(scenePath));
        MakeDirtyZone(edited, GUID::Generate(), 1.0f);
        document.MarkDirty();
        ASSERT_EQ(document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        if (backupSceneIsGone)
        {
            ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(scenePath)));
        }

        World world;
        Editor::EditorChangeNotifications notifications;
        UIElement root("TestRoot");
        Editor::SceneEditorController controller;
        controller.AttachToRoot(root, world, notifications, nullptr);
        ASSERT_NO_FATAL_FAILURE(DropRecoveryDialogLayout(root));
        std::vector<std::string> lines;
        {
            const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
            ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(controller, scenePath));
            controller.Update(nullptr);
            controller.Update(nullptr);
        }

        EXPECT_EQ(TestLog::CountLinesContaining(lines, "unsaved changes. The restore made 1 zone file for terrain that "
                                                       "had no file. Save the scene to keep the restored scene."),
                  backupSceneIsGone ? 0u : 1u);
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "Choose Discard Autosaved Changes to open the scene "
                                                       "without these strokes. Without the dialog, open_scene with "
                                                       "the restorePolicy 'discard' does that."),
                  backupSceneIsGone ? 1u : 0u);
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "Correct it, then open the scene again."), 0u);
        EXPECT_EQ(std::filesystem::exists(Editor::SceneZonesFolderFor(scenePath)), !backupSceneIsGone);
        EXPECT_EQ(controller.GetActiveScenePath() == std::optional<std::filesystem::path>(scenePath), !backupSceneIsGone);
    }
}

// When the dialog cannot show and the Restore that the open takes leaves a file staged, the open stops: a scene
// open would find the staged file again and restore again in a loop. The staged changes stay.
TEST_F(SceneBackupRecoveryTests, AnOpenWhoseRestoreDialogCannotShowStopsWhenTheRestoreLeavesAFileStaged)
{
    CrashState s;
    MakeCrashState(s, "no_dialog_refused");
    // Without a newer backup scene, the Restore queues a plain open, which scans again.
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(s.scenePath)));
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    ASSERT_NO_FATAL_FAILURE(DropRecoveryDialogLayout(root));

    std::vector<std::string> warnings;
    {
        const TestUtils::ScopedReadOnlyFile readOnly(s.liveTzone);
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(controller, s.scenePath));
        controller.Update(nullptr);
        controller.Update(nullptr);
    }

    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "Scene recovery: promote "), 1u)
        << "the open restored again in a loop";
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "' does not open, because the"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "The restore replaced the saved version of 0 zone files with "
                                                      "the autosaved version."),
              1u)
        << "the stop does not say how many files the restore wrote";
    EXPECT_NE(controller.GetActiveScenePath(), std::optional<std::filesystem::path>(s.scenePath));
    EXPECT_EQ(ReadAllBytes(s.stagedTzone), s.stagedBytesAtCrash) << "the staged changes were deleted";
}

// An orphan backup that the dialog could not show is not counted as offered, so the next open offers it.
TEST_F(SceneBackupRecoveryTests, AnOrphanBackupThatTheDialogCouldNotShowIsOfferedAtTheNextOpen)
{
    m_SceneFolder = AssetRootScratch() / "GoneUnshown";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState gone;
    MakeCrashState(gone, "Level");
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(gone.scenePath);
    ASSERT_TRUE(std::filesystem::remove(gone.scenePath));
    const std::string recorded = PathToUtf8(AssetRootScratch().filename()) + "/GoneUnshown/Level.scene";
    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, recorded);
    ASSERT_NE(orphan, nullptr);
    const std::string orphanText = Editor::OrphanSceneBackupPromptText(*orphan);

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    const std::filesystem::path scenePath = m_Dir / "OpensBesideAnOrphan.scene";
    ASSERT_TRUE(controller.SaveActiveSceneAs(scenePath, nullptr));
    RestoreSceneBackupModal* dialog = FindRecoveryDialog(root);
    ASSERT_NE(dialog, nullptr);
    UIElement* backdrop = RestoreSceneBackupModalTestAccess::DropLayout(*dialog);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(controller, scenePath));
    ASSERT_EQ(controller.GetActiveModalKind(), "") << "a dialog without its layout showed";

    RestoreSceneBackupModalTestAccess::PutLayoutBack(*dialog, backdrop);
    ASSERT_NO_FATAL_FAILURE(RequestOpenUpToTheScan(controller, scenePath));
    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup") << "the orphan backup was not offered again";
    const auto* message = dynamic_cast<const Label*>(root.FindById("restore-backup-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetText(), orphanText);
    ASSERT_TRUE(controller.RespondToActiveModal("discard", nullptr));
}

// A scene's GUID comes from its path. A new scene saved at a deleted scene's path does not write over that
// scene's backup: the backup is offered as an orphan, and a restore does not write over the new scene.
TEST_F(SceneBackupRecoveryTests, ANewSceneAtADeletedScenesPathLeavesThatBackupAnOrphan)
{
    m_SceneFolder = AssetRootScratch() / "SamePath";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState gone;
    MakeCrashState(gone, "Level");
    const std::vector<char> backupBytes = ReadAllBytes(Editor::SceneBackupPathFor(gone.scenePath));
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(gone.scenePath);
    ASSERT_TRUE(std::filesystem::remove(gone.scenePath));
    const std::string recorded = PathToUtf8(AssetRootScratch().filename()) + "/SamePath/Level.scene";

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.NewSceneUntitled(nullptr);
    ASSERT_TRUE(doc.SaveAs(gone.scenePath));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);

    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, recorded);
    ASSERT_NE(orphan, nullptr) << "the deleted scene's backup is offered";
    EXPECT_EQ(ReadAllBytes(orphan->Scan.BackupScenePath), backupBytes) << "its backup scene is untouched";
    EXPECT_EQ(orphan->Scan.StagedPayloads.size(), 1u);
    EXPECT_EQ(Editor::OrphanSceneBackupPromptText(*orphan),
              "\"" + recorded + "\" is now a new scene, and the scene that had this path before has autosaved "
              "changes" + PromptTimeOf(orphan->Scan)
                  + " from a session that did not close cleanly.\nRestore writes them as a new scene in the same "
              "folder, at a free name, and does not change the new scene. Discard deletes them.");
    EXPECT_NE(ReadAllBytes(Editor::SceneBackupPathFor(gone.scenePath)), backupBytes)
        << "the new scene has a backup of its own";

    const std::vector<char> newSceneBytes = ReadAllBytes(gone.scenePath);
    const Editor::OrphanSceneBackupRestore restored = Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(restored.NotRestored.empty());
    EXPECT_EQ(restored.ScenePath, m_SceneFolder / "Level (Recovered).scene");
    ExpectBackupWithTerrainOfItsOwn(restored.ScenePath, backupBytes, gone);
    EXPECT_EQ(ReadAllBytes(gone.scenePath), newSceneBytes) << "a restore does not write over the new scene";
}

// A manifest that does not parse, is not an object or records an owner that is not text belongs to another
// document. No writer writes over it, a new scene at a deleted scene's path moves its folder aside, and the scan
// offers the deleted scene's backup from the record in its backup scene.
TEST_F(SceneBackupRecoveryTests, ABackupFolderWhoseManifestDoesNotReadIsMovedAsideAndOffered)
{
    m_SceneFolder = AssetRootScratch() / "Damaged";
    std::filesystem::create_directories(m_SceneFolder);
    const std::string manifests[] = {"{\"document\": \"", "[\"document\"]", "{\"document\": 5}"};
    for (size_t shape = 0; shape < std::size(manifests); ++shape)
    {
        SCOPED_TRACE(manifests[shape]);
        CrashState gone;
        MakeCrashState(gone, "Level" + std::to_string(shape));
        const std::filesystem::path folder = Editor::SceneBackupFolderFor(gone.scenePath);
        const std::vector<char> backupBytes = ReadAllBytes(folder / "Scene.backup.scene");
        WriteBytes(folder / "Manifest.json", manifests[shape]);
        EXPECT_FALSE(RecordStagedPayload(gone.scenePath, GUID::Generate(), gone.liveTzone));
        EXPECT_FALSE(Editor::RecordSceneInBackupManifest(gone.scenePath, "writer", {}, false, {}));
        const std::vector<char> manifestBytes = ReadAllBytes(folder / "Manifest.json");
        EXPECT_EQ(std::string(manifestBytes.begin(), manifestBytes.end()), manifests[shape]);
        EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(gone.scenePath);
        ASSERT_TRUE(std::filesystem::remove(gone.scenePath));

        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        doc.NewSceneUntitled(nullptr);
        ASSERT_TRUE(doc.SaveAs(gone.scenePath));
        doc.MarkDirty();
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);

        const std::string recorded =
            PathToUtf8(AssetRootScratch().filename()) + "/Damaged/Level" + std::to_string(shape) + ".scene";
        const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
        const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, recorded);
        ASSERT_NE(orphan, nullptr) << "the deleted scene's backup is offered";
        EXPECT_TRUE(orphan->PathTaken);
        EXPECT_EQ(ReadAllBytes(orphan->Scan.BackupScenePath), backupBytes) << "its backup scene is untouched";
        std::filesystem::remove_all(orphan->Scan.Folder);
    }
}

// Each open, save and autosave reads whose backup a folder has. On Windows, a path from a text that is not UTF-8 throws.
TEST_F(SceneBackupRecoveryTests, ADamagedBackupThatNamesNoSceneIsOfTheSceneWithItsFolder)
{
    CrashState s;
    MakeCrashState(s, "damaged_name");
    const std::filesystem::path folder = s.stagedTzone.parent_path();
    WriteBytes(folder / "Manifest.json", "{");
    WriteBytes(folder / "Scene.backup.scene", "[scene name=\"Level\" backup_of=\"Level\xC3(.scene\" version=1]\n");

    EXPECT_EQ(Editor::ScanForSceneRecovery(s.scenePath).StagedPayloads.size(), 1u) << "the strokes are not offered";
    EXPECT_NO_THROW(Editor::ScanForOrphanSceneBackups());
    s.doc.MarkDirty();
    EXPECT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_TRUE(s.doc.Save()) << s.doc.GetLastSaveFailure().value_or("");
}

// While another program holds the manifest, an autosave writes nothing and keeps the scene's backup folder where it
// is, so the backup is not offered as another scene's. The next autosave after the hold writes the backup again.
TEST_F(SceneBackupRecoveryTests, AnAutosaveWhileTheManifestIsHeldKeepsTheBackupInPlace)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.NewSceneUntitled(nullptr);
    const std::filesystem::path scenePath = m_Dir / "Held.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(scenePath);
    const std::vector<char> manifestBytes = ReadAllBytes(folder / "Manifest.json");

    std::vector<std::string> warnings;
    {
        const ScopedUnreadableFile held(folder / "Manifest.json");
        if (!held.Holds())
            GTEST_SKIP() << "this user can read a file without read permissions";
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        doc.MarkDirty();
        EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Failed);
    }
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "did not open or read now"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "was not moved"), 0u);
    EXPECT_TRUE(std::filesystem::exists(folder / "Scene.backup.scene")) << "the backup stays in its folder";
    EXPECT_EQ(ReadAllBytes(folder / "Manifest.json"), manifestBytes);

    doc.MarkDirty();
    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    // The editor folder is shared by every test and every run, so only the orphans of this process count.
    const std::string scratchName = PathToUtf8(ProcessScratchRoot().filename());
    for (const Editor::OrphanSceneBackup& orphan : Editor::ScanForOrphanSceneBackups())
        EXPECT_EQ(orphan.RecordedScenePath.find(scratchName), std::string::npos) << orphan.RecordedScenePath;
}

// A restore of a folder whose manifest does not read gives the new scene each staged zone that its name places through
// the registry. It keeps the staged files that no live file is known for in a kept folder, which no question offers.
TEST_F(SceneBackupRecoveryTests, ARestoreOfAFolderWhoseManifestDoesNotReadRestoresTheZonesItsNamesPlace)
{
    m_SceneFolder = AssetRootScratch() / "Unread";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState gone;
    MakeCrashState(gone, "Level");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(gone.scenePath);
    WriteBytes(folder / "Manifest.json", "{\"document\": ");
    const std::string unplacedName = GUID::Generate().ToString() + ".tzone.backup";
    WriteBytes(folder / unplacedName, "a zone the project does not know");
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(gone.scenePath);
    ASSERT_TRUE(std::filesystem::remove(gone.scenePath));
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.NewSceneUntitled(nullptr);
    ASSERT_TRUE(doc.SaveAs(gone.scenePath));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);

    const std::string scratch = PathToUtf8(AssetRootScratch().filename());
    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, scratch + "/Unread/Level.scene");
    ASSERT_NE(orphan, nullptr);
    ASSERT_EQ(orphan->Scan.StagedPayloads.size(), 1u) << "the staged zone is placed by its name";
    EXPECT_EQ(Editor::OrphanSceneBackupPromptText(*orphan).find("Restore also replaces"), std::string::npos)
        << Editor::OrphanSceneBackupPromptText(*orphan);
    const std::vector<char> backupBytes = ReadAllBytes(orphan->Scan.BackupScenePath);

    const Editor::OrphanSceneBackupRestore restored =
        Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(restored.NotRestored.empty());
    ExpectBackupWithTerrainOfItsOwn(restored.ScenePath, backupBytes, gone);
    EXPECT_FALSE(std::filesystem::exists(orphan->Scan.Folder)) << "the folder goes";
    const std::vector<std::filesystem::path> kept = FilesNamed(orphan->Scan.Folder.parent_path(), unplacedName);
    ASSERT_EQ(kept.size(), 1u) << "the restore deleted a zone that it did not place";
    EXPECT_TRUE(Editor::ScanKeptSceneBackups(restored.ScenePath).empty())
        << "a question comes for a zone without a place";
    std::filesystem::remove_all(kept.front().parent_path());
}

// A reopen after a crash opens the scene file from disk: its autosave keeps the backup folder of that scene.
TEST_F(SceneBackupRecoveryTests, AReopenAfterACrashKeepsTheBackupAndOffersTheRestore)
{
    m_SceneFolder = AssetRootScratch() / "Reopen";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::string recorded = PathToUtf8(AssetRootScratch().filename()) + "/Reopen/Level.scene";

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(s.scenePath));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);

    EXPECT_EQ(FindOrphan(Editor::ScanForOrphanSceneBackups(), recorded), nullptr) << "nothing is moved aside";
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_TRUE(scan.RecoveryPending());
    EXPECT_EQ(scan.StagedPayloads, std::vector<std::filesystem::path>{s.stagedTzone}) << "the crash's payload stays";
}

// A restore of an orphan backup whose path a new scene took writes the backup as a new scene in the same folder,
// at a free name, and a notice names it. The new scene stays as it is.
TEST_F(SceneBackupRecoveryTests, ARestoreAtATakenPathWritesTheBackupAsANewSceneBesideIt)
{
    m_SceneFolder = AssetRootScratch() / "Taken";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState gone;
    MakeCrashState(gone, "Level");
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(gone.scenePath);
    ASSERT_TRUE(std::filesystem::remove(gone.scenePath));
    const std::string recorded = PathToUtf8(AssetRootScratch().filename()) + "/Taken/Level.scene";

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    ASSERT_TRUE(controller.GetDocument()->SaveAs(gone.scenePath));
    ASSERT_TRUE(controller.GetDocument()->SaveAs(m_Dir / "Other.scene"));
    const std::vector<char> newSceneBytes = ReadAllBytes(gone.scenePath);
    controller.RequestOpenScene(gone.scenePath, /*additive*/ false);
    controller.Update(nullptr);
    if (controller.GetActiveModalKind() == "saveChanges")
    {
        ASSERT_TRUE(controller.RespondToActiveModal("dontSave", nullptr));
        controller.Update(nullptr);
    }
    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");
    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, recorded);
    ASSERT_NE(orphan, nullptr);
    EXPECT_EQ(Editor::OrphanSceneBackupPromptText(*orphan),
              "\"" + recorded + "\" is now a new scene, and the scene that had this path before has autosaved "
              "changes" + PromptTimeOf(orphan->Scan)
                  + " from a session that did not close cleanly.\nRestore writes them as a new scene in the same "
              "folder, at a free name, and does not change the new scene. Discard deletes them.");
    const std::vector<char> backupBytes = ReadAllBytes(orphan->Scan.BackupScenePath);

    ASSERT_TRUE(controller.RespondToActiveModal("restore", nullptr));
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetText(), "The autosaved changes of the scene that had the path \"" + recorded
                                      + "\" are now the scene \"Level (Recovered).scene\" in the same folder. The "
                                        "scene at that path did not change.");
    ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
    ExpectBackupWithTerrainOfItsOwn(m_SceneFolder / "Level (Recovered).scene", backupBytes, gone);
    EXPECT_EQ(ReadAllBytes(gone.scenePath), newSceneBytes) << "a restore does not write over the new scene";
    EXPECT_EQ(FindOrphan(Editor::ScanForOrphanSceneBackups(), recorded), nullptr) << "it is offered once";
}

// A restore of an orphan backup at its free recorded path shows a notice that names the restored scene.
TEST_F(SceneBackupRecoveryTests, ARestoreAtTheFreeRecordedPathShowsANoticeThatNamesTheScene)
{
    m_SceneFolder = AssetRootScratch() / "FreePath";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState gone;
    MakeCrashState(gone, "Level");
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(gone.scenePath);
    ASSERT_TRUE(std::filesystem::remove(gone.scenePath));
    const std::string recorded = PathToUtf8(AssetRootScratch().filename()) + "/FreePath/Level.scene";

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    const std::filesystem::path other = m_Dir / "Other.scene";
    ASSERT_TRUE(controller.GetDocument()->SaveAs(other));
    controller.RequestOpenScene(other, /*additive*/ false);
    controller.Update(nullptr);
    if (controller.GetActiveModalKind() == "saveChanges")
    {
        ASSERT_TRUE(controller.RespondToActiveModal("dontSave", nullptr));
        controller.Update(nullptr);
    }
    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");
    ASSERT_NE(FindOrphan(Editor::ScanForOrphanSceneBackups(), recorded), nullptr);

    ASSERT_TRUE(controller.RespondToActiveModal("restore", nullptr));
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetText(), "The autosaved changes of the scene \"" + recorded
                                      + "\" are now the scene \"Level.scene\" at that path.");
    ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
    EXPECT_TRUE(std::filesystem::exists(gone.scenePath));
}

// A restore at a taken path takes the next free name when "<name> (Recovered).scene" is taken too.
TEST_F(SceneBackupRecoveryTests, ARestoreAtATakenPathTakesTheNextFreeName)
{
    m_SceneFolder = AssetRootScratch() / "Free";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
    std::filesystem::rename(folder, folder.parent_path() / (GUID::Generate().ToString() + ".orphan"));
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(s.scenePath);
    std::ofstream(s.scenePath, std::ios::binary | std::ios::trunc) << "new scene";
    std::ofstream(m_SceneFolder / "Level (Recovered).scene", std::ios::binary) << "another scene";
    const std::vector<char> takenBytes = ReadAllBytes(s.scenePath);
    const std::vector<char> recoveredBytes = ReadAllBytes(m_SceneFolder / "Level (Recovered).scene");
    const std::string recorded = PathToUtf8(AssetRootScratch().filename()) + "/Free/Level.scene";
    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, recorded);
    ASSERT_NE(orphan, nullptr);
    ASSERT_TRUE(orphan->PathTaken);
    const std::vector<char> backupBytes = ReadAllBytes(orphan->Scan.BackupScenePath);

    Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Restore);

    ExpectBackupWithTerrainOfItsOwn(m_SceneFolder / "Level (Recovered 2).scene", backupBytes, s);
    EXPECT_EQ(ReadAllBytes(m_SceneFolder / "Level (Recovered).scene"), recoveredBytes);
    EXPECT_EQ(ReadAllBytes(s.scenePath), takenBytes);
    EXPECT_EQ(FindOrphan(Editor::ScanForOrphanSceneBackups(), recorded), nullptr);
}

// The backup names a terrain zone and the sculpt of a planet whose files are gone, and the project does not list them. They
// can come back, for example with the next pull. A restore beside another scene names neither, because a save writes
// into the file that its scene names. A restore at the scene's own path names both: no other scene has them.
TEST_F(SceneBackupRecoveryTests, OnlyARestoreAtItsOwnPathNamesATerrainFileThatIsGone)
{
    for (const bool isPathTaken : {true, false})
    {
        SCOPED_TRACE(isPathTaken ? "beside another scene" : "at its own path");
        m_SceneFolder = AssetRootScratch() / (isPathTaken ? "GoneTerrainTaken" : "GoneTerrainFree");
        std::filesystem::create_directories(m_SceneFolder);
        CrashState s;
        ASSERT_NO_FATAL_FAILURE(MakeCrashState(s, "Level"));
        const GUID sculpt = GUID::Generate();
        std::ofstream(Editor::SceneBackupPathFor(s.scenePath), std::ios::binary | std::ios::app)
            << "\n[entity id=\"Planet\"]\nTerrain.heightLayer = \"" << sculpt.ToString() << "\"\n";
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        ASSERT_TRUE(std::filesystem::remove(s.stagedTzone));
        ASSERT_TRUE(std::filesystem::remove(s.liveTzone));
        ASSERT_TRUE(assets.GetRegistry().TryUnregisterAssetByPath(s.liveTzone));
        const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
        std::filesystem::rename(folder, folder.parent_path() / (GUID::Generate().ToString() + ".orphan"));
        assets.UnregisterAssetPath(s.scenePath);
        ASSERT_TRUE(std::filesystem::remove(s.scenePath));
        if (isPathTaken)
            std::ofstream(s.scenePath, std::ios::binary) << "new scene";
        const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
        const Editor::OrphanSceneBackup* orphan = FindOrphan(
            orphans, PathToUtf8(AssetRootScratch().filename() / m_SceneFolder.filename()) + "/Level.scene");
        ASSERT_NE(orphan, nullptr);

        const Editor::OrphanSceneBackupRestore restored =
            Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Restore);

        ASSERT_EQ(restored.ScenePath == s.scenePath, !isPathTaken) << PathToUtf8(restored.ScenePath);
        const std::vector<char> bytes = ReadAllBytes(restored.ScenePath);
        const std::string text(bytes.begin(), bytes.end());
        EXPECT_NE(text.find("TerrainSculptZone.payload = \""), std::string::npos) << "control: the zone names no file";
        EXPECT_EQ(text.find(s.payloadGuid.ToString()) == std::string::npos, isPathTaken);
        EXPECT_EQ(text.find(sculpt.ToString()) == std::string::npos, isPathTaken);
    }
}

// The restore of an orphan scene publishes a complete file at the recorded path. It replaces a link that is left
// there and writes no file through it.
TEST_F(SceneBackupRecoveryTests, AnOrphanRestorePublishesTheSceneAndWritesNothingThroughALinkAtItsPath)
{
    m_SceneFolder = AssetRootScratch() / "Linked";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(s.scenePath);
    ASSERT_TRUE(std::filesystem::remove(s.scenePath));
    const std::filesystem::path elsewhere = m_Dir / "Elsewhere.scene";
    std::error_code linkError;
    std::filesystem::create_symlink(elsewhere, s.scenePath, linkError);
    if (linkError)
        GTEST_SKIP() << "this user cannot create a link: " << linkError.message();
    const std::string recorded = PathToUtf8(AssetRootScratch().filename()) + "/Linked/Level.scene";
    const std::vector<Editor::OrphanSceneBackup> orphans = Editor::ScanForOrphanSceneBackups();
    const Editor::OrphanSceneBackup* orphan = FindOrphan(orphans, recorded);
    ASSERT_NE(orphan, nullptr);
    ASSERT_FALSE(orphan->PathTaken);
    const std::vector<char> backupBytes = ReadAllBytes(orphan->Scan.BackupScenePath);

    Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Restore);

    EXPECT_FALSE(std::filesystem::is_symlink(s.scenePath));
    EXPECT_EQ(ReadAllBytes(s.scenePath), backupBytes);
    EXPECT_FALSE(std::filesystem::exists(elsewhere)) << "the restore writes no file through the link";
    for (const auto& entry : std::filesystem::directory_iterator(m_SceneFolder))
        EXPECT_NE(entry.path().extension(), ".tmp") << PathToUtf8(entry.path());
}

// The manifest member of a payload entry `name` with the GUID text `guid` and the recorded path `path`.
static std::string PayloadEntry(const std::string& name, const std::string& guid, const std::string& path)
{
    return "\"" + name + "\": {\"guid\": \"" + guid + "\", \"path\": \"" + path + "\"}, ";
}

// Adds the members `entries` (PayloadEntry) to the payload entries of the manifest in `folder`.
static void AddPayloadEntries(const std::filesystem::path& folder, const std::string& entries)
{
    const std::vector<char> bytes = ReadAllBytes(folder / "Manifest.json");
    std::string manifest(bytes.begin(), bytes.end());
    manifest.insert(manifest.find("\"payloads\": {") + 13, entries);
    WriteBytes(folder / "Manifest.json", manifest);
}

// A manifest entry whose key names the folder's manifest, in any letter case, is not read, so a restore does
// not copy the manifest over the live payload.
TEST_F(SceneBackupRecoveryTests, AManifestEntryNamedAsTheManifestIsNotRead)
{
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
    AddPayloadEntries(folder, PayloadEntry("Manifest.json", s.payloadGuid.ToString(), "")
                                  + PayloadEntry("MANIFEST.JSON", s.payloadGuid.ToString(), ""));

    EXPECT_EQ(Editor::ScanForSceneRecovery(s.scenePath).StagedPayloads, std::vector<std::filesystem::path>{s.stagedTzone});
}

// A manifest entry whose key names the folder's backup scene, in any letter case, is not read.
TEST_F(SceneBackupRecoveryTests, AManifestEntryNamedAsTheBackupSceneIsNotRead)
{
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
    AddPayloadEntries(folder, PayloadEntry("Scene.backup.scene", s.payloadGuid.ToString(), "")
                                  + PayloadEntry("scene.BACKUP.SCENE", s.payloadGuid.ToString(), ""));

    EXPECT_EQ(Editor::ScanForSceneRecovery(s.scenePath).StagedPayloads, std::vector<std::filesystem::path>{s.stagedTzone});
}

// A manifest entry whose key is the staged name of another GUID is not read.
TEST_F(SceneBackupRecoveryTests, AManifestEntryNamedForAnotherGuidIsNotRead)
{
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
    const std::string otherName = GUID::Generate().ToString() + ".tzone.backup";
    std::filesystem::copy_file(s.stagedTzone, folder / otherName);
    AddPayloadEntries(folder, PayloadEntry(otherName, s.payloadGuid.ToString(), ""));

    EXPECT_EQ(Editor::ScanForSceneRecovery(s.scenePath).StagedPayloads, std::vector<std::filesystem::path>{s.stagedTzone});
}

// A manifest entry whose staged name leaves the backup folder, whose live path leaves the asset root or whose
// fields are not text is not read, so a discard deletes and a restore writes no file there.
TEST_F(SceneBackupRecoveryTests, AManifestEntryThatLeavesItsFoldersIsNotRead)
{
    m_SceneFolder = AssetRootScratch() / "Crafted";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
    // Each key is the staged name of its GUID, so only the folder and path rules refuse these entries.
    const std::string victimName = GUID::Generate().ToString() + ".tzone.backup";
    const std::string insideName = GUID::Generate().ToString() + ".tzone.backup";
    const std::filesystem::path victim = folder.parent_path() / victimName;
    std::filesystem::copy_file(s.stagedTzone, folder / insideName);
    std::filesystem::copy_file(s.stagedTzone, victim, std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(s.stagedTzone, folder / "Typed.tzone.backup");
    std::string entries = PayloadEntry("../" + victimName, victimName.substr(0, 36), "Victim.tzone")
                          + PayloadEntry(insideName, insideName.substr(0, 36), "../Outside.tzone")
                          + "\"Typed.tzone.backup\": {\"guid\": 5, \"path\": [\"Typed.tzone\"]}, ";
#ifdef _WIN32
    // A path with a root that is not absolute on this platform.
    const std::string rootedName = GUID::Generate().ToString() + ".tzone.backup";
    std::filesystem::copy_file(s.stagedTzone, folder / rootedName);
    entries += PayloadEntry(rootedName, rootedName.substr(0, 36), "/Rooted.tzone");
#endif
    AddPayloadEntries(folder, entries);

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_EQ(scan.StagedPayloads, std::vector<std::filesystem::path>{s.stagedTzone});
    Editor::DiscardSceneBackups(scan);
    EXPECT_TRUE(std::filesystem::exists(victim)) << "a discard deletes no file outside the backup folder";
    std::filesystem::remove(victim);
    std::filesystem::remove_all(folder);
}

// A manifest entry whose live file is not a terrain payload is not read, so a restore writes nothing there.
TEST_F(SceneBackupRecoveryTests, ARestoreWritesNoLiveFileThatIsNotAPayload)
{
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path notes = m_Dir / "Notes.txt";
    WriteBytes(notes, "the user's notes");
    const GUID guid = GUID::Generate();
    ASSERT_TRUE(RecordStagedPayload(s.scenePath, guid, notes));
    WriteBytes(Editor::StagedZonePayloadPathFor(s.scenePath, guid, notes), "staged bytes");

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_EQ(scan.StagedPayloads, std::vector<std::filesystem::path>{s.stagedTzone});
    Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    const std::vector<char> notesBytes = ReadAllBytes(notes);
    EXPECT_EQ(std::string(notesBytes.begin(), notesBytes.end()), "the user's notes");
}

// The prompt names each live file outside the asset root that a restore writes.
TEST_F(SceneBackupRecoveryTests, TheRecoveryPromptNamesEachLiveFileOutsideTheAssetRoot)
{
    CrashState s;
    MakeCrashState(s, "Level");
    const std::string named = "\nRestore also writes these files outside the project's assets: \"";
    const std::string prompt = Editor::SceneRecoveryPromptText(Editor::ScanForSceneRecovery(s.scenePath), {});
    EXPECT_NE(prompt.find(named), std::string::npos) << prompt;
    EXPECT_NE(prompt.find(PathToUtf8(s.liveTzone.filename()) + "\"."), std::string::npos) << prompt;
}

// A manifest entry whose GUID the registry does not list names a live file in the assets. The prompt names that
// file when a file is there, and a restore replaces no such file that the prompt did not name: it asks again first.
TEST_F(SceneBackupRecoveryTests, ARestoreReplacesNoUnlistedFileInTheAssetsThatThePromptDidNotName)
{
    m_SceneFolder = AssetRootScratch() / "Crafted";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
    const std::string scratch = PathToUtf8(AssetRootScratch().filename());
    const std::filesystem::path named = AssetRootScratch() / "Other_Zones" / "Named.tzone";
    const std::filesystem::path unnamed = AssetRootScratch() / "Other_Zones" / "Unnamed.tzone";
    std::filesystem::create_directories(named.parent_path());
    WriteBytes(named, "other scene's zone");
    const std::string namedKey = GUID::Generate().ToString() + ".tzone.backup";
    const std::string unnamedKey = GUID::Generate().ToString() + ".tzone.backup";
    std::filesystem::copy_file(s.stagedTzone, folder / namedKey);
    std::filesystem::copy_file(s.stagedTzone, folder / unnamedKey);
    AddPayloadEntries(folder, PayloadEntry(namedKey, namedKey.substr(0, 36), scratch + "/Other_Zones/Named.tzone")
                                  + PayloadEntry(unnamedKey, unnamedKey.substr(0, 36),
                                                 scratch + "/Other_Zones/Unnamed.tzone"));

    EXPECT_EQ(Editor::SceneRecoveryPromptText(Editor::ScanForSceneRecovery(s.scenePath), {}),
              "\"Level.scene\" has autosaved changes" + PromptTimeOf(Editor::ScanForSceneRecovery(s.scenePath))
                  + " from a session that did not close cleanly.\n"
              "Restore them, or discard them and open the last saved version?\n"
              "Restore also replaces these files in the project's assets: \""
                  + scratch + "/Other_Zones/Named.tzone\".");
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_EQ(scan.StagedPayloads.size(), 3u);
    WriteBytes(unnamed, "a file made after the prompt");
    const Editor::SceneRecoveryResolution r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(r.AsksAgain);
    const std::vector<char> unnamedBytes = ReadAllBytes(unnamed);
    EXPECT_EQ(std::string(unnamedBytes.begin(), unnamedBytes.end()), "a file made after the prompt");
    const Editor::SceneRecoveryScan again = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_NE(Editor::SceneRecoveryPromptText(again, {}).find(scratch + "/Other_Zones/Unnamed.tzone"), std::string::npos);
    EXPECT_FALSE(Editor::ResolveRecoveryDecision(again, Editor::SceneBackupChoice::Restore).AsksAgain);
    EXPECT_EQ(ReadAllBytes(unnamed), s.stagedBytesAtCrash) << "the prompt named it";
    EXPECT_EQ(ReadAllBytes(named), s.stagedBytesAtCrash) << "the named file is replaced";
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash);
}

// A manifest entry whose GUID the registry lists for a file at another path than the entry records: the prompt
// names the registry's file, which a restore replaces.
TEST_F(SceneBackupRecoveryTests, ThePromptNamesTheListedFileOfAnEntryThatRecordsAnotherPath)
{
    m_SceneFolder = AssetRootScratch() / "Crafted";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
    const std::string scratch = PathToUtf8(AssetRootScratch().filename());
    const std::filesystem::path listed = AssetRootScratch() / "Other_Zones" / "Listed.tzone";
    std::filesystem::create_directories(listed.parent_path());
    WriteBytes(listed, "other scene's zone");
    AssetMetadata meta{};
    meta.Guid = GUID::Generate();
    meta.Path = listed;
    EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetMetadata(meta);
    const std::string key = meta.Guid.ToString() + ".tzone.backup";
    std::filesystem::copy_file(s.stagedTzone, folder / key);
    AddPayloadEntries(folder, PayloadEntry(key, key.substr(0, 36), scratch + "/Other_Zones/Elsewhere.tzone"));

    EXPECT_EQ(Editor::SceneRecoveryPromptText(Editor::ScanForSceneRecovery(s.scenePath), {}),
              "\"Level.scene\" has autosaved changes" + PromptTimeOf(Editor::ScanForSceneRecovery(s.scenePath))
                  + " from a session that did not close cleanly.\n"
              "Restore them, or discard them and open the last saved version?\n"
              "Restore also replaces these files in the project's assets: \""
                  + scratch + "/Other_Zones/Listed.tzone\".");
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(ReadAllBytes(listed), s.stagedBytesAtCrash) << "the named file is replaced";
}

// Two payloads of one file name in two folders keep two staged files, named by their GUIDs.
TEST_F(SceneBackupRecoveryTests, TwoPayloadsOfOneFileNameInTwoFoldersKeepTwoStagedFiles)
{
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path other = m_Dir / "Other" / s.liveTzone.filename();
    std::filesystem::create_directories(other.parent_path());
    WriteBytes(other, "saved other");
    EXPECT_FALSE(RecordStagedPayload(s.scenePath, GUID::Null(), other)) << "a payload with no GUID";
    const GUID otherGuid = GUID::Generate();
    ASSERT_TRUE(RecordStagedPayload(s.scenePath, otherGuid, other));
    WriteBytes(Editor::StagedZonePayloadPathFor(s.scenePath, otherGuid, other), "staged other");

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_EQ(scan.StagedPayloads.size(), 2u);
    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(restore.UnpromotedPayloads.empty());
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash);
    const std::vector<char> otherBytes = ReadAllBytes(other);
    EXPECT_EQ(std::string(otherBytes.begin(), otherBytes.end()), "staged other");
}

// A discard removes the temporary files that a crash during a write left, so no backup folder stays.
TEST_F(SceneBackupRecoveryTests, ADiscardRemovesTheTemporaryFilesOfACrashedWrite)
{
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(s.scenePath);
    // 99999999 is no process id on any platform that the engine runs on, so its writer has ended.
    WriteBytes(folder / "Manifest.json.ge-99999999-1-1.tmp", "{");
    WriteBytes(folder / "Scene.backup.scene.ge-99999999-1-2.tmp", "[scene");
    WriteBytes(folder / (GUID::Generate().ToString() + ".tzone.backup.ge-99999999-1-3.tmp"), "half a payload");

    Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(s.scenePath));
    EXPECT_FALSE(std::filesystem::exists(folder));
}

// A payload file moved in the project keeps its GUID, so a restore writes the staged bytes onto its new path.
TEST_F(SceneBackupRecoveryTests, ARestoreWritesAMovedZoneFileAtItsNewPath)
{
    m_SceneFolder = AssetRootScratch() / "MovedZone";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path moved = AssetRootScratch() / "MovedZone" / "Elsewhere" / s.liveTzone.filename();
    std::filesystem::create_directories(moved.parent_path());
    std::filesystem::rename(s.liveTzone, moved);
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RenameAssetPath(s.liveTzone, moved));

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_EQ(scan.LivePayloads.size(), 1u);
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::equivalent(scan.LivePayloads.front(), moved, ec)) << "the GUID finds the moved file";
    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(restore.UnpromotedPayloads.empty());
    EXPECT_EQ(ReadAllBytes(moved), s.stagedBytesAtCrash);
    EXPECT_FALSE(std::filesystem::exists(s.liveTzone)) << "no file is written at the old path";
}

// Two scenes with one file name in two folders keep two backups in the editor folder.
TEST_F(SceneBackupRecoveryTests, TwoScenesOfOneNameInTwoFoldersKeepTwoBackups)
{
    const std::filesystem::path north = AssetRootScratch() / "North" / "Level.scene";
    const std::filesystem::path south = AssetRootScratch() / "South" / "Level.scene";
    // One document a scene: a Save As from one scene to the other would discard the first scene's backup.
    for (const std::filesystem::path& scene : {north, south})
    {
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        std::filesystem::create_directories(scene.parent_path());
        ASSERT_TRUE(doc.SaveAs(scene));
        doc.MarkDirty();
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    }

    EXPECT_NE(Editor::SceneBackupPathFor(north), Editor::SceneBackupPathFor(south));
    EXPECT_EQ(Editor::ReadSceneBackupFile(north), Editor::SceneBackupFile::Backup);
    EXPECT_EQ(Editor::ReadSceneBackupFile(south), Editor::SceneBackupFile::Backup);
}

// `path` with the letter case of every ASCII letter changed: one more spelling of the same file on a file
// system that ignores case.
static std::filesystem::path WithAsciiCaseFlipped(const std::filesystem::path& path)
{
    std::string text = PathToUtf8(path);
    for (char& c : text)
    {
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
        else if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return PathFromUtf8(text);
}

// A scene that the project has no GUID for keeps its backups in one folder in the Paths folder, whatever the letter
// case of the scene path. A scene outside the asset root has a folder there too.
TEST_F(SceneBackupRecoveryTests, ASceneWithNoGuidInAnyLetterCaseHasOneBackupFolderInThePathsFolder)
{
    const std::filesystem::path scene = AssetRootScratch() / "Scenes" / "Level.scene";
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(scene);
    const std::filesystem::path paths = Editor::GetCurrentEditorProjectPaths().projectEditorRoot / "Backups" / "Paths";

    EXPECT_EQ(folder.parent_path(), paths);
    EXPECT_EQ(Editor::SceneBackupFolderFor(WithAsciiCaseFlipped(scene)), folder);
    const std::filesystem::path outside = Editor::SceneBackupFolderFor(m_Dir / "Level.scene");
    EXPECT_EQ(outside.parent_path(), paths);
    EXPECT_NE(outside, folder);
}

// The number of backup folders that a claim moved aside as orphans in `backups`.
static size_t CountMovedAsideFolders(const std::filesystem::path& backups)
{
    std::error_code ec;
    size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(backups, ec))
        count += entry.path().extension() == ".orphan" ? 1u : 0u;
    return count;
}

// A Save As of the opened scene to its own file in another letter case moves no backup aside as an orphan.
TEST_F(SceneBackupRecoveryTests, ASaveAsOfTheOpenedSceneInAnotherLetterCaseMovesNoBackupAside)
{
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path backups = Editor::SceneBackupFolderFor(s.scenePath).parent_path().parent_path();
    const size_t movedAsideBefore = CountMovedAsideFolders(backups);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(s.scenePath));
    doc.MarkDirty();
    std::filesystem::path otherCase = s.scenePath.parent_path() / WithAsciiCaseFlipped(s.scenePath.stem());
    otherCase += s.scenePath.extension();
    ASSERT_TRUE(doc.SaveAs(otherCase));
    EXPECT_EQ(CountMovedAsideFolders(backups), movedAsideBefore);
}

// A scene in an asset folder whose path repeats the path of a scene outside the asset root, or whose top folder
// has the name of a GUID, shares no backup folder with another scene.
TEST_F(SceneBackupRecoveryTests, AnAssetFolderNamedLikeABackupFolderSharesNoBackupFolder)
{
    const std::filesystem::path outsideScene = m_Dir / "Level.scene";
    const std::filesystem::path mirror = EngineCore::GetInstance().GetResolvedAssetRoot() / "Outside"
                                         / std::filesystem::weakly_canonical(m_Dir).relative_path() / "Level.scene";
    EXPECT_NE(Editor::SceneBackupFolderFor(mirror), Editor::SceneBackupFolderFor(outsideScene));

    const std::string guidName = GUID::Generate().ToString();
    const std::filesystem::path guidFolder = Editor::GetCurrentEditorProjectPaths().projectEditorRoot / "Backups"
                                             / guidName;
    const std::filesystem::path inGuidNamedFolder =
        Editor::SceneBackupFolderFor(EngineCore::GetInstance().GetResolvedAssetRoot() / guidName / "Level.scene");
    EXPECT_NE(inGuidNamedFolder.parent_path(), guidFolder) << PathToUtf8(inGuidNamedFolder);
}

// The backup path of a scene with no GUID has the same length at any folder depth.
TEST_F(SceneBackupRecoveryTests, ADeepSceneHasABackupPathOfTheSameLength)
{
    std::filesystem::path deep = m_Dir;
    for (int level = 0; level < 40; ++level)
        deep /= "Folder";
    EXPECT_EQ(PathToUtf8(Editor::SceneBackupPathFor(deep / "Level.scene")).size(),
              PathToUtf8(Editor::SceneBackupPathFor(m_Dir / "Level.scene")).size());
}

#ifdef _WIN32
// Scenes at one path on two drives have two backup folders: the key keeps the root name. The share pair takes some
// seconds: the key resolves the path on disk, and the look-up of a share that does not exist waits on the network.
TEST_F(SceneBackupRecoveryTests, ScenesAtOnePathOnTwoDrivesHaveTwoBackupFolders)
{
    EXPECT_NE(Editor::SceneBackupFolderFor("C:/Scenes/Level.scene"),
              Editor::SceneBackupFolderFor("D:/Scenes/Level.scene"));
    EXPECT_NE(Editor::SceneBackupFolderFor("//one/share/Level.scene"),
              Editor::SceneBackupFolderFor("//two/share/Level.scene"));
}
#endif

// A scene outside the asset root keeps one backup folder however its path is spelled: a path through a symbolic
// link names the folder of the file that the link reaches.
TEST_F(SceneBackupRecoveryTests, ASceneOutsideTheAssetRootReachedThroughALinkHasOneBackupFolder)
{
    const std::filesystem::path real = m_Dir / "Real";
    const std::filesystem::path link = m_Dir / "Link";
    std::filesystem::create_directories(real);
    std::error_code ec;
    std::filesystem::create_directory_symlink(real, link, ec);
    if (ec)
        GTEST_SKIP() << "this platform refused a directory link: " << ec.message();
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.SaveAs(link / "Level.scene"));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);

    EXPECT_EQ(Editor::SceneBackupFolderFor(link / "Level.scene"), Editor::SceneBackupFolderFor(real / "Level.scene"));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(real / "Level.scene").BackupScenePath.empty())
        << "an open through the other spelling finds the backup";
}

// A zone file outside the asset root that the registry does not know, as after a restart, is restored at its
// recorded path.
TEST_F(SceneBackupRecoveryTests, AZoneFileOutsideTheAssetRootThatTheRegistryDoesNotKnowIsRestored)
{
    CrashState s;
    MakeCrashState(s, "Level");
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(s.liveTzone);

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_EQ(scan.LivePayloads.size(), 1u);
    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(restore.UnpromotedPayloads.empty());
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash);
}

// "Don't Save" then reopen must actually discard: a replace-open clears the
// resident zone payload store. A leaked resident payload would keep NeedsSave
// forever (phantom-dirty document) and the next explicit Save would silently
// persist the strokes the user chose to discard.
TEST_F(SceneBackupRecoveryTests, ReplaceOpenDropsResidentPayloadEdits)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const std::filesystem::path scenePath = m_Dir / "reopen.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));

    const GUID guid = GUID::Generate();
    MakeDirtyZone(world, guid, 4.0f); // the "discarded" stroke: resident + NeedsSave
    ASSERT_TRUE(TerrainService::Get().AnyZonePayloadNeedsSave());

    ASSERT_TRUE(doc.OpenSceneReplace(scenePath));

    EXPECT_FALSE(TerrainService::Get().AnyZonePayloadNeedsSave())
        << "a replace-open must not leak the previous session's payload edits";
    EXPECT_EQ(TerrainService::Get().GetZonePayload(guid), nullptr)
        << "the discarded payload must not stay resident";
}

// After an explicit Save, an idle autosave tick writes NOTHING — no backup
// scene, no staged payloads. Without this gate every clean-session crash would
// leave a "newer" backup scene behind and prompt spurious recovery.
TEST_F(SceneBackupRecoveryTests, IdleAutosaveAfterSaveWritesNoBackup)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const GUID authored = GUID::Generate();
    MakeDirtyZone(world, authored, 1.0f);
    const std::filesystem::path scenePath = m_Dir / "idle.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));

    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Skipped) << "nothing unsaved -> the tick is a no-op";
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneBackupPathFor(scenePath)));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending());
}

// An ordinary scene that autosave did not write, at the backup name of the scene `scenePath`. The scene
// is made an hour older, so the file is newer than the scene, as a backup with unsaved work is.
constexpr const char* kNeighborSceneText = "[scene name=\"Neighbor\" version=1]\n";

std::filesystem::path WriteNeighborAtTheBackupName(const std::filesystem::path& scenePath)
{
    const std::filesystem::path neighbor = Editor::SceneBackupPathFor(scenePath);
    std::filesystem::create_directories(neighbor.parent_path());
    WriteBytes(neighbor, kNeighborSceneText);
    std::filesystem::last_write_time(scenePath, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    return neighbor;
}

std::vector<char> NeighborBytes()
{
    const std::string text = kNeighborSceneText;
    return std::vector<char>(text.begin(), text.end());
}

// A clean close deletes only the backups that autosave wrote for the scene.
TEST_F(SceneBackupRecoveryTests, ACleanCloseKeepsAFileAtTheBackupNameThatAutosaveDidNotWrite)
{
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    WriteBytes(scenePath, "[scene name=\"Level\" version=1]\n");
    const std::filesystem::path neighbor = WriteNeighborAtTheBackupName(scenePath);

    Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(scenePath));

    EXPECT_EQ(ReadAllBytes(neighbor), NeighborBytes());
}

// The open of the scene does not offer the file, Restore does not open it and Discard does not delete it.
TEST_F(SceneBackupRecoveryTests, AnOpenDoesNotOfferAFileAtTheBackupNameThatAutosaveDidNotWrite)
{
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    WriteBytes(scenePath, "[scene name=\"Level\" version=1]\n");
    const std::filesystem::path neighbor = WriteNeighborAtTheBackupName(scenePath);

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scenePath);
    EXPECT_FALSE(scan.RecoveryPending());

    const Editor::SceneRecoveryResolution restored = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_FALSE(restored.OpenedFromBackup);
    EXPECT_EQ(restored.ContentPathToOpen, scenePath);
    Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Discard);
    EXPECT_EQ(ReadAllBytes(neighbor), NeighborBytes());
}

// A backup whose header names another scene is not offered, and Discard keeps it.
TEST_F(SceneBackupRecoveryTests, AnOpenDoesNotOfferTheBackupOfAnotherScene)
{
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    WriteBytes(scenePath, "[scene name=\"Level\" version=1]\n");
    const std::filesystem::path otherBackup = WriteNeighborAtTheBackupName(scenePath);
    WriteBytes(otherBackup, "[scene name=\"Other\" version=1 backup_of=\"Other.scene\"]\n");

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scenePath);
    EXPECT_FALSE(scan.RecoveryPending());
    Editor::DiscardSceneBackups(scan);
    EXPECT_TRUE(std::filesystem::exists(otherBackup));
}

// The autosave tick refuses, and keeps, each class of file at the backup name that is not the scene's
// backup: a file that autosave did not write, a backup of another scene, a backup that names no scene.
// When the file is gone, the tick writes the scene's backup again.
TEST_F(SceneBackupRecoveryTests, AutosaveKeepsEveryFileAtTheBackupNameThatIsNotTheScenesBackup)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const std::filesystem::path backup = Editor::SceneBackupPathFor(scenePath);
    // No autosave ran yet, so the backup folder in the editor folder does not exist.
    std::filesystem::create_directories(backup.parent_path());
    doc.MarkDirty();

    const std::vector<std::string> otherFiles = {
        "notes that autosave did not write\n",
        "[scene name=\"Other.backup\" version=1 backup_of=\"Other.scene\"]\n",
        "[scene name=\"Level.backup\" version=1]\n",
    };
    for (const std::string& text : otherFiles)
    {
        WriteBytes(backup, text);
        EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::RefusedNameTaken) << text;
        EXPECT_EQ(ReadAllBytes(backup), std::vector<char>(text.begin(), text.end()));
    }

    ASSERT_TRUE(std::filesystem::remove(backup));
    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_EQ(Editor::ReadSceneBackupFile(scenePath), Editor::SceneBackupFile::Backup);
}

// Another program holds its file at the backup name and lets go of it at any moment of the tick. The tick knows whose
// the file is only when the file opens, so it never writes over it.
TEST_F(SceneBackupRecoveryTests, ATickWritesOverNoFileOfAnotherProgramThatIsHeldForAMoment)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const std::filesystem::path backup = Editor::SceneBackupPathFor(scenePath);
    std::filesystem::create_directories(backup.parent_path());
    const std::string notes = "notes that autosave did not write\n";
    WriteBytes(backup, notes);
    doc.MarkDirty();
    {
        std::atomic<bool> isOver = false;
        std::thread otherProgram(
            [&backup, &isOver]
            {
                while (!isOver)
                {
                    {
                        const ScopedUnreadableFile held(backup);
                        std::this_thread::sleep_for(std::chrono::milliseconds(12));
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            });
        // About a quarter of the ticks start while the file is held and are not over when it is free again.
        constexpr int kTicks = 60;
        int written = 0;
        for (int tick = 0; tick < kTicks; ++tick)
            written += doc.SaveBackupCopy() == Editor::SceneBackupWrite::Written ? 1 : 0;
        isOver = true;
        otherProgram.join();
        EXPECT_EQ(written, 0);
    }
    EXPECT_EQ(ReadAllBytes(backup), std::vector<char>(notes.begin(), notes.end()));
}

// No manifest is there, so nobody knows whose the file is. A move of its folder would wait until the file is free, and
// the tick would then write in the empty place.
TEST_F(SceneBackupRecoveryTests, ATickMovesNoFileThatDoesNotOpenNow)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const std::filesystem::path backup = Editor::SceneBackupPathFor(scenePath);
    std::filesystem::create_directories(backup.parent_path());
    const std::string notes = "notes that autosave did not write\n";
    WriteBytes(backup, notes);
    doc.MarkDirty();
    {
        auto held = std::make_unique<ScopedUnreadableFile>(backup);
        ASSERT_TRUE(held->Holds());
        EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Failed);
        EXPECT_EQ(doc.GetLastSaveFailure(), Editor::SceneBackupDoesNotOpenText(scenePath));
        // Within the time that a rename waits for a held file (RenameWithRetry).
        std::thread otherProgram(
            [&held]
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                held.reset();
            });
        EXPECT_NE(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        otherProgram.join();
    }
    ASSERT_TRUE(std::filesystem::exists(backup)) << "the tick moved the file of the other program";
    EXPECT_EQ(ReadAllBytes(backup), std::vector<char>(notes.begin(), notes.end()));
    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::RefusedNameTaken);
}

// A program holds the backup for a moment. The notice about a name that is taken tells the user to delete the file, and
// here that file is the only backup.
TEST_F(SceneBackupRecoveryTests, ATickTakesABackupThatDoesNotOpenNowForNoOtherFile)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    {
        const ScopedUnreadableFile held(Editor::SceneBackupPathFor(scenePath));
        ASSERT_TRUE(held.Holds());
        EXPECT_EQ(doc.SaveBackupCopy(Editor::SceneBackupRequest::WriteIfChanged), Editor::SceneBackupWrite::UpToDate);
        doc.MarkDirty();
        EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Failed);
        EXPECT_EQ(doc.GetLastSaveFailure(), Editor::SceneBackupDoesNotOpenText(scenePath));
        EXPECT_TRUE(Editor::ScanForSceneRecovery(scenePath).OlderThanLastChanges);
    }
    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
}

// The saved scene has all work, so the next open must not offer the backup, also when a program held it at the save.
TEST_F(SceneBackupRecoveryTests, ASaveEndsABackupThatDoesNotOpenNow)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    {
        const ScopedUnreadableFile held(Editor::SceneBackupPathFor(scenePath));
        ASSERT_TRUE(held.Holds());
        EXPECT_TRUE(doc.Save());
    }
    EXPECT_FALSE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending());
}

// The new scene has all work, so the next open of the former scene must not offer the backup.
TEST_F(SceneBackupRecoveryTests, ASaveAsEndsTheBackupOfTheFormerSceneWhoseManifestDoesNotOpenNow)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    {
        const ScopedUnreadableFile held(Editor::SceneBackupFolderFor(scenePath) / "Manifest.json");
        ASSERT_TRUE(held.Holds());
        EXPECT_TRUE(doc.SaveAs(m_Dir / "Copy.scene"));
    }
    EXPECT_FALSE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending());
}

// Two editors have the scene open. A save of one does not know what is in a backup that it cannot read, and the
// file is not the one that it wrote.
TEST_F(SceneBackupRecoveryTests, ASaveLeavesTheBackupOfAnotherEditorThatDoesNotOpenNow)
{
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.SaveAs(scenePath));
    ASSERT_TRUE(doc.OpenSceneReplace(scenePath));
    World otherWorld;
    Editor::SceneDocumentManager other;
    other.SetWorld(&otherWorld);
    ASSERT_TRUE(other.OpenSceneReplace(scenePath));
    other.MarkDirty();
    ASSERT_EQ(other.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::filesystem::path backup = Editor::SceneBackupPathFor(scenePath);
    const std::vector<char> unsavedWork = ReadAllBytes(backup);
    {
        const ScopedUnreadableFile held(backup);
        ASSERT_TRUE(held.Holds());
        EXPECT_TRUE(doc.Save());
    }
    EXPECT_TRUE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending());
    EXPECT_EQ(ReadAllBytes(backup), unsavedWork);
}

// A file that replaced the backup of this document can be the one of another editor, also when it has the same size and
// write time. The manifest still names this document, and a program can hold it, so it does not tell the writer.
TEST_F(SceneBackupRecoveryTests, ASaveLeavesABackupThatReplacedItsOwn)
{
    for (const std::string heldFile : {"Manifest.json", "Scene.backup.scene"})
    {
        SCOPED_TRACE(heldFile + " does not open");
        const std::filesystem::path scenePath = m_Dir / (heldFile + ".scene");
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        ASSERT_TRUE(doc.SaveAs(scenePath));
        doc.MarkDirty();
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        const std::filesystem::path backup = Editor::SceneBackupPathFor(scenePath);
        const std::filesystem::file_time_type written = std::filesystem::last_write_time(backup);
        const std::filesystem::path other = m_Dir / "OtherEditor.scene";
        std::filesystem::copy_file(backup, other);
        std::filesystem::last_write_time(other, written);
        std::filesystem::rename(other, backup);
        ASSERT_EQ(std::filesystem::last_write_time(backup), written);
        {
            const ScopedUnreadableFile held(backup.parent_path() / heldFile);
            ASSERT_TRUE(held.Holds());
            EXPECT_TRUE(doc.Save());
        }
        EXPECT_TRUE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending());
    }
}

// Two editors can write within one step of a coarse clock, so such a write time does not say whose a file is. A file of
// another size is not the one that the document wrote.
TEST_F(SceneBackupRecoveryTests, AWriteTimeOfACoarseClockDoesNotNameTheBackupOfADocument)
{
    const std::filesystem::path file = m_Dir / "Scene.backup.scene";
    const std::string text = "backup";
    WriteBytes(file, text);
    const std::filesystem::file_time_type wholeSecond =
        std::chrono::floor<std::chrono::seconds>(std::filesystem::last_write_time(file));
    std::filesystem::last_write_time(file, wholeSecond);
    EXPECT_FALSE(Editor::FindWrittenSceneBackup(file, text.size()).has_value());
    std::filesystem::last_write_time(file, wholeSecond + std::chrono::microseconds(1));
    EXPECT_TRUE(Editor::FindWrittenSceneBackup(file, text.size()).has_value());
    EXPECT_FALSE(Editor::FindWrittenSceneBackup(file, text.size() + 1).has_value());
}

// Longer than the longest autosave interval, so each call is one autosave tick.
constexpr float kOneAutoSaveTickSeconds = 301.0f;

// Many refused autosave ticks show one notice and write one log line, both with the cause and the fix.
// When the file is gone, the next tick writes the scene's backup, and a later refusal shows the notice again.
TEST_F(SceneBackupRecoveryTests, RefusedAutosaveTicksShowOneNoticeAndResumeWhenTheFileIsGone)
{
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    ASSERT_TRUE(doc->SaveAs(scenePath));
    const std::filesystem::path neighbor = WriteNeighborAtTheBackupName(scenePath);
    doc->MarkDirty();

    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
        ASSERT_EQ(controller.GetActiveModalKind(), "notice");
        const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
        ASSERT_NE(message, nullptr);
        EXPECT_EQ(message->GetText(), Editor::SceneBackupNameTakenText(scenePath));
        ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
        controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
        controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    }
    EXPECT_EQ(controller.GetActiveModalKind(), "");
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, Editor::SceneBackupNameTakenText(scenePath)), 1u);
    EXPECT_EQ(ReadAllBytes(neighbor), NeighborBytes());

    ASSERT_TRUE(std::filesystem::remove(neighbor));
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_EQ(Editor::ReadSceneBackupFile(scenePath), Editor::SceneBackupFile::Backup);

    WriteNeighborAtTheBackupName(scenePath);
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_EQ(controller.GetActiveModalKind(), "notice");
}

// The autosave tick reads no preferences file: a value written to the file changes nothing.
// The settings page reports each change to the controller, and that report applies it.
TEST_F(SceneBackupRecoveryTests, AnAutosavePreferenceChangesOnlyWhenTheSettingsPageReportsIt)
{
    const ScopedEditorUserDataRoot userDataRoot(m_Dir / "user");
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    ASSERT_TRUE(doc->SaveAs(scenePath));
    const std::filesystem::path backup = Editor::SceneBackupPathFor(scenePath);

    {
        Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
        std::string err;
        (void)prefs.Load(&err);
        prefs.SetBool("editor.autoSaveEnabled", false);
        ASSERT_TRUE(prefs.Save(&err)) << err;
    }
    {
        Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
        std::string err;
        ASSERT_TRUE(prefs.Load(&err)) << err;
        bool enabled = true;
        ASSERT_TRUE(prefs.TryGetBool("editor.autoSaveEnabled", enabled));
        ASSERT_FALSE(enabled) << "the preferences file does not hold the written value";
    }

    doc->MarkDirty();
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_EQ(Editor::ReadSceneBackupFile(scenePath), Editor::SceneBackupFile::Backup)
        << "the tick read the preferences file";

    std::error_code ec;
    std::filesystem::remove(backup, ec);
    controller.SetAutoSaveEnabled(false);
    doc->MarkDirty();
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_FALSE(std::filesystem::exists(backup)) << "autosave ran after the settings page switched it off";

    controller.SetAutoSaveEnabled(true);
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_EQ(Editor::ReadSceneBackupFile(scenePath), Editor::SceneBackupFile::Backup)
        << "autosave did not resume when switched on again";
}

// Autosave wrote a backup and was then switched off. The backup is marked as older after the next change of the scene
// or of its terrain, and not before it.
TEST_F(SceneBackupRecoveryTests, ABackupFromBeforeAutosaveWasSwitchedOffIsMarkedOlderAfterTheNextChange)
{
    const ScopedEditorUserDataRoot userDataRoot(m_Dir / "user");
    CrashState s;
    ASSERT_NO_FATAL_FAILURE(MakeCrashState(s, "Switched"));
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_TRUE(doc->OpenSceneReplace(s.scenePath));
    ASSERT_NE(TerrainService::Get().ResolveZonePayload(s.payloadGuid), nullptr);
    const auto tick = [&controller] { controller.TickAutoSave(kOneAutoSaveTickSeconds, false); };
    const auto isOlder = [&s] { return Editor::ScanForSceneRecovery(s.scenePath).OlderThanLastChanges; };

    for (const bool terrain : {false, true})
    {
        SCOPED_TRACE(terrain ? "a stroke" : "a change of the scene");
        controller.SetAutoSaveEnabled(true);
        doc->MarkDirty();
        ASSERT_NO_FATAL_FAILURE(Stroke(s.payloadGuid, terrain ? 4.0f : 3.0f));
        tick();
        ASSERT_FALSE(isOlder());
        const std::vector<char> stagedBytes = ReadAllBytes(s.stagedTzone);

        controller.SetAutoSaveEnabled(false);
        tick();
        EXPECT_FALSE(isOlder()) << "nothing changed after the backup";
        if (terrain)
            ASSERT_NO_FATAL_FAILURE(Stroke(s.payloadGuid, 5.0f));
        else
            doc->MarkDirty();
        tick();
        EXPECT_TRUE(isOlder());
        EXPECT_EQ(ReadAllBytes(s.stagedTzone), stagedBytes) << "autosave is off";
    }
}

// Autosave is off, and the mark of the older backup cannot be written at the first interval: the manifest does not open,
// or it is read-only. The next interval tries again, also when nothing changed in between.
TEST_F(SceneBackupRecoveryTests, AnOlderMarkThatWasNotWrittenIsTriedAgain)
{
    for (const bool unreadable : {false, true})
    {
        SCOPED_TRACE(unreadable ? "the manifest does not open" : "the manifest is read-only");
        CrashState s;
        ASSERT_NO_FATAL_FAILURE(MakeCrashState(s, unreadable ? "HeldMark" : "ReadOnlyMark"));
        const std::filesystem::path manifest = Editor::SceneBackupFolderFor(s.scenePath) / "Manifest.json";
        const auto isOlder = [&s] { return Editor::ScanForSceneRecovery(s.scenePath).OlderThanLastChanges; };
        ASSERT_NO_FATAL_FAILURE(Stroke(s.payloadGuid, 3.0f));
        {
            std::optional<ScopedUnreadableFile> held;
            std::optional<ScopedReadOnlyFile> readOnly;
            if (unreadable)
                ASSERT_TRUE(held.emplace(manifest).Holds());
            else
                readOnly.emplace(manifest);
            s.doc.MarkBackupOlderAfterChanges();
        }
        ASSERT_FALSE(isOlder()) << "the mark was written, so this case tests nothing";
        s.doc.MarkBackupOlderAfterChanges();
        EXPECT_TRUE(isOlder());
    }
}

// The person restored a backup with autosave off. The restored state is the backup, so only a change makes it older.
TEST_F(SceneBackupRecoveryTests, ARestoredBackupIsMarkedOlderAfterAChangeWhileAutosaveIsOff)
{
    CrashState s;
    ASSERT_NO_FATAL_FAILURE(MakeCrashState(s, "RestoredOff"));
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    ASSERT_TRUE(restore.UnpromotedPayloads.empty());
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneRecovered(scan.BackupScenePath, s.scenePath));
    while (doc.IsSceneBuildInProgress())
        doc.PumpSceneBuild(std::chrono::milliseconds(100));
    const auto isOlder = [&s] { return Editor::ScanForSceneRecovery(s.scenePath).OlderThanLastChanges; };

    doc.MarkBackupOlderAfterChanges();
    EXPECT_FALSE(isOlder());
    doc.MarkDirty();
    doc.MarkBackupOlderAfterChanges();
    EXPECT_TRUE(isOlder());
}

// A restored scene was read from its backup file, and no save of the document writes that file. So the references that
// were found by their path count for the open scene. Autosave does not settle them. They go with a save and with a new
// scene.
TEST_F(SceneBackupRecoveryTests, TheReferencesOfARestoredSceneThatWereFoundByPathGoWithItsSaveOrWithTheScene)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const std::string wood = "Restored-" + GUID::Generate().ToString() + ".material";
    const std::filesystem::path woodFile = assets.GetRegistry().GetAssetRoot() / wood;
    std::ofstream(woodFile, std::ios::binary) << "{}";
    ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(woodFile).IsOk());
    const auto users = [&assets, &wood]
    {
        std::vector<std::filesystem::path> files;
        for (const ReferenceFoundByPath& reference : assets.GetReferencesFoundByPath().GetAll())
            if (reference.Path == wood)
                files.push_back(reference.UserFile);
        return files;
    };
    const std::vector<std::filesystem::path> theOpenScene(1); // no file
    for (const bool isSaved : {true, false})
    {
        SCOPED_TRACE(isSaved ? "saved" : "left for a new scene");
        CrashState s;
        ASSERT_NO_FATAL_FAILURE(MakeCrashState(s, isSaved ? "FoundByPathSaved" : "FoundByPathLeft"));
        const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
        std::ofstream(scan.BackupScenePath, std::ios::binary | std::ios::app)
            << "\n[entity id=\"wall\"]\nMeshRenderer.material = [path=\"" << wood << "\" guid=\""
            << GUID::Generate().ToString() << "\"]\n";
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        ASSERT_TRUE(doc.OpenSceneRecovered(scan.BackupScenePath, s.scenePath));
        while (doc.IsSceneBuildInProgress())
            doc.PumpSceneBuild(std::chrono::milliseconds(100));
        EXPECT_EQ(users(), theOpenScene);

        doc.MarkDirty();
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        EXPECT_EQ(users(), theOpenScene);
        if (isSaved)
            EXPECT_TRUE(doc.Save());
        else
            doc.NewSceneUntitled(nullptr);
        EXPECT_TRUE(users().empty());
    }
    std::filesystem::remove(woodFile);
}

// The Scene settings page gives each change of the autosave switch and interval to the editor, which hands it to
// the controller: the autosave tick reads no file, so a page that only stores the change leaves autosave as it was.
TEST_F(SceneBackupRecoveryTests, TheSceneSettingsPageReportsEachAutosaveChange)
{
    auto enabledReports = std::make_shared<std::vector<bool>>();
    auto intervalReports = std::make_shared<std::vector<float>>();
    Editor::RegisterSceneAutoSaveSettingsCategory(
        [enabledReports](bool enabled) { enabledReports->push_back(enabled); },
        [intervalReports](float seconds) { intervalReports->push_back(seconds); });
    Editor::SettingsCategoryDescriptor page;
    ASSERT_TRUE(Editor::EditorSettingsRegistry::Get().TryGet("sceneAutoSave", page));

    const Editor::SettingsFieldDescriptor::ToggleField* toggle = nullptr;
    const Editor::SettingsFieldDescriptor::SliderField* slider = nullptr;
    for (const Editor::SettingsFieldDescriptor& field : page.Fields)
    {
        if (const auto* fieldToggle = std::get_if<Editor::SettingsFieldDescriptor::ToggleField>(&field.Control))
            toggle = fieldToggle;
        if (const auto* fieldSlider = std::get_if<Editor::SettingsFieldDescriptor::SliderField>(&field.Control))
            slider = fieldSlider;
    }
    ASSERT_NE(toggle, nullptr);
    ASSERT_NE(slider, nullptr);
    ASSERT_TRUE(toggle->Set) << "the autosave switch reports no change";
    ASSERT_TRUE(slider->Set) << "the autosave interval reports no change";

    toggle->Set(false);
    slider->Set(45.0f);
    EXPECT_EQ(*enabledReports, std::vector<bool>{false});
    EXPECT_EQ(*intervalReports, std::vector<float>{45.0f});
}

// An autosave that cannot write the scene's backup shows one notice and writes one log line, both saying that a save
// keeps the changes, also after a name-taken refusal. After a backup is written, a later failure shows it again.
TEST_F(SceneBackupRecoveryTests, AFailedAutosaveShowsOneNoticeUntilABackupIsWritten)
{
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    ASSERT_TRUE(doc->SaveAs(scenePath));
    WriteNeighborAtTheBackupName(scenePath);
    doc->MarkDirty();
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
    // A file where the backup folder goes: no backup can be written there, on every platform.
    const std::filesystem::path folder = Editor::SceneBackupFolderFor(scenePath);
    std::filesystem::remove_all(folder);
    WriteBytes(folder, "not a folder\n");
    const std::string text = Editor::SceneBackupWriteFailedText(scenePath, {});

    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
        ASSERT_EQ(controller.GetActiveModalKind(), "notice");
        const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
        ASSERT_NE(message, nullptr);
        EXPECT_EQ(message->GetText(), text);
        ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
        controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
        controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    }
    EXPECT_EQ(controller.GetActiveModalKind(), "");
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, text), 1u);

    ASSERT_TRUE(std::filesystem::remove(folder));
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_EQ(Editor::ReadSceneBackupFile(scenePath), Editor::SceneBackupFile::Backup);

    std::filesystem::remove_all(folder);
    WriteBytes(folder, "not a folder\n");
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_EQ(controller.GetActiveModalKind(), "notice");
    std::filesystem::remove(folder);
}

// The scene itself stops the backup: the module of a component is not loaded, so a save stops too. The notice gives
// the reason of the failed write and does not say that a save keeps the changes. It comes again only for a new reason.
TEST_F(SceneBackupRecoveryTests, AnAutosaveThatTheSceneStopsShowsTheReason)
{
    constexpr std::string_view kModule = "AutosaveGame";
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(m_Dir / "Level.scene"));
    const int armor = 22;
    const ECS::EntityHandle armored = world.CreateEntity();
    {
        const ECS::ActiveRegistrationModuleScope stamp(kModule, 1);
        const ECS::ComponentTypeId type = ECS::ComponentRegistry::RegisterBlobComponent("AutosaveArmor", sizeof(armor));
        ASSERT_TRUE(world.SetComponentBytesImmediate(armored, type, &armor, sizeof(armor)));
    }
    ASSERT_EQ(ECS::ComponentRegistry::PurgeModuleComponents(kModule, 1), 1u);
    doc->MarkDirty();

    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
    ASSERT_NE(message, nullptr);
    const std::string text(message->GetText());
    EXPECT_NE(text.find("the component 'AutosaveArmor' of the native module 'AutosaveGame'"), std::string::npos) << text;
    EXPECT_EQ(text.find("Save the scene to keep them"), std::string::npos) << text;
    ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_EQ(controller.GetActiveModalKind(), "");

    world.DestroyEntityImmediate(armored);
    const ECS::EntityHandle door = world.CreateHandle(Components::MakeName("Door"));
    const ECS::EntityHandle lid = world.CreateHandle(Components::MakeName("Lid"), Components::Parent{door});
    world.AddComponentImmediate(door, Components::Parent{lid});
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_NE(std::string(message->GetText()).find("is under itself"), std::string::npos) << message->GetText();
}

// The person sees one notice when the copy of a terrain file is not written, also when the scene has no other change.
// The notice names the file. After a good copy, a later failure shows it again.
TEST_F(SceneBackupRecoveryTests, ATerrainFileThatAutosaveCannotWriteShowsOneNotice)
{
    CrashState s;
    ASSERT_NO_FATAL_FAILURE(MakeCrashState(s, "Coast"));
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    ASSERT_TRUE(controller.GetDocument()->OpenSceneReplace(s.scenePath));
    ASSERT_NE(TerrainService::Get().ResolveZonePayload(s.payloadGuid), nullptr);
    const auto tick = [&controller] { controller.TickAutoSave(kOneAutoSaveTickSeconds, false); };

    for (const float32 height : {3.0f, 4.0f})
    {
        SCOPED_TRACE(height);
        // A file does not replace a folder, so the write of the staged copy fails.
        ASSERT_TRUE(std::filesystem::remove(s.stagedTzone));
        ASSERT_TRUE(std::filesystem::create_directory(s.stagedTzone));
        ASSERT_NO_FATAL_FAILURE(Stroke(s.payloadGuid, height));
        tick();
        ASSERT_EQ(controller.GetActiveModalKind(), "notice");
        const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
        ASSERT_NE(message, nullptr);
        EXPECT_EQ(message->GetText(), Editor::SceneBackupMissesTerrainText(s.scenePath, s.liveTzone));
        EXPECT_NE(std::string(message->GetText()).find(PathToUtf8(s.liveTzone.filename())), std::string::npos);
        ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
        tick();
        EXPECT_EQ(controller.GetActiveModalKind(), "") << "the same failure again";

        ASSERT_TRUE(std::filesystem::remove(s.stagedTzone));
        tick();
        EXPECT_EQ(controller.GetActiveModalKind(), "");
        EXPECT_TRUE(std::filesystem::is_regular_file(s.stagedTzone));
    }
}

// The notice waits while another dialog is open. It comes at the next tick, also when that tick has nothing to write.
TEST_F(SceneBackupRecoveryTests, ANoticeThatWaitedForADialogComesWhenNothingElseChanged)
{
    CrashState s;
    ASSERT_NO_FATAL_FAILURE(MakeCrashState(s, "Fjord"));
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    ASSERT_TRUE(controller.GetDocument()->OpenSceneReplace(s.scenePath));
    ASSERT_NE(TerrainService::Get().ResolveZonePayload(s.payloadGuid), nullptr);
    const auto tick = [&controller] { controller.TickAutoSave(kOneAutoSaveTickSeconds, false); };

    // A file does not replace a folder, so the write of the staged copy fails.
    ASSERT_TRUE(std::filesystem::remove(s.stagedTzone));
    ASSERT_TRUE(std::filesystem::create_directory(s.stagedTzone));
    ASSERT_NO_FATAL_FAILURE(Stroke(s.payloadGuid, 3.0f));
    controller.GetDocument()->MarkDirty();
    controller.RequestOpenScene(s.scenePath, /*additive*/ false);
    controller.Update(nullptr);
    ASSERT_EQ(controller.GetActiveModalKind(), "saveChanges");
    tick();
    ASSERT_EQ(controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(controller.RespondToActiveModal("cancel", nullptr));
    ASSERT_EQ(controller.GetActiveModalKind(), "");

    tick();
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetText(), Editor::SceneBackupMissesTerrainText(s.scenePath, s.liveTzone));
    ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
    tick();
    EXPECT_EQ(controller.GetActiveModalKind(), "") << "the same failure again";
}

// The copy of a terrain file is never written, and nothing else changes. The scene is written at the first tick and
// then once for each ten minutes, not at each tick.
TEST_F(SceneBackupRecoveryTests, AMissedTerrainFileDoesNotWriteTheSceneAtEachTick)
{
    CrashState s;
    ASSERT_NO_FATAL_FAILURE(MakeCrashState(s, "Reef"));
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    controller.SetAutoSaveIntervalSeconds(120.0f);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_TRUE(doc->OpenSceneReplace(s.scenePath));
    ASSERT_NE(TerrainService::Get().ResolveZonePayload(s.payloadGuid), nullptr);
    int writeCount = 0;
    doc->SetHierarchyUiCaptureForSave(
        [&writeCount]
        {
            ++writeCount;
            return Scene::SceneHierarchyUi{};
        });
    // A file does not replace a folder, so the write of the staged copy fails.
    ASSERT_TRUE(std::filesystem::remove(s.stagedTzone));
    ASSERT_TRUE(std::filesystem::create_directory(s.stagedTzone));
    ASSERT_NO_FATAL_FAILURE(Stroke(s.payloadGuid, 3.0f));
    doc->MarkDirty();

    for (int tick = 1; tick <= 7; ++tick)
    {
        controller.TickAutoSave(120.0f, /*inhibitWhileNotEditing*/ false);
        EXPECT_EQ(writeCount, 1 + (tick - 1) / 5) << "tick " << tick;
    }
    EXPECT_TRUE(Editor::ScanForSceneRecovery(s.scenePath).OlderThanLastChanges);
}

// Only the backup file is read-only, so a save of the scene works. The notice gives the reason, says that a save keeps
// the changes, and names the Log and the next try.
TEST_F(SceneBackupRecoveryTests, AnAutosaveThatOnlyTheBackupFileStopsAdvisesASave)
{
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    ASSERT_TRUE(doc->SaveAs(scenePath));
    doc->MarkDirty();
    ASSERT_EQ(doc->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::filesystem::path backup = Editor::SceneBackupPathFor(scenePath);
    constexpr std::filesystem::perms kAllWrite =
        std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write;
    std::filesystem::permissions(backup, kAllWrite, std::filesystem::perm_options::remove);
    std::string reason;
    ASSERT_FALSE(FileSystem::ReplaceFileContents(backup, "text", &reason));

    doc->MarkDirty();
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(scenePath).OlderThanLastChanges) << "the backup is from before the tick";
    const bool saved = doc->Save();
    std::error_code removedBySave;
    std::filesystem::permissions(backup, std::filesystem::perms::owner_write, std::filesystem::perm_options::add,
                                 removedBySave);
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetText(),
              "Autosave could not write the backup of \"Level.scene\", so its unsaved changes have no backup now. "
              "Reason: Failed to write file: " +
                  reason +
                  ". Make sure that its folder exists, that the file and the folder are writable, that no other "
                  "program holds the file and that the disk has free space. "
                  "If that reason also stops a save, repair it first. Then save the scene. The Log holds more. "
                  "Autosave tries again at each interval, but it backs up no change while the reason lasts.");
    EXPECT_TRUE(saved);
}

// A refused autosave tick shows no notice and writes no log line while another scene dialog is open.
// The first tick after that dialog closes reports the refusal.
TEST_F(SceneBackupRecoveryTests, ARefusedAutosaveWaitsUntilNoSceneDialogIsOpen)
{
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    const std::filesystem::path scenePath = m_Dir / "Level.scene";
    ASSERT_TRUE(doc->SaveAs(scenePath));
    WriteNeighborAtTheBackupName(scenePath);
    doc->MarkDirty();
    controller.PromptSaveBefore("quitting", [](bool) {}, {});
    ASSERT_EQ(controller.GetActiveModalKind(), "saveChanges");

    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(warnings, Editor::SceneBackupNameTakenText(scenePath)), 0u);
        ASSERT_TRUE(controller.RespondToActiveModal("cancel", nullptr));
        controller.Update(nullptr);
        controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    }
    EXPECT_EQ(controller.GetActiveModalKind(), "notice");
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, Editor::SceneBackupNameTakenText(scenePath)), 1u);
}

// Backups live in the editor folder, so a scene whose name ends in ".backup.scene" saves and opens like any other.
TEST_F(SceneBackupRecoveryTests, ASceneNameThatEndsInBackupSceneIsSavedAndOpened)
{
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    const std::filesystem::path named = m_Dir / "Level.backup.scene";
    ASSERT_TRUE(doc->SaveAs(named));
    ASSERT_TRUE(doc->SaveAs(m_Dir / "Level.scene"));

    controller.RequestOpenScene(named, /*additive*/ false);
    controller.Update(nullptr);
    EXPECT_EQ(controller.GetActiveScenePath(), std::optional<std::filesystem::path>(named));
}

// Names that share a stem with a scene but do not end in the exact scene extension.
const std::vector<std::filesystem::path> kNamesWithoutTheExactSceneExtension = {"Shared.alt", "Shared.SCENE"};
constexpr const char* kSceneExtensionFix = "a scene file name ends in \".scene\", in lower case";

// An open of a name without the exact scene extension is refused with a notice that states the fix. It does
// not close the open scene, and it does not scan, discard or open the staging of the scene that shares its stem.
TEST_F(SceneBackupRecoveryTests, AnOpenOfANameWithoutTheExactSceneExtensionIsRefusedWithTheFix)
{
    const CrashLeftovers shared = WriteCrashLeftovers(m_Dir, "Shared");
    WriteBytes(m_Dir / "Shared.alt", "[scene name=\"Shared\" version=1]\n");
    const std::vector<char> stagedBytes = ReadAllBytes(shared.StagedPayload);

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    const std::filesystem::path openScene = m_Dir / "Level.scene";
    ASSERT_TRUE(doc->SaveAs(openScene));
    const std::filesystem::path openSceneStaged =
        Editor::StagedZonePayloadPathFor(m_Dir / "Level.scene", GUID::Generate(), m_Dir / "Level_Zones" / "Zone_0_0.tzone");
    std::filesystem::create_directories(openSceneStaged.parent_path());
    WriteBytes(openSceneStaged, "staged payload");

    for (const std::filesystem::path& name : kNamesWithoutTheExactSceneExtension)
    {
        controller.RequestOpenScene(m_Dir / name, /*additive*/ false,
                                    Editor::SceneEditorController::OpenRestorePolicy::Discard);
        controller.Update(nullptr);
        controller.Update(nullptr);

        EXPECT_TRUE(std::filesystem::exists(openSceneStaged)) << name;
        EXPECT_EQ(ReadAllBytes(shared.StagedPayload), stagedBytes) << name;
        EXPECT_TRUE(std::filesystem::exists(shared.BackupScenePath)) << name;
        EXPECT_EQ(controller.GetActiveScenePath(), std::optional<std::filesystem::path>(openScene)) << name;
        ASSERT_EQ(controller.GetActiveModalKind(), "notice") << name;
        const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
        ASSERT_NE(message, nullptr);
        EXPECT_NE(message->GetText().find(kSceneExtensionFix), std::string::npos) << message->GetText();
        ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
    }
}

// Save As to a name without the exact scene extension is refused: it writes nothing, logs the fix and hands
// the fix to the caller.
TEST_F(SceneBackupRecoveryTests, ASaveAsToANameWithoutTheExactSceneExtensionIsRefusedWithTheFix)
{
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);

    std::vector<std::string> errors;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        for (const std::filesystem::path& name : kNamesWithoutTheExactSceneExtension)
        {
            std::string error;
            EXPECT_FALSE(controller.SaveActiveSceneAs(m_Dir / name, &error)) << name;
            EXPECT_NE(error.find(kSceneExtensionFix), std::string::npos) << error;
            EXPECT_FALSE(std::filesystem::exists(m_Dir / name)) << name;
        }
    }
    EXPECT_EQ(TestLog::CountLinesContaining(errors, kSceneExtensionFix), 2u);
}

// A tool that saves over a file that the scene includes gets the reason and what to do.
TEST_F(SceneBackupRecoveryTests, ASaveAsOverAnIncludedFileHandsTheReasonToTheCaller)
{
    m_SceneFolder = AssetRootScratch() / "Scenes"; // the loader refuses an include outside the project
    std::filesystem::create_directories(m_SceneFolder);
    WriteBytes(m_SceneFolder / "Paints.scene", "[scene name=\"Paints\" version=1]\n");
    WriteBytes(m_SceneFolder / "Yard.scene",
               "[scene name=\"Yard\" version=1]\n\n[include path=\"Paints.scene\"]\n");
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    ASSERT_NE(controller.GetDocument(), nullptr);
    ASSERT_TRUE(controller.GetDocument()->OpenSceneReplace(m_SceneFolder / "Yard.scene"));

    std::string error;
    EXPECT_FALSE(controller.SaveActiveSceneAs(m_SceneFolder / "Paints.scene", &error));
    EXPECT_NE(error.find("the open scene uses this file as an include"), std::string::npos) << error;
}

// The Editor's quit in its own order: backup cleanup and build cancellation run while the engine is
// alive, the scene controller releases, and then the engine shuts down. A suite of its own, so that
// engine shutdown comes after every test of the shared fixture.
class SceneBackupQuitTests : public SceneBackupRecoveryTests
{
};

// A quit that asked nobody (the device-loss dialog's Restart, the debug port's shutdown) keeps the backups of the
// unsaved work, so the next open of the scene offers to restore it.
TEST_F(SceneBackupQuitTests, AQuitThatDidNotAskKeepsTheBackupsOfTheUnsavedWork)
{
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    const std::filesystem::path scenePath = m_Dir / "Quit.scene";
    ASSERT_TRUE(controller.SaveActiveSceneAs(scenePath, nullptr));
    controller.GetDocument()->MarkDirty();
    ASSERT_EQ(controller.GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);

    controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
    EXPECT_TRUE(std::filesystem::exists(Editor::SceneBackupFolderFor(scenePath)));
    EXPECT_TRUE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending()) << "the next open offers the restore";
}

// A quit with unsaved changes logs that it kept the autosave backups only when a backup holds them. Without a backup,
// one line says that no backup holds the changes.
TEST_F(SceneBackupQuitTests, AQuitLogsKeptBackupsOnlyWhenABackupExists)
{
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    const std::filesystem::path scenePath = m_Dir / "QuitNoBackup.scene";
    ASSERT_TRUE(controller.SaveActiveSceneAs(scenePath, nullptr));
    controller.GetDocument()->MarkDirty();
    ASSERT_FALSE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending());

    std::vector<std::string> withoutBackup;
    {
        const TestLog::ScopedLogCapture capture(&withoutBackup);
        controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
    }
    EXPECT_EQ(TestLog::CountLinesContaining(withoutBackup, "kept the autosave backups"), 0u)
        << "the quit names backups that do not exist";
    EXPECT_EQ(TestLog::CountLinesContaining(withoutBackup, "unsaved changes to '" + PathToUtf8(scenePath) +
                                                               "' that were not saved or discarded. No autosave "
                                                               "backup holds them"),
              1u);

    ASSERT_EQ(controller.GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    std::vector<std::string> withBackup;
    {
        const TestLog::ScopedLogCapture capture(&withBackup);
        controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
    }
    EXPECT_EQ(TestLog::CountLinesContaining(withBackup, "kept the autosave backups"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(withBackup, "No autosave backup holds them"), 0u)
        << "the quit says that changes a backup holds are lost";
}

// The quit prompt's Don't Save discards the unsaved work, so its backups go before the controller
// releases and the engine shuts down.
TEST_F(SceneBackupQuitTests, AQuitAfterDontSaveDiscardsTheBackups)
{
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    auto controller = std::make_unique<Editor::SceneEditorController>();
    controller->AttachToRoot(root, world, notifications, nullptr);
    const std::filesystem::path scenePath = m_Dir / "Quit.scene";
    ASSERT_TRUE(controller->SaveActiveSceneAs(scenePath, nullptr));
    controller->GetDocument()->MarkDirty();
    ASSERT_EQ(controller->GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    std::optional<bool> discarded;
    controller->PromptSaveBefore("quitting", [&discarded](bool changesDiscarded) { discarded = changesDiscarded; },
                                 {});
    ASSERT_TRUE(controller->RespondToActiveModal("dontSave", nullptr));
    ASSERT_EQ(discarded, std::optional<bool>(true));

    controller->ShutdownForQuit(*discarded);
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneBackupFolderFor(scenePath)))
        << "the next open of the scene offers no recovery";

    controller.reset();
    EngineCore::GetInstance().Shutdown();
    InitializeEngine();
}

// A scene with no unsaved changes has nothing to restore, so a quit that did not ask deletes its backups too. The
// backup was written while the scene was dirty; the scene then went back to its saved state.
TEST_F(SceneBackupQuitTests, AQuitOfASceneWithNoUnsavedChangesDiscardsItsBackups)
{
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    const std::filesystem::path scenePath = m_Dir / "Quit.scene";
    ASSERT_TRUE(controller.SaveActiveSceneAs(scenePath, nullptr));
    controller.GetDocument()->MarkDirty();
    ASSERT_EQ(controller.GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    controller.GetDocument()->MarkClean();
    ASSERT_FALSE(controller.IsSceneDirty());

    controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneBackupFolderFor(scenePath)));
}

std::size_t FirstLineContaining(const std::vector<std::string>& lines, std::string_view needle)
{
    for (std::size_t index = 0; index < lines.size(); ++index)
    {
        if (lines[index].find(needle) != std::string::npos)
            return index;
    }
    return lines.size();
}

// Quitting while a scene build is in flight cancels the build before EngineCore::Shutdown so
// build-pump model references unload before engine shutdown completes.
TEST_F(SceneBackupQuitTests, AQuitDuringASceneBuildReleasesBuildAssetsBeforeEngineShutdown)
{
    const GUID modelGuid = GUID::Generate();
    std::weak_ptr<ModelAsset> modelWeak;
    {
        auto model = MakeShared<ModelAsset>(modelGuid, "QuitDuringBuildModel.glb");
        model->SetMeshesForTest({});
        EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(modelGuid, model);
        modelWeak = model;
    }

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    auto controller = std::make_unique<Editor::SceneEditorController>();
    controller->AttachToRoot(root, world, notifications, nullptr);

    Components::MeshRenderer meshRenderer{};
    meshRenderer.meshGpuHandleId = 0;
    meshRenderer.modelAssetGuid.Set(modelGuid);
    world.Create<Components::MeshRenderer>(meshRenderer);
    world.ProcessCommands();

    const std::filesystem::path scenePath = m_Dir / "QuitDuringBuild.scene";
    ASSERT_TRUE(controller->SaveActiveSceneAs(scenePath, nullptr));

    Engine::Renderer::RenderServices renderServices;
    EditorTesting::ScopedRenderingLoop renderingLoop(renderServices);
    ASSERT_TRUE(renderingLoop.IsEnabled());
    ASSERT_TRUE(controller->GetDocument()->OpenSceneReplace(scenePath));
    ASSERT_TRUE(controller->IsSceneBuildInProgress());
    ASSERT_FALSE(modelWeak.expired());

    std::vector<std::string> logLines;
    {
        const TestLog::ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Debug);
        controller->ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
        EXPECT_FALSE(controller->IsSceneBuildInProgress());
        EXPECT_EQ(modelWeak.use_count(), 1) << "ShutdownForQuit must drop build-pump model references";

        controller.reset();
        renderingLoop.Disable();
        EngineCore::GetInstance().Shutdown();
        EXPECT_TRUE(modelWeak.expired()) << "build-pump model stayed alive past EngineCore::Shutdown";
    }

    InitializeEngine();

    const std::size_t engineShutdownLine = FirstLineContaining(logLines, "Game Engine shutdown complete");
    const std::size_t modelUnloadLine = FirstLineContaining(logLines, "Model unloaded: QuitDuringBuildModel");
    EXPECT_LT(engineShutdownLine, logLines.size());
    EXPECT_LT(modelUnloadLine, logLines.size());
    EXPECT_LT(modelUnloadLine, engineShutdownLine)
        << "model unloaded after Game Engine shutdown complete";
}

// Quitting without asking while a recovered scene build is in flight keeps the autosave backup and
// releases build-pump model references before EngineCore::Shutdown completes.
TEST_F(SceneBackupQuitTests, AQuitDuringARecoveredSceneBuildKeepsBackupsAndReleasesAssetsBeforeEngineShutdown)
{
    const GUID modelGuid = GUID::Generate();
    std::weak_ptr<ModelAsset> modelWeak;
    {
        auto model = MakeShared<ModelAsset>(modelGuid, "QuitDuringRecoveredBuildModel.glb");
        model->SetMeshesForTest({});
        EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(modelGuid, model);
        modelWeak = model;
    }

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    auto controller = std::make_unique<Editor::SceneEditorController>();
    controller->AttachToRoot(root, world, notifications, nullptr);

    Components::MeshRenderer meshRenderer{};
    meshRenderer.meshGpuHandleId = 0;
    meshRenderer.modelAssetGuid.Set(modelGuid);
    world.Create<Components::MeshRenderer>(meshRenderer);
    world.ProcessCommands();

    const std::filesystem::path scenePath = m_Dir / "QuitDuringRecoveredBuild.scene";
    ASSERT_TRUE(controller->SaveActiveSceneAs(scenePath, nullptr));
    controller->GetDocument()->MarkDirty();
    ASSERT_EQ(controller->GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::filesystem::path backupPath = Editor::SceneBackupPathFor(scenePath);
    ASSERT_TRUE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending());
    controller->GetDocument()->MarkClean();

    Engine::Renderer::RenderServices renderServices;
    EditorTesting::ScopedRenderingLoop renderingLoop(renderServices);
    ASSERT_TRUE(renderingLoop.IsEnabled());
    ASSERT_TRUE(controller->GetDocument()->OpenSceneRecovered(backupPath, scenePath));
    ASSERT_TRUE(controller->IsSceneBuildInProgress());
    EXPECT_TRUE(controller->IsSceneDirty()) << "an in-flight recovered scene carries unsaved work";
    ASSERT_FALSE(modelWeak.expired());

    std::vector<std::string> logLines;
    {
        const TestLog::ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Debug);
        controller->ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
        EXPECT_FALSE(controller->IsSceneBuildInProgress());
        EXPECT_EQ(modelWeak.use_count(), 1) << "ShutdownForQuit must drop build-pump model references";
        EXPECT_TRUE(std::filesystem::exists(Editor::SceneBackupFolderFor(scenePath)))
            << "cancelling the build must not delete the recovered scene's backup";
        EXPECT_TRUE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending());

        controller.reset();
        renderingLoop.Disable();
        EngineCore::GetInstance().Shutdown();
        EXPECT_TRUE(modelWeak.expired()) << "build-pump model stayed alive past EngineCore::Shutdown";
    }

    InitializeEngine();

    const std::size_t engineShutdownLine = FirstLineContaining(logLines, "Game Engine shutdown complete");
    const std::size_t modelUnloadLine =
        FirstLineContaining(logLines, "Model unloaded: QuitDuringRecoveredBuildModel");
    EXPECT_LT(engineShutdownLine, logLines.size());
    EXPECT_LT(modelUnloadLine, logLines.size());
    EXPECT_LT(modelUnloadLine, engineShutdownLine)
        << "model unloaded after Game Engine shutdown complete";
}

// A scene build that resolves across frames needs render services, so these tests give the engine its rendering loop.
// The scene holds one model that no source resolves, so its build stays open until the test drains it.
class SceneBackupRestoredLoadTests : public SceneBackupQuitTests
{
protected:
    void SetUp() override
    {
        SceneBackupQuitTests::SetUp();
        m_ScenePath = m_Dir / "Restored.scene";
        Rendering::IDevice* device = SharedHeadlessDevice();
        if (!device)
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_EQ(EngineCore::GetInstance().GetRenderServices(), nullptr);
        ASSERT_TRUE(m_RenderServices.Initialize(device));
        ASSERT_TRUE(EngineCore::GetInstance().EnableRenderingLoop(&m_RenderServices));
        m_LoopEnabled = true;
        m_Controller.AttachToRoot(m_Root, m_World, m_Notifications, nullptr);
    }

    void TearDown() override
    {
        if (m_LoopEnabled)
            EngineCore::GetInstance().DisableRenderingLoop();
        m_World.Clear();
        m_RenderServices.Shutdown();
        SceneBackupQuitTests::TearDown();
    }

    static void AddAnUnresolvableModel(World& world)
    {
        Components::MeshRenderer renderer{};
        const uint8_t kUnresolvableModelGuid[16] = {0xEE, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                                    0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
        renderer.modelAssetGuid.Set(GUID::FromBytes(kUnresolvableModelGuid));
        world.Create<Components::MeshRenderer>(renderer);
    }

    // Saves the scene and opens its backup (OpenTheBackupOfTheOpenScene).
    void OpenRestoredSceneHeldInItsBuild()
    {
        AddAnUnresolvableModel(m_World);
        ASSERT_TRUE(m_Controller.SaveActiveSceneAs(m_ScenePath, nullptr));
        OpenTheBackupOfTheOpenScene();
    }

    // Writes the autosave backup of the scene at m_ScenePath, which is open, and opens it as the restore choice does.
    // The build of the restored scene is still running when this returns.
    void OpenTheBackupOfTheOpenScene()
    {
        // The unsaved work: an entity that only the backup holds.
        m_World.Create<Components::Transform>(Components::Transform{});
        m_Controller.GetDocument()->MarkDirty();
        ASSERT_EQ(m_Controller.GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        // At the next start the scene that is open before the restore has no unsaved changes.
        m_Controller.GetDocument()->MarkClean();
        const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
            Editor::ScanForSceneRecovery(m_ScenePath), Editor::SceneBackupChoice::Restore);
        ASSERT_TRUE(restore.OpenedFromBackup);
        ASSERT_TRUE(m_Controller.GetDocument()->OpenSceneRecovered(restore.ContentPathToOpen, restore.DocumentPath));
        ASSERT_TRUE(m_Controller.IsSceneBuildInProgress()) << "the build ended in the open, so no test holds it";
    }

    Engine::Renderer::RenderServices m_RenderServices;
    bool m_LoopEnabled = false;
    World m_World;
    Editor::EditorChangeNotifications m_Notifications;
    UIElement m_Root{"TestRoot"};
    Editor::SceneEditorController m_Controller;
    std::filesystem::path m_ScenePath;
};

// A restored scene holds unsaved work from its open on. A quit that did not ask, while the restored scene still loads,
// keeps the backup, which is the only copy of that work. A quit after the load ends keeps it too.
TEST_F(SceneBackupRestoredLoadTests, AQuitWhileARestoredSceneLoadsKeepsItsBackup)
{
    ASSERT_NO_FATAL_FAILURE(OpenRestoredSceneHeldInItsBuild());
    EXPECT_TRUE(m_Controller.IsSceneDirty()) << "the restored scene reads as saved while it loads";

    m_Controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
    EXPECT_FALSE(m_Controller.IsSceneBuildInProgress());
    EXPECT_TRUE(std::filesystem::exists(Editor::SceneBackupFolderFor(m_ScenePath)))
        << "the quit during the load deleted the only copy of the restored work";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_ScenePath).RecoveryPending()) << "the next open offers the restore";

    // Re-open the kept backup as the next start does, let the load finish, and verify a quit after the load keeps
    // the backup too.
    const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
        Editor::ScanForSceneRecovery(m_ScenePath), Editor::SceneBackupChoice::Restore);
    ASSERT_TRUE(restore.OpenedFromBackup);
    ASSERT_TRUE(m_Controller.GetDocument()->OpenSceneRecovered(restore.ContentPathToOpen, restore.DocumentPath));
    ASSERT_TRUE(m_Controller.IsSceneBuildInProgress());
    m_Controller.DrainSceneBuild();
    ASSERT_FALSE(m_Controller.IsSceneBuildInProgress());
    EXPECT_TRUE(m_Controller.IsSceneDirty());
    m_Controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ false);
    EXPECT_TRUE(std::filesystem::exists(Editor::SceneBackupFolderFor(m_ScenePath)));
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_ScenePath).RecoveryPending());
}

// A save while the restored scene still loads writes the restored work to the scene file, so the scene stays saved
// when the load ends.
TEST_F(SceneBackupRestoredLoadTests, ASaveWhileARestoredSceneLoadsLeavesItSavedAfterTheLoad)
{
    ASSERT_NO_FATAL_FAILURE(OpenRestoredSceneHeldInItsBuild());
    const std::size_t restoredEntityCount = m_World.GetEntityCount();
    World before;
    ASSERT_TRUE(Scene::ReadSceneInto(before, m_ScenePath));
    ASSERT_EQ(before.GetEntityCount() + 1, restoredEntityCount) << "only the backup holds the added entity";

    ASSERT_TRUE(m_Controller.SaveActiveScene(nullptr));
    EXPECT_FALSE(m_Controller.IsSceneDirty()) << "the saved scene reads as unsaved while it loads";
    m_Controller.DrainSceneBuild();
    ASSERT_FALSE(m_Controller.IsSceneBuildInProgress());
    EXPECT_FALSE(m_Controller.IsSceneDirty()) << "the end of the load marked the saved scene unsaved";
    World saved;
    ASSERT_TRUE(Scene::ReadSceneInto(saved, m_ScenePath));
    EXPECT_EQ(saved.GetEntityCount(), restoredEntityCount) << "the save did not write the restored work";
}

// The restored state is the backup, so a change that comes while the scene still loads makes the backup older.
TEST_F(SceneBackupRestoredLoadTests, AChangeWhileARestoredSceneLoadsMakesItsBackupOlder)
{
    ASSERT_NO_FATAL_FAILURE(OpenRestoredSceneHeldInItsBuild());
    m_World.Create<Components::Transform>(Components::Transform{});
    m_Controller.MarkSceneDirty();
    m_Controller.DrainSceneBuild();
    ASSERT_FALSE(m_Controller.IsSceneBuildInProgress());

    m_Controller.GetDocument()->MarkBackupOlderAfterChanges();
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_ScenePath).OlderThanLastChanges);
}

// The unsaved mark belongs to the open scene, also while that scene still loads.
class SceneUnsavedMarkDuringALoadTests : public SceneBackupRestoredLoadTests
{
protected:
    void SetUp() override
    {
        SceneBackupRestoredLoadTests::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        m_Controller.GetDocument()->SetUndoRedoService(&m_History);
        World longLoad;
        AddAnUnresolvableModel(longLoad);
        ASSERT_TRUE(Scene::WriteSceneFile(longLoad, m_ScenePath));
    }

    void TearDown() override
    {
        if (Editor::SceneDocumentManager* document = m_Controller.GetDocument())
            document->SetUndoRedoService(nullptr);
        m_History.Clear();
        SceneBackupRestoredLoadTests::TearDown();
    }

    // Replaces the scene as an open does after its questions. The new scene still loads when this returns.
    void OpenTheLongLoad()
    {
        ASSERT_TRUE(m_Controller.GetDocument()->OpenSceneReplace(m_ScenePath));
        m_History.Clear();
        ASSERT_TRUE(m_Controller.IsSceneBuildInProgress()) << "the build ended in the open, so no test holds it";
    }

    Editor::UndoRedoService m_History;
};

// The person answered Don't Save for the closed scene. A quit or another open does not ask about its changes again.
TEST_F(SceneUnsavedMarkDuringALoadTests, TheChangesOfTheClosedSceneAreNotAskedAboutAgain)
{
    const std::filesystem::path next = m_Dir / "Next.scene";
    m_World.Create<Components::Transform>(Components::Transform{});
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, next));
    m_Controller.MarkSceneDirty();
    ASSERT_TRUE(m_Controller.IsSceneDirty());
    ASSERT_NO_FATAL_FAILURE(OpenTheLongLoad());
    EXPECT_FALSE(m_Controller.ClosingLosesWork()) << "a quit asks to save the scene that only loads";

    ASSERT_TRUE(m_Controller.RequestOpenScene(next, /*additive*/ false));
    m_Controller.Update(nullptr);
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "");
    EXPECT_EQ(m_Controller.GetActiveScenePath(), next);
}

// A drop on the Hierarchy marks the scene like this. The end of the load keeps the mark, so a quit asks, and autosave
// writes the change.
TEST_F(SceneUnsavedMarkDuringALoadTests, AChangeDuringTheLoadStaysUnsavedAfterIt)
{
    ASSERT_NO_FATAL_FAILURE(OpenTheLongLoad());
    m_World.Create<Components::Transform>(Components::Transform{});
    m_Controller.MarkSceneDirty();
    EXPECT_TRUE(m_Controller.ClosingLosesWork());

    m_Controller.DrainSceneBuild();
    ASSERT_FALSE(m_Controller.IsSceneBuildInProgress());
    EXPECT_TRUE(m_Controller.ClosingLosesWork()) << "a quit loses the change without a question";
    EXPECT_EQ(m_Controller.GetDocument()->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
}

// The editor ends the load before it records a step. It cannot while the device is lost, so a step can come before the
// end of the load.
TEST_F(SceneUnsavedMarkDuringALoadTests, TheUndoOfAStepDuringTheLoadLeavesASavedScene)
{
    for (const bool undoneDuringTheLoad : {true, false})
    {
        SCOPED_TRACE(undoneDuringTheLoad ? "undone during the load" : "undone after the load");
        ASSERT_NO_FATAL_FAILURE(OpenTheLongLoad());
        const ECS::EntityHandle placed = m_World.Create<Components::Transform>(Components::Transform{}).GetHandle();
        m_History.CommitAlreadyApplied(
            std::make_unique<Editor::SceneViewDropUndoCommand>(
                "Place", &m_World, &m_Notifications, std::vector<ECS::EntityHandle>{placed},
                std::vector<UI::Interaction::ItemId>{}, 0, std::vector<UI::Interaction::ItemId>{}, 0,
                Editor::SceneViewDropUndoCommand::ApplySelectionFn{}),
            Editor::WorldStructureNotifier(&m_Notifications, &m_World));
        EXPECT_TRUE(m_Controller.IsSceneDirty());
        if (undoneDuringTheLoad)
            m_History.Undo();
        m_Controller.DrainSceneBuild();
        ASSERT_FALSE(m_Controller.IsSceneBuildInProgress());
        if (!undoneDuringTheLoad)
        {
            EXPECT_TRUE(m_Controller.IsSceneDirty());
            m_History.Undo();
        }
        EXPECT_FALSE(m_Controller.IsSceneDirty());
    }
}

TEST_F(SceneUnsavedMarkDuringALoadTests, ALoadWithNoChangeEndsWithASavedScene)
{
    m_Controller.MarkSceneDirty();
    ASSERT_NO_FATAL_FAILURE(OpenTheLongLoad());
    m_Controller.DrainSceneBuild();
    ASSERT_FALSE(m_Controller.IsSceneBuildInProgress());
    EXPECT_FALSE(m_Controller.IsSceneDirty()) << "the end of the load marks the scene itself";
}

// The Editor's own checks run around a load, and nobody edits. The scene has an instance of a prefab whose file changes
// after the save, an asset that is missing, a subscene and a terrain. The prefab editor and the list of the missing
// assets listen as in the Editor.
class SceneMarkOfNoPersonTests : public SceneUnsavedMarkDuringALoadTests
{
protected:
    void SetUp() override
    {
        SceneUnsavedMarkDuringALoadTests::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        // The registration of the prefab editor keeps its channel for the rest of the process.
        static Editor::EditorChangeNotifications s_Changes;
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        Editor::RegisterPrefabEditor(s_Changes, nullptr, nullptr, {}, {});
        m_Controller.GetDocument()->SetChangeNotifications(&s_Changes);
        m_Context.World = &m_World;
        m_Context.Assets = &assets;
        m_Context.ChangeNotifications = &s_Changes;
        m_MissingAssets.Bind(&m_Context, &m_PreUiActions);

        std::filesystem::create_directories(AssetRootScratch());
        m_Prefab = (AssetRootScratch() / "Crate.prefab").lexically_normal();
        WriteBytes(m_Prefab, PrefabWithLid("Lid"));
        ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(m_Prefab).IsOk());
        // The engine keeps the prefab that an earlier test left at this path.
        Scene::RebuildPrefab(assets.ResolveAssetGuid(m_Prefab));
        const std::filesystem::path part = m_Dir / "Part.scene";
        World partWorld;
        partWorld.Create<Components::Transform>(Components::Transform{});
        ASSERT_TRUE(Scene::WriteSceneFile(partWorld, part));

        AddAnUnresolvableModel(m_World);
        MakeDirtyZone(m_World, GUID::Generate(), 1.0f);
        ASSERT_TRUE(Editor::PrefabService(assets).Place(m_World, m_Prefab, Components::Transform{}, {}).IsValid());
        ASSERT_TRUE(m_Controller.SaveActiveSceneAs(m_ScenePath, nullptr));
        std::ofstream(m_ScenePath, std::ios::binary | std::ios::app)
            << "\n[resource id=\"part\" path=\"" << PathToUtf8(part)
            << "\"]\n[subscene id=\"yard\" source=\"part\"]\nenabled = true\n";
    }

    void TearDown() override
    {
        m_MissingAssets.Bind(nullptr, nullptr);
        if (Editor::SceneDocumentManager* document = m_Controller.GetDocument())
            document->SetChangeNotifications(&m_Notifications);
        SceneUnsavedMarkDuringALoadTests::TearDown();
    }

    static std::string PrefabWithLid(const std::string& name)
    {
        return "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"lid\" parent=\"root\"]\nName.value = \"" + name
               + "\"\n";
    }

    // The instances whose lid has the name of the changed prefab.
    std::size_t CountChangedInstances()
    {
        std::size_t count = 0;
        m_World.Query<ECS::Read<Components::Name>>().Each(
            [&](ECS::EntityHandle, const Components::Name& name) { count += name.View() == "Top" ? 1 : 0; });
        return count;
    }

    // The file of the prefab changes while the scene loads, the file watcher reports it, and the load ends.
    void ChangeThePrefabAndEndTheLoad()
    {
        ASSERT_TRUE(m_Controller.IsSceneBuildInProgress());
        ASSERT_EQ(CountChangedInstances(), 0u);
        WriteBytes(m_Prefab, PrefabWithLid("Top"));
        Scene::RebuildPrefab(EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(m_Prefab));
        m_PreUiActions.FlushOnce();
        m_Controller.Update(nullptr);
        m_Controller.DrainSceneBuild();
        m_PreUiActions.FlushOnce();
        ASSERT_FALSE(m_Controller.IsSceneBuildInProgress());

        EXPECT_EQ(CountChangedInstances(), 1u) << "the change of the prefab did not reach the scene";
        EXPECT_GT(m_MissingAssets.GetMissingCount(), 0u) << "no asset of the scene is missing";
        std::size_t subscenes = 0;
        m_World.Query<ECS::Read<Components::SceneSubsceneInstance>>().IncludeDisabled().Each(
            [&](ECS::EntityHandle, const Components::SceneSubsceneInstance&) { ++subscenes; });
        EXPECT_EQ(subscenes, 1u);
        std::size_t zones = 0;
        m_World.Query<ECS::Read<Components::TerrainSculptZone>>().Each(
            [&](ECS::EntityHandle, const Components::TerrainSculptZone&) { ++zones; });
        EXPECT_EQ(zones, 1u);
    }

    std::filesystem::path m_Prefab;
    DeferredActionQueue m_PreUiActions;
    EditorContext m_Context{};
    MissingAssetTracker m_MissingAssets;
};

TEST_F(SceneMarkOfNoPersonTests, ALoadWithNobodyEditingEndsWithASavedScene)
{
    ASSERT_NO_FATAL_FAILURE(OpenTheLongLoad());
    ASSERT_NO_FATAL_FAILURE(ChangeThePrefabAndEndTheLoad());
    EXPECT_FALSE(m_Controller.IsSceneDirty()) << "the scene counts as changed right after its open";
}

TEST_F(SceneMarkOfNoPersonTests, ARestoredSceneStaysUnsavedAndItsBackupCurrent)
{
    ASSERT_NO_FATAL_FAILURE(OpenTheLongLoad());
    m_Controller.DrainSceneBuild();
    ASSERT_FALSE(m_Controller.IsSceneDirty());
    ASSERT_NO_FATAL_FAILURE(OpenTheBackupOfTheOpenScene());
    ASSERT_NO_FATAL_FAILURE(ChangeThePrefabAndEndTheLoad());
    EXPECT_TRUE(m_Controller.IsSceneDirty()) << "the restored work counts as saved";

    m_Controller.GetDocument()->MarkBackupOlderAfterChanges();
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_ScenePath).OlderThanLastChanges) << "the load counts as a change";
}
} // namespace
