#include <optional>
#include <gtest/gtest.h>

#include "../TerrainZoneTexelTestAccess.h"
#include "EditorChangeNotifications.h"
#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Settings/SettingsStore.h"
#include "EngineLogCapture.h"
#include "LogCapture.h"
#include "SceneBackupTestFolders.h"
#include "Editor/EditorPaths.h"
#include "Scene/SceneAutoSaveSettings.h"
#include "Scene/SceneBackupRecovery.h"

#include <algorithm>
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "Scene/SceneIO.h"
#include "ScopedEditorUserDataRoot.h"
#include "ScopedReadOnlyFile.h"
#include "Terrain/TerrainZonePayloadSaver.h"

#include "AssetCore/Asset.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "SharedHeadlessDevice.h"
#include "TerrainECS/Scene/TerrainSceneSchemas.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <cstdio>
#include <process.h>
#include <share.h>
#else
#include <unistd.h>
#endif

namespace
{
using namespace GameEngine;
using GameEngine::ECS::World;
using GameEngine::TerrainECS::TerrainService;
using GameEngine::TerrainECS::TerrainZonePayload;
using GameEngine::TerrainECS::ZonePayloadFormat;
using GameEngine::TestUtils::ScopedReadOnlyFile;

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
std::filesystem::path ProcessScratchRoot()
{
#if defined(_WIN32)
    const auto pid = static_cast<unsigned long>(_getpid());
#else
    const auto pid = static_cast<unsigned long>(getpid());
#endif
    return std::filesystem::temp_directory_path() /
           ("GameEngine_SceneBackupRecoveryTests_" + std::to_string(pid));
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

    void TearDown() override { RemoveScratch(); }

    // Removes the scratch folders and the backups that autosave keeps for them in the editor folder.
    void RemoveScratch() const
    {
        std::error_code ec;
        SceneBackupTests::RemoveBackupFoldersOfScratch(m_Dir);
        RemoveBackupFoldersOfProcessScratch();
        // A scene that the registry has a GUID for has its backup folder by that GUID.
        std::vector<std::string> sceneIds;
        for (const std::filesystem::path& root : {m_Dir, AssetRootScratch()})
        {
            for (auto it = std::filesystem::recursive_directory_iterator(root, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            {
                if (it->path().extension() != ".scene")
                    continue;
                std::filesystem::remove_all(Editor::SceneBackupFolderFor(it->path()), ec);
                sceneIds.push_back(Editor::SceneBackupIdentityFor(it->path()));
            }
            ec.clear();
        }
        RemoveMovedAsideFoldersOf(sceneIds);
        // The registry of the process keeps the GUID of each scratch file that a test registered, and a later test
        // reuses the path. Unregister after the backup folders go, because a folder is found by that GUID.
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

    // Removes the backup folders, moved-aside ones too, whose manifest records a file in a scratch folder of this
    // process.
    static void RemoveBackupFoldersOfProcessScratch()
    {
        const std::string scratchPath = PathToUtf8(ProcessScratchRoot().filename()) + "/";
        const std::filesystem::path backups = Editor::GetCurrentEditorProjectPaths().projectEditorRoot / "Backups";
        std::vector<std::filesystem::path> folders;
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(backups, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
        {
            if (it->path().filename() != "Manifest.json")
                continue;
            const std::vector<char> manifest = ReadAllBytes(it->path());
            if (std::string_view(manifest.data(), manifest.size()).find(scratchPath) != std::string_view::npos)
                folders.push_back(it->path().parent_path());
        }
        for (const std::filesystem::path& folder : folders)
            std::filesystem::remove_all(folder, ec);
    }

    // Removes the folders that a claim moved aside whose backup scene is the backup of one of `sceneIds`. Such a
    // folder can keep a manifest that does not read, so its manifest does not name the scratch folder.
    static void RemoveMovedAsideFoldersOf(const std::vector<std::string>& sceneIds)
    {
        const std::filesystem::path backups = Editor::GetCurrentEditorProjectPaths().projectEditorRoot / "Backups";
        std::vector<std::filesystem::path> folders;
        std::error_code ec;
        for (auto it = std::filesystem::directory_iterator(backups, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
        {
            if (it->path().extension() != ".orphan")
                continue;
            const std::string backupOf = Scene::ReadSceneBackupOf(it->path() / "Scene.backup.scene");
            if (std::ranges::find(sceneIds, backupOf) != sceneIds.end())
                folders.push_back(it->path());
        }
        for (const std::filesystem::path& folder : folders)
            std::filesystem::remove_all(folder, ec);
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
    EXPECT_EQ(Editor::FlushDirtyZonePayloads(s.world, s.scenePath, registry, svc,
                                             Editor::ZonePayloadFlushMode::BackupExistingOnly,
                                             &ledger),
              1u)
        << "fresh ledger: the dirty zone stages once";
    EXPECT_EQ(Editor::FlushDirtyZonePayloads(s.world, s.scenePath, registry, svc,
                                             Editor::ZonePayloadFlushMode::BackupExistingOnly,
                                             &ledger),
              0u)
        << "no stroke since -> idle tick re-stages nothing";

    Stroke(s.payloadGuid, 3.0f);
    EXPECT_EQ(Editor::FlushDirtyZonePayloads(s.world, s.scenePath, registry, svc,
                                             Editor::ZonePayloadFlushMode::BackupExistingOnly,
                                             &ledger),
              1u)
        << "a new stroke bumps DataVersion -> re-stages";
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

// A backup scene OLDER than the scene (pre-dating the last explicit Save) is
// stale and never offered.
TEST_F(SceneBackupRecoveryTests, ScanIgnoresBackupSceneOlderThanScene)
{
    CrashState s;
    MakeCrashState(s, "scan_stale");

    // Save: supersedes the staging and makes the scene newer than the backup.
    ASSERT_TRUE(s.doc.Save());

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    EXPECT_FALSE(scan.BackupSceneUsable) << "backup older than the scene is stale";
    EXPECT_TRUE(scan.StagedPayloads.empty());
    EXPECT_FALSE(scan.RecoveryPending());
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

    EXPECT_EQ(ReadAllBytes(s.stagedTzone), s.stagedBytesAtCrash)
        << "the staged file is the only copy of the recovered edits";
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.liveBytesAtSave) << "a refused promotion leaves the live payload as saved";
    EXPECT_EQ(ReadAllBytes(writableLive), writableStagedBytes) << "the writable payload is promoted";
    ASSERT_EQ(r.UnpromotedPayloads.size(), 1u) << "the resolution lists the refused payload, and only it";
    EXPECT_EQ(r.UnpromotedPayloads.front().filename(), s.stagedTzone.filename());
    const Editor::SceneRecoveryScan rescan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_EQ(rescan.StagedPayloads.size(), 1u);
    EXPECT_EQ(rescan.StagedPayloads.front().filename(), s.stagedTzone.filename())
        << "the next open finds the refused payload again";
}

// The prompt asks the first time. After a Restore that left payloads staged, it counts them, names
// their folder, states the fix and says what Discard deletes.
TEST_F(SceneBackupRecoveryTests, RecoveryPromptCountsThePayloadsARestoreLeftStaged)
{
    const std::filesystem::path scenePath = std::filesystem::path("Project") / "Level.scene";
    const std::filesystem::path zonesDir = Editor::SceneZonesFolderFor(scenePath);
    const std::filesystem::path stagedZone = Editor::StagedZonePayloadPathFor(scenePath, GUID::Generate(), zonesDir / "Zone_0_0.tzone");
    const std::filesystem::path stagedNeighbor = Editor::StagedZonePayloadPathFor(scenePath, GUID::Generate(), zonesDir / "Zone_0_1.tzone");
    const std::filesystem::path stagedHeights = Editor::StagedZonePayloadPathFor(scenePath, GUID::Generate(), zonesDir / "Planet.gepage");

    EXPECT_EQ(Editor::SceneRecoveryPromptText(scenePath, {}),
              "\"Level.scene\" has autosaved changes from a session that did not close cleanly.\n"
              "Restore them, or discard them and open the last saved version?");
    EXPECT_EQ(Editor::SceneRecoveryPromptText(scenePath, {stagedZone}),
              "The autosaved changes to 1 file in \"Level_Zones\" could not be restored. The log has the reason.\n"
              "If the file is read-only, make it writable, then choose Restore. "
              "Discard deletes the autosaved changes that were not restored.");
    EXPECT_EQ(Editor::SceneRecoveryPromptText(scenePath, {stagedZone, stagedNeighbor, stagedHeights}),
              "The autosaved changes to 3 files in \"Level_Zones\" could not be restored. The log has the reasons.\n"
              "If the files are read-only, make them writable, then choose Restore. "
              "Discard deletes the autosaved changes that were not restored.");
}

// Keeps other readers from opening a file for the scope, as a program that holds it does. Windows: a handle that
// shares nothing. Other platforms: no read permissions, which a user with every right ignores (Holds() is false).
class ScopedUnreadableFile
{
  public:
    explicit ScopedUnreadableFile(std::filesystem::path file) : m_File(std::move(file))
    {
#if defined(_WIN32)
        m_Handle = _wfsopen(m_File.c_str(), L"rb", _SH_DENYRW);
#else
        const auto allRead = std::filesystem::perms::owner_read | std::filesystem::perms::group_read
                             | std::filesystem::perms::others_read;
        std::filesystem::permissions(m_File, allRead, std::filesystem::perm_options::remove);
#endif
    }
    ~ScopedUnreadableFile()
    {
#if defined(_WIN32)
        if (m_Handle != nullptr)
            std::fclose(m_Handle);
#else
        std::error_code ignored;
        std::filesystem::permissions(m_File, std::filesystem::perms::owner_read, std::filesystem::perm_options::add,
                                     ignored);
#endif
    }
    ScopedUnreadableFile(const ScopedUnreadableFile&) = delete;
    ScopedUnreadableFile& operator=(const ScopedUnreadableFile&) = delete;

    bool Holds() const
    {
#if defined(_WIN32)
        if (m_Handle == nullptr)
            return false;
#endif
        return !std::ifstream(m_File, std::ios::binary).is_open();
    }

  private:
    std::filesystem::path m_File;
#if defined(_WIN32)
    std::FILE* m_Handle = nullptr;
#endif
};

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
    EXPECT_EQ(message->GetText(), Editor::SceneRecoveryPromptText(s.scenePath, {s.stagedTzone}));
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
    EXPECT_EQ(message->GetText(), Editor::SceneRecoveryPromptText(s.scenePath, {}));

    {
        const TestUtils::ScopedReadOnlyFile readOnly(s.liveTzone);
        ASSERT_TRUE(controller.RespondToActiveModal("restore", nullptr));
        controller.Update(nullptr);
    }
    ASSERT_EQ(controller.GetActiveModalKind(), "restoreBackup");
    EXPECT_EQ(message->GetText(), Editor::SceneRecoveryPromptText(s.scenePath, {s.stagedTzone}));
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
#endif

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

// Clean close (what SceneEditorController::CleanupBackupsForCleanClose runs on
// scene switch and quit): no backup litter survives — no staged payloads,
// no leftover atomic-write temps, no backup scene — so the next open of this
// scene sees no recovery prompt.
TEST_F(SceneBackupRecoveryTests, CleanCloseLeavesNoBackupLitter)
{
    CrashState s;
    MakeCrashState(s, "clean_close");

    // A crashed staging write can also leave the temporary sibling of a process that ended (99999999 is no pid).
    const std::filesystem::path stagedTemp = PathFromUtf8(PathToUtf8(s.stagedTzone) + ".99999999-1-1.tmp");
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
    stagedTemp += ".99999999-1-1.tmp";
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
    EXPECT_TRUE(Editor::IsSceneBackupOf(backupScene, s.scenePath));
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
    ASSERT_TRUE(Editor::IsSceneBackupOf(backupScene, s.scenePath));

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
    ASSERT_TRUE(Editor::IsSceneBackupOf(backupScene, s.scenePath));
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
    const std::filesystem::path backupScene = Editor::SceneBackupPathFor(s.scenePath);
    ASSERT_TRUE(Editor::IsSceneBackupOf(backupScene, s.scenePath));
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

    ASSERT_TRUE(s.doc.SaveAs(copiedScene));
    ASSERT_TRUE(std::filesystem::exists(s.liveTzone)) << "the scene still uses the zone file in the first folder";
    const std::vector<char> liveBytesAtSaveAs = ReadAllBytes(s.liveTzone);
    Stroke(s.payloadGuid, 3.0f);
    EXPECT_NE(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Failed); // the autosave tick

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(copiedScene);
    const Editor::SceneRecoveryResolution r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(r.UnpromotedPayloads.empty());
    EXPECT_EQ(ReadAllBytes(unusedCopy), unusedCopyBytes) << "a restore writes no file that the scene does not use";
    EXPECT_NE(ReadAllBytes(s.liveTzone), liveBytesAtSaveAs) << "the restore writes the zone file that the scene uses";
}

// A zone whose file is in another folder than the scene's zones folder is backed up, and a restore writes its file.
TEST_F(SceneBackupRecoveryTests, AZoneFileInAnotherFolderIsBackedUpAndRestoredOntoThatFile)
{
    m_SceneFolder = AssetRootScratch() / "Scenes" / "A";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    MakeCrashState(s, "Level");
    const std::filesystem::path otherScene = AssetRootScratch() / "Scenes" / "B" / "Level.scene";
    ASSERT_TRUE(s.doc.SaveAs(otherScene));
    const std::vector<char> liveBytesAtSaveAs = ReadAllBytes(s.liveTzone);
    Stroke(s.payloadGuid, 3.0f);
    ASSERT_EQ(s.doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written); // the autosave tick

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(otherScene);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u) << "the zone file in the first folder is backed up";
    const std::vector<char> stagedBytes = ReadAllBytes(scan.StagedPayloads.front());
    ASSERT_NE(stagedBytes, liveBytesAtSaveAs);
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
              "\"" + recorded + "\" is no longer in the project, and it has autosaved changes from a session that "
              "did not close cleanly.\nRestore them as a new scene at that path, or discard them?");
    EXPECT_TRUE(orphan->Scan.BackupSceneUsable);
    ASSERT_EQ(orphan->Scan.StagedPayloads.size(), 1u);
    // One notice for every failure: of the scene, of a zone, or of both.
    EXPECT_EQ(Editor::OrphanSceneBackupNotRestoredText(*orphan),
              "Not all autosaved changes for \"" + recorded + "\" could be restored. The log has the reason. What was "
              "not restored is kept, and the editor offers it again when you next open a scene.");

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
    EXPECT_EQ(message->GetText(), Editor::SceneRecoveryPromptText(s.scenePath, {}));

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
              "changes from a session that did not close cleanly.\nRestore writes them as a new scene in the same "
              "folder, at a free name, and does not change the new scene. Discard deletes them.");
    EXPECT_NE(ReadAllBytes(Editor::SceneBackupPathFor(gone.scenePath)), backupBytes)
        << "the new scene has a backup of its own";

    const std::vector<char> newSceneBytes = ReadAllBytes(gone.scenePath);
    const Editor::OrphanSceneBackupRestore restored = Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(restored.NotRestored.empty());
    EXPECT_EQ(restored.ScenePath, m_SceneFolder / "Level (Recovered).scene");
    EXPECT_EQ(ReadAllBytes(restored.ScenePath), backupBytes);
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
        EXPECT_FALSE(Editor::RecordSceneInBackupManifest(gone.scenePath, "writer"));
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

// A restore of a folder whose manifest does not read restores each staged zone that its name places through the
// registry, and the prompt names that zone file. It deletes the staged files that no live file is known for, and
// the folder goes.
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
    EXPECT_NE(Editor::OrphanSceneBackupPromptText(*orphan).find(
                  "\nRestore also replaces these files in the project's assets: \"" + scratch + "/Unread/"
                  + PathToUtf8(Editor::SceneZonesFolderFor(gone.scenePath).filename()) + "/"
                  + PathToUtf8(gone.liveTzone.filename()) + "\"."),
              std::string::npos)
        << Editor::OrphanSceneBackupPromptText(*orphan);

    const Editor::OrphanSceneBackupRestore restored =
        Editor::ResolveOrphanSceneBackup(*orphan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(restored.NotRestored.empty());
    EXPECT_EQ(ReadAllBytes(gone.liveTzone), gone.stagedBytesAtCrash) << "the zone changes are restored";
    EXPECT_FALSE(std::filesystem::exists(orphan->Scan.Folder)) << "the folder goes";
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
              "changes from a session that did not close cleanly.\nRestore writes them as a new scene in the same "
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
    EXPECT_EQ(ReadAllBytes(m_SceneFolder / "Level (Recovered).scene"), backupBytes);
    EXPECT_EQ(ReadAllBytes(gone.liveTzone), gone.stagedBytesAtCrash);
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

    EXPECT_EQ(ReadAllBytes(m_SceneFolder / "Level (Recovered 2).scene"), backupBytes);
    EXPECT_EQ(ReadAllBytes(m_SceneFolder / "Level (Recovered).scene"), recoveredBytes);
    EXPECT_EQ(ReadAllBytes(s.scenePath), takenBytes);
    EXPECT_EQ(FindOrphan(Editor::ScanForOrphanSceneBackups(), recorded), nullptr);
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
    const std::string prompt = Editor::SceneRecoveryPromptText(s.scenePath, {});
    EXPECT_NE(prompt.find(named), std::string::npos) << prompt;
    EXPECT_NE(prompt.find(PathToUtf8(s.liveTzone.filename()) + "\"."), std::string::npos) << prompt;
}

// A manifest entry whose GUID the registry does not list names a live file in the assets. The prompt names that
// file when a file is there, and a restore replaces no such file that the prompt did not name.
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

    EXPECT_EQ(Editor::SceneRecoveryPromptText(s.scenePath, {}),
              "\"Level.scene\" has autosaved changes from a session that did not close cleanly.\n"
              "Restore them, or discard them and open the last saved version?\n"
              "Restore also replaces these files in the project's assets: \""
                  + scratch + "/Other_Zones/Named.tzone\".");
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_EQ(scan.StagedPayloads.size(), 3u);
    WriteBytes(unnamed, "a file made after the prompt");
    const Editor::SceneRecoveryResolution r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(r.UnpromotedPayloads, std::vector<std::filesystem::path>{folder / unnamedKey});
    const std::vector<char> unnamedBytes = ReadAllBytes(unnamed);
    EXPECT_EQ(std::string(unnamedBytes.begin(), unnamedBytes.end()), "a file made after the prompt");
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

    EXPECT_EQ(Editor::SceneRecoveryPromptText(s.scenePath, {}),
              "\"Level.scene\" has autosaved changes from a session that did not close cleanly.\n"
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
    EXPECT_TRUE(Editor::PromoteStagedZonePayloads(scan).empty());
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
    WriteBytes(folder / "Manifest.json.99999999-1-1.tmp", "{");
    WriteBytes(folder / "Scene.backup.scene.99999999-1-2.tmp", "[scene");
    WriteBytes(folder / (GUID::Generate().ToString() + ".tzone.backup.99999999-1-3.tmp"), "half a payload");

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
    EXPECT_TRUE(Editor::PromoteStagedZonePayloads(scan).empty());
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
    EXPECT_TRUE(Editor::IsSceneBackupOf(Editor::SceneBackupPathFor(north), north));
    EXPECT_TRUE(Editor::IsSceneBackupOf(Editor::SceneBackupPathFor(south), south));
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
    EXPECT_TRUE(Editor::PromoteStagedZonePayloads(scan).empty());
    EXPECT_EQ(ReadAllBytes(s.liveTzone), s.stagedBytesAtCrash);
}

// The registry can spell a zone's file in another letter case than the disk does. The recovery still finds the
// zone's backup and restores it.
TEST_F(SceneBackupRecoveryTests, AZoneWhoseRegistryPathHasAnotherLetterCaseIsBackedUpWhereTheRecoveryLooks)
{
    m_SceneFolder = AssetRootScratch() / "Scenes";
    std::filesystem::create_directories(m_SceneFolder);
    CrashState s;
    ASSERT_NO_FATAL_FAILURE(MakeCrashState(s, "Level"));
    AssetMetadata meta{};
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(s.payloadGuid, meta));
    if (PathToUtf8(meta.Path) == PathToUtf8(s.liveTzone))
        GTEST_SKIP() << "The registry keeps the disk's spelling on this file system: "
                     << PathToUtf8(meta.Path);

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(s.scenePath);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    EXPECT_EQ(ReadAllBytes(scan.StagedPayloads[0]), s.stagedBytesAtCrash);
    const Editor::SceneRecoveryResolution r = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(r.UnpromotedPayloads.empty());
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
    EXPECT_TRUE(Editor::IsSceneBackupOf(backup, scenePath));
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
    EXPECT_TRUE(Editor::IsSceneBackupOf(neighbor, scenePath));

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
    EXPECT_TRUE(Editor::IsSceneBackupOf(backup, scenePath)) << "the tick read the preferences file";

    std::error_code ec;
    std::filesystem::remove(backup, ec);
    controller.SetAutoSaveEnabled(false);
    doc->MarkDirty();
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_FALSE(std::filesystem::exists(backup)) << "autosave ran after the settings page switched it off";

    controller.SetAutoSaveEnabled(true);
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_TRUE(Editor::IsSceneBackupOf(backup, scenePath)) << "autosave did not resume when switched on again";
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
    const std::string text = Editor::SceneBackupWriteFailedText(scenePath);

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
    EXPECT_TRUE(Editor::IsSceneBackupOf(Editor::SceneBackupPathFor(scenePath), scenePath));

    std::filesystem::remove_all(folder);
    WriteBytes(folder, "not a folder\n");
    controller.TickAutoSave(kOneAutoSaveTickSeconds, /*inhibitWhileNotEditing*/ false);
    EXPECT_EQ(controller.GetActiveModalKind(), "notice");
    std::filesystem::remove(folder);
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

// Enables the engine's rendering loop against a stack RenderServices and disables it on every exit,
// so an early ASSERT never leaves EngineCore pointing at a destroyed RenderServices.
class ScopedRenderingLoop
{
  public:
    explicit ScopedRenderingLoop(Engine::Renderer::RenderServices& renderServices)
        : m_Enabled(EngineCore::GetInstance().EnableRenderingLoop(&renderServices))
    {
    }

    ~ScopedRenderingLoop() { Disable(); }

    ScopedRenderingLoop(const ScopedRenderingLoop&) = delete;
    ScopedRenderingLoop& operator=(const ScopedRenderingLoop&) = delete;

    bool IsEnabled() const { return m_Enabled; }

    void Disable()
    {
        if (!m_Enabled)
            return;
        EngineCore::GetInstance().DisableRenderingLoop();
        m_Enabled = false;
    }

  private:
    bool m_Enabled = false;
};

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
    ScopedRenderingLoop renderingLoop(renderServices);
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
    ScopedRenderingLoop renderingLoop(renderServices);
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

    // Saves the scene, writes its autosave backup and opens the backup as the restore choice does. The build of the
    // restored scene is still running when this returns.
    void OpenRestoredSceneHeldInItsBuild()
    {
        Components::MeshRenderer renderer{};
        const uint8_t kUnresolvableModelGuid[16] = {0xEE, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                                    0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
        renderer.modelAssetGuid.Set(GUID::FromBytes(kUnresolvableModelGuid));
        m_World.Create<Components::MeshRenderer>(renderer);
        ASSERT_TRUE(m_Controller.SaveActiveSceneAs(m_ScenePath, nullptr));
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
} // namespace
