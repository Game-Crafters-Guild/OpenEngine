#include <gtest/gtest.h>

#include "Editor/Entities/EditorECSHelpers.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "EditorChangeNotifications.h"
#include "Inspectors/SavedComponentSettings/ComponentSettings.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/ScenePayloadRoot.h"
#include "Types/PathUtils.h"
#include "Terrain/Planet/PlanetHeightLayerSaver.h"
#include "Terrain/Planet/PlanetLayerReferences.h"
#include "Terrain/Planet/PlanetSculptStrokeCommand.h"
#include "Terrain/TerrainZonePayloadSaver.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/UndoRedoService.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "FileSystem/FileSystem.h"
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
#include <chrono>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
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

std::vector<char> ReadAllBytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool IsInFolder(const std::filesystem::path& file, const std::filesystem::path& folder)
{
    std::error_code ec;
    return std::filesystem::equivalent(file.parent_path(), folder, ec);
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

// FlushPlanetHeightLayers keeps the zones' contract for the planet's sculpt: Save mints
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
        // The service outlives a test. Strokes that stay there are unsaved work for the next test class.
        TerrainService::Shutdown();
        TerrainService::Initialize();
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
    static ECS::EntityHandle MakeSculptedPlanet(World& world)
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
        EXPECT_TRUE(NeedsSave(world, entity));
        return entity;
    }

    static GUID LayerGuid(World& world, ECS::EntityHandle planet)
    {
        return world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();
    }

    static bool NeedsSave(World& world, ECS::EntityHandle planet)
    {
        return TerrainService::Get().PlanetHeightLayerNeedsSave(planet, LayerGuid(world, planet));
    }

    // What a frame of the editor does for the planet that it draws.
    static void DrawSculpt(World& world, ECS::EntityHandle planet)
    {
        TerrainService::Get().EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel,
                                                            LayerGuid(world, planet));
    }

    // The copy that a user makes of a planet with the height layer `layer`, and then sculpts.
    static ECS::EntityHandle MakeSculptedCopy(World& world, const GUID& layer)
    {
        const ECS::EntityHandle copy = MakeSculptedPlanet(world);
        TerrainService::Get().DropPlanetSculpt(copy);
        world.GetComponentForWrite<Components::Terrain>(copy)->HeightLayerGuid.Set(layer);
        DrawSculpt(world, copy);
        Dab(copy, {0.4f, 1.0f, -0.2f}, 1.0f);
        return copy;
    }

    static void Dab(ECS::EntityHandle planet, const Mathematics::Vector3& center, float32 amplitude)
    {
        TerrainService::Get().ApplyPlanetSculptDab(planet, kFaceSamples,
                                                   TerrainECS::PlanetSculptDab(center, 0.05f, amplitude));
    }

    // The flush of a document that opened `world` just now and, for a save, what follows its scene file.
    static uint32 Flush(World& world, const std::filesystem::path& scenePath, Editor::ZonePayloadFlushMode mode,
                        Editor::ZonePayloadStagingLedger* ledger = nullptr,
                        Editor::EditorChangeNotifications* notifications = nullptr)
    {
        Editor::PlanetLayerReferences references;
        Editor::ScenePayloadPlacements placements;
        const uint32 files = Editor::FlushPlanetHeightLayers(world, Editor::ScenePayloadRoot(scenePath, scenePath, {}),
                                                             Registry(), TerrainService::Get(), references, mode, ledger,
                                                             notifications, &placements);
        if (mode == Editor::ZonePayloadFlushMode::SaveMintAndSwap)
        {
            Editor::RemoveEmptiedPayloadFiles(placements);
            Editor::RemoveSupersededStagedPayloads(scenePath, {});
        }
        return files;
    }

    static AssetRegistry& Registry() { return EngineCore::GetInstance().GetAssetManager().GetRegistry(); }

    static std::filesystem::path LayerPath(World& world, ECS::EntityHandle planet)
    {
        AssetMetadata meta{};
        return Registry().TryGetAssetMetadata(LayerGuid(world, planet), meta)
                   ? meta.Path.OnDisk()
                   : std::filesystem::path{};
    }

    struct ExternalLayerPlanet
    {
        ECS::EntityHandle Planet{};
        GUID LayerGuid{};
        std::vector<ComposedPage> SavedPages;
        std::vector<ComposedPage> SculptedPages;
    };

    // Creates a planet whose height layer is saved and registered at `externalLayer`, and reloads it.
    ExternalLayerPlanet MakePlanetWithExternalLayer(World& world, const std::filesystem::path& externalLayer)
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
        EXPECT_FALSE(NeedsSave(world, result.Planet));
        return result;
    }

    // MakePlanetWithExternalLayer, and one unsaved sculpt dab.
    ExternalLayerPlanet MakePlanetWithExternalLayerAndUnsavedDab(World& world,
                                                                 const std::filesystem::path& externalLayer)
    {
        auto& service = TerrainService::Get();
        ExternalLayerPlanet result = MakePlanetWithExternalLayer(world, externalLayer);
        Dab(result.Planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        EXPECT_TRUE(NeedsSave(world, result.Planet));
        result.SculptedPages = EveryPage(*service.FindPlanetPageOverlay(result.Planet)->Layer);
        EXPECT_FALSE(result.SculptedPages == result.SavedPages);
        return result;
    }

    // The undo entry of a brush stroke on every page of the layer of `planet`: it makes them from no page, or it leaves the
    // layer with no page. UndoRedoService::Execute applies it.
    enum class WholeStroke { Makes, Empties };
    static std::unique_ptr<Editor::PlanetSculptStrokeCommand> SculptStroke(World& world, ECS::EntityHandle planet,
                                                                           WholeStroke kind)
    {
        auto& service = TerrainService::Get();
        const PageStreaming::HeightPageLayer& layer = *service.FindPlanetPageOverlay(planet)->Layer;
        const std::span<const PageStreaming::PageStoreLevel> levels = layer.Levels();
        std::vector<PageStreaming::HeightPageLayerPage> keys;
        for (uint8 face = 0; face < layer.FaceCount(); ++face)
            for (uint8 level = 0; level < levels.size(); ++level)
                for (uint32 z = 0; z < levels[level].PagesZ; ++z)
                    for (uint32 x = 0; x < levels[level].PagesX; ++x)
                        for (const bool written : {false, true})
                            keys.push_back({PageStreaming::PageAddress{face, level, x, z}, written, {}});
        std::vector<PageStreaming::HeightPageLayerPage> before = service.CopyPlanetSculptPages(planet, keys);
        std::erase_if(before, [](const PageStreaming::HeightPageLayerPage& page) { return page.Deltas.empty(); });
        std::vector<PageStreaming::HeightPageLayerPage> after = before;
        for (PageStreaming::HeightPageLayerPage& page : after)
            page.Deltas.clear();
        if (kind == WholeStroke::Makes)
            std::swap(before, after);
        return std::make_unique<Editor::PlanetSculptStrokeCommand>(&service, &world, planet, std::move(before),
                                                                   std::move(after));
    }

    // The undo entry of a brush stroke that is on the planet now.
    static std::unique_ptr<Editor::PlanetSculptStrokeCommand> BrushStroke(World& world, ECS::EntityHandle planet)
    {
        auto& service = TerrainService::Get();
        service.BeginPlanetSculptStroke(planet, kFaceSamples);
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        std::vector<PageStreaming::HeightPageLayerPage> before = service.TakePlanetSculptStroke(planet);
        std::vector<PageStreaming::HeightPageLayerPage> after = service.CopyPlanetSculptPages(planet, before);
        return std::make_unique<Editor::PlanetSculptStrokeCommand>(&service, &world, planet, std::move(before),
                                                                   std::move(after));
    }

    // A stroke that leaves the layer of `planet` with no page, as one that flattens every page back to zero does.
    static std::unique_ptr<Editor::PlanetSculptStrokeCommand> EmptyingStroke(World& world, ECS::EntityHandle planet)
    {
        return SculptStroke(world, planet, WholeStroke::Empties);
    }

    // An edit of `terrain` as the editor records it: the step holds the whole component.
    static void RecordedPixelError(Editor::UndoRedoService& history, World& world, ECS::EntityHandle terrain,
                                   float32 value)
    {
        ASSERT_TRUE(Editor::CommitEntityComponentsEdit(world, terrain, &history, nullptr, "Target Pixel Error", [&] {
            Components::Terrain edited = *world.GetComponent<Components::Terrain>(terrain);
            edited.TargetPixelError = value;
            world.AddComponentImmediate(terrain, edited);
            return true;
        }));
    }

    // The height layer reference of the planet of scene `scenePath`, opened in a new world.
    static std::optional<GUID> ReopenedLayerReference(const std::filesystem::path& scenePath)
    {
        World world;
        Editor::SceneDocumentManager reader;
        reader.SetWorld(&world);
        if (!reader.OpenSceneReplace(scenePath))
            return std::nullopt;
        std::optional<GUID> layer;
        world.Query<ECS::Read<Components::Terrain>>().Each(
            [&](const Components::Terrain& terrain) { layer = terrain.HeightLayerGuid.ToGuid(); });
        return layer;
    }

    std::filesystem::path m_Dir;
};

