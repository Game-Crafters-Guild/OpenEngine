#include <gtest/gtest.h>

#include "../TerrainZoneTexelTestAccess.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/ScenePayloadRoot.h"
#include "Scene/SceneDocumentManager.h"
#include "Types/PathUtils.h"
#include "Terrain/TerrainZonePayloadSaver.h"

#include "AssetCore/Asset.h"
#include "AssetCore/GUID.h"
#include "AssetCore/PathNormalization.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "FileSystem/FileSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"

#include "SceneBackupTestFolders.h"
#include "ScopedDeepTempDir.h"
#include "TestTempDir.h"
#include "ZoneFileReport.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace
{
using namespace GameEngine;
using GameEngine::ECS::World;
using GameEngine::TerrainECS::TerrainService;
using GameEngine::TerrainECS::TerrainZonePayload;
using GameEngine::TerrainECS::ZonePayloadFormat;

// SceneDocumentManager::SaveBackupCopy stages dirty zone payloads as `.tzone.backup` in the editor folder and
// never writes the live .tzone: only Save does. The writes are atomic (temporary file, then rename), and the
// timer never mints or swaps the reference of an unsaved zone.
class SceneBackupZonePayloadFlushTests : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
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
    }

    void SetUp() override
    {
        if (!TerrainService::IsInitialized())
            TerrainService::Initialize();
        m_Dir = TestUtils::MakeUniqueTempDirectory("GameEngine_SceneBackupZonePayloadFlushTests");
        std::error_code ec;
        std::filesystem::create_directories(m_Dir, ec);
    }

    // Removes the scratch folder and the backups that autosave keeps for its scenes in the editor folder.
    void TearDown() override
    {
        // The service outlives a test. Strokes that stay there are unsaved work for the next test class.
        TerrainService::Shutdown();
        TerrainService::Initialize();
        std::error_code ec;
        for (auto it = std::filesystem::directory_iterator(m_Dir, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
        {
            if (it->path().extension() == ".scene")
                std::filesystem::remove_all(Editor::SceneBackupFolderFor(it->path()), ec);
        }
        ec.clear();
        SceneBackupTests::RemoveBackupFoldersOfScratch(m_Dir);
        std::filesystem::remove_all(m_Dir, ec);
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

    // Make `guid` resolve to an existing .tzone under the scene's companion folder,
    // without going through Save (so the backup path sees it as file-backed).
    std::filesystem::path RegisterFileBackedZone(const GUID& guid, const std::string& sceneStem)
    {
        const std::filesystem::path zonesDir = m_Dir / (sceneStem + "_Zones");
        std::error_code ec;
        std::filesystem::create_directories(zonesDir, ec);
        const std::filesystem::path tzone = zonesDir / (guid.ToString() + ".tzone");
        AssetMetadata meta{};
        meta.Guid = guid;
        meta.Path = tzone;
        EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetMetadata(meta);
        return tzone;
    }

    static uint32_t SaveZones(World& world, const std::filesystem::path& scenePath)
    {
        return Editor::FlushDirtyZonePayloads(world, Editor::ScenePayloadRoot(scenePath, scenePath, {}),
                                              EngineCore::GetInstance().GetAssetManager().GetRegistry(),
                                              TerrainService::Get(), Editor::ZonePayloadFlushMode::SaveMintAndSwap);
    }

    // A brush stroke that sets the first texel of the payload.
    static void Stroke(const GUID& guid, float32 offset)
    {
        TerrainService::Get().EditZoneTexels(guid)->Offset(0, 0) = offset;
        TerrainService::Get().NotifyZonePayloadEdited(guid, 0, 0, 1, 1);
    }

    static void ExpectUnsavedOffset(const GUID& guid, float32 offset)
    {
        const TerrainZonePayload* payload = TerrainService::Get().GetZonePayload(guid);
        ASSERT_NE(payload, nullptr) << "the report of the save dropped the payload";
        EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*payload, 0), offset);
        EXPECT_TRUE(payload->NeedsSave) << "the next save writes the change";
    }

    std::filesystem::path m_Dir;
};

