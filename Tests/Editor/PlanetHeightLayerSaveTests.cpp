#include <gtest/gtest.h>

#include "EditorChangeNotifications.h"
#include "Scene/SceneBackupRecovery.h"
#include "Types/PathUtils.h"
#include "Terrain/Planet/PlanetHeightLayerSaver.h"
#include "Terrain/TerrainZonePayloadSaver.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "PageStreaming/Height/HeightLayerStore.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "TerrainECS/Planet/PlanetPageRequester.h"
#include "TerrainECS/Planet/PlanetSculptDab.h"
#include "TerrainECS/TerrainService.h"

#include "EngineLogCapture.h"
#include "SceneBackupTestFolders.h"
#include "TestTempDir.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace GameEngine;
using GameEngine::ECS::World;
using GameEngine::TerrainECS::TerrainService;

constexpr uint32 kFaceSamples = 1025;
constexpr float32 kTexel = 1.0f; // meters, the level-0 texel of a terrain at one sample a meter

constexpr std::string_view kPlanetName = "Planet P-Sculpt";

// True when one of `lines` holds every one of `parts`.
bool OneLineHoldsAll(const std::vector<std::string>& lines, std::initializer_list<std::string_view> parts)
{
    for (const std::string& line : lines)
        if (std::all_of(parts.begin(), parts.end(),
                        [&line](std::string_view part) { return line.find(part) != std::string::npos; }))
            return true;
    return false;
}

// A page the layer adds to: its address and what it composes over a zero base page, the bytes the
// page upload reads.
struct ComposedPage
{
    PageStreaming::PageAddress Address;
    std::vector<float32> Samples;

    bool operator==(const ComposedPage&) const = default;
};

// Every page of every level the layer adds to.
std::vector<ComposedPage> EveryPage(const PageStreaming::HeightPageLayer& layer)
{
    std::vector<ComposedPage> pages;
    std::vector<float32> samples(PageStreaming::kPageSampleCount);
    const std::span<const PageStreaming::PageStoreLevel> levels = layer.Levels();
    for (uint8 face = 0; face < layer.FaceCount(); ++face)
        for (uint8 level = 0; level < levels.size(); ++level)
            for (uint32 z = 0; z < levels[level].PagesZ; ++z)
                for (uint32 x = 0; x < levels[level].PagesX; ++x)
                {
                    const PageStreaming::PageAddress address{face, level, x, z};
                    std::fill(samples.begin(), samples.end(), 0.0f);
                    if (layer.ApplyToPage(address, samples))
                        pages.push_back(ComposedPage{address, samples});
                }
    EXPECT_FALSE(pages.empty()) << "the layer adds to no page";
    return pages;
}

// Writes one meter over a 4 x 4 sample rect of face 0 of the modifier layer `layer`.
void WriteOneModifierRect(PageStreaming::HeightPageLayer& layer, std::vector<PageStreaming::PageFaceRect>& changed)
{
    const PageStreaming::PageSampleRect rect{100u, 100u, 103u, 103u};
    layer.WriteLevel0(0u, rect, std::vector<float32>(static_cast<size_t>(rect.Width()) * rect.Height(), 1.0f));
    changed.push_back(PageStreaming::PageFaceRect{0u, rect});
}

// Expects that the record of the last layer change of planet `planet` starts at version 0 (no layer) and
// holds every level-0 sample that the planet's layers hold on each face.
void ExpectTheChangeHoldsEveryLayerSample(ECS::EntityHandle planet, std::string_view change)
{
    const TerrainService::PlanetPageOverlay* overlay = TerrainService::Get().FindPlanetPageOverlay(planet);
    ASSERT_NE(overlay, nullptr) << change;
    EXPECT_EQ(overlay->ChangedSince, 0u) << change;
    bool held = false;
    for (const PageStreaming::HeightPageLayer* layer : {overlay->Layer.get(), overlay->Modifiers.get()})
        for (uint8 face = 0; layer && face < layer->FaceCount(); ++face)
        {
            const std::optional<PageStreaming::PageSampleRect>& extent = layer->Extent(face);
            if (!extent)
                continue;
            held = true;
            const std::optional<PageStreaming::PageSampleRect>& changed = overlay->Changed[face];
            ASSERT_TRUE(changed.has_value()) << change << ": face " << static_cast<uint32>(face)
                                             << " holds layer samples and the record holds no change there";
            EXPECT_TRUE(changed->Contains(extent->MinX, extent->MinZ) && changed->Contains(extent->MaxX, extent->MaxZ))
                << change << ": face " << static_cast<uint32>(face) << " holds layer samples outside the record";
        }
    EXPECT_TRUE(held) << change << ": the planet's layers hold no sample";
}