TEST_F(PlanetHeightLayerSaveTests, SaveMintsTheLayerInTheZonesFolderSwapsTheReferenceAndQuiesces)
{
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "mint.scene";

    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    EXPECT_FALSE(NeedsSave(world, planet));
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
    EXPECT_FALSE(NeedsSave(world, planet)) << "a loaded layer is saved";
}

// The autosave stages a backup once per sculpt version, also for a planet that has no layer file yet. It changes no
// planet and no live file; the recovery scan lists the backup and the promotion puts it in place of the file.
TEST_F(PlanetHeightLayerSaveTests, ABackupStagesASculptOnceAndTheRecoveryRestoresIt)
{
    auto& service = TerrainService::Get();
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "backup.scene";
    Editor::ZonePayloadStagingLedger ledger;

    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 1u);
    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 0u);
    EXPECT_TRUE(world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.IsNull()) << "a backup never mints";
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneZonesFolderFor(scenePath))) << "a backup never mints";
    Editor::DiscardSceneBackups(Editor::ScanForSceneRecovery(scenePath));

    ledger = {};
    ASSERT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    const std::filesystem::path live = LayerPath(world, planet);
    const uintmax_t savedSize = std::filesystem::file_size(live);
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::vector<ComposedPage> sculpted =EveryPage(*service.FindPlanetPageOverlay(planet)->Layer);

    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(
        scenePath, world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid(), live);
    ASSERT_TRUE(std::filesystem::create_directories(staged));
    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 0u);
    EXPECT_EQ(ledger.UnstagedFile, live) << "a file does not replace a folder, so the copy is not written";
    ASSERT_TRUE(std::filesystem::remove(staged));

    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 1u);
    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 0u)
        << "the same sculpt version is staged once";
    EXPECT_TRUE(std::filesystem::exists(staged));
    EXPECT_EQ(std::filesystem::file_size(live), savedSize) << "a backup does not write the live file";
    EXPECT_TRUE(NeedsSave(world, planet)) << "a backup is not a save";

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scenePath);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::equivalent(scan.StagedPayloads.front(), staged, ec));
    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    ASSERT_TRUE(restore.UnpromotedPayloads.empty());
    EXPECT_FALSE(std::filesystem::exists(staged));

    service.ResetPlanetSculpt();
    service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel,
                                          world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid());
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
    ASSERT_NE(overlay, nullptr);
    ASSERT_NE(overlay->Layer, nullptr);
    EXPECT_TRUE(EveryPage(*overlay->Layer) == sculpted) << "the promoted backup holds the sculpt after the save";
}

// A stroke changes no component. A tick of the autosave stages it and writes the backup. A copy that fails marks the
// backup as older, and the mark stays while the ticks have nothing new to write.
TEST_F(PlanetHeightLayerSaveTests, AStrokeThatNothingReportsIsInTheNextBackup)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const std::filesystem::path scenePath = m_Dir / "World.scene";
    const std::filesystem::path layer = m_Dir / "Planets" / "WorldHeight.gepage";
    const ExternalLayerPlanet setup = MakePlanetWithExternalLayer(world, layer);
    ASSERT_TRUE(doc.SaveAs(scenePath));
    doc.MarkDirty();
    const auto tick = [&doc] { return doc.SaveBackupCopy(Editor::SceneBackupRequest::WriteIfChanged); };
    ASSERT_EQ(tick(), Editor::SceneBackupWrite::Written);
    ASSERT_EQ(tick(), Editor::SceneBackupWrite::UpToDate);

    Dab(setup.Planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::Written);
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::UpToDate);

    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(scenePath, setup.LayerGuid, layer);
    ASSERT_TRUE(std::filesystem::remove(staged));
    ASSERT_TRUE(std::filesystem::create_directories(staged)) << "a file does not replace a folder";
    Dab(setup.Planet, {0.4f, 1.0f, -0.2f}, 1.0f);
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::MissesTerrain);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(scenePath).OlderThanLastChanges);
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::UpToDate) << "the backup misses the same file";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(scenePath).OlderThanLastChanges);

    ASSERT_TRUE(std::filesystem::remove(staged));
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::Written);
    EXPECT_FALSE(Editor::ScanForSceneRecovery(scenePath).OlderThanLastChanges);
}

// A save writes the sculpt of each planet of the scene, also of one that is switched off, and so does a backup.
TEST_F(PlanetHeightLayerSaveTests, ASaveAndABackupWriteTheSculptOfEachPlanetOnce)
{
    const TerrainService& service = TerrainService::Get();
    World world;
    const ECS::EntityHandle off = MakeSculptedPlanet(world);
    const ECS::EntityHandle active = MakeSculptedPlanet(world);
    ASSERT_TRUE(world.SetEntityEnabledImmediate(off, false));
    const std::filesystem::path scenePath = m_Dir / "planets.scene";
    EXPECT_TRUE(service.AnyPlanetHeightLayerNeedsSave(world));

    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 2u);
    EXPECT_FALSE(service.AnyPlanetHeightLayerNeedsSave(world)) << "the scene asks for a save after the save";
    EXPECT_TRUE(std::filesystem::exists(LayerPath(world, off)));
    EXPECT_TRUE(std::filesystem::exists(LayerPath(world, active)));
    EXPECT_NE(LayerPath(world, off), LayerPath(world, active));

    for (const ECS::EntityHandle planet : {off, active})
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    Editor::ZonePayloadStagingLedger ledger;
    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 2u);
    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 0u)
        << "the same sculpt versions are staged once";
}

// A copy of a planet names the file of the original until each of them has a sculpt of its own to save. A backup stages
// each sculpt for a file of its own.
TEST_F(PlanetHeightLayerSaveTests, PlanetsThatNameOneFileSaveTheirOwnSculpts)
{
    World world;
    const ECS::EntityHandle original = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "copies.scene";
    ASSERT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    const ECS::EntityHandle copy = MakeSculptedCopy(world, LayerGuid(world, original));
    Dab(original, {-0.3f, 1.0f, 0.4f}, 1.5f);
    Editor::ZonePayloadStagingLedger ledger;
    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 2u);
    std::vector<std::filesystem::path> files = Editor::ScanForSceneRecovery(scenePath).LivePayloads;
    ASSERT_EQ(files.size(), 2u);
    EXPECT_NE(files[0], files[1]);
    EXPECT_EQ(std::ranges::count(files, LayerPath(world, original)), 0)
        << "a restore would give both planets the sculpt that the backup keeps for the file";

    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 2u);
    for (const ECS::EntityHandle planet : {original, copy})
    {
        std::shared_ptr<PageStreaming::HeightPageLayer> saved;
        ASSERT_EQ(PageStreaming::LoadHeightLayer(LayerPath(world, planet), saved), "");
        EXPECT_TRUE(EveryPage(*saved) == EveryPage(*TerrainService::Get().FindPlanetPageOverlay(planet)->Layer))
            << (planet == original ? "original" : "copy");
    }
}

// A rename keeps the old GUID of a file as a redirect to the new one. Two planets that name the file by the two GUIDs
// share it.
TEST_F(PlanetHeightLayerSaveTests, PlanetsThatNameOneFileByTwoGuidsSaveTheirOwnSculpts)
{
    World world;
    const ECS::EntityHandle original = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "renamed.scene";
    ASSERT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    const GUID fileGuid = world.GetComponent<Components::Terrain>(original)->HeightLayerGuid.ToGuid();
    const GUID earlierGuid = GUID::Generate();
    ASSERT_TRUE(Registry().AddRedirect(earlierGuid, fileGuid));
    const ECS::EntityHandle copy = MakeSculptedCopy(world, earlierGuid);

    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    EXPECT_TRUE(Registry().RemoveRedirect(earlierGuid));
    EXPECT_NE(LayerPath(world, copy), LayerPath(world, original));
}