// A backup stages each dirty payload in the backup folder, also one that no save wrote. The live .tzone paths are
// untouched and no zone changes its reference. NeedsSave stays set: the next explicit Save must write the live bytes.
TEST_F(SceneBackupZonePayloadFlushTests, ABackupStagesAZoneWithAFileAndAZoneThatNoSaveWrote)
{
    auto& svc = TerrainService::Get();
    World world;

    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const std::filesystem::path scenePath = m_Dir / "backup.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath)); // establishes the scene path (empty world)

    // Zone A is already file-backed; zone B was created since the last Save.
    const GUID gA = GUID::Generate();
    const GUID gB = GUID::Generate();
    const std::filesystem::path aTzone = RegisterFileBackedZone(gA, PathToUtf8(scenePath.stem()));
    MakeDirtyZone(world, gA, 1.0f);
    const ECS::EntityHandle zoneB = MakeDirtyZone(world, gB, 2.0f);
    ASSERT_TRUE(svc.GetZonePayload(gA)->NeedsSave);
    ASSERT_TRUE(svc.GetZonePayload(gB)->NeedsSave);

    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);

    const std::filesystem::path aStaged = Editor::StagedZonePayloadPathFor(scenePath, gA, aTzone);
    EXPECT_TRUE(std::filesystem::exists(aStaged)) << "backup stages the file-backed zone backup-side";
    EXPECT_FALSE(std::filesystem::exists(aTzone))
        << "the live .tzone is written ONLY by explicit Save — the timer must not touch it";
    EXPECT_TRUE(svc.GetZonePayload(gA)->NeedsSave)
        << "staging must not clear NeedsSave: the next explicit Save still owns the live write";
    EXPECT_TRUE(svc.GetZonePayload(gB)->NeedsSave) << "a backup is not a save";
    EXPECT_EQ(world.GetComponent<Components::TerrainSculptZone>(zoneB)->PayloadRef.ToGuid(), gB)
        << "the timer changed the scene";
    const std::vector<std::filesystem::path> live = Editor::ScanForSceneRecovery(scenePath).LivePayloads;
    EXPECT_EQ(live.size(), 2u) << "zone B has no staged copy";
    for (const std::filesystem::path& file : live)
        EXPECT_FALSE(std::filesystem::exists(file)) << "the timer made a live file";
}

// One backup tick stages every dirty file-backed zone, and the scene's recovery scan offers each of them.
TEST_F(SceneBackupZonePayloadFlushTests, OneBackupStagesTwoZonesAndTheScanOffersBoth)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const std::filesystem::path scenePath = m_Dir / "two_zones.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const GUID gA = GUID::Generate();
    const GUID gB = GUID::Generate();
    const std::filesystem::path aTzone = RegisterFileBackedZone(gA, PathToUtf8(scenePath.stem()));
    const std::filesystem::path bTzone = RegisterFileBackedZone(gB, PathToUtf8(scenePath.stem()));
    MakeDirtyZone(world, gA, 1.0f);
    MakeDirtyZone(world, gB, 2.0f);

    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);

    EXPECT_TRUE(std::filesystem::exists(Editor::StagedZonePayloadPathFor(scenePath, gA, aTzone)));
    EXPECT_TRUE(std::filesystem::exists(Editor::StagedZonePayloadPathFor(scenePath, gB, bTzone)));
    EXPECT_EQ(Editor::ScanForSceneRecovery(scenePath).StagedPayloads.size(), 2u);
}

// At the saver: StageBackup stages an unsaved zone once and keeps it unsaved; SaveMintAndSwap mints it.
// Quiescence: once flushed (clean), a re-run writes nothing.
TEST_F(SceneBackupZonePayloadFlushTests, SaveMintsUnsavedZoneBackupStagesItAndBothQuiesce)
{
    auto& svc = TerrainService::Get();
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    World world;
    const GUID guid = GUID::Generate();
    MakeDirtyZone(world, guid, 3.0f);

    const std::filesystem::path scenePath = m_Dir / "mint.scene";
    Editor::ZonePayloadStagingLedger ledger;
    const auto backup = [&]
    {
        return Editor::FlushDirtyZonePayloads(world, Editor::ScenePayloadRoot(scenePath, scenePath, {}), registry, svc,
                                              Editor::ZonePayloadFlushMode::StageBackup, &ledger);
    };
    EXPECT_EQ(backup(), 1u);
    EXPECT_EQ(backup(), 0u) << "the same strokes are staged once";
    EXPECT_TRUE(svc.GetZonePayload(guid)->NeedsSave) << "a backup is not a save";

    // Save mints it and clears NeedsSave (F6: on this path the ref may swap to the
    // file-derived GUID — the quiescence below re-queries the world either way).
    EXPECT_EQ(Editor::FlushDirtyZonePayloads(world, Editor::ScenePayloadRoot(scenePath, scenePath, {}),
                                             registry, svc, Editor::ZonePayloadFlushMode::SaveMintAndSwap),
              1u)
        << "save mints the .tzone";

    // No strokes since -> a re-run writes nothing.
    EXPECT_EQ(Editor::FlushDirtyZonePayloads(world, Editor::ScenePayloadRoot(scenePath, scenePath, {}),
                                             registry, svc, Editor::ZonePayloadFlushMode::SaveMintAndSwap),
              0u)
        << "quiescent: no stroke -> no write";
}