// FlushPlanetHeightLayer keeps the zones' contract for the planet's sculpt: Save mints
// <sceneStem>_Zones/<guid>.gepage, swaps Terrain.HeightLayerGuid to the file's GUID and quiesces; a
// backup stages an existing file in the scene's backup folder, and recovery promotes it.
class PlanetHeightLayerSaveTests : public ::testing::Test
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
        // A fresh service per test: the planet layers are service state.
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
        m_Dir = TestUtils::MakeUniqueTempDirectory("GameEngine_PlanetHeightLayerSaveTests");
    }

    // Removes the scratch folder, its registry rows and the backups that autosave keeps for its scenes
    // in the editor folder.
    void TearDown() override
    {
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(m_Dir, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
        {
            if (it->path().extension() == ".scene")
                std::filesystem::remove_all(Editor::SceneBackupFolderFor(it->path()), ec);
        }
        ec.clear();
        SceneBackupTests::RemoveBackupFoldersOfScratch(m_Dir);
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        for (auto it = std::filesystem::recursive_directory_iterator(m_Dir, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
        {
            if (!assets.GetRegistry().GetAssetGUID(it->path()).IsNull())
                assets.UnregisterAssetPath(it->path());
        }
        ec.clear();
        std::filesystem::remove_all(m_Dir, ec);
    }

    // An active spherical planet with one sculpt dab.
    ECS::EntityHandle MakeSculptedPlanet(World& world)
    {
        const ECS::EntityHandle entity = world.CreateEntity();
        Components::Terrain terrain{};
        terrain.Domain = Components::TerrainDomain::Spherical;
        terrain.PlanetRadius = 2000.0f;
        // FindActiveTerrainEntity (the saver's resolver) needs a provisioned terrain.
        terrain.TerrainDataGeneration = 1;
        world.AddComponentImmediate(entity, Components::Transform{});
        world.AddComponentImmediate(entity, terrain);
        Dab(entity, {0.2f, 1.0f, 0.1f}, 2.0f);
        EXPECT_TRUE(TerrainService::Get().PlanetHeightLayerNeedsSave(entity));
        return entity;
    }

    static void Dab(ECS::EntityHandle planet, const Mathematics::Vector3& center, float32 amplitude)
    {
        TerrainService::Get().ApplyPlanetSculptDab(planet, kFaceSamples,
                                                   TerrainECS::PlanetSculptDab(center, 0.05f, amplitude));
    }

    static uint32 Flush(World& world, const std::filesystem::path& scenePath, Editor::ZonePayloadFlushMode mode,
                        Editor::ZonePayloadStagingLedger* ledger = nullptr,
                        Editor::EditorChangeNotifications* notifications = nullptr)
    {
        return Editor::FlushPlanetHeightLayer(world, scenePath, Registry(), TerrainService::Get(), mode, ledger,
                                              notifications);
    }

    static AssetRegistry& Registry() { return EngineCore::GetInstance().GetAssetManager().GetRegistry(); }

    static std::filesystem::path LayerPath(World& world, ECS::EntityHandle planet)
    {
        AssetMetadata meta{};
        const GUID guid = world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();
        return Registry().TryGetAssetMetadata(guid, meta) ? meta.Path : std::filesystem::path{};
    }

    struct ExternalLayerPlanet
    {
        ECS::EntityHandle Planet{};
        GUID LayerGuid{};
        std::vector<ComposedPage> SavedPages;
        std::vector<ComposedPage> SculptedPages;
    };

    // Creates a planet whose height layer is saved and registered at `externalLayer`, reloads it,
    // and applies one unsaved sculpt dab.
    ExternalLayerPlanet MakePlanetWithExternalLayerAndUnsavedDab(World& world,
                                                                 const std::filesystem::path& externalLayer)
    {
        auto& service = TerrainService::Get();
        ExternalLayerPlanet result;
        result.Planet = MakeSculptedPlanet(world);
        result.SavedPages = EveryPage(*service.FindPlanetPageOverlay(result.Planet)->Layer);

        std::error_code ec;
        std::filesystem::create_directories(externalLayer.parent_path(), ec);
        EXPECT_EQ(PageStreaming::SaveHeightLayer(*service.FindPlanetPageOverlay(result.Planet)->Layer, externalLayer),
                  "");
        const auto registered = Registry().RegisterAssetByPath(externalLayer);
        EXPECT_TRUE(registered.IsOk());
        result.LayerGuid = registered.IsOk() ? registered.Value() : GUID::Null();

        Components::Terrain updated = *world.GetComponent<Components::Terrain>(result.Planet);
        updated.HeightLayerGuid.Set(result.LayerGuid);
        world.AddComponentImmediate(result.Planet, updated);

        service.ResetPlanetSculpt();
        service.EnsurePlanetHeightLayerLoaded(result.Planet, kPlanetName, kFaceSamples, kTexel, result.LayerGuid);
        EXPECT_FALSE(service.PlanetHeightLayerNeedsSave(result.Planet));

        Dab(result.Planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        EXPECT_TRUE(service.PlanetHeightLayerNeedsSave(result.Planet));
        result.SculptedPages = EveryPage(*service.FindPlanetPageOverlay(result.Planet)->Layer);
        EXPECT_FALSE(result.SculptedPages == result.SavedPages);
        return result;
    }

    std::filesystem::path m_Dir;
};

TEST_F(PlanetHeightLayerSaveTests, SaveMintsTheLayerInTheZonesFolderSwapsTheReferenceAndQuiesces)
{
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "mint.scene";

    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    EXPECT_FALSE(TerrainService::Get().PlanetHeightLayerNeedsSave(planet));
    const std::filesystem::path layer = LayerPath(world, planet);
    ASSERT_FALSE(layer.empty()) << "the save swaps the reference to the file's GUID";
    EXPECT_TRUE(std::filesystem::exists(layer));
    EXPECT_EQ(PathToUtf8(layer.extension()), ".gepage");
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::equivalent(layer.parent_path(), Editor::SceneZonesFolderFor(scenePath), ec))
        << layer.parent_path();

    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 0u) << "nothing new to save";
}

// The Save that sets Terrain.HeightLayerGuid rebuilds the Terrain inspector rows, so the Height Layer
// row shows the file without a new selection.
TEST_F(PlanetHeightLayerSaveTests, TheSaveThatSetsTheReferenceRebuildsTheTerrainInspector)
{
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    Editor::EditorChangeNotifications notifications;
    int rebuilds = 0;
    notifications.SubscribeComponentChanged(
        [&](const Editor::EditorChangeNotifications::ComponentChangedEvent& e)
        {
            if (e.entity == planet && e.componentType == ECS::GetComponentTypeId<Components::Terrain>() &&
                e.kind == Editor::EditorChangeNotifications::ChangeKind::InspectorRebuild)
                ++rebuilds;
        });

    ASSERT_EQ(Flush(world, m_Dir / "rebuild.scene", Editor::ZonePayloadFlushMode::SaveMintAndSwap, nullptr,
                    &notifications),
              1u);
    EXPECT_EQ(rebuilds, 1);
}

// A save, then a reset and a load from the reference: every page of every level is the same, so the
// uploaded page bytes are the same.
TEST_F(PlanetHeightLayerSaveTests, AReloadedLayerHoldsEveryPageTheSavedSculptHeld)
{
    auto& service = TerrainService::Get();
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    Dab(planet, {1.0f, 1.0f, 0.2f}, -0.75f); // across a cube edge
    const std::filesystem::path scenePath = m_Dir / "reload.scene";
    ASSERT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    const std::vector<ComposedPage> saved =EveryPage(*service.FindPlanetPageOverlay(planet)->Layer);

    service.ResetPlanetSculpt();
    ASSERT_EQ(service.FindPlanetPageOverlay(planet), nullptr);
    service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel,
                                          world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid());
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
    ASSERT_NE(overlay, nullptr);
    ASSERT_NE(overlay->Layer, nullptr);
    EXPECT_TRUE(EveryPage(*overlay->Layer) == saved) << "a page differs after the reload";
    EXPECT_FALSE(service.PlanetHeightLayerNeedsSave(planet)) << "a loaded layer is saved";
}