// No save can write the sculpt of a deleted planet or of one whose Terrain is removed, so the scene does not ask for one
// until an undo brings the planet back.
TEST_F(PlanetHeightLayerSaveTests, ADeletedPlanetAsksForNoSaveUntilItIsBack)
{
    const TerrainService& service = TerrainService::Get();
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const Components::Terrain terrain = *world.GetComponent<Components::Terrain>(planet);
    world.DestroyEntityImmediatePreserveHandle(planet);
    EXPECT_FALSE(service.AnyPlanetHeightLayerNeedsSave(world));
    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(planet));
    world.AddComponentImmediate(planet, terrain);
    EXPECT_TRUE(service.AnyPlanetHeightLayerNeedsSave(world));

    world.RemoveComponentImmediate<Components::Terrain>(planet);
    EXPECT_FALSE(service.AnyPlanetHeightLayerNeedsSave(world));
    world.AddComponentImmediate(planet, terrain);
    EXPECT_TRUE(service.AnyPlanetHeightLayerNeedsSave(world));
}

// In a project whose staged layer path passes the 260 characters of a plain Windows path, a good save removes the
// staged layer, so the next open offers nothing and a Restore writes no older sculpt over the saved file.
TEST_F(PlanetHeightLayerSaveTests, AGoodSaveInADeepProjectRemovesTheStagedLayer)
{
    auto& service = TerrainService::Get();
    const SceneBackupTests::ScopedDeepProject project(200);
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_EQ(Flush(world, project.ScenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    const std::filesystem::path live = LayerPath(world, planet);
    ASSERT_FALSE(live.empty());
    const GUID layerGuid = world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();

    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    Editor::ZonePayloadStagingLedger ledger;
    ASSERT_EQ(Flush(world, project.ScenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 1u);
    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(project.ScenePath, layerGuid, live);
    ASSERT_GE(staged.native().size(), SceneBackupTests::kPlainPathLimit) << PathToUtf8(staged);
    ASSERT_TRUE(SceneBackupTests::IsOnDisk(staged));

    Dab(planet, {0.4f, 1.0f, -0.2f}, 1.0f);
    ASSERT_EQ(Flush(world, project.ScenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap, &ledger), 1u);
    const std::vector<ComposedPage> saved = EveryPage(*service.FindPlanetPageOverlay(planet)->Layer);

    EXPECT_FALSE(SceneBackupTests::IsOnDisk(staged)) << "a good save removes the staged layer";
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(project.ScenePath);
    EXPECT_FALSE(scan.RecoveryPending()) << "the next open offers no autosaved changes";
    (void)Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    service.ResetPlanetSculpt();
    service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel,
                                          world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid());
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
    ASSERT_NE(overlay, nullptr);
    ASSERT_NE(overlay->Layer, nullptr);
    EXPECT_TRUE(EveryPage(*overlay->Layer) == saved) << "the saved file keeps the sculpt of the save";
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(LayerPath(world, planet));
}

// In a project whose layer path passes the 260 characters of a plain Windows path, a save points the Terrain at the
// layer file, so the next load of the planet has the sculpt.
TEST_F(PlanetHeightLayerSaveTests, ASculptSavedInADeepProjectIsThereAtTheNextLoad)
{
    auto& service = TerrainService::Get();
    const SceneBackupTests::ScopedDeepProject project(210);
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::vector<ComposedPage> sculpted = EveryPage(*service.FindPlanetPageOverlay(planet)->Layer);
    ASSERT_EQ(Flush(world, project.ScenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    const std::filesystem::path live = LayerPath(world, planet);
    ASSERT_GE(live.native().size(), SceneBackupTests::kPlainPathLimit)
        << "the Terrain refers to no registered layer file: '" << PathToUtf8(live) << "'";

    service.ResetPlanetSculpt();
    service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel,
                                          world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid());
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
    ASSERT_NE(overlay, nullptr);
    ASSERT_NE(overlay->Layer, nullptr) << "the next load has no sculpt";
    EXPECT_TRUE(EveryPage(*overlay->Layer) == sculpted) << "the next load has the saved sculpt";
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(live);
}

// In a project whose layer path passes the 260 characters of a plain Windows path, the save of an emptied sculpt
// removes the layer file.
TEST_F(PlanetHeightLayerSaveTests, TheSaveOfAnEmptiedSculptInADeepProjectRemovesTheLayerFile)
{
    auto& service = TerrainService::Get();
    const SceneBackupTests::ScopedDeepProject project(210);
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_EQ(Flush(world, project.ScenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    const std::filesystem::path live = LayerPath(world, planet);
    ASSERT_GE(live.native().size(), SceneBackupTests::kPlainPathLimit) << PathToUtf8(live);

    service.ClearPlanetPageLayer(planet);
    ASSERT_TRUE(NeedsSave(world, planet));
    EXPECT_EQ(Flush(world, project.ScenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
    EXPECT_TRUE(world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.IsNull());
    EXPECT_FALSE(SceneBackupTests::IsOnDisk(live)) << "the save removes the file of the emptied sculpt";
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(live);
}

// The save of an emptied sculpt whose layer file is outside the scene's zones folder keeps the file's bytes for the
// other scenes that name it. Only the scene's reference clears, and no recovery writes this scene's backup onto it.
TEST_F(PlanetHeightLayerSaveTests, TheSaveOfAnEmptiedSculptKeepsALayerFileOutsideTheZonesFolder)
{
    auto& service = TerrainService::Get();
    World world;
    const std::filesystem::path scenePath = m_Dir / "Scenes" / "World.scene";
    const std::filesystem::path sharedLayer = m_Dir / "Planets" / "SharedHeight.gepage";
    std::error_code ec;
    std::filesystem::create_directories(scenePath.parent_path(), ec);
    {
        std::ofstream sceneFile(scenePath, std::ios::binary | std::ios::trunc);
        sceneFile << "[scene name=\"World\" version=1]\n";
    }
    const ExternalLayerPlanet setup = MakePlanetWithExternalLayerAndUnsavedDab(world, sharedLayer);
    ASSERT_FALSE(setup.LayerGuid.IsNull());
    Editor::ZonePayloadStagingLedger ledger;
    ASSERT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 1u);
    const std::vector<char> sharedBytes = ReadAllBytes(sharedLayer);
    ASSERT_FALSE(sharedBytes.empty());
    service.ClearPlanetPageLayer(setup.Planet);
    ASSERT_TRUE(NeedsSave(world, setup.Planet));

    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap, &ledger), 0u)
        << "the save removes no file";

    EXPECT_EQ(ReadAllBytes(sharedLayer), sharedBytes) << "the save changed the shared layer file";
    EXPECT_TRUE(world.GetComponent<Components::Terrain>(setup.Planet)->HeightLayerGuid.IsNull());
    EXPECT_FALSE(NeedsSave(world, setup.Planet));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(scenePath).RecoveryPending())
        << "a recovery would write the scene's backup onto the shared layer file";
}

// Two scenes name one layer file. After the first scene saves its emptied sculpt, it loads as a planet with no sculpt
// and no warning, and the second scene loads the shared sculpt.
TEST_F(PlanetHeightLayerSaveTests, AfterOneSceneSavesAnEmptiedSculptEachSceneLoadsAsItWasSaved)
{
    auto& service = TerrainService::Get();
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const std::filesystem::path first = m_Dir / "First.scene";
    const std::filesystem::path second = m_Dir / "Second.scene";
    const ExternalLayerPlanet setup = MakePlanetWithExternalLayer(world, m_Dir / "Planets" / "SharedHeight.gepage");
    ASSERT_TRUE(doc.SaveAs(second));
    ASSERT_TRUE(doc.SaveAs(first));
    history.Execute(EmptyingStroke(world, setup.Planet));
    ASSERT_EQ(service.FindPlanetPageOverlay(setup.Planet)->Layer->Bytes(), 0u);

    ASSERT_TRUE(doc.Save());

    ASSERT_EQ(ReopenedLayerReference(first), std::optional<GUID>(GUID::Null()));
    service.ResetPlanetSculpt();
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        service.EnsurePlanetHeightLayerLoaded(setup.Planet, kPlanetName, kFaceSamples, kTexel, GUID::Null());
        Logger::Log::Flush();
    }
    EXPECT_EQ(service.FindPlanetPageOverlay(setup.Planet), nullptr) << "the first scene loads a sculpt";
    EXPECT_TRUE(warnings.empty()) << warnings.front();

    ASSERT_EQ(ReopenedLayerReference(second), std::optional<GUID>(setup.LayerGuid));
    service.EnsurePlanetHeightLayerLoaded(setup.Planet, kPlanetName, kFaceSamples, kTexel, setup.LayerGuid);
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(setup.Planet);
    ASSERT_NE(overlay, nullptr);
    ASSERT_NE(overlay->Layer, nullptr) << "the second scene's sculpt did not load";
    EXPECT_TRUE(EveryPage(*overlay->Layer) == setup.SavedPages) << "the second scene lost its sculpt";
}

// The settings of a planet from before its first sculpt save name no layer file. A restore of them and a save keep the
// file that the sculpt has now.
TEST_F(PlanetHeightLayerSaveTests, ARestoreOfSettingsFromBeforeTheFirstSculptSaveKeepsTheSculpt)
{
    auto& service = TerrainService::Get();
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const ECS::ComponentTypeId terrainType = ECS::GetComponentTypeId<Components::Terrain>();
    const Editor::ComponentSettings settings{"Setting 1", Editor::ReadComponentSettings(world, planet, terrainType)};
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::vector<ComposedPage> sculpt = EveryPage(*service.FindPlanetPageOverlay(planet)->Layer);
    const std::filesystem::path scenePath = m_Dir / "World.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const GUID layer = world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();
    ASSERT_FALSE(layer.IsNull());

    std::string error;
    ASSERT_TRUE(Editor::RestoreComponentSettings(world, planet, terrainType, settings, nullptr, &history, nullptr, error))
        << error;
    ASSERT_TRUE(doc.Save());

    ASSERT_EQ(ReopenedLayerReference(scenePath), std::optional<GUID>(layer)) << "the saved scene has no sculpt";
    service.ResetPlanetSculpt();
    service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel, layer);
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
    ASSERT_NE(overlay, nullptr);
    EXPECT_TRUE(overlay->Layer && EveryPage(*overlay->Layer) == sculpt);
}

// A planet that becomes planar, by the Domain row or by a reset to the values from before it was a planet, still names
// its sculpt in the scene. The sculpt shows again when the terrain is a planet again.
TEST_F(PlanetHeightLayerSaveTests, APlanetThatBecomesPlanarKeepsItsSavedSculpt)
{
    auto& service = TerrainService::Get();
    const ECS::ComponentTypeId terrainType = ECS::GetComponentTypeId<Components::Terrain>();
    for (const bool byReset : {true, false})
    {
        SCOPED_TRACE(byReset ? "Reset Terrain values" : "the Domain row");
        Editor::UndoRedoService history;
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        doc.SetUndoRedoService(&history);
        const ECS::EntityHandle planet = MakeSculptedPlanet(world);
        const auto setDomain = [&](Components::TerrainDomain domain)
        {
            Components::Terrain terrain = *world.GetComponent<Components::Terrain>(planet);
            terrain.Domain = domain;
            Editor::CommitComponentUpdate(&world, planet, nullptr, terrain);
        };
        setDomain(Components::TerrainDomain::Planar);
        std::vector<uint8> beforeThePlanet;
        ASSERT_TRUE(world.CaptureComponentBytes(planet, terrainType, beforeThePlanet));
        setDomain(Components::TerrainDomain::Spherical);
        const std::vector<ComposedPage> sculpt = EveryPage(*service.FindPlanetPageOverlay(planet)->Layer);
        const std::filesystem::path scenePath = m_Dir / (byReset ? "Reset.scene" : "Row.scene");
        ASSERT_TRUE(doc.SaveAs(scenePath));
        const GUID layer = world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();
        ASSERT_FALSE(layer.IsNull());

        std::string error;
        if (byReset)
        {
            ASSERT_TRUE(Editor::ResetComponentValues(world, planet, terrainType, beforeThePlanet, nullptr, &history,
                                                     nullptr, error))
                << error;
        }
        else
        {
            setDomain(Components::TerrainDomain::Planar);
        }
        ASSERT_EQ(world.GetComponent<Components::Terrain>(planet)->Domain, Components::TerrainDomain::Planar);
        // The sculpt comes from the file then, as after an open of the scene.
        service.ResetPlanetSculpt();
        ASSERT_TRUE(doc.Save());

        ASSERT_EQ(ReopenedLayerReference(scenePath), std::optional<GUID>(layer)) << "the saved scene has no sculpt";
        service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel, layer);
        const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
        ASSERT_NE(overlay, nullptr);
        EXPECT_TRUE(overlay->Layer && EveryPage(*overlay->Layer) == sculpt);
        service.ResetPlanetSculpt();
    }
}