// A save makes the zones folder of a scene whose zones folder path is too long for a plain Windows folder path, and
// writes the new zone's payload in it.
TEST_F(SceneBackupZonePayloadFlushTests, SaveMintsAZoneOfASceneInADeepFolder)
{
    const TestUtils::ScopedDeepTempDir deep("ge_deep_zones");
    const std::filesystem::path sceneFolder = TestUtils::FolderOfLength(deep.Path(), 240);
    std::error_code ec;
    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(sceneFolder), ec);
    const std::filesystem::path scenePath = sceneFolder / "deep.scene";
    World world;
    const GUID guid = GUID::Generate();
    MakeDirtyZone(world, guid, 3.0f);
    const std::filesystem::path live = Editor::SceneZonesFolderFor(scenePath) / (guid.ToString() + ".tzone");
    ASSERT_GE(live.native().size(), SceneBackupTests::kPlainPathLimit) << PathToUtf8(live);

    EXPECT_EQ(Editor::FlushDirtyZonePayloads(world, Editor::ScenePayloadRoot(scenePath, scenePath, {}),
                                             EngineCore::GetInstance().GetAssetManager().GetRegistry(),
                                             TerrainService::Get(), Editor::ZonePayloadFlushMode::SaveMintAndSwap),
              1u);
    EXPECT_TRUE(SceneBackupTests::IsOnDisk(live)) << "the save writes the new zone's payload";
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(live);
}

// A save of a new zone of a scene in a folder that passes the 260 characters of a plain Windows path points the zone
// at its payload file, so the next load finds the payload.
TEST_F(SceneBackupZonePayloadFlushTests, ASavedZoneOfASceneInADeepFolderRefersToItsFile)
{
    const TestUtils::ScopedDeepTempDir deep("ge_deep_zones");
    const std::filesystem::path sceneFolder = TestUtils::FolderOfLength(deep.Path(), 240);
    std::error_code ec;
    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(sceneFolder), ec);
    const std::filesystem::path scenePath = sceneFolder / "deep.scene";
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    World world;
    const GUID minted = GUID::Generate();
    const ECS::EntityHandle zone = MakeDirtyZone(world, minted, 3.0f);
    const std::filesystem::path live = Editor::SceneZonesFolderFor(scenePath) / (minted.ToString() + ".tzone");

    ASSERT_EQ(Editor::FlushDirtyZonePayloads(world, Editor::ScenePayloadRoot(scenePath, scenePath, {}), registry,
                                             TerrainService::Get(), Editor::ZonePayloadFlushMode::SaveMintAndSwap),
              1u);
    const GUID referenced = world.GetComponent<Components::TerrainSculptZone>(zone)->PayloadRef.ToGuid();
    AssetMetadata meta{};
    ASSERT_TRUE(registry.TryGetAssetMetadata(referenced, meta)) << "the zone keeps a GUID that no file has";
    EXPECT_EQ(AssetPaths::NormalizeForRegistryKey(meta.Path), AssetPaths::NormalizeForRegistryKey(live));
    TerrainService::Get().ClearZonePayloads();
    EXPECT_NE(TerrainService::Get().ResolveZonePayload(referenced), nullptr) << "the next load finds no payload";
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(live);
}

// F1: an interrupted write (temp written, rename never happened) leaves the last good
// .tzone intact. The atomic temp+rename guarantees the committed file is never the one
// being truncated, so a hard-kill mid-write cannot zero the last save.
TEST_F(SceneBackupZonePayloadFlushTests, InterruptedWritePreservesLastGoodBytes)
{
    auto& svc = TerrainService::Get();
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    World world;
    const GUID guid = GUID::Generate();
    const std::filesystem::path tzone = RegisterFileBackedZone(guid, "interrupt");

    // Write the known-good payload (fill 5.0) through the atomic live-write path
    // (file-backed, so Save overwrites in place without minting).
    MakeDirtyZone(world, guid, 5.0f);
    const std::filesystem::path scenePath = m_Dir / "interrupt.scene";
    ASSERT_EQ(Editor::FlushDirtyZonePayloads(world, Editor::ScenePayloadRoot(scenePath, scenePath, {}),
                                             registry, svc, Editor::ZonePayloadFlushMode::SaveMintAndSwap),
              1u);
    ASSERT_TRUE(std::filesystem::exists(tzone));

    // Simulate a crash mid-write: a temp exists with garbage, but the rename never ran.
    {
        std::ofstream tmp(PathFromUtf8(PathToUtf8(tzone) + ".ge-99999999-1-1.tmp"), std::ios::binary | std::ios::trunc);
        const char garbage[] = {0x00, 0x01, 0x02, 0x03};
        tmp.write(garbage, sizeof(garbage));
    }

    // The committed file still decodes to the last good payload.
    std::ifstream in(tzone, std::ios::binary);
    std::vector<uint8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    TerrainZonePayload decoded;
    ASSERT_TRUE(TerrainECS::DecodeZonePayload(bytes.data(), bytes.size(), decoded));
    ASSERT_NE(TerrainECS::ZoneTexelTestAccess::Table(decoded), nullptr);
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(decoded, 0), 5.0f) << "interrupted write did not corrupt the last save";
}