// The autosave stages a backup only for an existing layer file, once per sculpt version; the live file
// keeps its bytes; the recovery scan lists the backup and the promotion puts it in place of the file.
TEST_F(PlanetHeightLayerSaveTests, ABackupStagesAnExistingLayerOnlyAndTheRecoveryRestoresIt)
{
    auto& service = TerrainService::Get();
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "backup.scene";
    Editor::ZonePayloadStagingLedger ledger;

    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::BackupExistingOnly, &ledger), 0u);
    EXPECT_TRUE(world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.IsNull()) << "a backup never mints";

    ASSERT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    const std::filesystem::path live = LayerPath(world, planet);
    const uintmax_t savedSize = std::filesystem::file_size(live);
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::vector<ComposedPage> sculpted =EveryPage(*service.FindPlanetPageOverlay(planet)->Layer);

    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::BackupExistingOnly, &ledger), 1u);
    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::BackupExistingOnly, &ledger), 0u)
        << "the same sculpt version is staged once";
    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(
        scenePath, world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid(), live);
    EXPECT_TRUE(std::filesystem::exists(staged));
    EXPECT_EQ(std::filesystem::file_size(live), savedSize) << "a backup does not write the live file";
    EXPECT_TRUE(service.PlanetHeightLayerNeedsSave(planet)) << "a backup is not a save";

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scenePath);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::equivalent(scan.StagedPayloads.front(), staged, ec));
    ASSERT_TRUE(Editor::PromoteStagedZonePayloads(scan).empty());
    EXPECT_FALSE(std::filesystem::exists(staged));

    service.ResetPlanetSculpt();
    service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel,
                                          world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid());
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
    ASSERT_NE(overlay, nullptr);
    ASSERT_NE(overlay->Layer, nullptr);
    EXPECT_TRUE(EveryPage(*overlay->Layer) == sculpted) << "the promoted backup holds the sculpt after the save";
}