// The step of an edit from before the save that made the layer holds a planet without a layer. After its undo the scene
// still names the layer, so the sculpt is there at the next open.
TEST_F(PlanetHeightLayerSaveTests, AnUndoOfAnEditFromBeforeTheFirstSculptSaveKeepsTheSculpt)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    RecordedPixelError(history, world, planet, 20.0f);
    const std::filesystem::path scenePath = m_Dir / "World.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const GUID layer = world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();
    ASSERT_FALSE(layer.IsNull());

    history.Undo();
    EXPECT_EQ(world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid(), layer);
    history.Redo();
    EXPECT_EQ(world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid(), layer);
    history.Undo();
    ASSERT_TRUE(doc.Save());

    EXPECT_FALSE(NeedsSave(world, planet));
    EXPECT_EQ(ReopenedLayerReference(scenePath), std::optional<GUID>(layer)) << "the saved scene has no sculpt";
}

// The save of an emptied sculpt deletes the layer file. An undo of an edit from before the sculpt does not give the
// planet the reference to that file.
TEST_F(PlanetHeightLayerSaveTests, AnUndoAfterTheSaveOfAnEmptiedSculptNamesNoDeletedLayer)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    RecordedPixelError(history, world, planet, 20.0f);
    history.CommitAlreadyApplied(SculptStroke(world, planet, WholeStroke::Makes));
    const std::filesystem::path scenePath = m_Dir / "World.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const std::filesystem::path layerFile = LayerPath(world, planet);
    ASSERT_TRUE(std::filesystem::exists(layerFile));
    history.Undo();
    ASSERT_TRUE(doc.Save());
    ASSERT_FALSE(std::filesystem::exists(layerFile));

    history.Undo();
    EXPECT_TRUE(world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.IsNull());
    ASSERT_TRUE(doc.Save());
    EXPECT_EQ(ReopenedLayerReference(scenePath), std::optional<GUID>(GUID::Null()));
}

// After the save of an emptied sculpt cleared the reference to a shared layer, the next stroke and save give the scene
// a layer file of its own in its zones folder; the shared file keeps its bytes.
TEST_F(PlanetHeightLayerSaveTests, AStrokeAfterTheSceneLeftASharedLayerSavesIntoTheScenesOwnZonesFolder)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const std::filesystem::path scenePath = m_Dir / "World.scene";
    const std::filesystem::path sharedLayer = m_Dir / "Planets" / "SharedHeight.gepage";
    const ExternalLayerPlanet setup = MakePlanetWithExternalLayer(world, sharedLayer);
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const std::vector<char> sharedBytes = ReadAllBytes(sharedLayer);
    history.Execute(EmptyingStroke(world, setup.Planet));
    ASSERT_TRUE(doc.Save());

    Dab(setup.Planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_TRUE(doc.Save());

    EXPECT_EQ(ReadAllBytes(sharedLayer), sharedBytes) << "the stroke was written into the shared layer file";
    const std::filesystem::path own = LayerPath(world, setup.Planet);
    EXPECT_TRUE(IsInFolder(own, Editor::SceneZonesFolderFor(scenePath))) << PathToUtf8(own);
    EXPECT_FALSE(NeedsSave(world, setup.Planet));
}