// The watcher reports the editor's own save a moment after it, so a stroke can come before the report.
TEST_F(SceneBackupZonePayloadFlushTests, AStrokeAfterASaveStaysWhenTheSaveIsReported)
{
    auto& svc = TerrainService::Get();
    World world;
    const GUID guid = GUID::Generate();
    RegisterFileBackedZone(guid, "stroke");
    MakeDirtyZone(world, guid, 2.0f);
    ASSERT_EQ(SaveZones(world, m_Dir / "stroke.scene"), 1u);
    ASSERT_FALSE(svc.GetZonePayload(guid)->NeedsSave);

    Stroke(guid, 3.0f);
    TestUtils::ReportZoneFile(world, guid);
    ExpectUnsavedOffset(guid, 3.0f);
}

// The first save of a zone gives the payload the GUID of its new file, and the report names that GUID.
TEST_F(SceneBackupZonePayloadFlushTests, AStrokeAfterTheFirstSaveOfAZoneStays)
{
    World world;
    const GUID unsaved = GUID::Generate();
    const ECS::EntityHandle zone = MakeDirtyZone(world, unsaved, 2.0f);
    ASSERT_EQ(SaveZones(world, m_Dir / "first.scene"), 1u);
    const GUID saved = world.GetComponent<Components::TerrainSculptZone>(zone)->PayloadRef.ToGuid();
    ASSERT_NE(saved, unsaved);

    Stroke(saved, 3.0f);
    TestUtils::ReportZoneFile(world, saved);
    ExpectUnsavedOffset(saved, 3.0f);
}

// An undo puts back a payload from before the save.
TEST_F(SceneBackupZonePayloadFlushTests, AnUndoAfterASaveStaysWhenTheSaveIsReported)
{
    auto& svc = TerrainService::Get();
    World world;
    const GUID guid = GUID::Generate();
    RegisterFileBackedZone(guid, "undo");
    MakeDirtyZone(world, guid, 1.0f);
    TerrainZonePayload before = *svc.GetZonePayload(guid);
    Stroke(guid, 2.0f);
    ASSERT_EQ(SaveZones(world, m_Dir / "undo.scene"), 1u);

    svc.SetZonePayload(guid, std::move(before));
    TestUtils::ReportZoneFile(world, guid);
    ExpectUnsavedOffset(guid, 1.0f);
}

// The note of a save covers only the file that the save wrote: a file that replaced it is read again.
TEST_F(SceneBackupZonePayloadFlushTests, AFileThatReplacedTheSavedOneDropsThePayload)
{
    auto& svc = TerrainService::Get();
    World world;
    const GUID guid = GUID::Generate();
    const std::filesystem::path tzone = RegisterFileBackedZone(guid, "replaced");
    MakeDirtyZone(world, guid, 2.0f);
    ASSERT_EQ(SaveZones(world, m_Dir / "replaced.scene"), 1u);

    TerrainZonePayload other;
    other.Allocate(ZonePayloadFormat::SculptOffsetR32F, 8, 8);
    TestZoneTexels::Fill<float32>(other, 7.0f);
    const std::vector<uint8> bytes = TerrainECS::EncodeZonePayload(other);
    ASSERT_TRUE(FileSystem::ReplaceFileContents(tzone, {reinterpret_cast<const char*>(bytes.data()), bytes.size()}));
    TestUtils::ReportZoneFile(world, guid);

    const TerrainZonePayload* payload = svc.ResolveZonePayload(guid);
    ASSERT_NE(payload, nullptr);
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*payload, 0), 7.0f);
}
} // namespace