// A planet whose height layer is registered outside <Scene>_Zones stages its backup in the scene's
// backup folder, appears in ScanForSceneRecovery, and restores onto its external live file.
TEST_F(PlanetHeightLayerSaveTests, AnExternalHeightLayerIsStagedScannedAndRestored)
{
    auto& service = TerrainService::Get();
    World world;
    const std::filesystem::path scenePath = m_Dir / "Scenes" / "World.scene";
    const std::filesystem::path externalLayer = m_Dir / "Planets" / "WorldHeight.gepage";
    std::error_code ec;
    std::filesystem::create_directories(scenePath.parent_path(), ec);
    {
        std::ofstream sceneFile(scenePath, std::ios::binary | std::ios::trunc);
        sceneFile << "[scene name=\"World\" version=1]\n";
    }

    const ExternalLayerPlanet setup = MakePlanetWithExternalLayerAndUnsavedDab(world, externalLayer);
    ASSERT_FALSE(setup.LayerGuid.IsNull());
    ASSERT_FALSE(std::filesystem::exists(Editor::SceneZonesFolderFor(scenePath)));

    const uintmax_t savedSize = std::filesystem::file_size(externalLayer);
    Editor::ZonePayloadStagingLedger ledger;
    ASSERT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::BackupExistingOnly, &ledger), 1u);

    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(scenePath, setup.LayerGuid, externalLayer);
    EXPECT_TRUE(std::filesystem::exists(staged));
    EXPECT_FALSE(std::filesystem::exists(PathFromUtf8(PathToUtf8(externalLayer) + ".backup")))
        << "staging writes in the scene's backup folder, not beside the external live file";
    EXPECT_EQ(std::filesystem::file_size(externalLayer), savedSize) << "staging leaves the live file untouched";

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scenePath);
    EXPECT_TRUE(scan.RecoveryPending());
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    ASSERT_EQ(scan.LivePayloads.size(), 1u);
    EXPECT_TRUE(std::filesystem::equivalent(scan.StagedPayloads.front(), staged, ec));
    EXPECT_TRUE(std::filesystem::equivalent(scan.LivePayloads.front(), externalLayer, ec));

    const Editor::SceneRecoveryResolution resolution =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(resolution.UnpromotedPayloads.empty());
    EXPECT_FALSE(std::filesystem::exists(staged));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending());
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneZonesFolderFor(scenePath)));

    service.ResetPlanetSculpt();
    service.EnsurePlanetHeightLayerLoaded(setup.Planet, kPlanetName, kFaceSamples, kTexel, setup.LayerGuid);
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(setup.Planet);
    ASSERT_NE(overlay, nullptr);
    ASSERT_NE(overlay->Layer, nullptr);
    EXPECT_TRUE(EveryPage(*overlay->Layer) == setup.SculptedPages)
        << "restore writes the sculpted bytes onto the external height layer";
}