// Autosave has a copy of a sculpt, and the sculpt becomes empty. The copy stays and the backup is marked as older. A
// sculpt that comes back gets a new copy.
TEST_F(PlanetHeightLayerSaveTests, AnEmptiedSculptKeepsItsAutosaveCopyAndMarksTheBackupOlder)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "Emptied.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(
        scenePath, world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid(), LayerPath(world, planet));
    const auto isOlder = [&scenePath] { return Editor::ScanForSceneRecovery(scenePath).OlderThanLastChanges; };
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::vector<char> stagedBytes = ReadAllBytes(staged);
    ASSERT_FALSE(stagedBytes.empty());

    history.Execute(EmptyingStroke(world, planet));
    for (const bool dirty : {false, true})
    {
        SCOPED_TRACE(dirty);
        if (dirty)
            doc.MarkDirty();
        EXPECT_EQ(doc.SaveBackupCopy(), dirty ? Editor::SceneBackupWrite::Written : Editor::SceneBackupWrite::Skipped);
        EXPECT_EQ(ReadAllBytes(staged), stagedBytes);
        EXPECT_TRUE(isOlder());
    }

    history.Undo();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_FALSE(isOlder());
}

// One planet has a new stroke and the sculpt of the other one is empty, in either order. The backup is older.
TEST_F(PlanetHeightLayerSaveTests, AnEmptiedSculptBesideAnotherPlanetMarksTheBackupOlder)
{
    for (const bool emptiedFirst : {false, true})
    {
        SCOPED_TRACE(emptiedFirst);
        Editor::UndoRedoService history;
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        doc.SetUndoRedoService(&history);
        const ECS::EntityHandle first = MakeSculptedPlanet(world);
        const ECS::EntityHandle second = MakeSculptedPlanet(world);
        const std::filesystem::path scenePath = m_Dir / (emptiedFirst ? "EmptiedFirst.scene" : "EmptiedSecond.scene");
        ASSERT_TRUE(doc.SaveAs(scenePath));
        history.Execute(EmptyingStroke(world, emptiedFirst ? first : second));
        Dab(emptiedFirst ? second : first, {-0.3f, 1.0f, 0.4f}, 1.5f);
        doc.MarkDirty();

        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        EXPECT_TRUE(Editor::ScanForSceneRecovery(scenePath).OlderThanLastChanges);
    }
}

// The strokes come back after an autosave that found the sculpt empty, and the editor crashes before the next one: the
// restore has every stroke. The same when a save of the empty sculpt had deleted the layer file.
TEST_F(PlanetHeightLayerSaveTests, StrokesThatComeBackAfterTheAutosaveOfAnEmptySculptAreRestored)
{
    auto& service = TerrainService::Get();
    for (const bool savedEmpty : {false, true})
    {
        SCOPED_TRACE(savedEmpty);
        service.ResetPlanetSculpt();
        Editor::UndoRedoService history;
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        doc.SetUndoRedoService(&history);
        const ECS::EntityHandle planet = MakeSculptedPlanet(world);
        const std::filesystem::path scenePath = m_Dir / (savedEmpty ? "SavedEmpty.scene" : "Redone.scene");
        ASSERT_TRUE(doc.SaveAs(scenePath));
        const GUID layer = world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();
        const std::filesystem::path live = LayerPath(world, planet);
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        const std::vector<ComposedPage> strokes = EveryPage(*service.FindPlanetPageOverlay(planet)->Layer);

        history.Execute(EmptyingStroke(world, planet));
        if (savedEmpty)
        {
            ASSERT_TRUE(doc.Save());
            ASSERT_FALSE(std::filesystem::exists(live));
        }
        history.Undo();
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        history.Redo();
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Skipped);
        history.Undo();

        const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scenePath);
        (void)Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
        service.ResetPlanetSculpt();
        service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel, layer);
        const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
        ASSERT_TRUE(overlay && overlay->Layer) << "the restored scene names a layer file that is not there";
        EXPECT_TRUE(EveryPage(*overlay->Layer) == strokes) << "strokes are lost";
    }
}

// A sculpt becomes empty, or comes back, and no edit reports it. The next autosave tick marks the backup as older, or
// takes the mark away, and the tick after it writes nothing. The same when the empty sculpt was seen with autosave off.
TEST_F(PlanetHeightLayerSaveTests, AnUnreportedEmptySculptMarksTheBackupOlderWhileItIsEmpty)
{
    for (const bool seenWhileOff : {false, true})
    {
        SCOPED_TRACE(seenWhileOff);
        TerrainService::Get().ResetPlanetSculpt();
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        const ECS::EntityHandle planet = MakeSculptedPlanet(world);
        const std::filesystem::path scenePath = m_Dir / (seenWhileOff ? "OffQuietly.scene" : "Quietly.scene");
        ASSERT_TRUE(doc.SaveAs(scenePath));
        const auto isOlder = [&scenePath] { return Editor::ScanForSceneRecovery(scenePath).OlderThanLastChanges; };
        const auto tick = [&doc] { return doc.SaveBackupCopy(Editor::SceneBackupRequest::WriteIfChanged); };
        doc.MarkDirty();
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        ASSERT_EQ(tick(), Editor::SceneBackupWrite::Written);

        const std::unique_ptr<Editor::PlanetSculptStrokeCommand> emptying = EmptyingStroke(world, planet);
        emptying->Do();
        if (seenWhileOff)
        {
            doc.MarkBackupOlderAfterChanges();
        }
        else
        {
            EXPECT_EQ(tick(), Editor::SceneBackupWrite::Written);
            EXPECT_EQ(tick(), Editor::SceneBackupWrite::UpToDate) << "the sculpt is empty still";
        }
        EXPECT_TRUE(isOlder());

        emptying->Undo();
        EXPECT_EQ(tick(), Editor::SceneBackupWrite::Written);
        EXPECT_FALSE(isOlder());
        EXPECT_EQ(tick(), Editor::SceneBackupWrite::UpToDate);
    }
}

// While autosave is off, a stroke makes the backup older. The backup keeps its copy of each sculpt, and each planet its
// layer file and its reference.
TEST_F(PlanetHeightLayerSaveTests, AStrokeWhileAutosaveIsOffMarksTheBackupOlder)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const ECS::EntityHandle other = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "Switched.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const std::vector<std::filesystem::path> live = {LayerPath(world, planet), LayerPath(world, other)};
    const std::vector<std::vector<char>> liveBytes = {ReadAllBytes(live[0]), ReadAllBytes(live[1])};
    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(
        scenePath, world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid(), LayerPath(world, planet));
    const auto isOlder = [&scenePath] { return Editor::ScanForSceneRecovery(scenePath).OlderThanLastChanges; };
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::vector<char> stagedBytes = ReadAllBytes(staged);

    doc.MarkBackupOlderAfterChanges();
    EXPECT_FALSE(isOlder());
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 0.5f);
    Dab(other, {-0.3f, 1.0f, 0.4f}, 0.5f);
    doc.MarkBackupOlderAfterChanges();
    EXPECT_TRUE(isOlder());
    EXPECT_EQ(ReadAllBytes(staged), stagedBytes);
    EXPECT_EQ((std::vector<std::filesystem::path>{LayerPath(world, planet), LayerPath(world, other)}), live);
    EXPECT_EQ((std::vector<std::vector<char>>{ReadAllBytes(live[0]), ReadAllBytes(live[1])}), liveBytes);
}

// Another editor with the same scene saves it, which deletes the staged copies in the backup folder.
TEST_F(PlanetHeightLayerSaveTests, AnAutosaveWritesTheSculptAgainThatAnotherEditorDeletedFromTheBackup)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "Shared.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryScan before = Editor::ScanForSceneRecovery(scenePath);
    ASSERT_EQ(before.StagedPayloads.size(), 1u);
    const std::vector<char> sculpt = ReadAllBytes(before.StagedPayloads.front());

    Editor::RemoveSupersededStagedPayloads(scenePath, {});
    doc.MarkBackupOlderAfterChanges(); // the tick while autosave is off
    EXPECT_TRUE(Editor::ScanForSceneRecovery(scenePath).OlderThanLastChanges);
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryScan after = Editor::ScanForSceneRecovery(scenePath);
    ASSERT_EQ(after.StagedPayloads.size(), 1u) << "a crash loses the sculpt";
    EXPECT_EQ(ReadAllBytes(after.StagedPayloads.front()), sculpt);
}