// Discarding scene backups removes a staged backup of an external planet height layer and keeps
// the live file at its saved bytes.
TEST_F(PlanetHeightLayerSaveTests, DiscardDeletesAStagedExternalHeightLayerAndKeepsTheSavedBytes)
{
    auto& service = TerrainService::Get();
    World world;
    const std::filesystem::path scenePath = m_Dir / "Scenes" / "Discard.scene";
    const std::filesystem::path externalLayer = m_Dir / "Planets" / "DiscardHeight.gepage";
    std::error_code ec;
    std::filesystem::create_directories(scenePath.parent_path(), ec);
    {
        std::ofstream sceneFile(scenePath, std::ios::binary | std::ios::trunc);
        sceneFile << "[scene name=\"Discard\" version=1]\n";
    }

    const ExternalLayerPlanet setup = MakePlanetWithExternalLayerAndUnsavedDab(world, externalLayer);
    ASSERT_FALSE(setup.LayerGuid.IsNull());

    Editor::ZonePayloadStagingLedger ledger;
    ASSERT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::BackupExistingOnly, &ledger), 1u);

    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(scenePath, setup.LayerGuid, externalLayer);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scenePath);
    ASSERT_TRUE(scan.RecoveryPending());
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);

    Editor::DiscardSceneBackups(scan);
    EXPECT_FALSE(std::filesystem::exists(staged));
    EXPECT_FALSE(std::filesystem::exists(scan.Folder));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending());

    service.ResetPlanetSculpt();
    service.EnsurePlanetHeightLayerLoaded(setup.Planet, kPlanetName, kFaceSamples, kTexel, setup.LayerGuid);
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(setup.Planet);
    ASSERT_NE(overlay, nullptr);
    ASSERT_NE(overlay->Layer, nullptr);
    EXPECT_TRUE(EveryPage(*overlay->Layer) == setup.SavedPages)
        << "discard leaves the external live height layer at its saved bytes";
}

// A layer file that does not load is kept: the brush does not make a new sculpt over it, and a save
// neither writes over nor deletes the file.
TEST_F(PlanetHeightLayerSaveTests, ARefusedLayerFileIsNotReplacedByADabNorWrittenOverByASave)
{
    auto& service = TerrainService::Get();
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "refused.scene";
    ASSERT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    const std::filesystem::path live = LayerPath(world, planet);
    {
        std::ofstream damaged(live, std::ios::binary | std::ios::trunc);
        damaged << "not a page store";
    }
    const uintmax_t damagedSize = std::filesystem::file_size(live);
    const GUID reference = world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();

    service.ResetPlanetSculpt();
    service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel, reference);
    EXPECT_FALSE(service.PlanetSculptRefusal(planet, kFaceSamples, kTexel).empty());
    service.BeginPlanetSculptStroke(planet, kFaceSamples);
    Dab(planet, {0.2f, 1.0f, 0.1f}, 2.0f);
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
    ASSERT_NE(overlay, nullptr);
    EXPECT_EQ(overlay->Layer, nullptr) << "a dab made a new sculpt in place of the refused file";
    EXPECT_FALSE(service.PlanetHeightLayerNeedsSave(planet));
    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 0u);
    ASSERT_TRUE(std::filesystem::exists(live)) << "the save deleted the refused file";
    EXPECT_EQ(std::filesystem::file_size(live), damagedSize) << "the save wrote over the refused file";
    EXPECT_EQ(world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid(), reference);
}