// Another editor sculpts the same planet and saves after the autosave of this one. The saved sculpt is the later one,
// so no autosave brings the older copy back, and a restore leaves the saved sculpt.
TEST_F(PlanetHeightLayerSaveTests, ARestoreLeavesTheSculptThatAnotherEditorSavedAfterTheAutosave)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "Shared.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const std::filesystem::path live = LayerPath(world, planet);
    const std::vector<char> saved = ReadAllBytes(live);
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);

    std::filesystem::last_write_time(live, std::filesystem::last_write_time(live) + std::chrono::seconds(2));
    Editor::RemoveSupersededStagedPayloads(scenePath, {});
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    }
    const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
        Editor::ScanForSceneRecovery(scenePath), Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(restore.UnpromotedPayloads.empty());
    EXPECT_EQ(ReadAllBytes(live), saved) << "the restore puts an older sculpt over the saved one";
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "another editor saved its own changes"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "Save Scene asks before it writes them over"), 1u);

    Dab(planet, {-0.3f, 1.0f, 0.4f}, 0.5f);
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_EQ(Editor::ScanForSceneRecovery(scenePath).StagedPayloads.size(), 1u) << "a new stroke is in no backup";
}

// Another editor saves the sculpt that this one loaded or saved before, so the unsaved strokes here began from an
// earlier file.
TEST_F(PlanetHeightLayerSaveTests, TheRestoreQuestionNamesASculptThatAnotherEditorSavedAfterTheStrokesBegan)
{
    auto& service = TerrainService::Get();
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "Shared.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const std::filesystem::path live = LayerPath(world, planet);
    const auto anotherEditorSaves = [&]
    {
        std::filesystem::last_write_time(live, std::filesystem::last_write_time(live) + std::chrono::seconds(2));
        Editor::RemoveSupersededStagedPayloads(scenePath, {});
    };
    // A plain save stops before it replaces the file of the other editor.
    const auto saveOverTheOtherEditor = [&] { return doc.Save(Editor::DegradedSavePolicy::SaveAnyway); };
    const auto isNamedAfterAStroke = [&]
    {
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 0.5f);
        doc.MarkDirty();
        EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        const std::string question = Editor::SceneRecoveryPromptText(Editor::ScanForSceneRecovery(scenePath), {});
        const std::size_t sentence = question.find("saved after the autosaved changes to them began");
        return sentence != std::string::npos &&
               question.find(PathToUtf8(live.filename()), sentence) != std::string::npos;
    };
    EXPECT_FALSE(isNamedAfterAStroke());
    anotherEditorSaves();
    EXPECT_TRUE(isNamedAfterAStroke()) << "between two autosaves";
    ASSERT_TRUE(saveOverTheOtherEditor());
    EXPECT_FALSE(isNamedAfterAStroke()) << "the last save was this editor's";

    ASSERT_TRUE(doc.Save());
    anotherEditorSaves();
    EXPECT_TRUE(isNamedAfterAStroke()) << "before the first autosave";

    ASSERT_TRUE(saveOverTheOtherEditor());
    service.ResetPlanetSculpt();
    const GUID layer = world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();
    service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel, layer);
    EXPECT_FALSE(isNamedAfterAStroke()) << "the strokes began from the file as it is";
    anotherEditorSaves();
    EXPECT_TRUE(isNamedAfterAStroke()) << "after a load";

    // The sculpt goes back to one from before the save of the other editor.
    ASSERT_TRUE(saveOverTheOtherEditor());
    service.SnapshotPlanetSculptForPlay();
    service.ResetPlanetSculpt(); // a game that loads a scene in Play
    anotherEditorSaves();
    service.EnsurePlanetHeightLayerLoaded(planet, kPlanetName, kFaceSamples, kTexel, layer);
    service.RestorePlanetSculptFromPlaySnapshot();
    EXPECT_TRUE(isNamedAfterAStroke()) << "after Stop";

    ASSERT_TRUE(saveOverTheOtherEditor());
    anotherEditorSaves();
    const std::filesystem::path copy = m_Dir / "Copy.scene";
    {
        std::ofstream out(copy, std::ios::binary);
        out << "# read-only, so a Save As writes its terrain and stops at the scene file";
    }
    constexpr std::filesystem::perms kAllWrite = std::filesystem::perms::owner_write |
                                                 std::filesystem::perms::group_write |
                                                 std::filesystem::perms::others_write;
    std::filesystem::permissions(copy, kAllWrite, std::filesystem::perm_options::remove);
    Dab(planet, {0.3f, 1.0f, 0.4f}, 0.5f);
    EXPECT_FALSE(doc.SaveAs(copy));
    std::filesystem::permissions(copy, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    ASSERT_EQ(LayerPath(world, planet), live) << "control: the planet did not get its file back";
    EXPECT_TRUE(isNamedAfterAStroke()) << "after a Save As that stopped";
}

TEST_F(PlanetHeightLayerSaveTests, AnUndoOfTheEmptyingStrokeGivesBackTheWriteTimeOfTheLayer)
{
    auto& service = TerrainService::Get();
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const std::filesystem::path shared = m_Dir / "Planets" / "SharedHeight.gepage"; // a save does not delete it
    const ExternalLayerPlanet setup = MakePlanetWithExternalLayer(world, shared);
    ASSERT_TRUE(doc.SaveAs(m_Dir / "World.scene"));
    const auto loaded = service.FindPlanetPageOverlay(setup.Planet)->LayerWriteTime;
    ASSERT_TRUE(loaded.has_value());
    history.Execute(EmptyingStroke(world, setup.Planet));
    ASSERT_TRUE(doc.Save());
    std::filesystem::last_write_time(shared, *loaded + std::chrono::seconds(2)); // another editor saves it

    history.Undo();
    EXPECT_EQ(service.FindPlanetPageOverlay(setup.Planet)->LayerWriteTime, loaded);

    ASSERT_TRUE(doc.Save(Editor::DegradedSavePolicy::SaveAnyway)); // over the file of the other editor
    const auto saved = service.FindPlanetPageOverlay(setup.Planet)->LayerWriteTime;
    ASSERT_NE(saved, loaded) << "control: the save wrote the file";
    history.Redo();
    ASSERT_TRUE(doc.Save());
    history.Undo();
    EXPECT_EQ(service.FindPlanetPageOverlay(setup.Planet)->LayerWriteTime, saved) << "after a second undo";
}

// An undo of the emptying stroke after the save that cleared the reference gives the sculpt and the reference back,
// so the next save writes the sculpt into the layer file that the scene named before.
TEST_F(PlanetHeightLayerSaveTests, AnUndoOfTheEmptyingStrokeGivesBackTheSharedLayerReference)
{
    auto& service = TerrainService::Get();
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const std::filesystem::path scenePath = m_Dir / "World.scene";
    const ExternalLayerPlanet setup = MakePlanetWithExternalLayer(world, m_Dir / "Planets" / "SharedHeight.gepage");
    ASSERT_TRUE(doc.SaveAs(scenePath));
    history.Execute(EmptyingStroke(world, setup.Planet));
    ASSERT_TRUE(doc.Save());
    ASSERT_TRUE(world.GetComponent<Components::Terrain>(setup.Planet)->HeightLayerGuid.IsNull());

    history.Undo();

    EXPECT_EQ(world.GetComponent<Components::Terrain>(setup.Planet)->HeightLayerGuid.ToGuid(), setup.LayerGuid);
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(setup.Planet);
    ASSERT_NE(overlay, nullptr);
    EXPECT_EQ(overlay->LayerAsset, setup.LayerGuid) << "the layer loader would read the file over the restored sculpt";
    ASSERT_NE(overlay->Layer, nullptr);
    EXPECT_TRUE(EveryPage(*overlay->Layer) == setup.SavedPages);
    EXPECT_TRUE(NeedsSave(world, setup.Planet));
    ASSERT_TRUE(doc.Save());
    EXPECT_EQ(ReopenedLayerReference(scenePath), std::optional<GUID>(setup.LayerGuid));
}

// The change review keeps a stroke of Play after Stop. The scene does not hold the sculpt of a planet that Play switched
// on, so the stroke loads the planet's file first.
TEST_F(PlanetHeightLayerSaveTests, AKeptStrokeOfAPlanetWithNoLoadedSculptGoesOntoItsFile)
{
    auto& service = TerrainService::Get();
    Editor::UndoRedoService history;
    World world;
    const ExternalLayerPlanet setup = MakePlanetWithExternalLayer(world, m_Dir / "Planets" / "SharedHeight.gepage");
    auto stroke = BrushStroke(world, setup.Planet);
    const std::vector<ComposedPage> sculpted = EveryPage(*service.FindPlanetPageOverlay(setup.Planet)->Layer);
    ASSERT_FALSE(sculpted == setup.SavedPages);
    service.ResetPlanetSculpt();

    history.Execute(std::move(stroke));
    service.EnsurePlanetHeightLayerLoaded(setup.Planet, kPlanetName, kFaceSamples, kTexel, setup.LayerGuid);
    EXPECT_TRUE(EveryPage(*service.FindPlanetPageOverlay(setup.Planet)->Layer) == sculpted)
        << "the sculpt is not the file and the kept stroke";
    EXPECT_TRUE(NeedsSave(world, setup.Planet));
    history.Undo();
    EXPECT_TRUE(EveryPage(*service.FindPlanetPageOverlay(setup.Planet)->Layer) == setup.SavedPages);
}

// A stroke alone is not the planet's sculpt, so it never takes the place of a file that did not load.
TEST_F(PlanetHeightLayerSaveTests, AKeptStrokeIsRefusedWhenTheSculptFileOfItsPlanetIsDamagedOrMissing)
{
    auto& service = TerrainService::Get();
    const std::filesystem::path file = m_Dir / "Planets" / "SharedHeight.gepage";
    for (const bool missing : {false, true})
    {
        SCOPED_TRACE(missing ? "missing" : "damaged");
        Editor::UndoRedoService history;
        World world;
        const ExternalLayerPlanet setup = MakePlanetWithExternalLayer(world, file);
        auto stroke = BrushStroke(world, setup.Planet);
        service.ResetPlanetSculpt();
        if (missing)
            EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(file);
        else
            std::ofstream(file, std::ios::binary | std::ios::trunc) << "not a page store";

        std::vector<std::string> warnings;
        {
            TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
            history.Execute(std::move(stroke));
            Logger::Log::Flush();
        }
        EXPECT_FALSE(NeedsSave(world, setup.Planet)) << "a save would write the stroke alone";
        const std::string planetName = Editor::EntityDisplayName(world, setup.Planet);
        EXPECT_TRUE(OneLineHoldsAll(warnings, {planetName, "sculpt stroke of Play Mode is not in the scene"}))
            << "the stroke is lost with no message";
        service.ResetPlanetSculpt();
    }
}

// An undo gives back a reference that a later Save As replaced: the planet names the new scene's layer, and the sculpt
// that the undo restored stays the planet's sculpt.
TEST_F(PlanetHeightLayerSaveTests, AnUndoAfterASaveAsGivesBackTheNewScenesLayerWithTheRestoredSculpt)
{
    auto& service = TerrainService::Get();
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::filesystem::path source = m_Dir / "Source.scene";
    const std::filesystem::path copy = m_Dir / "Copy.scene";
    ASSERT_TRUE(doc.SaveAs(source));
    const std::vector<ComposedPage> sculpt = EveryPage(*service.FindPlanetPageOverlay(planet)->Layer);
    history.Execute(EmptyingStroke(world, planet));
    history.Undo();
    ASSERT_TRUE(doc.SaveAs(copy));
    const GUID copyLayer = world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();
    ASSERT_TRUE(IsInFolder(LayerPath(world, planet), Editor::SceneZonesFolderFor(copy)));
    history.Redo();
    ASSERT_TRUE(doc.Save());
    ASSERT_TRUE(world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.IsNull());

    history.Undo();

    EXPECT_EQ(world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid(), copyLayer);
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
    ASSERT_NE(overlay, nullptr);
    EXPECT_EQ(overlay->LayerAsset, copyLayer) << "the layer loader would read the file over the restored sculpt";
    ASSERT_NE(overlay->Layer, nullptr);
    EXPECT_TRUE(EveryPage(*overlay->Layer) == sculpt);
}

// An undo after the planet's sculpt was reset (the active planet changed identity) gives back the reference to the
// shared layer and lets the loader read the file, so the next stroke and save keep the file's sculpt.
TEST_F(PlanetHeightLayerSaveTests, AnUndoAfterTheSculptWasResetLoadsTheSharedLayerAndASaveKeepsItsPages)
{
    auto& service = TerrainService::Get();
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const std::filesystem::path scenePath = m_Dir / "World.scene";
    const std::filesystem::path sharedLayer = m_Dir / "Planets" / "SharedHeight.gepage";
    const ExternalLayerPlanet setup = MakePlanetWithExternalLayer(world, sharedLayer);
    ASSERT_TRUE(doc.SaveAs(scenePath));
    history.Execute(EmptyingStroke(world, setup.Planet));
    ASSERT_TRUE(doc.Save());
    service.ResetPlanetSculpt();

    history.Undo();

    ASSERT_EQ(world.GetComponent<Components::Terrain>(setup.Planet)->HeightLayerGuid.ToGuid(), setup.LayerGuid);
    service.EnsurePlanetHeightLayerLoaded(setup.Planet, kPlanetName, kFaceSamples, kTexel, setup.LayerGuid);
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(setup.Planet);
    ASSERT_NE(overlay, nullptr);
    EXPECT_TRUE(overlay->Layer && EveryPage(*overlay->Layer) == setup.SavedPages)
        << "the planet names the shared layer and the loader did not read the file";
    const Mathematics::Vector3 dabCenter{-0.3f, 1.0f, 0.4f};
    Dab(setup.Planet, dabCenter, 1.5f);
    std::shared_ptr<PageStreaming::HeightPageLayer> expected;
    ASSERT_EQ(PageStreaming::LoadHeightLayer(sharedLayer, expected), "");
    std::vector<PageStreaming::PageFaceRect> changed;
    TerrainECS::PlanetSculptDab(dabCenter, 0.05f, 1.5f).AddTo(*expected, changed);
    ASSERT_TRUE(doc.Save());

    std::shared_ptr<PageStreaming::HeightPageLayer> saved;
    ASSERT_EQ(PageStreaming::LoadHeightLayer(sharedLayer, saved), "");
    EXPECT_TRUE(EveryPage(*saved) == EveryPage(*expected)) << "the save wrote over the sculpt of the shared layer file";
}

// An undo after the planet's sculpt was reset and the modifier bake made the planet a layer record with modifiers only
// gives back the reference to the shared layer and lets the loader read the file, so a stroke and a save keep its sculpt.
TEST_F(PlanetHeightLayerSaveTests, AnUndoAfterAResetAndAModifierBakeLoadsTheSharedLayer)
{
    auto& service = TerrainService::Get();
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const std::filesystem::path scenePath = m_Dir / "World.scene";
    const std::filesystem::path sharedLayer = m_Dir / "Planets" / "SharedHeight.gepage";
    const ExternalLayerPlanet setup = MakePlanetWithExternalLayer(world, sharedLayer);
    ASSERT_TRUE(doc.SaveAs(scenePath));
    history.Execute(EmptyingStroke(world, setup.Planet));
    ASSERT_TRUE(doc.Save());
    service.ResetPlanetSculpt();
    auto* writeModifiers = &WriteOneModifierRect;
    service.WritePlanetModifierLayer(setup.Planet, kFaceSamples, true, writeModifiers);
    ASSERT_NE(service.FindPlanetPageOverlay(setup.Planet), nullptr);
    ASSERT_EQ(service.FindPlanetPageOverlay(setup.Planet)->Layer, nullptr);

    history.Undo();

    ASSERT_EQ(world.GetComponent<Components::Terrain>(setup.Planet)->HeightLayerGuid.ToGuid(), setup.LayerGuid);
    service.EnsurePlanetHeightLayerLoaded(setup.Planet, kPlanetName, kFaceSamples, kTexel, setup.LayerGuid);
    const TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(setup.Planet);
    ASSERT_NE(overlay, nullptr);
    EXPECT_TRUE(overlay->Layer && EveryPage(*overlay->Layer) == setup.SavedPages)
        << "the planet names the shared layer and the loader did not read the file";
    const Mathematics::Vector3 dabCenter{-0.3f, 1.0f, 0.4f};
    Dab(setup.Planet, dabCenter, 1.5f);
    std::shared_ptr<PageStreaming::HeightPageLayer> expected;
    ASSERT_EQ(PageStreaming::LoadHeightLayer(sharedLayer, expected), "");
    std::vector<PageStreaming::PageFaceRect> changed;
    TerrainECS::PlanetSculptDab(dabCenter, 0.05f, 1.5f).AddTo(*expected, changed);
    ASSERT_TRUE(doc.Save());

    std::shared_ptr<PageStreaming::HeightPageLayer> saved;
    ASSERT_EQ(PageStreaming::LoadHeightLayer(sharedLayer, saved), "");
    EXPECT_TRUE(EveryPage(*saved) == EveryPage(*expected)) << "the save wrote over the sculpt of the shared layer file";
}