// A height layer of one face is not a planet's sculpt: the load refuses it with the reason, and the
// brush does not make a new sculpt in its place.
TEST_F(PlanetHeightLayerSaveTests, AOneFaceLayerIsRefusedAndTheBrushKeepsItsPlace)
{
    auto& service = TerrainService::Get();
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::vector<PageStreaming::PageStoreLevel> levels =
        PageStreaming::BuildPageStoreLevels(kFaceSamples, kFaceSamples);
    PageStreaming::HeightPageLayer oneFace(1u, levels);
    oneFace.WriteLevel0(0u, PageStreaming::PageSampleRect{10u, 10u, 11u, 11u}, std::vector<float32>(4u, 1.0f));
    const std::filesystem::path file = m_Dir / "oneface.gepage";
    ASSERT_EQ(PageStreaming::SaveHeightLayer(oneFace, file), "");
    const auto registered = Registry().RegisterAssetByPath(file);
    ASSERT_TRUE(registered.IsOk());

    service.ResetPlanetSculpt();
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel, registered.Value());
        Logger::Log::Flush();
    }
    EXPECT_NE(service.PlanetSculptRefusal(planet, kFaceSamples, kTexel).find("face count of 1"), std::string::npos);
    EXPECT_TRUE(OneLineHoldsAll(warnings, {kPlanetName, file.filename().string(), "face count of 1"}))
        << "the load warning does not name the planet and its sculpt file";
    const std::string fileName = file.filename().string();
    const auto refused =
        std::find_if(warnings.begin(), warnings.end(),
                     [](const std::string& line) { return line.find("face count of 1") != std::string::npos; });
    ASSERT_NE(refused, warnings.end());
    EXPECT_EQ(refused->find(fileName), refused->rfind(fileName)) << "the load warning names the sculpt file twice";
    Dab(planet, {0.2f, 1.0f, 0.1f}, 2.0f);
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
    ASSERT_NE(overlay, nullptr);
    EXPECT_EQ(overlay->Layer, nullptr) << "a dab made a new sculpt in place of the refused layer";
    EXPECT_FALSE(service.PlanetHeightLayerNeedsSave(planet));
}

// A sculpt saved for another pyramid is kept and not shown. The load warns with the Planet Radius range
// that the sculpt fits, so a user without the inspector (a Player log) can set the radius back.
TEST_F(PlanetHeightLayerSaveTests, ALayerOfAnotherPyramidWarnsAtLoadWithTheRadiusRangeItFits)
{
    auto& service = TerrainService::Get();
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_EQ(Flush(world, m_Dir / "pyramid.scene", Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    service.ResetPlanetSculpt();

    const GUID sculpt = world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();
    const std::filesystem::path sculptPath = LayerPath(world, planet);
    ASSERT_FALSE(sculptPath.empty());

    // A 2,000 m planet at one sample a meter has 3,169 samples a side; the sculpt has 1,025.
    const uint32 otherSamples = TerrainECS::PlanetFaceSamples(2000.0, kTexel);
    ASSERT_NE(otherSamples, kFaceSamples);
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, otherSamples, kTexel, sculpt);
        Logger::Log::Flush();
    }

    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
    ASSERT_NE(overlay, nullptr);
    EXPECT_NE(overlay->Layer, nullptr) << "the sculpt of another pyramid is kept";
    const std::string refusal = service.PlanetSculptRefusal(planet, otherSamples, kTexel);
    EXPECT_NE(refusal.find("651"), std::string::npos) << refusal;
    // At one sample a meter, 1,025 samples a side is a Planet Radius from 647 m to 651 m.
    EXPECT_TRUE(OneLineHoldsAll(warnings, {"647", "651"})) << "the load warning does not state the Planet Radius range";
    EXPECT_TRUE(OneLineHoldsAll(warnings, {kPlanetName, sculptPath.string(), "651"}))
        << "the load warning does not name the planet and its sculpt file";
}

// A change that loads, makes or removes a planet layer gives no rect of its own. Its record never says
// "nothing changed": a reader that holds no layer (version 0) rewrites every sample that the layers hold.
TEST_F(PlanetHeightLayerSaveTests, ALayerLoadedMadeOrRemovedRecordsEverySampleThatTheLayersHold)
{
    auto& service = TerrainService::Get();
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    Dab(planet, {1.0f, 1.0f, 0.2f}, -0.75f); // across a cube edge
    ASSERT_EQ(Flush(world, m_Dir / "record.scene", Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);

    service.ResetPlanetSculpt();
    service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel,
                                          world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid());
    ExpectTheChangeHoldsEveryLayerSample(planet, "a load");

    auto* writeModifiers = &WriteOneModifierRect;
    service.WritePlanetModifierLayer(planet, kFaceSamples, true, writeModifiers);
    ExpectTheChangeHoldsEveryLayerSample(planet, "a new modifier layer");

    service.ClearPlanetPageLayer(planet);
    ExpectTheChangeHoldsEveryLayerSample(planet, "a removed sculpt");
}

} // namespace