// An undo of the emptying stroke after a later save gave the scene a layer file of its own keeps that reference, so a
// save of the restored sculpt writes into the scene's own file and the shared file keeps its bytes.
TEST_F(PlanetHeightLayerSaveTests, AnUndoAfterALaterSaveGaveTheSceneItsOwnLayerKeepsThatLayer)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const std::filesystem::path scenePath = m_Dir / "World.scene";
    const std::filesystem::path sharedLayer = m_Dir / "Planets" / "SharedHeight.gepage";
    const ExternalLayerPlanet setup = MakePlanetWithExternalLayer(world, sharedLayer);
    ASSERT_TRUE(doc.SaveAs(scenePath));
    const std::vector<char> sharedBytes = ReadAllBytes(sharedLayer);
    history.Execute(EmptyingStroke(world, setup.Planet));
    ASSERT_TRUE(doc.Save());
    Dab(setup.Planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_TRUE(doc.Save());
    const GUID own = world.GetComponent<Components::Terrain>(setup.Planet)->HeightLayerGuid.ToGuid();
    ASSERT_TRUE(IsInFolder(LayerPath(world, setup.Planet), Editor::SceneZonesFolderFor(scenePath)));

    history.Undo();

    EXPECT_EQ(world.GetComponent<Components::Terrain>(setup.Planet)->HeightLayerGuid.ToGuid(), own)
        << "the undo gave back the shared layer reference over the scene's own layer";
    ASSERT_TRUE(doc.Save());
    EXPECT_EQ(ReadAllBytes(sharedLayer), sharedBytes) << "the save wrote the restored sculpt into the shared layer file";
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
    ASSERT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 1u);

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
    ASSERT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::StageBackup, &ledger), 1u);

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
    EXPECT_FALSE(NeedsSave(world, planet));
    EXPECT_EQ(Flush(world, scenePath, Editor::ZonePayloadFlushMode::SaveMintAndSwap), 0u);
    ASSERT_TRUE(std::filesystem::exists(live)) << "the save deleted the refused file";
    EXPECT_EQ(std::filesystem::file_size(live), damagedSize) << "the save wrote over the refused file";
    EXPECT_EQ(world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid(), reference);
}

// A height layer of one face is not a planet's sculpt: the load refuses it with the reason, and the
// brush does not make a new sculpt in its place. The warning names the file as the disk spells it.
TEST_F(PlanetHeightLayerSaveTests, AOneFaceLayerIsRefusedAndTheBrushKeepsItsPlace)
{
    auto& service = TerrainService::Get();
    World world;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::vector<PageStreaming::PageStoreLevel> levels =
        PageStreaming::BuildPageStoreLevels(kFaceSamples, kFaceSamples);
    PageStreaming::HeightPageLayer oneFace(1u, levels);
    oneFace.WriteLevel0(0u, PageStreaming::PageSampleRect{10u, 10u, 11u, 11u}, std::vector<float32>(4u, 1.0f));
    const std::filesystem::path file = m_Dir / "OneFace.gepage";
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
    EXPECT_FALSE(NeedsSave(world, planet));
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
    const std::string fileOnDisk = PathToUtf8(FileSystem::PathAsOnDisk(sculptPath));
    EXPECT_TRUE(OneLineHoldsAll(warnings, {kPlanetName, fileOnDisk, "651"}))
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

// The Terrain of a sculpted planet is removed, and a new one is added to the same entity. The new Terrain names no
// file, so it shows no sculpt, and the save gives it none.
TEST_F(PlanetHeightLayerSaveTests, ANewTerrainOnTheEntityOfAPlanetDoesNotTakeTheSavedSculpt)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const std::filesystem::path scenePath = m_Dir / "World.scene";
    ASSERT_TRUE(doc.SaveAs(scenePath));
    Components::Terrain fresh = *world.GetComponent<Components::Terrain>(planet);
    fresh.HeightLayerGuid.Clear();
    world.RemoveComponentImmediate<Components::Terrain>(planet);
    world.AddComponentImmediate(planet, fresh);

    DrawSculpt(world, planet);
    EXPECT_EQ(TerrainService::Get().FindPlanetPageOverlay(planet)->Layer, nullptr)
        << "the new planet has the old sculpt";
    ASSERT_TRUE(doc.Save());
    EXPECT_EQ(ReopenedLayerReference(scenePath), std::optional<GUID>(GUID::Null()));
}

// A planet that the editor does not draw has unsaved strokes, and a paste gives it a Terrain that names the sculpt file
// of another scene. The save writes no stroke into that file. The undo of the paste brings the strokes back.
TEST_F(PlanetHeightLayerSaveTests, APastedTerrainDoesNotPutTheStrokesOfThePlanetIntoItsFile)
{
    for (const Components::TerrainDomain domain :
         {Components::TerrainDomain::Spherical, Components::TerrainDomain::Planar})
    {
        SCOPED_TRACE(domain == Components::TerrainDomain::Planar ? "planar" : "spherical");
        const std::string name = domain == Components::TerrainDomain::Planar ? "Planar" : "Spherical";
        World world;
        const std::filesystem::path otherFile = m_Dir / name / "Other.gepage";
        const ExternalLayerPlanet other = MakePlanetWithExternalLayer(world, otherFile);
        const ExternalLayerPlanet setup =
            MakePlanetWithExternalLayerAndUnsavedDab(world, m_Dir / name / "Home.gepage");
        const std::vector<char> otherSculpt = ReadAllBytes(otherFile);
        Components::Terrain pasted = *world.GetComponent<Components::Terrain>(other.Planet);
        pasted.Domain = domain;
        world.DestroyEntityImmediate(other.Planet);
        const Components::Terrain authored = *world.GetComponent<Components::Terrain>(setup.Planet);
        world.AddComponentImmediate(setup.Planet, pasted);

        EXPECT_FALSE(TerrainService::Get().AnyPlanetHeightLayerNeedsSave(world));
        Flush(world, m_Dir / (name + ".scene"), Editor::ZonePayloadFlushMode::SaveMintAndSwap);
        EXPECT_TRUE(ReadAllBytes(otherFile) == otherSculpt) << "the strokes replaced the sculpt of the other scene";

        world.AddComponentImmediate(setup.Planet, authored);
        EXPECT_TRUE(NeedsSave(world, setup.Planet));
        EXPECT_TRUE(EveryPage(*TerrainService::Get().FindPlanetPageOverlay(setup.Planet)->Layer) ==
                    setup.SculptedPages);
    }
}

// No file has unsaved strokes. They stay with a Terrain that names no file or a file that the project does not have,
// and the save gives them a new file.
TEST_F(PlanetHeightLayerSaveTests, UnsavedStrokesStayWithATerrainThatNamesNoFileOfTheProject)
{
    for (const GUID& layer : {GUID::Null(), GUID::Generate()})
    {
        SCOPED_TRACE(layer.IsNull() ? "no file" : "a missing file");
        World world;
        const std::filesystem::path home = m_Dir / layer.ToString() / "Home.gepage";
        const ExternalLayerPlanet setup = MakePlanetWithExternalLayerAndUnsavedDab(world, home);
        const std::vector<char> savedSculpt = ReadAllBytes(home);
        Components::Terrain edited = *world.GetComponent<Components::Terrain>(setup.Planet);
        layer.IsNull() ? edited.HeightLayerGuid.Clear() : edited.HeightLayerGuid.Set(layer);
        world.AddComponentImmediate(setup.Planet, edited);

        DrawSculpt(world, setup.Planet);
        EXPECT_TRUE(NeedsSave(world, setup.Planet)) << "the strokes are lost with no message";
        EXPECT_EQ(Flush(world, m_Dir / "World.scene", Editor::ZonePayloadFlushMode::SaveMintAndSwap), 1u);
        EXPECT_TRUE(ReadAllBytes(home) == savedSculpt);
        TerrainService::Get().ResetPlanetSculpt();
        DrawSculpt(world, setup.Planet);
        EXPECT_TRUE(EveryPage(*TerrainService::Get().FindPlanetPageOverlay(setup.Planet)->Layer) ==
                    setup.SculptedPages);
    }
}

} // namespace
