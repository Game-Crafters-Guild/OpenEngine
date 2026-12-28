// A Save As writes the payloads of the open scene (terrain zones, the planet's height layer) into the zones folder
// of the new scene and points the saved scene at them. The files of the scene that the document came from keep
// their bytes, so the scene that the user wanted to keep stays as it was saved.
// A save, a failed save and a restore after a crash keep the sculpt of each planet, also of planets that name one file.
#include <gtest/gtest.h>

#include "../HangGuard.h"
#include "../TerrainZoneTexelTestAccess.h"
#include "Editor/Entities/ComponentRemoval.h"
#include "Editor/Entities/EntityDuplicate.h"
#include "EditorChangeNotifications.h"
#include "Inspectors/ComponentClipboard/ComponentPaste.h"
#include "Prefabs/PrefabHierarchyRows.h"
#include "Prefabs/PrefabInstanceDescriptions.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "Scene/SceneIO.h"
#include "Scene/WorldSnapshotCommand.h"
#include "Terrain/Planet/PlanetLayerReferences.h"
#include "Terrain/Planet/PlanetSculptStrokeCommand.h"
#include "Terrain/TerrainBrush/TerrainBrushSettings.h"
#include "Terrain/TerrainBrush/TerrainHandZoneStroke.h"
#include "Terrain/TerrainBrush/TerrainZoneStrokeCommand.h"
#include "Terrain/TerrainEntityProvisioning.h"
#include "Terrain/TerrainMaterialLibraryMint.h"
#include "Terrain/TerrainZonePayloadSaver.h"
#include "Types/PathUtils.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/History/HistoryComponentTargets.h"
#include "UndoRedo/RenameAssetCommand.h"
#include "UndoRedo/SceneViewDropUndoCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "CBTTerrainECS/TerrainProvisioning.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/HierarchyQueries.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderServices.h"
#include "FileSystem/FileSystem.h"
#include "PageStreaming/Height/HeightLayerStore.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "TerrainECS/Planet/PlanetSculptDab.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include "EngineLogCapture.h"
#include "SceneBackupTestFolders.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedFileSizeLimit.h"
#include "ScopedProjectSource.h"
#include "ScopedRenderingLoop.h"
#include "TestTempDir.h"
#include "ZoneFileReport.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine;
using GameEngine::ECS::World;
using GameEngine::TerrainECS::TerrainService;
using GameEngine::TerrainECS::TerrainZonePayload;
using GameEngine::TerrainECS::ZonePayloadFormat;

constexpr uint32 kFaceSamples = 1025;
// Longer than the longest autosave interval, so each call is one autosave tick.
constexpr float32 kOneAutoSaveTickSeconds = 301.0f;

using FileBytes = std::map<std::filesystem::path, std::vector<char>>;

std::vector<char> ReadAllBytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The bytes of every file under `folder`.
FileBytes FilesUnder(const std::filesystem::path& folder)
{
    FileBytes files;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(folder, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
    {
        if (it->is_regular_file())
            files[it->path()] = ReadAllBytes(it->path());
    }
    return files;
}

// Expects that each file of `before` still has its bytes.
void ExpectUnchanged(const FileBytes& before)
{
    for (const auto& [path, bytes] : before)
        EXPECT_EQ(ReadAllBytes(path), bytes) << PathToUtf8(path) << " changed";
}

bool IsInFolder(const std::filesystem::path& file, const std::filesystem::path& folder)
{
    std::error_code ec;
    return std::filesystem::equivalent(file.parent_path(), folder, ec);
}

class SceneSaveAsPayloadTests : public ::testing::Test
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
        // A fresh service per test: the zone payloads and the planet layers are service state.
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
        SceneBackupTests::RemoveEachBackup();
        m_Dir = TestUtils::MakeUniqueTempDirectory("GameEngine_SceneSaveAsPayloadTests");
        std::error_code ec;
        std::filesystem::create_directories(m_Dir, ec);
        m_Source = m_Dir / "Source.scene";
        m_Copy = m_Dir / "Copy.scene";
        m_SecondCopy = m_Dir / "SecondCopy.scene";
        m_AssetRootDir = EngineCore::GetInstance().GetResolvedAssetRoot() / m_Dir.filename();
    }

    // Removes the scratch folders, their registry rows and the backups that autosave keeps for their scenes.
    void TearDown() override
    {
        // The service outlives a test. Strokes that stay there are unsaved work for the next test class.
        TerrainService::Shutdown();
        TerrainService::Initialize();
        std::error_code ec;
        for (const std::filesystem::path& scene : {m_Source, m_Copy, m_SecondCopy})
            std::filesystem::remove_all(Editor::SceneBackupFolderFor(scene), ec);
        for (const std::filesystem::path& folder : {m_Dir, m_AssetRootDir})
        {
            SceneBackupTests::RemoveBackupFoldersOfScratch(folder);
            AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
            for (auto it = std::filesystem::recursive_directory_iterator(folder, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            {
                std::filesystem::permissions(it->path(), std::filesystem::perms::owner_write,
                                             std::filesystem::perm_options::add, ec);
                if (!assets.GetRegistry().GetAssetGUID(it->path()).IsNull())
                    assets.UnregisterAssetPath(it->path());
            }
            ec.clear();
            std::filesystem::remove_all(folder, ec);
        }
    }

    static AssetRegistry& Registry() { return EngineCore::GetInstance().GetAssetManager().GetRegistry(); }

    static std::filesystem::path FileOf(const GUID& guid)
    {
        AssetMetadata meta{};
        return Registry().TryGetAssetMetadata(guid, meta)
                   ? meta.Path.OnDisk()
                   : std::filesystem::path{};
    }

    // The saved sculpts that the manifest of the backup lists.
    std::optional<std::vector<GUID>> SavedLayersInBackup() const
    {
        return Editor::ReadSavedLayers(Editor::SceneBackupFolderFor(m_Source), m_Source);
    }

    // A sculpt zone whose resident payload is filled to `fill` and not saved.
    static ECS::EntityHandle MakeDirtyZone(World& world, float32 fill)
    {
        const GUID guid = GUID::Generate();
        const ECS::EntityHandle e = world.CreateEntity();
        Components::TerrainSculptZone z{};
        z.ExtentX = 16.0f;
        z.ExtentZ = 16.0f;
        z.PayloadRef.Set(guid);
        world.AddComponentImmediate(e, Components::Transform{});
        world.AddComponentImmediate(e, z);
        TerrainZonePayload p;
        p.Allocate(ZonePayloadFormat::SculptOffsetR32F, 8, 8);
        TestZoneTexels::Fill<float32>(p, fill);
        TerrainService::Get().SetZonePayload(guid, std::move(p));
        return e;
    }

    // Another program replaces the file of the payload `guid` with one whose offsets are all `fill`.
    static void ReplaceZoneFile(const GUID& guid, float32 fill)
    {
        TerrainZonePayload p;
        p.Allocate(ZonePayloadFormat::SculptOffsetR32F, 8, 8);
        TestZoneTexels::Fill<float32>(p, fill);
        const std::vector<uint8> bytes = TerrainECS::EncodeZonePayload(p);
        ASSERT_TRUE(FileSystem::ReplaceFileContents(FileOf(guid),
                                                    {reinterpret_cast<const char*>(bytes.data()), bytes.size()}));
    }

    static GUID ZoneGuid(World& world, ECS::EntityHandle zone)
    {
        const auto* z = world.GetComponent<Components::TerrainSculptZone>(zone);
        return z ? z->PayloadRef.ToGuid() : GUID::Null();
    }

    // A brush stroke over the whole payload `guid`: every offset becomes `fill`. It reads the payload first, as the
    // brush does.
    static void Stroke(const GUID& guid, float32 fill)
    {
        const TerrainZonePayload* p = TerrainService::Get().ResolveZonePayload(guid);
        ASSERT_NE(p, nullptr);
        std::optional<TerrainECS::ZoneTexelWriter> writer = TerrainService::Get().EditZoneTexels(guid);
        ASSERT_TRUE(writer.has_value());
        for (uint32 z = 0; z < p->Height(); ++z)
            for (uint32 x = 0; x < p->Width(); ++x)
                writer->Offset(x, z) = fill;
        TerrainService::Get().NotifyZonePayloadEdited(guid, 0, 0, static_cast<int32>(p->Width()),
                                                      static_cast<int32>(p->Height()));
    }

    // Opens `scenePath` in a new world and returns the first offset of its one sculpt zone, read from the zone's file.
    static std::optional<float32> ReopenedZoneOffset(const std::filesystem::path& scenePath,
                                                     std::filesystem::path& outZoneFile)
    {
        World world;
        Editor::SceneDocumentManager reader;
        reader.SetWorld(&world);
        if (!reader.OpenSceneReplace(scenePath))
            return std::nullopt;
        std::optional<float32> offset;
        world.Query<ECS::Read<Components::TerrainSculptZone>>().Each(
            [&](const Components::TerrainSculptZone& zone)
            {
                outZoneFile = FileOf(zone.PayloadRef.ToGuid());
                const GUID payloadGuid = zone.PayloadRef.ToGuid();
                if (const TerrainZonePayload* payload = TerrainService::Get().ResolveZonePayload(payloadGuid))
                    offset = TestZoneTexels::Offset(*payload, 0);
            });
        return offset;
    }

    // An active spherical planet with one unsaved sculpt dab.
    static ECS::EntityHandle MakePlanet(World& world, float32 radius = 2000.0f)
    {
        const ECS::EntityHandle entity = world.CreateEntity();
        Components::Terrain terrain{};
        terrain.Domain = Components::TerrainDomain::Spherical;
        terrain.PlanetRadius = radius;
        terrain.TerrainDataGeneration = 1; // the saver finds a provisioned terrain only
        world.AddComponentImmediate(entity, Components::Transform{});
        world.AddComponentImmediate(entity, terrain);
        return entity;
    }

    static ECS::EntityHandle MakeSculptedPlanet(World& world, float32 radius = 2000.0f)
    {
        const ECS::EntityHandle planet = MakePlanet(world, radius);
        Dab(planet, {0.2f, 1.0f, 0.1f}, 2.0f);
        return planet;
    }

    static void Dab(ECS::EntityHandle planet, const Mathematics::Vector3& center, float32 amplitude,
                    uint32 faceSamples = kFaceSamples)
    {
        TerrainService::Get().ApplyPlanetSculptDab(planet, faceSamples,
                                                   TerrainECS::PlanetSculptDab(center, 0.05f, amplitude));
    }

    static GUID LayerGuid(World& world, ECS::EntityHandle planet)
    {
        return world.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid();
    }

    static bool NeedsSave(World& world, ECS::EntityHandle planet)
    {
        return TerrainService::Get().PlanetHeightLayerNeedsSave(planet, LayerGuid(world, planet));
    }

    // What a frame of the editor does for the planet that it draws: the brush changes only a sculpt that is loaded.
    static void DrawSculpt(World& world, ECS::EntityHandle planet)
    {
        TerrainService::Get().EnsurePlanetHeightLayerLoaded(planet, "Planet", kFaceSamples, 1.0f,
                                                            LayerGuid(world, planet));
    }

    // A copy of `planet` with another radius. As the copy that a user makes, it names the layer file of `planet`.
    static ECS::EntityHandle CopyPlanet(World& world, ECS::EntityHandle planet, float32 radius)
    {
        Components::Terrain terrain = *world.GetComponent<Components::Terrain>(planet);
        terrain.PlanetRadius = radius;
        const ECS::EntityHandle copy = world.CreateEntity();
        world.AddComponentImmediate(copy, Components::Transform{});
        world.AddComponentImmediate(copy, terrain);
        DrawSculpt(world, copy);
        return copy;
    }

    // Writes the scene `outer`, which holds each of `scenes` as a subscene and nothing more. The first id is `id` and 0.
    static void WriteSceneWithSubscenes(const std::filesystem::path& outer,
                                        const std::vector<std::filesystem::path>& scenes,
                                        const std::string& id = "yard")
    {
        std::ofstream file(outer, std::ios::binary);
        file << "[scene name=\"Outer\" version=1]\n";
        for (std::size_t index = 0; index < scenes.size(); ++index)
            file << "[resource id=\"scene" << index << "\" path=\"" << PathToUtf8(scenes[index]) << "\"]\n";
        for (std::size_t index = 0; index < scenes.size(); ++index)
            file << "[subscene id=\"" << id << index << "\" source=\"scene" << index << "\"]\nenabled = true\n";
    }

    // Saves the scene `name`.scene with the planet "Home". An empty planet has no sculpt file.
    std::filesystem::path SaveSceneWithPlanet(const char* name, float32 radius = 2000.0f, bool empty = false) const
    {
        EditorRun inner;
        const ECS::EntityHandle planet = MakeSculptedPlanet(inner.Scene, radius);
        inner.Scene.AddComponentImmediate(planet, Components::MakeName("Home"));
        if (empty)
            TerrainService::Get().DropPlanetSculpt(planet);
        const std::filesystem::path scene = m_Dir / (std::string(name) + ".scene");
        EXPECT_TRUE(inner.Document.SaveAs(scene)) << inner.Document.GetLastSaveFailure().value_or("");
        return scene;
    }

    // Opens m_Source, which holds each of `scenes` as a subscene, and draws each planet once. Returns the planets.
    std::vector<ECS::EntityHandle> OpenWithSubscenes(World& world, Editor::SceneDocumentManager& document,
                                                     const std::vector<std::filesystem::path>& scenes,
                                                     const std::string& id = "yard") const
    {
        WriteSceneWithSubscenes(m_Source, scenes, id);
        EXPECT_TRUE(document.OpenSceneReplace(m_Source));
        std::vector<ECS::EntityHandle> planets;
        world.Query<ECS::Read<Components::Terrain>>().Each([&](ECS::EntityHandle planet, const Components::Terrain&)
                                                           { planets.push_back(planet); });
        EXPECT_EQ(planets.size(), scenes.size());
        for (const ECS::EntityHandle planet : planets)
            DrawSculpt(world, planet);
        return planets;
    }

    // The bytes of the layer file that a save of the sculpt of `planet` writes.
    std::vector<char> SculptBytes(ECS::EntityHandle planet) const
    {
        const std::filesystem::path file = m_Dir / "Sculpt.gepage";
        EXPECT_EQ(PageStreaming::SaveHeightLayer(*TerrainService::Get().FindPlanetPageOverlay(planet)->Layer, file), "");
        return ReadAllBytes(file);
    }

    static std::vector<char> LayerBytes(World& world, ECS::EntityHandle planet)
    {
        return ReadAllBytes(FileOf(LayerGuid(world, planet)));
    }

    // The samples of `layer` that the far view of a planet shows: the coarsest page of each face.
    static std::vector<float32> FarView(const PageStreaming::HeightPageLayer& layer)
    {
        std::vector<float32> samples(6 * PageStreaming::kPageSampleCount);
        const std::span<float32> all(samples);
        PageStreaming::PageAddress page{};
        page.Level = static_cast<uint8>(layer.Levels().size() - 1);
        for (; page.Face < 6; ++page.Face)
            layer.ApplyToPage(page, all.subspan(page.Face * PageStreaming::kPageSampleCount,
                                                PageStreaming::kPageSampleCount));
        return samples;
    }

    // Reads `scenePath` into a new world and returns the bytes of each planet's layer file, by the planet's radius. The
    // sculpts in memory stay, so a test can save again.
    static std::map<float32, std::vector<char>> ReopenedSculpts(const std::filesystem::path& scenePath)
    {
        World world;
        EXPECT_TRUE(Scene::ReadSceneInto(world, scenePath));
        return SculptFiles(world);
    }

    // The bytes of the layer file of each planet of `world`, by the planet's radius.
    static std::map<float32, std::vector<char>> SculptFiles(World& world)
    {
        std::map<float32, std::vector<char>> sculpts;
        world.Query<ECS::Read<Components::Terrain>>().Each(
            [&](const Components::Terrain& terrain)
            { sculpts[terrain.PlanetRadius] = ReadAllBytes(FileOf(terrain.HeightLayerGuid.ToGuid())); });
        return sculpts;
    }

    // A package that is mounted beside the project for the time of a test.
    class MountedPackage
    {
    public:
        MountedPackage()
        {
            AssetSourceDesc source{};
            source.Alias = kAlias;
            source.Root = m_Folder.Path();
            source.RequiresScan = false;
            source.RegisterFileWatcher = false;
            EXPECT_TRUE(EngineCore::GetInstance().GetAssetManager().RegisterSource(source));
        }

        ~MountedPackage()
        {
            AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
            bool isUnmounted = false;
            EXPECT_TRUE(assets.BeginUnregisterSource(kAlias, [&isUnmounted](bool) { isUnmounted = true; }));
            EXPECT_TRUE(Tests::HoldsBeforeHangGuard(
                [&]
                {
                    assets.Update();
                    return isUnmounted;
                }));
        }

        MountedPackage(const MountedPackage&) = delete;
        MountedPackage& operator=(const MountedPackage&) = delete;

        std::filesystem::path Add(const char* name, std::span<const char> bytes) const
        {
            const std::filesystem::path file = m_Folder.Path() / name;
            std::ofstream(file, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            EXPECT_TRUE(Registry().RegisterAssetByPath(file).IsOk());
            return file;
        }

        const std::filesystem::path& Path() const { return m_Folder.Path(); }

        // A prefab with one entity that has the component lines `lines`.
        GUID AddPrefab(const char* name, const std::string& lines) const
        {
            return Registry().GetAssetGUID(Add(name, "[prefab version=1]\n[entity id=\"root\"]\n" + lines));
        }

    private:
        static constexpr std::string_view kAlias = "ground-package";
        TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("ge_ground_package")};
    };

    // A prefab in `package` with one Hand Sculpt that names the ground in `file`.
    static GUID AddPrefabOfModifier(const MountedPackage& package, const std::filesystem::path& file)
    {
        return package.AddPrefab("PackagePad.prefab",
                                 "TerrainSculptZone.extentX = 16\nTerrainSculptZone.extentZ = 16\n"
                                 "TerrainSculptZone.payload = \"" +
                                     Registry().GetAssetGUID(file).ToString() + "\"\n");
    }

    // One run of the editor on a scene. The next run starts after a crash of this one.
    struct EditorRun
    {
        World Scene;
        Editor::UndoRedoService History;
        Editor::SceneDocumentManager Document;

        EditorRun()
        {
            Document.SetWorld(&Scene);
            Document.SetUndoRedoService(&History);
        }

        void Delete(ECS::EntityHandle planet)
        {
            History.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete planet", &Scene, nullptr,
                                                                            std::vector<ECS::EntityHandle>{planet}));
        }

        Editor::SceneBackupWrite Autosave()
        {
            Document.MarkDirty();
            return Document.SaveBackupCopy();
        }
    };

    // An editor with its scene dialogs.
    struct AutosavedEditor
    {
        Editor::UndoRedoService History;
        World Scene;
        Editor::EditorChangeNotifications Notifications;
        UIElement Root{"TestRoot"};
        Editor::SceneEditorController Controller;

        AutosavedEditor() { Controller.AttachToRoot(Root, Scene, Notifications, &History); }

        void Name(ECS::EntityHandle entity, const char* name)
        {
            Scene.AddComponentImmediate(entity, Components::MakeName(name));
        }

        // Runs one autosave and answers its notice, which names `planets`. No planets: it opens no notice.
        void ExpectNoticeAtTheNextAutosave(const std::filesystem::path& scenePath,
                                           const std::vector<Editor::NamedSculptBackupGap>& planets)
        {
            Controller.TickAutoSave(kOneAutoSaveTickSeconds, false);
            ASSERT_EQ(Controller.GetActiveModalKind(), planets.empty() ? "" : "notice");
            if (planets.empty())
                return;
            const auto* message = dynamic_cast<const Label*>(Root.FindById("confirm-action-message"_sid));
            ASSERT_NE(message, nullptr);
            EXPECT_EQ(message->GetText(), Editor::SceneBackupMissesSculptText(scenePath, planets));
            ASSERT_TRUE(Controller.RespondToActiveModal("ok", nullptr));
        }
    };

    // The run saves the scene with one planet. Autosave then finds only the copy of that planet, with its name and its
    // layer file. Returns the layer file.
    std::filesystem::path AutosaveTheCopyOfADeletedPlanet(EditorRun& run) const
    {
        const ECS::EntityHandle planet = MakeSculptedPlanet(run.Scene);
        run.Scene.AddComponentImmediate(planet, Components::MakeName("Planet"));
        EXPECT_TRUE(run.Document.SaveAs(m_Source));
        const std::filesystem::path layerFile = FileOf(LayerGuid(run.Scene, planet));
        run.Scene.AddComponentImmediate(CopyPlanet(run.Scene, planet, 2100.0f), Components::MakeName("Planet"));
        run.Delete(planet);
        EXPECT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
        return layerFile;
    }

    // Opens the scene in `run` with the answer Restore.
    void Restore(EditorRun& run) const
    {
        const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
            Editor::ScanForSceneRecovery(m_Source), Editor::SceneBackupChoice::Restore);
        ASSERT_TRUE(restore.OpenedFromBackup);
        ASSERT_TRUE(run.Document.OpenSceneRecovered(restore.ContentPathToOpen, m_Source));
    }

    // Another program writes the scene file, for example a pull: the scene as it is there, with one object more.
    void PullAnotherScene() const
    {
        std::ofstream(m_Source, std::ios::binary | std::ios::app) << "\n[entity id=\"pulled\"]\n";
    }

    // Opens in `run` the scene that a Restore of the backup writes beside m_Source. Returns its path.
    std::filesystem::path RestoreBeside(EditorRun& run) const
    {
        const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
            Editor::ScanForSceneRecovery(m_Source), Editor::SceneBackupChoice::Restore);
        EXPECT_EQ(PathToUtf8(restore.DocumentPath.filename()), PathToUtf8(m_Source.stem()) + " (Recovered).scene");
        EXPECT_FALSE(restore.OpenedFromBackup);
        EXPECT_TRUE(restore.UnpromotedPayloads.empty());
        EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Source).RecoveryPending()) << "the next open asks again";
        EXPECT_TRUE(run.Document.OpenSceneReplace(restore.DocumentPath));
        return restore.DocumentPath;
    }

    // The offer of the backup of m_Source after its file is gone.
    Editor::OrphanSceneBackup OrphanOfTheGoneSource() const
    {
        // Other tests can leave backups of scenes in other folders.
        for (const Editor::OrphanSceneBackup& orphan : Editor::ScanForOrphanSceneBackups())
            if (orphan.Scan.ScenePath.parent_path().filename() == m_Dir.filename())
                return orphan;
        ADD_FAILURE() << "the start offers no backup of the scene";
        return {};
    }

    // The backup of the scene at m_Source, as the offer after another scene took the path.
    Editor::OrphanSceneBackup OrphanWithTheSourcePathTaken() const
    {
        Editor::OrphanSceneBackup orphan;
        orphan.RecordedScenePath = "Source.scene";
        orphan.PathTaken = true;
        orphan.Scan = Editor::ScanForSceneRecovery(m_Source);
        orphan.Scan.AnotherSceneAtPath = true;
        return orphan;
    }

    // Opens m_Source with a subscene in `run` and autosaves strokes on the planet of the subscene. Returns the sculpts.
    std::map<float32, std::vector<char>> AutosaveStrokesOnASubscene(EditorRun& run) const
    {
        const ECS::EntityHandle planet =
            OpenWithSubscenes(run.Scene, run.Document, {SaveSceneWithPlanet("Yard")}).front();
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        EXPECT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
        return {{2000.0f, SculptBytes(planet)}};
    }

    // The first offset of each sculpt zone of `world`, read from its file or the memory, the lowest first.
    static std::vector<float32> ZoneOffsets(World& world)
    {
        std::vector<float32> offsets;
        for (const ECS::EntityHandle zone : SculptZones(world))
        {
            const TerrainZonePayload* payload = TerrainService::Get().ResolveZonePayload(ZoneGuid(world, zone));
            EXPECT_NE(payload, nullptr);
            if (payload)
                offsets.push_back(TestZoneTexels::Offset(*payload, 0));
        }
        std::ranges::sort(offsets);
        return offsets;
    }

    // Finds the planet and draws it once.
    static ECS::EntityHandle PlanetOfRadius(World& world, float32 radius)
    {
        ECS::EntityHandle found;
        world.Query<ECS::Read<Components::Terrain>>().Each(
            [&](ECS::EntityHandle planet, const Components::Terrain& terrain)
            {
                if (terrain.PlanetRadius == radius)
                    found = planet;
            });
        if (found.IsValid())
            DrawSculpt(world, found);
        return found;
    }

    // The two objects with a `TComponent`: the one that is no instance of a prefab, then the instance.
    template <typename TComponent>
    static std::pair<ECS::EntityHandle, ECS::EntityHandle> CopyAndInstance(World& world)
    {
        std::pair<ECS::EntityHandle, ECS::EntityHandle> found;
        world.Query<ECS::Read<TComponent>>().Each(
            [&](ECS::EntityHandle entity, const TComponent&)
            { (Editor::FindInstanceRoot(world, entity).IsValid() ? found.second : found.first) = entity; });
        return found;
    }

    static void SetWritable(const std::filesystem::path& path, bool writable)
    {
        using std::filesystem::perm_options;
        using std::filesystem::perms;
        constexpr perms kAllWrite = perms::owner_write | perms::group_write | perms::others_write;
        std::filesystem::permissions(path, writable ? perms::owner_write : kAllWrite,
                                     writable ? perm_options::add : perm_options::remove);
    }

    // The one entity of `world` with a `Component`.
    template <typename Component>
    static ECS::EntityHandle Only(World& world)
    {
        ECS::EntityHandle found{};
        world.Query<ECS::Read<Component>>().Each([&found](ECS::EntityHandle entity, const Component&)
                                                 { found = entity; });
        return found;
    }

    static Editor::PastedComponent CopySculpt(const World& world, ECS::EntityHandle zone)
    {
        Editor::PastedComponent copied{ECS::GetComponentTypeId<Components::TerrainSculptZone>(), {}};
        EXPECT_TRUE(world.CaptureComponentBytes(zone, copied.TypeId, copied.Bytes));
        return copied;
    }

    // A new object of the terrain, for a modifier.
    static ECS::EntityHandle NewZoneEntity(World& world)
    {
        const ECS::EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, Components::Transform{});
        world.AddComponentImmediate(entity, Components::Parent{Only<Components::Terrain>(world)});
        return entity;
    }

    // Pastes `copied` on `entity`. Returns the text for the person.
    static std::string Paste(World& world, Editor::UndoRedoService& history,
                             const Editor::SceneDocumentManager& document, ECS::EntityHandle entity,
                             const Editor::PastedComponent& copied)
    {
        const Editor::ComponentPasteResult result = Editor::CommitComponentPaste(
            world, &history, nullptr, entity, "Paste Component", {copied}, nullptr, &document);
        EXPECT_TRUE(result.Pasted) << result.Notice;
        return result.Notice;
    }
    static std::string Paste(EditorRun& run, ECS::EntityHandle entity, const Editor::PastedComponent& copied)
    {
        return Paste(run.Scene, run.History, run.Document, entity, copied);
    }

    // The Remove Component row of the Inspector, on a Hand Sculpt.
    static void RemoveSculpt(World& world, Editor::UndoRedoService& history, ECS::EntityHandle zone)
    {
        Editor::CommitComponentRemoval(world, &history, nullptr, zone,
                                       ECS::GetComponentTypeId<Components::TerrainSculptZone>(), "Remove");
    }

    static std::vector<ECS::EntityHandle> SculptZones(World& world)
    {
        std::vector<ECS::EntityHandle> zones;
        world.Query<ECS::Read<Components::TerrainSculptZone>>().Each(
            [&zones](ECS::EntityHandle entity, const Components::TerrainSculptZone&) { zones.push_back(entity); });
        return zones;
    }

    // A terrain with one unsaved Hand Sculpt.
    static ECS::EntityHandle MakeSculptedTerrain(World& world)
    {
        const ECS::EntityHandle zone = MakeDirtyZone(world, 2.0f);
        world.AddComponentImmediate(zone, Components::Parent{MakeTerrain(world)});
        return zone;
    }

    // The world poses that the brush reads, of `terrain` and of each Hand Sculpt.
    static void UpdateWorldPoses(World& world, ECS::EntityHandle terrain)
    {
        world.AddComponentImmediate(terrain, Components::ComputeWorldPose(world, terrain));
        for (const ECS::EntityHandle each : SculptZones(world))
            world.AddComponentImmediate(each, Components::ComputeWorldPose(world, each));
    }

    // A stroke of the Terrain Brush on `zone`, a Hand Sculpt around the origin, from there to a place past its edge. An
    // undo of the stroke calls `notifications` again.
    static void Brush(Editor::UndoRedoService& history, Editor::EditorChangeNotifications& notifications, World& world,
                      ECS::EntityHandle zone)
    {
        const ECS::EntityHandle terrain = world.GetComponent<Components::Parent>(zone)->Entity;
        UpdateWorldPoses(world, terrain);
        ASSERT_NE(TerrainService::Get().ResolveZonePayload(ZoneGuid(world, zone)), nullptr);

        Editor::SceneTools::TerrainBrushSettings settings;
        Editor::SceneTools::TerrainHandZoneStroke stroke(world, TerrainService::Get(), &history, &notifications);
        const std::vector<ECS::EntityHandle> selection{zone};
        ASSERT_TRUE(stroke.Begin(terrain, selection, Mathematics::WorldPosition{}, settings, 0.25f));
        stroke.Dab(terrain, Mathematics::WorldPosition{30.0, 0.0, 0.0}, settings, 0.25f);
        ASSERT_TRUE(stroke.End(settings));
    }

    // The first stroke of the Terrain Brush on `terrain`: its step makes a Hand Sculpt.
    static void BrushANewZone(Editor::UndoRedoService& history, Editor::EditorChangeNotifications& notifications,
                              World& world, ECS::EntityHandle terrain)
    {
        world.AddComponentImmediate(terrain, Components::ComputeWorldPose(world, terrain));
        Editor::SceneTools::TerrainBrushSettings settings;
        Editor::SceneTools::TerrainHandZoneStroke stroke(world, TerrainService::Get(), &history, &notifications);
        ASSERT_TRUE(stroke.Begin(terrain, {}, Mathematics::WorldPosition{}, settings, 0.25f));
        ASSERT_TRUE(stroke.End(settings));
        ASSERT_EQ(SculptZones(world).size(), 1u);
    }

    // Brush on a zone of the open scene: the zone grows.
    static void BrushOverTheEdge(Editor::UndoRedoService& history, Editor::EditorChangeNotifications& notifications,
                                 World& world, ECS::EntityHandle zone)
    {
        const float32 extent = world.GetComponent<Components::TerrainSculptZone>(zone)->ExtentX;
        ASSERT_NO_FATAL_FAILURE(Brush(history, notifications, world, zone));
        ASSERT_GT(world.GetComponent<Components::TerrainSculptZone>(zone)->ExtentX, extent) << "the zone did not grow";
    }

    // A Hand Sculpt as a scene file and its data file give it.
    struct SavedZone
    {
        float32 ExtentX = 0.0f;
        std::vector<float32> Heights;
        std::filesystem::path File;
    };

    // The Hand Sculpts of `scene`, the smallest first, read from the disk. It ends every open document's terrain.
    static std::vector<SavedZone> ReadSavedZones(const std::filesystem::path& scene)
    {
        TerrainService::Shutdown();
        TerrainService::Initialize();
        World world;
        Editor::SceneDocumentManager reader;
        reader.SetWorld(&world);
        EXPECT_TRUE(reader.OpenSceneReplace(scene));
        std::vector<SavedZone> zones;
        for (const ECS::EntityHandle zone : SculptZones(world))
        {
            const GUID guid = ZoneGuid(world, zone);
            const TerrainZonePayload* data = TerrainService::Get().ResolveZonePayload(guid);
            zones.push_back({.ExtentX = world.GetComponent<Components::TerrainSculptZone>(zone)->ExtentX,
                             .Heights = data ? TestZoneTexels::Rows<float32>(*data) : std::vector<float32>{},
                             .File = FileOf(guid)});
        }
        std::ranges::sort(zones, {}, &SavedZone::ExtentX);
        return zones;
    }

    // The first height of each Hand Sculpt of `scene`, by its data file, read from the disk (ReadSavedZones).
    static std::map<std::filesystem::path, float32> SavedGround(const std::filesystem::path& scene)
    {
        std::map<std::filesystem::path, float32> ground;
        for (const SavedZone& zone : ReadSavedZones(scene))
            ground[zone.File] = zone.Heights.empty() ? -1.0f : zone.Heights.front();
        return ground;
    }

    // Saves a scene file with a terrain that has one Hand Sculpt.
    static void SaveSculptedTerrain(const std::filesystem::path& scene)
    {
        EditorRun first;
        (void)MakeSculptedTerrain(first.Scene);
        EXPECT_TRUE(first.Document.SaveAs(scene));
    }

    struct SceneAndPartZones
    {
        ECS::EntityHandle Own;      // of the open scene
        ECS::EntityHandle OfPart;   // of the subscene
        std::filesystem::path File; // the data file that OfPart names
    };

    // Opens m_Source in `run` with the scene `part` as a subscene. Each has one Hand Sculpt (SaveSculptedTerrain).
    SceneAndPartZones OpenWithSubscene(EditorRun& run, const std::filesystem::path& part) const
    {
        std::ofstream(m_Source, std::ios::binary | std::ios::app)
            << "\n[resource id=\"part\" path=\"" << PathToUtf8(part)
            << "\"]\n[subscene id=\"yard\" source=\"part\"]\nenabled = true\n";
        EXPECT_TRUE(run.Document.OpenSceneReplace(m_Source));
        SceneAndPartZones zones;
        for (const ECS::EntityHandle zone : SculptZones(run.Scene))
            (Scene::IsEntityOfSubscene(run.Scene, zone) ? zones.OfPart : zones.Own) = zone;
        EXPECT_TRUE(zones.Own.IsValid() && zones.OfPart.IsValid());
        zones.File = FileOf(ZoneGuid(run.Scene, zones.OfPart));
        return zones;
    }

    // OpenWithSubscene with a copy of the file of m_Source as the subscene, so the zones of both name one data file.
    SceneAndPartZones OpenWithItsCopyAsSubscene(EditorRun& run) const
    {
        const std::filesystem::path part = m_Dir / "Part.scene";
        SaveSculptedTerrain(m_Source);
        std::filesystem::copy_file(m_Source, part);
        const SceneAndPartZones zones = OpenWithSubscene(run, part);
        EXPECT_EQ(ZoneGuid(run.Scene, zones.Own), ZoneGuid(run.Scene, zones.OfPart));
        return zones;
    }

    // Paints on the subscene's zone, saves the open scene under a new name when `saveAs`, takes the stroke back, paints
    // it again when `redo`, and saves. The open scene keeps the ground from before the stroke.
    void ExpectTheGroundOfEachSceneAfterAnUndo(bool saveAs, bool redo) const
    {
        const std::vector<float32> flat(64, 2.0f);
        std::vector<float32> stroked;
        std::filesystem::path file;
        {
            Editor::EditorChangeNotifications notifications;
            EditorRun run;
            const SceneAndPartZones zones = OpenWithItsCopyAsSubscene(run);
            file = zones.File;
            ASSERT_NO_FATAL_FAILURE(Brush(run.History, notifications, run.Scene, zones.OfPart));
            stroked = TestZoneTexels::Rows<float32>(
                *TerrainService::Get().GetZonePayload(ZoneGuid(run.Scene, zones.OfPart)));
            ASSERT_NE(stroked, flat) << "the stroke painted nothing";
            if (saveAs)
                ASSERT_TRUE(run.Document.SaveAs(m_Copy));
            run.History.Undo();
            EXPECT_EQ(run.History.GetUndoCount(), 0u) << "the stroke has more than one step";
            if (redo)
                run.History.Redo();
            ASSERT_TRUE(run.Document.Save());
        }
        const std::vector<SavedZone> saved = ReadSavedZones(saveAs ? m_Copy : m_Source);
        ASSERT_EQ(saved.size(), 2u);
        EXPECT_NE(saved[0].File, saved[1].File);
        for (const SavedZone& zone : saved)
            EXPECT_EQ(zone.Heights, redo && zone.File == file ? stroked : flat) << zone.File;
    }

    // The payload reference of the first sculpt zone of `world`.
    static GUID FirstZoneGuid(World& world)
    {
        GUID guid;
        world.Query<ECS::Read<Components::TerrainSculptZone>>().Each(
            [&](const Components::TerrainSculptZone& zone) { guid = zone.PayloadRef.ToGuid(); });
        return guid;
    }

    // The state of `zone` that the brush records for the undo of a stroke.
    static Editor::ZoneStrokeState CaptureZone(World& world, ECS::EntityHandle zone)
    {
        Editor::ZoneStrokeState state;
        state.Sculpt = *world.GetComponent<Components::TerrainSculptZone>(zone);
        state.Transform = *world.GetComponent<Components::Transform>(zone);
        state.Payload = *TerrainService::Get().ResolveZonePayload(ZoneGuid(world, zone));
        return state;
    }

    // A brush stroke over the whole zone (Stroke), recorded in `history` as the brush records it.
    static void RecordedStroke(Editor::UndoRedoService& history, World& world, ECS::EntityHandle zone, float32 fill)
    {
        const GUID guid = ZoneGuid(world, zone);
        Editor::ZoneStrokeState before = CaptureZone(world, zone);
        Stroke(guid, fill);
        Editor::ZoneStrokeState after = CaptureZone(world, zone);
        history.CommitAlreadyApplied(std::make_unique<Editor::TerrainZoneStrokeCommand>(
            &world, nullptr, &TerrainService::Get(), zone, guid, false, std::move(before), std::move(after)));
    }

    static ECS::EntityHandle MakeTerrain(World& world)
    {
        const ECS::EntityHandle terrain = world.CreateEntity();
        world.AddComponentImmediate(terrain, Components::Transform{});
        world.AddComponentImmediate(terrain, Components::Terrain{});
        return terrain;
    }

    // A brush stroke on the sculpt that is in memory, with its undo step.
    static void RecordedDab(Editor::UndoRedoService& history, World& world, ECS::EntityHandle planet,
                            const Mathematics::Vector3& center, float32 amplitude, uint32 faceSamples = kFaceSamples)
    {
        auto& service = TerrainService::Get();
        service.BeginPlanetSculptStroke(planet, faceSamples);
        Dab(planet, center, amplitude, faceSamples);
        std::vector<PageStreaming::HeightPageLayerPage> before = service.TakePlanetSculptStroke(planet);
        std::vector<PageStreaming::HeightPageLayerPage> after = service.CopyPlanetSculptPages(planet, before);
        history.CommitAlreadyApplied(std::make_unique<Editor::PlanetSculptStrokeCommand>(
            &service, &world, planet, std::move(before), std::move(after)));
    }

    // Makes `planet` name `layer`, as the paste of a Terrain does, and draws the planet.
    static void RecordedLayer(Editor::UndoRedoService& history, World& world, ECS::EntityHandle planet,
                              const GUID& layer)
    {
        ASSERT_TRUE(Editor::CommitEntityComponentsEdit(world, planet, &history, nullptr, "Paste Terrain", [&] {
            Components::Terrain edited = *world.GetComponent<Components::Terrain>(planet);
            edited.HeightLayerGuid.Set(layer);
            world.AddComponentImmediate(planet, edited);
            return true;
        }));
        DrawSculpt(world, planet);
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

    static GUID LibraryGuid(World& world, ECS::EntityHandle terrain)
    {
        return world.GetComponent<Components::Terrain>(terrain)->MaterialLibraryGuid.ToGuid();
    }

    std::size_t CountLibraries() const
    {
        std::size_t libraries = 0;
        for (const auto& [path, bytes] : FilesUnder(m_AssetRootDir))
            libraries += path.extension() == ".terrainmatlib" ? 1u : 0u;
        return libraries;
    }

    // Writes `bytes` as the file `path` and removes its write permission, so a save onto it fails.
    static void MakeReadOnlyFile(const std::filesystem::path& path, const std::string& bytes)
    {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        {
            std::ofstream out(path, std::ios::binary);
            out << bytes;
        }
        using std::filesystem::perms;
        constexpr perms kAllWrite = perms::owner_write | perms::group_write | perms::others_write;
        std::filesystem::permissions(path, kAllWrite, std::filesystem::perm_options::remove);
    }

    std::filesystem::path m_Dir;
    std::filesystem::path m_Source;
    std::filesystem::path m_Copy;
    std::filesystem::path m_SecondCopy;
    std::filesystem::path m_AssetRootDir; // a folder of this test under the project's asset root
};

// The reported case: a stroke after the last save, then Save As. The new scene holds the stroke in its own zones
// folder, and no file of the source scene changes.
TEST_F(SceneSaveAsPayloadTests, ASaveAsWritesAnUnsavedStrokeIntoTheNewSceneAndKeepsTheSourceFiles)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    Stroke(ZoneGuid(world, zone), 2.0f);
    const FileBytes sourceFiles = FilesUnder(m_Dir);
    ASSERT_FALSE(FilesUnder(Editor::SceneZonesFolderFor(m_Source)).empty());

    ASSERT_TRUE(doc.SaveAs(m_Copy));

    ExpectUnchanged(sourceFiles);
    ASSERT_TRUE(doc.GetScenePath().has_value());
    EXPECT_EQ(*doc.GetScenePath(), m_Copy);
    EXPECT_FALSE(doc.IsDirty());
    EXPECT_FALSE(TerrainService::Get().AnyZonePayloadNeedsSave()) << "the stroke is saved, in the new scene";
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Copy, zoneFile), std::optional<float32>(2.0f)) << "the new scene holds the stroke";
    EXPECT_TRUE(IsInFolder(zoneFile, Editor::SceneZonesFolderFor(m_Copy))) << PathToUtf8(zoneFile);
    std::filesystem::path sourceZoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Source, sourceZoneFile), std::optional<float32>(1.0f))
        << "the source scene keeps its saved zone";
}

// A zone with no unsaved stroke moves to the new scene too, so the next stroke and Save write only the new scene.
TEST_F(SceneSaveAsPayloadTests, ASaveAfterASaveAsWritesOnlyTheFilesOfTheNewScene)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const FileBytes sourceFiles = FilesUnder(m_Dir);

    ASSERT_TRUE(doc.SaveAs(m_Copy));
    Stroke(ZoneGuid(world, zone), 3.0f);
    ASSERT_TRUE(doc.Save());

    ExpectUnchanged(sourceFiles);
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Copy, zoneFile), std::optional<float32>(3.0f));
    EXPECT_TRUE(IsInFolder(zoneFile, Editor::SceneZonesFolderFor(m_Copy))) << PathToUtf8(zoneFile);
}

// The planet's height layer follows the zones: the sculpt after the last save goes into the new scene's layer file.
TEST_F(SceneSaveAsPayloadTests, ASaveAsWritesAnUnsavedPlanetSculptIntoTheNewSceneAndKeepsTheSourceLayer)
{
    TerrainService& service = TerrainService::Get();
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    ASSERT_FALSE(LayerGuid(world, planet).IsNull());
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const FileBytes sourceFiles = FilesUnder(m_Dir);
    const std::filesystem::path sculpted = m_Dir / "Sculpted.gepage";
    ASSERT_EQ(PageStreaming::SaveHeightLayer(*service.FindPlanetPageOverlay(planet)->Layer, sculpted), "");

    ASSERT_TRUE(doc.SaveAs(m_Copy));

    ExpectUnchanged(sourceFiles);
    EXPECT_FALSE(NeedsSave(world, planet));
    World reopened;
    Editor::SceneDocumentManager reader;
    reader.SetWorld(&reopened);
    ASSERT_TRUE(reader.OpenSceneReplace(m_Copy));
    std::filesystem::path layer;
    reopened.Query<ECS::Read<Components::Terrain>>().Each(
        [&](const Components::Terrain& terrain) { layer = FileOf(terrain.HeightLayerGuid.ToGuid()); });
    EXPECT_TRUE(IsInFolder(layer, Editor::SceneZonesFolderFor(m_Copy))) << PathToUtf8(layer);
    EXPECT_EQ(ReadAllBytes(layer), ReadAllBytes(sculpted)) << "the new scene's layer holds the sculpt";
}

// A planar terrain that was a planet names a sculpt that is not in memory: the new scene gets a file of its own.
TEST_F(SceneSaveAsPayloadTests, ASaveAsOfAPlanetThatBecamePlanarGivesTheNewSceneItsOwnLayer)
{
    TerrainService& service = TerrainService::Get();
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const std::filesystem::path sourceLayer = FileOf(LayerGuid(world, planet));
    Components::Terrain planar = *world.GetComponent<Components::Terrain>(planet);
    planar.Domain = Components::TerrainDomain::Planar;
    world.AddComponentImmediate(planet, planar);
    service.ResetPlanetSculpt();
    const FileBytes sourceFiles = FilesUnder(m_Dir);

    ASSERT_TRUE(doc.SaveAs(m_Copy));

    ExpectUnchanged(sourceFiles);
    const std::filesystem::path layer = FileOf(LayerGuid(world, planet));
    EXPECT_TRUE(IsInFolder(layer, Editor::SceneZonesFolderFor(m_Copy))) << PathToUtf8(layer);
    EXPECT_EQ(ReadAllBytes(layer), ReadAllBytes(sourceLayer));
}

// A sculpt emptied since the last save: the Save As does not delete the source scene's layer file.
TEST_F(SceneSaveAsPayloadTests, ASaveAsOfAnEmptiedPlanetSculptKeepsTheSourceLayer)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    TerrainService::Get().ClearPlanetPageLayer(planet);
    const FileBytes sourceFiles = FilesUnder(m_Dir);

    ASSERT_TRUE(doc.SaveAs(m_Copy));

    ExpectUnchanged(sourceFiles);
    EXPECT_TRUE(LayerGuid(world, planet).IsNull()) << "the new scene has no layer";
}

// A Save As whose scene write fails keeps the source's files, the document's path and the unsaved stroke; a Save
// after it writes the stroke into the source scene.
TEST_F(SceneSaveAsPayloadTests, AFailedSaveAsKeepsTheSourceFilesAndTheUnsavedStroke)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const GUID sourceZone = ZoneGuid(world, zone);
    Stroke(sourceZone, 2.0f);
    {
        std::ofstream out(m_Copy, std::ios::binary);
        out << "# the target's own bytes\n";
    }
    using std::filesystem::perms;
    constexpr perms kAllWrite = perms::owner_write | perms::group_write | perms::others_write;
    std::filesystem::permissions(m_Copy, kAllWrite, std::filesystem::perm_options::remove);
    const FileBytes sourceFiles = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
    const std::vector<char> sourceScene = ReadAllBytes(m_Source);

    EXPECT_FALSE(doc.SaveAs(m_Copy));

    std::filesystem::permissions(m_Copy, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    ExpectUnchanged(sourceFiles);
    EXPECT_EQ(ReadAllBytes(m_Source), sourceScene);
    EXPECT_TRUE(doc.GetLastSaveFailure().has_value()) << "the failed save says so";
    ASSERT_TRUE(doc.GetScenePath().has_value());
    EXPECT_EQ(*doc.GetScenePath(), m_Source);
    EXPECT_EQ(ZoneGuid(world, zone), sourceZone) << "the zone still names the source scene's file";
    EXPECT_TRUE(TerrainService::Get().AnyZonePayloadNeedsSave()) << "the stroke is still unsaved";
    EXPECT_TRUE(FilesUnder(Editor::SceneZonesFolderFor(m_Copy)).empty()) << "the failed save leaves no zone file";

    ASSERT_TRUE(doc.Save());
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Source, zoneFile), std::optional<float32>(2.0f));
}

// A Save As copies the file of a zone without strokes. The file can be newer than the zone in memory, and the zone
// shows what its new file holds.
TEST_F(SceneSaveAsPayloadTests, ASaveAsOfAZoneWithoutStrokesShowsItsNewFile)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    ReplaceZoneFile(ZoneGuid(world, zone), 7.0f);

    ASSERT_TRUE(doc.SaveAs(m_Copy));

    const GUID copied = ZoneGuid(world, zone);
    TestUtils::ReportZoneFile(world, copied);
    const TerrainZonePayload* payload = TerrainService::Get().ResolveZonePayload(copied);
    ASSERT_NE(payload, nullptr);
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*payload, 0), 7.0f);
}

TEST_F(SceneSaveAsPayloadTests, AStrokeAfterASaveAsOfAZoneWithoutStrokesStays)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    ASSERT_TRUE(doc.SaveAs(m_Copy));
    const GUID copied = ZoneGuid(world, zone);

    Stroke(copied, 3.0f);
    TestUtils::ReportZoneFile(world, copied);

    const TerrainZonePayload* payload = TerrainService::Get().GetZonePayload(copied);
    ASSERT_NE(payload, nullptr);
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*payload, 0), 3.0f);
    EXPECT_TRUE(payload->NeedsSave);
}

// The Assets panel reports each file under a renamed folder. The zone here is read from a file that no save of this
// session wrote.
TEST_F(SceneSaveAsPayloadTests, AStrokeStaysWhenTheFolderOfTheSceneIsRenamed)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    std::filesystem::create_directories(m_AssetRootDir / "Village");
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_AssetRootDir / "Village" / "House.scene"));
    const GUID guid = ZoneGuid(world, zone);
    ReplaceZoneFile(guid, 7.0f);
    TerrainService::Get().ClearZonePayloads();
    Stroke(guid, 3.0f);

    const std::filesystem::path before = FileOf(guid);
    Editor::RenameAssetCommand rename(Editor::PlanAssetRename(m_AssetRootDir / "Village", "Town"), &assets, {});
    rename.Do();
    ASSERT_NE(FileOf(guid), before) << "the rename keeps the GUID and moves the file";
    TestUtils::ReportZoneFile(world, guid);

    const TerrainZonePayload* payload = TerrainService::Get().GetZonePayload(guid);
    ASSERT_NE(payload, nullptr) << "the report of the rename dropped the stroke";
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*payload, 0), 3.0f);
    EXPECT_TRUE(payload->NeedsSave);
}

// Play reads a file that changed, and Stop puts back the zone from before. A report after Stop reads the file again.
TEST_F(SceneSaveAsPayloadTests, AReportAfterPlayReadsTheFileThatChangedInPlay)
{
    auto& service = TerrainService::Get();
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const GUID guid = ZoneGuid(world, zone);

    service.SnapshotZonePayloadsForPlay();
    ReplaceZoneFile(guid, 7.0f);
    TestUtils::ReportZoneFile(world, guid);
    ASSERT_NE(service.ResolveZonePayload(guid), nullptr);
    service.RestoreZonePayloadsFromPlaySnapshot();
    TestUtils::ReportZoneFile(world, guid);

    const TerrainZonePayload* payload = service.ResolveZonePayload(guid);
    ASSERT_NE(payload, nullptr);
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*payload, 0), 7.0f);
}

// Undo of a stroke made before a Save As, one more stroke, Save: the zone stays on the new scene's file, so the
// source scene's files keep their bytes.
TEST_F(SceneSaveAsPayloadTests, AnUndoAfterASaveAsKeepsTheZoneOnTheNewScenesFile)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    RecordedStroke(history, world, zone, 2.0f);
    ASSERT_TRUE(doc.SaveAs(m_Copy));
    const FileBytes sourceFiles = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
    const std::vector<char> sourceScene = ReadAllBytes(m_Source);

    history.Undo();
    Stroke(ZoneGuid(world, zone), 5.0f);
    ASSERT_TRUE(doc.Save());

    ExpectUnchanged(sourceFiles);
    EXPECT_EQ(ReadAllBytes(m_Source), sourceScene);
    EXPECT_TRUE(IsInFolder(FileOf(ZoneGuid(world, zone)), Editor::SceneZonesFolderFor(m_Copy)));
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Copy, zoneFile), std::optional<float32>(5.0f));
}

// Undo and redo of a stroke made before a Save As, then Save: the redone stroke goes into the new scene's file.
TEST_F(SceneSaveAsPayloadTests, ARedoAfterASaveAsWritesTheStrokeIntoTheNewScenesFile)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    RecordedStroke(history, world, zone, 2.0f);
    ASSERT_TRUE(doc.SaveAs(m_Copy));
    const FileBytes sourceFiles = FilesUnder(Editor::SceneZonesFolderFor(m_Source));

    history.Undo();
    history.Redo();
    ASSERT_TRUE(doc.Save());

    ExpectUnchanged(sourceFiles);
    EXPECT_TRUE(IsInFolder(FileOf(ZoneGuid(world, zone)), Editor::SceneZonesFolderFor(m_Copy)));
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Copy, zoneFile), std::optional<float32>(2.0f));
}

// A zone deleted before a Save As comes back by undo: the next Save gives it a file of the new scene and leaves the
// source scene's file as it was.
TEST_F(SceneSaveAsPayloadTests, AZoneThatAnUndoBringsBackAfterASaveAsGetsAFileOfTheNewScene)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    Stroke(ZoneGuid(world, zone), 2.0f);
    history.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete Entity", &world, nullptr,
                                                                    std::vector<ECS::EntityHandle>{zone}));
    ASSERT_EQ(FirstZoneGuid(world), GUID::Null());
    ASSERT_TRUE(doc.SaveAs(m_Copy));
    const FileBytes sourceFiles = FilesUnder(Editor::SceneZonesFolderFor(m_Source));

    history.Undo();
    ASSERT_NE(FirstZoneGuid(world), GUID::Null());
    ASSERT_TRUE(doc.Save());

    ExpectUnchanged(sourceFiles);
    EXPECT_TRUE(IsInFolder(FileOf(FirstZoneGuid(world)), Editor::SceneZonesFolderFor(m_Copy)))
        << PathToUtf8(FileOf(FirstZoneGuid(world)));
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Copy, zoneFile), std::optional<float32>(2.0f));
}

// Two Save As in a row, then an undo of a stroke made before both: the zone goes to the last scene's file, and the
// files of the two earlier scenes keep their bytes.
TEST_F(SceneSaveAsPayloadTests, AnUndoAfterTwoSaveAsKeepsTheZoneOnTheLastScenesFile)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    RecordedStroke(history, world, zone, 2.0f);
    ASSERT_TRUE(doc.SaveAs(m_Copy));
    ASSERT_TRUE(doc.SaveAs(m_SecondCopy));
    FileBytes earlierFiles = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
    earlierFiles.merge(FilesUnder(Editor::SceneZonesFolderFor(m_Copy)));

    history.Undo();
    Stroke(ZoneGuid(world, zone), 5.0f);
    ASSERT_TRUE(doc.Save());

    ExpectUnchanged(earlierFiles);
    EXPECT_TRUE(IsInFolder(FileOf(ZoneGuid(world, zone)), Editor::SceneZonesFolderFor(m_SecondCopy)));
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_SecondCopy, zoneFile), std::optional<float32>(5.0f));
}

// Two zones name one payload (a duplicated zone) with an unsaved stroke: the Save As moves the payload once, both
// zones name the new file, and that file holds the stroke.
TEST_F(SceneSaveAsPayloadTests, TwoZonesThatShareAPayloadKeepTheStrokeInTheNewScene)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const GUID shared = ZoneGuid(world, zone);
    const ECS::EntityHandle twin = world.CreateEntity();
    world.AddComponentImmediate(twin, Components::Transform{});
    world.AddComponentImmediate(twin, *world.GetComponent<Components::TerrainSculptZone>(zone));
    Stroke(shared, 2.0f);
    const FileBytes sourceFiles = FilesUnder(Editor::SceneZonesFolderFor(m_Source));

    ASSERT_TRUE(doc.SaveAs(m_Copy));

    ExpectUnchanged(sourceFiles);
    EXPECT_EQ(ZoneGuid(world, zone), ZoneGuid(world, twin));
    EXPECT_TRUE(IsInFolder(FileOf(ZoneGuid(world, zone)), Editor::SceneZonesFolderFor(m_Copy)));
    EXPECT_EQ(FilesUnder(Editor::SceneZonesFolderFor(m_Copy)).size(), 1u);
    EXPECT_FALSE(TerrainService::Get().AnyZonePayloadNeedsSave());
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Copy, zoneFile), std::optional<float32>(2.0f)) << PathToUtf8(zoneFile);
}

// The new scene's zone file cannot be written (its zones folder is a file): the Save As stops before the scene file,
// says which file and what to do, and keeps the document, the stroke and the source's backup of it.
TEST_F(SceneSaveAsPayloadTests, AZoneFileThatCannotBeWrittenStopsTheSaveAsWithANotice)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const GUID sourceGuid = ZoneGuid(world, zone);
    const std::filesystem::path sourceFile = FileOf(sourceGuid);
    Stroke(sourceGuid, 2.0f);
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const std::filesystem::path stagedStroke = Editor::StagedZonePayloadPathFor(m_Source, sourceGuid, sourceFile);
    ASSERT_TRUE(std::filesystem::exists(stagedStroke));
    const std::filesystem::path copyZones = Editor::SceneZonesFolderFor(m_Copy);
    {
        std::ofstream blocker(copyZones, std::ios::binary);
        blocker << "a file where the zones folder goes\n";
    }
    const FileBytes sourceFiles = FilesUnder(Editor::SceneZonesFolderFor(m_Source));

    EXPECT_FALSE(doc.SaveAs(m_Copy));

    EXPECT_FALSE(std::filesystem::exists(m_Copy)) << "the scene file is not written";
    ASSERT_TRUE(doc.GetLastSaveFailure().has_value()) << "the user sees a notice";
    EXPECT_NE(doc.GetLastSaveFailure()->find(PathToUtf8(copyZones)), std::string::npos) << *doc.GetLastSaveFailure();
    EXPECT_NE(doc.GetLastSaveFailure()->find("can be written"), std::string::npos) << *doc.GetLastSaveFailure();
    EXPECT_TRUE(doc.IsDirty());
    ASSERT_TRUE(doc.GetScenePath().has_value());
    EXPECT_EQ(*doc.GetScenePath(), m_Source);
    EXPECT_EQ(ZoneGuid(world, zone), sourceGuid);
    EXPECT_TRUE(TerrainService::Get().AnyZonePayloadNeedsSave()) << "the stroke is still unsaved";
    EXPECT_TRUE(std::filesystem::exists(stagedStroke)) << "the source's backup of the stroke stays";
    ExpectUnchanged(sourceFiles);
}

// The new scene is in a folder whose files the project does not register (node_modules): its moved zone file has no
// asset identity, so the Save As stops before the scene file and deletes the zone file it made.
TEST_F(SceneSaveAsPayloadTests, AZoneFileThatTheProjectDoesNotRegisterStopsTheSaveAs)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const GUID sourceGuid = ZoneGuid(world, zone);
    Stroke(sourceGuid, 2.0f);
    const std::filesystem::path target = m_AssetRootDir / "node_modules" / "Copy.scene";
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);

    EXPECT_FALSE(doc.SaveAs(target));

    EXPECT_FALSE(std::filesystem::exists(target)) << "the scene file is not written";
    ASSERT_TRUE(doc.GetLastSaveFailure().has_value());
    EXPECT_NE(doc.GetLastSaveFailure()->find(PathToUtf8(Editor::SceneZonesFolderFor(target))), std::string::npos)
        << *doc.GetLastSaveFailure();
    EXPECT_TRUE(FilesUnder(Editor::SceneZonesFolderFor(target)).empty()) << "the zone file that it made is deleted";
    EXPECT_EQ(ZoneGuid(world, zone), sourceGuid);
    EXPECT_TRUE(TerrainService::Get().AnyZonePayloadNeedsSave());
}

// A Save As over a scene that was saved from the same source fails at the scene file: the zone files of that scene
// keep their bytes, and the rollback deletes none of them.
TEST_F(SceneSaveAsPayloadTests, AFailedSaveAsOverAnExistingSceneKeepsThatScenesFiles)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    ASSERT_TRUE(doc.SaveAs(m_Copy));
    const FileBytes copyFiles = FilesUnder(Editor::SceneZonesFolderFor(m_Copy));
    ASSERT_FALSE(copyFiles.empty());
    ASSERT_TRUE(doc.OpenSceneReplace(m_Source));
    const GUID sourceGuid = FirstZoneGuid(world);
    ASSERT_NE(TerrainService::Get().ResolveZonePayload(sourceGuid), nullptr);
    Stroke(sourceGuid, 2.0f);
    using std::filesystem::perms;
    std::filesystem::permissions(m_Copy, perms::owner_write | perms::group_write | perms::others_write,
                                 std::filesystem::perm_options::remove);

    EXPECT_FALSE(doc.SaveAs(m_Copy));

    std::filesystem::permissions(m_Copy, perms::owner_write, std::filesystem::perm_options::add);
    ExpectUnchanged(copyFiles);
    EXPECT_EQ(FilesUnder(Editor::SceneZonesFolderFor(m_Copy)).size(), copyFiles.size());
}

// A zone whose file is outside every zones folder (shared on purpose) is written in place by a Save As; when the scene
// file then fails, that file stays: the rollback deletes only the files that the save made.
TEST_F(SceneSaveAsPayloadTests, AFailedSaveAsKeepsAPayloadFileThatItWroteInPlace)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const std::filesystem::path sharedFile = m_Dir / "Shared" / "Shared.tzone";
    std::error_code ec;
    std::filesystem::create_directories(sharedFile.parent_path(), ec);
    TerrainZonePayload shared;
    shared.Allocate(ZonePayloadFormat::SculptOffsetR32F, 8, 8);
    TestZoneTexels::Fill<float32>(shared, 1.0f);
    {
        const std::vector<uint8> bytes = TerrainECS::EncodeZonePayload(shared);
        std::ofstream out(sharedFile, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    const auto registered = Registry().RegisterAssetByPath(sharedFile);
    ASSERT_TRUE(registered.IsOk());
    const ECS::EntityHandle sharedZone = world.CreateEntity();
    Components::TerrainSculptZone component{};
    component.ExtentX = 16.0f;
    component.ExtentZ = 16.0f;
    component.PayloadRef.Set(registered.Value());
    world.AddComponentImmediate(sharedZone, Components::Transform{});
    world.AddComponentImmediate(sharedZone, component);
    TerrainService::Get().SetZonePayload(registered.Value(), std::move(shared));
    Stroke(registered.Value(), 2.0f);
    MakeReadOnlyFile(m_Copy, "# the target's own bytes\n");

    EXPECT_FALSE(doc.SaveAs(m_Copy));

    EXPECT_TRUE(std::filesystem::exists(sharedFile)) << "the rollback deleted a file that the save did not make";
    EXPECT_EQ(ZoneGuid(world, sharedZone), registered.Value());
}

// A Save As of a terrain with no material library mints one beside the target; when the scene file then fails, the
// terrain binds no library and the minted file is gone.
TEST_F(SceneSaveAsPayloadTests, AFailedSaveAsUnbindsAndDeletesTheMaterialLibraryThatItMade)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle terrain = MakeTerrain(world);
    const std::filesystem::path target = m_AssetRootDir / "Copy.scene";
    MakeReadOnlyFile(target, "# the target's own bytes\n");

    EXPECT_FALSE(doc.SaveAs(target));

    EXPECT_TRUE(LibraryGuid(world, terrain).IsNull());
    EXPECT_EQ(CountLibraries(), 0u);
}

// A save writes no reference into a subscene, so a library for the terrain of a subscene would be a new file after each
// open. That terrain gets its library when its own scene is saved.
TEST_F(SceneSaveAsPayloadTests, ASaveMakesNoMaterialLibraryForTheTerrainOfASubscene)
{
    const std::filesystem::path outer = m_AssetRootDir / "Outer.scene";
    const std::filesystem::path part = m_AssetRootDir / "Part.scene";
    std::filesystem::create_directories(m_AssetRootDir);
    {
        World world;
        MakeTerrain(world);
        ASSERT_TRUE(Scene::WriteSceneFile(world, outer));
        ASSERT_TRUE(Scene::WriteSceneFile(world, part));
        std::ofstream(outer, std::ios::binary | std::ios::app)
            << "\n[resource id=\"part\" path=\"" << PathToUtf8(part)
            << "\"]\n[subscene id=\"yard\" source=\"part\"]\nenabled = true\n";
    }

    for (const char* open : {"first open", "second open"})
    {
        SCOPED_TRACE(open);
        EditorRun run;
        ASSERT_TRUE(run.Document.OpenSceneReplace(outer));
        ASSERT_TRUE(run.Document.Save());
        EXPECT_EQ(CountLibraries(), 1u);
        uint32 terrains = 0;
        run.Scene.Query<ECS::Read<Components::Terrain>>().Each(
            [&](ECS::EntityHandle entity, const Components::Terrain& terrain)
            {
                ++terrains;
                EXPECT_EQ(terrain.MaterialLibraryGuid.IsNull(), Scene::IsEntityOfSubscene(run.Scene, entity));
            });
        EXPECT_EQ(terrains, 2u);
    }

    EditorRun ofPart;
    ASSERT_TRUE(ofPart.Document.OpenSceneReplace(part));
    ASSERT_TRUE(ofPart.Document.Save());
    EXPECT_EQ(CountLibraries(), 2u);
}

// Of two terrains, the save gives a library to the one without. The other has the library that the user made, and the
// undo of that step takes it away.
TEST_F(SceneSaveAsPayloadTests, AnUndoTakesAwayTheLibraryOfTheUserAndKeepsTheLibraryOfTheSave)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle terrain = MakeTerrain(world);
    const ECS::EntityHandle other = MakeTerrain(world);
    RecordedPixelError(history, world, terrain, 20.0f);
    std::error_code ec;
    std::filesystem::create_directories(m_AssetRootDir, ec);
    ASSERT_TRUE(Editor::MintTerrainMaterialLibraryFor(world, other, m_AssetRootDir, "Other",
                                                      EngineCore::GetInstance().GetAssetManager(), &history));
    const GUID othersLibrary = LibraryGuid(world, other);
    ASSERT_TRUE(doc.SaveAs(m_AssetRootDir / "Copy.scene"));
    const GUID library = LibraryGuid(world, terrain);
    ASSERT_FALSE(library.IsNull());
    ASSERT_EQ(LibraryGuid(world, other), othersLibrary);

    history.Undo();
    EXPECT_TRUE(LibraryGuid(world, other).IsNull());
    history.Undo();
    EXPECT_TRUE(LibraryGuid(world, other).IsNull());
    EXPECT_EQ(LibraryGuid(world, terrain), library);
}

// The bakes of a terrain belong to the scene that has it. After a Save As that is the new scene, also when an undo or a
// redo brings back a step from before it.
TEST_F(SceneSaveAsPayloadTests, AnUndoAfterASaveAsKeepsTheTerrainInTheNewScene)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle terrain = MakeTerrain(world);
    const auto scene = [&world, terrain] { return world.GetComponent<Components::Terrain>(terrain)->BakeOriginScene; };
    RecordedPixelError(history, world, terrain, 20.0f);
    ASSERT_TRUE(doc.SaveAs(m_AssetRootDir / "First.scene"));
    const GUID first = scene();
    RecordedPixelError(history, world, terrain, 30.0f);
    ASSERT_TRUE(doc.SaveAs(m_AssetRootDir / "Second.scene"));
    const GUID second = scene();
    ASSERT_FALSE(second.IsNull());
    ASSERT_NE(second, first);

    history.Undo();
    EXPECT_EQ(scene(), second) << "a step from between the two saves";
    history.Undo();
    EXPECT_EQ(scene(), second) << "a step from before the first save";
    history.Redo();
    history.Redo();
    EXPECT_EQ(scene(), second);
}

// An edit takes the library and the scene of the terrain away, and the next save makes another library. The undo gives
// the first library back, and the redo gives the one of that save. The scene is always the one that has the terrain.
TEST_F(SceneSaveAsPayloadTests, AnUndoOfAnEditThatEmptiesTheTerrainGivesTheLibraryBack)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle terrain = MakeTerrain(world);
    const auto scene = [&world, terrain] { return world.GetComponent<Components::Terrain>(terrain)->BakeOriginScene; };
    RecordedPixelError(history, world, terrain, 20.0f);
    ASSERT_TRUE(doc.SaveAs(m_AssetRootDir / "First.scene"));
    const GUID library = LibraryGuid(world, terrain);
    ASSERT_FALSE(library.IsNull());

    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(world, terrain, &history, nullptr, "Empty Terrain", [&] {
        world.AddComponentImmediate(terrain, Components::Terrain{});
        return true;
    }));
    EXPECT_TRUE(LibraryGuid(world, terrain).IsNull()) << "the edit did not take the library away";
    ASSERT_TRUE(doc.SaveAs(m_AssetRootDir / "Second.scene"));
    const GUID second = scene();
    ASSERT_FALSE(second.IsNull());
    const GUID madeSinceTheEdit = LibraryGuid(world, terrain);
    ASSERT_NE(madeSinceTheEdit, library);

    history.Undo();
    EXPECT_EQ(LibraryGuid(world, terrain), library);
    EXPECT_EQ(scene(), second);
    history.Undo();
    EXPECT_EQ(LibraryGuid(world, terrain), library);
    EXPECT_EQ(scene(), second);
    history.Redo();
    history.Redo();
    EXPECT_EQ(LibraryGuid(world, terrain), madeSinceTheEdit);
    EXPECT_EQ(scene(), second);
}

// The user gives the terrain a library and undoes that, and the next save makes one. A redo gives the terrain the
// library of the user, and the undo of it gives the one of the save, whose materials can have edits since.
TEST_F(SceneSaveAsPayloadTests, AnUndoOfAChosenLibraryGivesTheLibraryOfTheSaveBack)
{
    std::error_code ec;
    std::filesystem::create_directories(m_AssetRootDir, ec);
    for (const bool isPicked : {true, false})
    {
        SCOPED_TRACE(isPicked ? "picked in the Inspector" : "made with Create Material Library");
        Editor::UndoRedoService history;
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        doc.SetUndoRedoService(&history);
        const ECS::EntityHandle terrain = MakeTerrain(world);
        if (isPicked)
            ASSERT_TRUE(Editor::CommitEntityComponentsEdit(world, terrain, &history, nullptr, "Material Library", [&] {
                world.GetComponentForWrite<Components::Terrain>(terrain)->MaterialLibraryGuid.Set(GUID::Generate());
                return true;
            }));
        else
            ASSERT_TRUE(Editor::MintTerrainMaterialLibraryFor(world, terrain, m_AssetRootDir, "Made",
                                                              EngineCore::GetInstance().GetAssetManager(), &history));
        const GUID ofTheUser = LibraryGuid(world, terrain);
        history.Undo();
        ASSERT_TRUE(LibraryGuid(world, terrain).IsNull());
        ASSERT_TRUE(doc.SaveAs(m_AssetRootDir / "Copy.scene"));
        const GUID ofTheSave = LibraryGuid(world, terrain);
        ASSERT_FALSE(ofTheSave.IsNull());
        ASSERT_NE(ofTheSave, ofTheUser);

        history.Redo();
        EXPECT_EQ(LibraryGuid(world, terrain), ofTheUser);
        history.Undo();
        EXPECT_EQ(LibraryGuid(world, terrain), ofTheSave);
    }
}

// A jump in the Undo History panel runs the steps from before the save and from after it in one go.
TEST_F(SceneSaveAsPayloadTests, AJumpOverTheSaveKeepsTheMaterialLibrary)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle terrain = MakeTerrain(world);
    const ECS::EntityHandle other = MakeTerrain(world);
    RecordedPixelError(history, world, terrain, 20.0f);
    ASSERT_TRUE(doc.SaveAs(m_AssetRootDir / "Copy.scene"));
    const GUID library = LibraryGuid(world, terrain);
    ASSERT_FALSE(library.IsNull());
    RecordedPixelError(history, world, other, 30.0f);
    const auto latest = history.GetCurrentNodeId();

    ASSERT_TRUE(history.Checkout(history.GetRootNodeId()));
    EXPECT_EQ(LibraryGuid(world, terrain), library);
    ASSERT_TRUE(history.Checkout(latest));
    EXPECT_EQ(LibraryGuid(world, terrain), library);
}

// One kind of undo step of the editor. `Record` leaves the terrain in the world and one step to undo or to redo.
struct TerrainStepKind
{
    const char* Name;
    ECS::EntityHandle (*Record)(Editor::UndoRedoService& history, World& world);
};

void PrintTo(const TerrainStepKind& kind, std::ostream* stream)
{
    *stream << kind.Name;
}

class TerrainStepSaveTests : public SceneSaveAsPayloadTests, public ::testing::WithParamInterface<TerrainStepKind>
{
public:
    static ECS::EntityHandle Edit(Editor::UndoRedoService& history, World& world)
    {
        const ECS::EntityHandle terrain = MakeTerrain(world);
        RecordedPixelError(history, world, terrain, 20.0f);
        return terrain;
    }

    // An Inspector row that is dragged.
    static ECS::EntityHandle Drag(Editor::UndoRedoService& history, World& world)
    {
        const ECS::EntityHandle terrain = MakeTerrain(world);
        auto drag = history.BeginInteractiveEdit(
            "Target Pixel Error", Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
                                      &world, {terrain}, ECS::GetComponentTypeId<Components::Terrain>(), nullptr));
        drag.Preview([&] { world.GetComponentForWrite<Components::Terrain>(terrain)->TargetPixelError = 20.0f; });
        drag.Commit();
        return terrain;
    }

    static ECS::EntityHandle Paste(Editor::UndoRedoService& history, World& world)
    {
        const ECS::EntityHandle terrain = MakeTerrain(world);
        const ECS::ComponentTypeId typeId = ECS::GetComponentTypeId<Components::Terrain>();
        const ECS::EntityHandle source = MakeTerrain(world);
        world.GetComponentForWrite<Components::Terrain>(source)->TargetPixelError = 20.0f;
        std::vector<std::uint8_t> bytes;
        EXPECT_TRUE(world.CaptureComponentBytes(source, typeId, bytes));
        world.DestroyEntityImmediate(source);
        EXPECT_TRUE(Editor::CommitComponentPaste(world, &history, nullptr, terrain, "Paste Terrain",
                                                 {{typeId, std::move(bytes)}}, nullptr, nullptr)
                        .Pasted);
        return terrain;
    }

    static ECS::EntityHandle RemoveComponent(Editor::UndoRedoService& history, World& world)
    {
        const ECS::EntityHandle terrain = MakeTerrain(world);
        Editor::CommitComponentRemoval(world, &history, nullptr, terrain,
                                       ECS::GetComponentTypeId<Components::Terrain>(), "Remove Terrain");
        history.Undo();
        return terrain;
    }

    static ECS::EntityHandle DeleteEntity(Editor::UndoRedoService& history, World& world)
    {
        const ECS::EntityHandle terrain = MakeTerrain(world);
        history.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete Entity", &world, nullptr,
                                                                        std::vector<ECS::EntityHandle>{terrain}));
        history.Undo();
        return terrain;
    }

    static ECS::EntityHandle CreateTerrain(Editor::UndoRedoService& history, World& world)
    {
        return Editor::CreateTerrainEntity(world, &history, nullptr, CBTTerrainECS::TerrainPreset{});
    }

    // The Spline tool records the whole world.
    static ECS::EntityHandle CreateSpline(Editor::UndoRedoService& history, World& world)
    {
        const ECS::EntityHandle terrain = MakeTerrain(world);
        std::vector<std::uint8_t> before = world.SerializeWorld();
        world.AddComponentImmediate(world.CreateEntity(), Components::Transform{});
        history.CommitAlreadyApplied(std::make_unique<Editor::WorldSnapshotCommand>(
            "Create Spline", &world, nullptr, std::move(before), world.SerializeWorld()));
        return terrain;
    }

    // Open Scene Additive records the whole world too, and here the terrain is in the scene that it adds.
    static ECS::EntityHandle OpenSceneAdditive(Editor::UndoRedoService& history, World& world)
    {
        std::vector<std::uint8_t> before = world.SerializeWorld();
        const ECS::EntityHandle terrain = MakeTerrain(world);
        history.CommitAlreadyApplied(std::make_unique<Editor::WorldSnapshotCommand>(
            "Open Scene Additive", &world, nullptr, std::move(before), world.SerializeWorld()));
        return terrain;
    }
};

// The first save after the step gives the terrain its library and its scene. Each undo and each redo of the step keeps
// both, also when the terrain itself goes and comes back, and the next save makes no second library.
TEST_P(TerrainStepSaveTests, KeepsTheLibraryThatTheNextSaveMade)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle terrain = GetParam().Record(history, world);
    ASSERT_NE(history.CanUndo(), history.CanRedo());
    ASSERT_TRUE(world.HasComponent<Components::Terrain>(terrain));
    ASSERT_TRUE(LibraryGuid(world, terrain).IsNull());
    ASSERT_TRUE(doc.SaveAs(m_AssetRootDir / "Copy.scene"));
    const GUID library = LibraryGuid(world, terrain);
    const GUID scene = world.GetComponent<Components::Terrain>(terrain)->BakeOriginScene;
    ASSERT_FALSE(library.IsNull());
    ASSERT_FALSE(scene.IsNull());

    for (int replay = 0; replay < 4; ++replay)
    {
        history.CanUndo() ? history.Undo() : history.Redo();
        EXPECT_TRUE(history.GetLastError().empty()) << history.GetLastError();
        if (const auto* now = world.GetComponent<Components::Terrain>(terrain))
        {
            EXPECT_EQ(now->MaterialLibraryGuid.ToGuid(), library) << "replay " << replay;
            EXPECT_EQ(now->BakeOriginScene, scene) << "replay " << replay;
        }
    }
    ASSERT_TRUE(world.HasComponent<Components::Terrain>(terrain));
    ASSERT_TRUE(doc.Save());
    EXPECT_EQ(LibraryGuid(world, terrain), library);
    EXPECT_EQ(CountLibraries(), 1u);
}

INSTANTIATE_TEST_SUITE_P(EachKind, TerrainStepSaveTests,
                         ::testing::Values(TerrainStepKind{"Edit", &TerrainStepSaveTests::Edit},
                                           TerrainStepKind{"Drag", &TerrainStepSaveTests::Drag},
                                           TerrainStepKind{"Paste", &TerrainStepSaveTests::Paste},
                                           TerrainStepKind{"RemoveComponent", &TerrainStepSaveTests::RemoveComponent},
                                           TerrainStepKind{"DeleteEntity", &TerrainStepSaveTests::DeleteEntity},
                                           TerrainStepKind{"CreateTerrain", &TerrainStepSaveTests::CreateTerrain},
                                           TerrainStepKind{"CreateSpline", &TerrainStepSaveTests::CreateSpline},
                                           TerrainStepKind{"OpenSceneAdditive",
                                                           &TerrainStepSaveTests::OpenSceneAdditive}),
                         [](const auto& info) { return std::string(info.param.Name); });

// Two zones name one payload with an unsaved stroke, and the Save As fails at the scene file: both zones name the
// source's payload again, the stroke stays unsaved, and the new zone file is gone.
TEST_F(SceneSaveAsPayloadTests, AFailedSaveAsGivesBothZonesOfASharedPayloadTheirReferenceBack)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const GUID shared = ZoneGuid(world, zone);
    const ECS::EntityHandle twin = world.CreateEntity();
    world.AddComponentImmediate(twin, Components::Transform{});
    world.AddComponentImmediate(twin, *world.GetComponent<Components::TerrainSculptZone>(zone));
    Stroke(shared, 2.0f);
    MakeReadOnlyFile(m_Copy, "# the target's own bytes\n");

    EXPECT_FALSE(doc.SaveAs(m_Copy));

    EXPECT_EQ(ZoneGuid(world, zone), shared);
    EXPECT_EQ(ZoneGuid(world, twin), shared);
    EXPECT_TRUE(TerrainService::Get().AnyZonePayloadNeedsSave());
    EXPECT_TRUE(FilesUnder(Editor::SceneZonesFolderFor(m_Copy)).empty());
}

// A copy of a planet is sculpted and saved. The next edits, saves and the reopen keep the two sculpts apart.
TEST_F(SceneSaveAsPayloadTests, ASculptedCopyOfAPlanetAndTheOriginalKeepTheirOwnFiles)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const std::vector<char> savedSculpt = SculptBytes(planet);
    const ECS::EntityHandle copy = CopyPlanet(world, planet, 2100.0f);
    Dab(copy, {-0.3f, 1.0f, 0.4f}, 1.5f);

    ASSERT_TRUE(doc.Save());
    EXPECT_NE(LayerGuid(world, copy), LayerGuid(world, planet));
    Dab(copy, {0.1f, 1.0f, 0.1f}, 2.0f);
    ASSERT_TRUE(doc.Save());
    EXPECT_EQ(LayerBytes(world, planet), savedSculpt);

    Dab(planet, {0.4f, 1.0f, -0.2f}, 1.0f);
    ASSERT_TRUE(doc.Save());
    const std::vector<char> planetSculpt = SculptBytes(planet);
    const std::vector<char> copySculpt = SculptBytes(copy);
    std::map<float32, std::vector<char>> reopened = ReopenedSculpts(m_Source);
    EXPECT_EQ(reopened[2000.0f], planetSculpt) << "the original";
    EXPECT_EQ(reopened[2100.0f], copySculpt) << "the copy";
}

// A save does not write the entities of a subscene, so no scene would name a new file of its planet: that planet writes its
// file in place. The planet of the scene that names the same file gets a file of its own with the saved sculpt.
TEST_F(SceneSaveAsPayloadTests, APlanetOfASubsceneWritesTheFileThatItSharesInPlace)
{
    const std::filesystem::path yard = m_Dir / "Yard.scene";
    {
        EditorRun inner;
        MakeSculptedPlanet(inner.Scene);
        ASSERT_TRUE(inner.Document.SaveAs(m_Source));
    }
    // The planet of the subscene keeps its file in the zones folder of the outer scene.
    std::filesystem::copy_file(m_Source, yard);
    WriteSceneWithSubscenes(m_Source, {yard});
    EditorRun outer;
    ASSERT_TRUE(outer.Document.OpenSceneReplace(m_Source));
    const ECS::EntityHandle inYard = PlanetOfRadius(outer.Scene, 2000.0f);
    const GUID yardLayer = LayerGuid(outer.Scene, inYard);
    const std::vector<char> savedSculpt = ReadAllBytes(FileOf(yardLayer));
    CopyPlanet(outer.Scene, inYard, 2100.0f);

    Dab(inYard, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_TRUE(outer.Document.Save()) << outer.Document.GetLastSaveFailure().value_or("");
    std::vector<char> yardSculpt = SculptBytes(inYard);
    ASSERT_NE(yardSculpt, savedSculpt);
    std::map<float32, std::vector<char>> reopened = ReopenedSculpts(m_Source);
    EXPECT_EQ(reopened[2000.0f], yardSculpt) << "the strokes on the planet of the subscene are lost";
    EXPECT_EQ(reopened[2100.0f], savedSculpt) << "the other planet has the strokes too";

    Dab(inYard, {0.4f, 1.0f, -0.2f}, 1.0f);
    ASSERT_TRUE(outer.Document.SaveAs(m_Copy)) << outer.Document.GetLastSaveFailure().value_or("");
    yardSculpt = SculptBytes(inYard);
    reopened = ReopenedSculpts(m_Copy);
    EXPECT_EQ(reopened[2000.0f], yardSculpt) << "a Save As loses the strokes on the planet of the subscene";
    EXPECT_EQ(reopened[2100.0f], savedSculpt) << "a Save As gives the strokes to the other planet";
}

// Where a save stops, in the order of its steps.
class StoppedSaveTests;
struct SaveStop
{
    const char* Name;
    void (*SetBroken)(StoppedSaveTests& test, bool broken);
    bool SceneIsWritten = false;
};

void PrintTo(const SaveStop& stop, std::ostream* out)
{
    *out << stop.Name;
}

// A scene with the planet of a subscene, a duplicate of that planet and a planet of its own.
class StoppedSaveTests : public SceneSaveAsPayloadTests, public ::testing::WithParamInterface<SaveStop>
{
public:
    static void FileOfThePlanetOfTheScene(StoppedSaveTests& test, bool broken)
    {
        SetWritable(test.m_MoonFile, !broken);
    }
    static void FileThatTheDuplicateLeaves(StoppedSaveTests& test, bool broken)
    {
        const std::filesystem::path away = test.m_Dir / "Away.gepage";
        std::filesystem::rename(broken ? test.m_HomeFile : away, broken ? away : test.m_HomeFile);
    }
    static void SceneFile(StoppedSaveTests& test, bool broken) { SetWritable(test.m_Source, !broken); }
    static void FileOfTheSubscene(StoppedSaveTests& test, bool broken) { SetWritable(test.m_HomeFile, !broken); }

protected:
    EditorRun m_Run;
    std::filesystem::path m_HomeFile;
    std::filesystem::path m_MoonFile;
};

// A save that stops at any of its steps gives no planet the strokes of another. The next save writes them all.
TEST_P(StoppedSaveTests, EachPlanetKeepsItsOwnSculpt)
{
    World& world = m_Run.Scene;
    const ECS::EntityHandle home = OpenWithSubscenes(world, m_Run.Document, {SaveSceneWithPlanet("Yard")}).front();
    const ECS::EntityHandle moon = MakeSculptedPlanet(world, 2200.0f);
    ASSERT_TRUE(m_Run.Document.Save()) << m_Run.Document.GetLastSaveFailure().value_or("");
    m_HomeFile = FileOf(LayerGuid(world, home));
    m_MoonFile = FileOf(LayerGuid(world, moon));
    const ECS::EntityHandle duplicate = Editor::DuplicateEntitySubtreeRoots(world, {home}).NewRoots.at(0);
    world.GetComponentForWrite<Components::Terrain>(duplicate)->PlanetRadius = 2100.0f;
    const std::vector<char> savedHome = LayerBytes(world, home);
    const std::vector<char> savedMoon = LayerBytes(world, moon);
    Dab(home, {-0.3f, 1.0f, 0.4f}, 1.5f);
    Dab(moon, {0.4f, 1.0f, -0.2f}, 1.0f);

    GetParam().SetBroken(*this, true);
    EXPECT_FALSE(m_Run.Document.Save());
    GetParam().SetBroken(*this, false);
    std::map<float32, std::vector<char>> onDisk = ReopenedSculpts(m_Source);
    EXPECT_TRUE(onDisk[2000.0f] == savedHome) << "the stopped save wrote the file of the subscene";
    EXPECT_TRUE(onDisk[2200.0f] == savedMoon || onDisk[2200.0f] == SculptBytes(moon));
    EXPECT_EQ(onDisk.contains(2100.0f), GetParam().SceneIsWritten);
    if (GetParam().SceneIsWritten)
        EXPECT_TRUE(onDisk[2100.0f] == savedHome);
    EXPECT_TRUE(NeedsSave(world, home));

    ASSERT_TRUE(m_Run.Document.Save()) << m_Run.Document.GetLastSaveFailure().value_or("");
    onDisk = ReopenedSculpts(m_Source);
    EXPECT_TRUE(onDisk[2000.0f] == SculptBytes(home)) << "the strokes on the planet of the subscene are lost";
    EXPECT_TRUE(onDisk[2100.0f] == savedHome) << "the duplicate has the strokes on the planet of the subscene";
    EXPECT_TRUE(onDisk[2200.0f] == SculptBytes(moon));
}

INSTANTIATE_TEST_SUITE_P(EachStep, StoppedSaveTests,
                         ::testing::Values(SaveStop{"FileOfThePlanetOfTheScene",
                                                    &StoppedSaveTests::FileOfThePlanetOfTheScene},
                                           SaveStop{"FileThatTheDuplicateLeaves",
                                                    &StoppedSaveTests::FileThatTheDuplicateLeaves},
                                           SaveStop{"SceneFile", &StoppedSaveTests::SceneFile},
                                           SaveStop{"FileOfTheSubscene", &StoppedSaveTests::FileOfTheSubscene, true}),
                         [](const auto& info) { return std::string(info.param.Name); });

// The sculpt file of the first subscene does not write. A quit that waits for the save stops and says why. The next
// save writes the strokes on both planets.
TEST_F(SceneSaveAsPayloadTests, AQuitStopsWhenTheSculptOfASubsceneIsNotSaved)
{
    AutosavedEditor editor;
    Editor::SceneDocumentManager& doc = *editor.Controller.GetDocument();
    const std::vector<ECS::EntityHandle> planets = OpenWithSubscenes(
        editor.Scene, doc, {SaveSceneWithPlanet("Yard"), SaveSceneWithPlanet("Field", 2100.0f)});
    std::map<float32, std::vector<char>> strokes;
    for (const ECS::EntityHandle planet : planets)
    {
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        strokes[editor.Scene.GetComponent<Components::Terrain>(planet)->PlanetRadius] = SculptBytes(planet);
    }
    const std::filesystem::path firstFile = FileOf(LayerGuid(editor.Scene, planets.front()));
    bool quits = false;
    const auto saveAndQuit = [&]
    {
        editor.Controller.PromptSaveBefore("quitting", [&](bool) { quits = true; }, {});
        ASSERT_TRUE(editor.Controller.RespondToActiveModal("save", nullptr));
    };

    SetWritable(firstFile, false);
    ASSERT_NO_FATAL_FAILURE(saveAndQuit());
    SetWritable(firstFile, true);
    EXPECT_FALSE(quits) << "the strokes go with the editor";
    ASSERT_EQ(editor.Controller.GetActiveModalKind(), "notice");
    const auto* message = dynamic_cast<const Label*>(editor.Root.FindById("confirm-action-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_NE(message->GetText().find("'" + PathToUtf8(m_Source) + "' was saved, but the strokes on \"Home\""),
              std::string::npos)
        << message->GetText();
    ASSERT_TRUE(editor.Controller.RespondToActiveModal("ok", nullptr));

    ASSERT_NO_FATAL_FAILURE(saveAndQuit());
    EXPECT_TRUE(quits);
    EXPECT_TRUE(ReopenedSculpts(m_Source) == strokes) << "a sculpt that was not written is lost";
}

// The backup of a sculpt that the save did not write stays, so a restore after a crash brings the strokes back.
TEST_F(SceneSaveAsPayloadTests, ASculptOfASubsceneThatIsNotSavedKeepsItsBackup)
{
    EditorRun run;
    const ECS::EntityHandle home =
        OpenWithSubscenes(run.Scene, run.Document, {SaveSceneWithPlanet("Yard")}).front();
    const std::filesystem::path file = FileOf(LayerGuid(run.Scene, home));
    Dab(home, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::vector<char> strokes = SculptBytes(home);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    SetWritable(file, false);
    EXPECT_FALSE(run.Document.Save());
    SetWritable(file, true);
    ASSERT_FALSE(ReadAllBytes(file) == strokes);

    // The save removed the backup scene, so the restore opens the saved scene and puts the sculpt in its file.
    const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
        Editor::ScanForSceneRecovery(m_Source), Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(restore.ContentPathToOpen, m_Source);
    EXPECT_TRUE(ReadAllBytes(file) == strokes) << "the strokes are lost";
}

// A save writes the file of a subscene after these planets left it: one was deleted, and one names no file now. The
// undo gives each of them the sculpt that it had.
TEST_F(SceneSaveAsPayloadTests, AnUndoAfterTheSaveOfASubsceneGivesAPlanetItsOwnSculptBack)
{
    EditorRun run;
    World& world = run.Scene;
    const ECS::EntityHandle home = OpenWithSubscenes(world, run.Document, {SaveSceneWithPlanet("Yard")}).front();
    const ECS::EntityHandle deleted = CopyPlanet(world, home, 2100.0f);
    const ECS::EntityHandle cleared = CopyPlanet(world, home, 2200.0f);
    const std::vector<char> savedSculpt = LayerBytes(world, home);
    RecordedPixelError(run.History, world, deleted, 20.0f);
    run.Delete(deleted);
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(world, cleared, &run.History, nullptr, "Height Layer", [&] {
        Components::Terrain edited = *world.GetComponent<Components::Terrain>(cleared);
        edited.HeightLayerGuid.Clear();
        world.AddComponentImmediate(cleared, edited);
        return true;
    }));

    Dab(home, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    EXPECT_TRUE(LayerGuid(world, cleared).IsNull()) << "the save gave the planet a file that it does not name";
    run.History.Undo();
    run.History.Undo();
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    std::map<float32, std::vector<char>> onDisk = ReopenedSculpts(m_Source);
    EXPECT_TRUE(onDisk[2000.0f] == SculptBytes(home));
    EXPECT_TRUE(onDisk[2100.0f] == savedSculpt) << "the undone delete brings the strokes of the subscene";
    EXPECT_TRUE(onDisk[2200.0f] == savedSculpt) << "the undone edit brings the strokes of the subscene";
}

TEST_F(SceneSaveAsPayloadTests, StrokesOnAPlanetWithALongPathGoToTheFileOfItsSubscene)
{
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    EditorRun run;
    const ECS::EntityHandle planet =
        OpenWithSubscenes(run.Scene, run.Document, {yard, yard}, std::string(100, 'y')).front();
    const std::filesystem::path file = FileOf(LayerGuid(run.Scene, planet));
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::vector<char> strokes = SculptBytes(planet);
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    EXPECT_TRUE(FileOf(LayerGuid(run.Scene, planet)) == file) << "no scene names another file for this planet";
    EXPECT_TRUE(ReadAllBytes(file) == strokes) << "the strokes are lost";
}

// The copies of one subscene have one sculpt file. After a save with strokes on one copy, the other copies load the
// file again, also a deleted one that an undo brings back. An undo of their older strokes changes no saved sculpt, and
// a notice says so.
TEST_F(SceneSaveAsPayloadTests, EachCopyOfASubsceneShowsTheStrokesThatASaveWrote)
{
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    EditorRun run;
    World& world = run.Scene;
    const std::vector<ECS::EntityHandle> planets = OpenWithSubscenes(world, run.Document, {yard, yard});
    const ECS::EntityHandle first = planets.front();
    const ECS::EntityHandle second = planets.back();
    const std::filesystem::path file = FileOf(LayerGuid(world, first));
    RecordedDab(run.History, world, first, {0.4f, 1.0f, -0.2f}, 1.0f);
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    DrawSculpt(world, second);
    EXPECT_TRUE(SculptBytes(second) == SculptBytes(first)) << "the second copy shows its old sculpt";

    Dab(second, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::vector<char> strokesOnBoth = SculptBytes(second);
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    Editor::TestStubs::LastSceneViewNotice().clear();
    run.History.Undo();
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("changed nothing"), std::string::npos)
        << "an undo that changes nothing does not say so";
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    EXPECT_TRUE(ReadAllBytes(file) == strokesOnBoth) << "the undo of an older stroke brings the old sculpt back";
    DrawSculpt(world, first);
    EXPECT_TRUE(SculptBytes(first) == strokesOnBoth) << "the first copy shows its old sculpt";

    run.Delete(first);
    Dab(second, {0.5f, 1.0f, 0.5f}, 1.0f);
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    run.History.Undo();
    EXPECT_TRUE(FileOf(LayerGuid(world, first)) == file) << "no scene names another file for a planet of a subscene";
    DrawSculpt(world, first);
    EXPECT_TRUE(SculptBytes(first) == SculptBytes(second)) << "the undone delete brings the old sculpt back";
}

// Both copies of one subscene have strokes at the save. The file takes the strokes of the copy that changed last, and
// the Log names the other. Before the save, autosave keeps the same strokes.
TEST_F(SceneSaveAsPayloadTests, StrokesOnTwoCopiesOfASubsceneKeepTheSculptThatChangedLastAndTheLogSaysSo)
{
    for (const bool lastRowChangesLast : {false, true})
    {
        SCOPED_TRACE(lastRowChangesLast ? "the last row changes last" : "the first row changes last");
        const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
        EditorRun run;
        World& world = run.Scene;
        std::vector<ECS::EntityHandle> planets = OpenWithSubscenes(world, run.Document, {yard, yard});
        if (lastRowChangesLast)
            std::ranges::reverse(planets);
        const std::filesystem::path file = FileOf(LayerGuid(world, planets.front()));
        Dab(planets.back(), {-0.3f, 1.0f, 0.4f}, 1.5f);
        EXPECT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written) << "the backup misses the strokes on one copy";
        Dab(planets.front(), {0.4f, 1.0f, -0.2f}, 1.0f);
        EXPECT_EQ(run.Autosave(), Editor::SceneBackupWrite::MissesSculpt);
        const std::vector<char> kept = SculptBytes(planets.front());
        EXPECT_TRUE(ReadAllBytes(Editor::StagedZonePayloadPathFor(m_Source, LayerGuid(world, planets.front()), file))
                    == kept)
            << "autosave and the save keep different strokes";

        std::vector<std::string> warnings;
        {
            TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
            ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
            Logger::Log::Flush();
        }
        EXPECT_TRUE(ReadAllBytes(file) == kept) << "the save dropped the last strokes";
        const std::string dropped(world.GetComponent<Components::SceneEntityTag>(planets.back())->View());
        const std::string line = TestLog::FirstLineContaining(warnings, "more than once");
        EXPECT_NE(line.find("dropped the last strokes on '" + dropped + "'"), std::string::npos) << line;
        for (const ECS::EntityHandle planet : planets)
        {
            EXPECT_FALSE(NeedsSave(world, planet));
            DrawSculpt(world, planet);
            EXPECT_TRUE(SculptBytes(planet) == kept);
        }
        TerrainService::Shutdown();
        TerrainService::Initialize();
    }
}

// A stroke of Play on one copy goes with Stop, so it does not make that copy the one that changed last.
TEST_F(SceneSaveAsPayloadTests, AStrokeOfPlayOnTheOtherCopyOfASubsceneDoesNotDropTheLastStrokes)
{
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    EditorRun run;
    const std::vector<ECS::EntityHandle> planets = OpenWithSubscenes(run.Scene, run.Document, {yard, yard});
    Dab(planets.front(), {-0.3f, 1.0f, 0.4f}, 1.5f);
    Dab(planets.back(), {0.4f, 1.0f, -0.2f}, 1.0f);
    const std::vector<char> last = SculptBytes(planets.back());

    TerrainService::Get().SnapshotPlanetSculptForPlay();
    Dab(planets.front(), {0.5f, 1.0f, 0.5f}, 1.0f);
    TerrainService::Get().RestorePlanetSculptFromPlaySnapshot();
    EXPECT_TRUE(NeedsSave(run.Scene, planets.front()));
    EXPECT_TRUE(NeedsSave(run.Scene, planets.back()));
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    EXPECT_TRUE(LayerBytes(run.Scene, planets.back()) == last) << "the save dropped the last strokes";
}

// Two sculpt files of subscenes do not write. The save writes the third one, which it tries last, and names the two
// others.
TEST_F(SceneSaveAsPayloadTests, ASculptOfASubsceneThatIsNotWrittenDoesNotStopTheOthers)
{
    EditorRun run;
    World& world = run.Scene;
    const std::vector<ECS::EntityHandle> planets = OpenWithSubscenes(
        world, run.Document, {SaveSceneWithPlanet("Yard"), SaveSceneWithPlanet("Field"), SaveSceneWithPlanet("Coast")});
    const ECS::EntityHandle last = planets.back();
    for (const ECS::EntityHandle planet : {last, planets.at(1), planets.front()})
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::filesystem::path held = FileOf(LayerGuid(world, planets.front()));
    const std::filesystem::path alsoHeld = FileOf(LayerGuid(world, planets.at(1)));
    SetWritable(held, false);
    SetWritable(alsoHeld, false);
    EXPECT_FALSE(run.Document.Save());
    SetWritable(held, true);
    SetWritable(alsoHeld, true);
    EXPECT_TRUE(LayerBytes(world, last) == SculptBytes(last)) << "the third sculpt was not tried";
    EXPECT_FALSE(NeedsSave(world, last));
    const std::string failure = run.Document.GetLastSaveFailure().value_or("");
    EXPECT_NE(failure.find(PathToUtf8(held.filename())), std::string::npos) << failure;
    EXPECT_NE(failure.find(PathToUtf8(alsoHeld.filename())), std::string::npos) << failure;

    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    for (const ECS::EntityHandle planet : planets)
        EXPECT_TRUE(LayerBytes(world, planet) == SculptBytes(planet));
}

// The newest strokes on two copies of a subscene do not write. The save does not try the older ones in their place.
TEST_F(SceneSaveAsPayloadTests, OlderStrokesOfACopyDoNotReplaceTheNewestOnesWhenTheirWriteFails)
{
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    EditorRun run;
    const std::vector<ECS::EntityHandle> planets = OpenWithSubscenes(run.Scene, run.Document, {yard, yard});
    Dab(planets.front(), {-0.3f, 1.0f, 0.4f}, 1.5f);
    Dab(planets.back(), {0.4f, 1.0f, -0.2f}, 1.0f);
    const std::vector<char> last = SculptBytes(planets.back());
    const std::filesystem::path file = FileOf(LayerGuid(run.Scene, planets.back()));
    SetWritable(file, false);
    EXPECT_FALSE(run.Document.Save());
    SetWritable(file, true);
    const std::string failure = run.Document.GetLastSaveFailure().value_or("");
    EXPECT_NE(failure.find("the strokes on"), std::string::npos) << failure;
    EXPECT_EQ(failure.find("The strokes on"), std::string::npos) << "the older copy was tried too: " << failure;
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Source).OlderThanLastChanges)
        << "the backup does not have the strokes on the older copy";
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    EXPECT_TRUE(ReadAllBytes(file) == last);
}

// The planets of two subscenes have no sculpt file yet. They share none, so a save drops the strokes of neither.
TEST_F(SceneSaveAsPayloadTests, TheFirstStrokesOnThePlanetsOfTwoSubscenesStayAfterASave)
{
    EditorRun run;
    const std::vector<ECS::EntityHandle> planets =
        OpenWithSubscenes(run.Scene, run.Document,
                          {SaveSceneWithPlanet("Yard", 2000.0f, true), SaveSceneWithPlanet("Field", 2100.0f, true)});
    Dab(planets.front(), {-0.3f, 1.0f, 0.4f}, 1.5f);
    Dab(planets.back(), {0.4f, 1.0f, -0.2f}, 1.0f);
    const std::vector<char> first = SculptBytes(planets.front());
    const std::vector<char> second = SculptBytes(planets.back());
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    for (const ECS::EntityHandle planet : planets)
        ASSERT_NE(TerrainService::Get().FindPlanetPageOverlay(planet)->Layer, nullptr) << "a save dropped the strokes";
    EXPECT_TRUE(SculptBytes(planets.front()) == first);
    EXPECT_TRUE(SculptBytes(planets.back()) == second);
}

// An emptied sculpt writes no file for a planet of a subscene, so it does not take the strokes of the other copy.
TEST_F(SceneSaveAsPayloadTests, AnEmptiedCopyOfASubsceneDoesNotDropTheStrokesOnTheOtherCopy)
{
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    EditorRun run;
    World& world = run.Scene;
    const std::vector<ECS::EntityHandle> planets = OpenWithSubscenes(world, run.Document, {yard, yard});
    const std::filesystem::path file = FileOf(LayerGuid(world, planets.front()));
    Dab(planets.front(), {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::vector<char> strokes = SculptBytes(planets.front());
    DrawSculpt(world, planets.back());
    TerrainService::Get().ClearPlanetPageLayer(planets.back());

    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    EXPECT_TRUE(ReadAllBytes(file) == strokes) << "the strokes are in no file";
}

// A Save As cannot write the sculpt of a subscene, and the backup folder of the new scene cannot take it either. The
// autosave of the old scene then has the only copy of the strokes on the disk.
TEST_F(SceneSaveAsPayloadTests, ASaveAsThatStagesNoStrokesKeepsTheAutosaveOfTheOldScene)
{
    for (const bool folderIsHeld : {false, true})
    {
        SCOPED_TRACE(folderIsHeld ? "the document cannot take the backup folder" : "the staged copy is not written");
        EditorRun run;
        World& world = run.Scene;
        const ECS::EntityHandle home = OpenWithSubscenes(world, run.Document, {SaveSceneWithPlanet("Yard")}).front();
        const GUID layer = LayerGuid(world, home);
        const std::filesystem::path homeFile = FileOf(layer);
        Dab(home, {-0.3f, 1.0f, 0.4f}, 1.5f);
        ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
        const std::filesystem::path manifest = Editor::SceneBackupFolderFor(m_Copy) / "Manifest.json";
        // A folder with the name of the file: the manifest does not open, or no staged copy can take the place.
        std::filesystem::create_directories(
            (folderIsHeld ? manifest : Editor::StagedZonePayloadPathFor(m_Copy, layer, homeFile)) / "Folder");

        SetWritable(homeFile, false);
        EXPECT_FALSE(run.Document.SaveAs(m_Copy));
        SetWritable(homeFile, true);
        EXPECT_TRUE(std::filesystem::exists(m_Copy));
        EXPECT_TRUE(ReadAllBytes(Editor::StagedZonePayloadPathFor(m_Source, layer, homeFile)) == SculptBytes(home))
            << "no file on the disk has the strokes";
        std::filesystem::remove_all(manifest.parent_path());
        std::filesystem::remove(m_Copy);
        TerrainService::Shutdown();
        TerrainService::Initialize();
    }
}

// A Save As writes the sculpt of neither subscene: one planet has a read-only file, and the other one has no file and no
// folder for a new one. The backup of the new scene has the strokes for the file and no file that a restore makes, so
// the autosave of the old scene stays, and the next autosave names the other planet.
TEST_F(SceneSaveAsPayloadTests, ASaveAsStagesNoNewFileForAPlanetOfASubscene)
{
    AutosavedEditor editor;
    Editor::SceneDocumentManager& doc = *editor.Controller.GetDocument();
    (void)OpenWithSubscenes(editor.Scene, doc,
                            {SaveSceneWithPlanet("Yard"), SaveSceneWithPlanet("Bare", 2100.0f, true)});
    const ECS::EntityHandle home = PlanetOfRadius(editor.Scene, 2000.0f);
    const ECS::EntityHandle bare = PlanetOfRadius(editor.Scene, 2100.0f);
    editor.Name(bare, "Bare");
    const GUID layer = LayerGuid(editor.Scene, home);
    const std::filesystem::path homeFile = FileOf(layer);
    Dab(home, {-0.3f, 1.0f, 0.4f}, 1.5f);
    Dab(bare, {0.4f, 1.0f, -0.2f}, 1.0f);
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::MissesSculpt);

    std::ofstream(Editor::SceneZonesFolderFor(m_Copy)) << "A file with the name of the folder.";
    SetWritable(homeFile, false);
    EXPECT_FALSE(doc.SaveAs(m_Copy));
    SetWritable(homeFile, true);
    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(m_Copy, layer, homeFile);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Copy);
    EXPECT_EQ(scan.StagedPayloads, std::vector<std::filesystem::path>{staged});
    EXPECT_TRUE(ReadAllBytes(staged) == SculptBytes(home));
    EXPECT_TRUE(scan.NewLivePayloads.empty());
    EXPECT_TRUE(scan.OlderThanLastChanges);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Source).RecoveryPending()) << "the autosave of the old scene is gone";
    ASSERT_NO_FATAL_FAILURE(
        editor.ExpectNoticeAtTheNextAutosave(m_Copy, {{"Bare", Editor::SculptBackupGap::FileOfSubscene}}));
}

// The same failure, and a Save after it fails too. The first save that writes the strokes deletes the autosave of the old
// scene: its next open must not offer strokes that are older than the file.
TEST_F(SceneSaveAsPayloadTests, TheAutosaveOfTheOldSceneGoesWithTheSaveThatWritesItsStrokes)
{
    EditorRun run;
    const ECS::EntityHandle home =
        OpenWithSubscenes(run.Scene, run.Document, {SaveSceneWithPlanet("Yard")}).front();
    const GUID layer = LayerGuid(run.Scene, home);
    const std::filesystem::path homeFile = FileOf(layer);
    Dab(home, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    // A folder with the name of the file: no staged copy can take the place.
    std::filesystem::create_directories(Editor::StagedZonePayloadPathFor(m_Copy, layer, homeFile) / "Folder");

    SetWritable(homeFile, false);
    EXPECT_FALSE(run.Document.SaveAs(m_Copy));
    EXPECT_FALSE(run.Document.Save());
    SetWritable(homeFile, true);
    EXPECT_TRUE(ReadAllBytes(Editor::StagedZonePayloadPathFor(m_Source, layer, homeFile)) == SculptBytes(home))
        << "no file on the disk has the strokes";

    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    EXPECT_TRUE(ReadAllBytes(homeFile) == SculptBytes(home));
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Source).RecoveryPending()) << "the old scene offers older strokes";
}

// Autosave has the strokes of Moon, and then the user copies Moon. The save gives Moon its own file and stops at the
// file of a subscene. The restore after a crash gives each planet its own sculpt: the copy keeps the saved one.
TEST_F(SceneSaveAsPayloadTests, ARestoreAfterASculptThatIsNotSavedGivesEachPlanetItsOwnSculpt)
{
    for (const bool savesAs : {false, true})
    {
        SCOPED_TRACE(savesAs ? "Save As" : "Save");
        EditorRun run;
        World& world = run.Scene;
        const ECS::EntityHandle home = OpenWithSubscenes(world, run.Document, {SaveSceneWithPlanet("Yard")}).front();
        const ECS::EntityHandle moon = MakeSculptedPlanet(world, 2200.0f);
        ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
        const std::vector<char> savedMoon = LayerBytes(world, moon);
        const std::filesystem::path homeFile = FileOf(LayerGuid(world, home));
        Dab(moon, {0.4f, 1.0f, -0.2f}, 1.0f);
        ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
        CopyPlanet(world, moon, 2100.0f);
        Dab(home, {-0.3f, 1.0f, 0.4f}, 1.5f);

        const std::filesystem::path& saved = savesAs ? m_Copy : m_Source;
        SetWritable(homeFile, false);
        EXPECT_FALSE(savesAs ? run.Document.SaveAs(m_Copy) : run.Document.Save());
        SetWritable(homeFile, true);
        const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(saved);
        EXPECT_FALSE(scan.OlderThanLastChanges) << "the backup has the last strokes";
        const Editor::SceneRecoveryResolution restore =
            Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
        EXPECT_EQ(restore.ContentPathToOpen, saved);
        std::map<float32, std::vector<char>> onDisk = ReopenedSculpts(saved);
        EXPECT_TRUE(onDisk[2000.0f] == SculptBytes(home)) << "the strokes on the planet of the subscene are lost";
        EXPECT_TRUE(onDisk[2200.0f] == SculptBytes(moon));
        EXPECT_TRUE(onDisk[2100.0f] == savedMoon) << "the copy shows the strokes on the original";
        if (savesAs)
            EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Source).RecoveryPending())
                << "a restore of the old scene can write older strokes into the file of the subscene";
        TerrainService::Shutdown();
        TerrainService::Initialize();
    }
}

// The write of an emptied sculpt of a subscene throws. The save counts as not complete, so the quit does not go on, and
// the save of the other sculpt does.
TEST_F(SceneSaveAsPayloadTests, AQuitStopsWhenTheSaveOfASculptOfASubsceneThrows)
{
    AutosavedEditor editor;
    const std::vector<ECS::EntityHandle> planets =
        OpenWithSubscenes(editor.Scene, *editor.Controller.GetDocument(),
                          {SaveSceneWithPlanet("Yard"), SaveSceneWithPlanet("Field", 2100.0f)});
    Dab(planets.back(), {-0.3f, 1.0f, 0.4f}, 1.5f);
    TerrainService::Get().ClearPlanetPageLayer(planets.front());
    const auto broken = editor.Notifications.SubscribeComponentChanged(
        [](const Editor::EditorChangeNotifications::ComponentChangedEvent&) { throw std::runtime_error("row broke"); });
    bool quits = false;
    editor.Controller.PromptSaveBefore("quitting", [&](bool) { quits = true; }, {});
    ASSERT_TRUE(editor.Controller.RespondToActiveModal("save", nullptr));
    editor.Notifications.Unsubscribe(broken);
    EXPECT_FALSE(quits) << "the strokes go with the editor";
    const std::string failure = editor.Controller.GetDocument()->GetLastSaveFailure().value_or("");
    EXPECT_NE(failure.find("row broke"), std::string::npos) << failure;
    EXPECT_TRUE(LayerBytes(editor.Scene, planets.back()) == SculptBytes(planets.back()));
}

// One click in the Undo History panel runs many steps with no frame between them. Each stroke goes into the sculpt that
// the planet names at that step, so no stroke goes into the sculpt file of another scene, and none is lost.
TEST_F(SceneSaveAsPayloadTests, AJumpInTheHistoryKeepsEachStrokeOnItsOwnSculpt)
{
    const std::filesystem::path field = SaveSceneWithPlanet("Field", 2300.0f);
    EditorRun run;
    World& world = run.Scene;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    GUID other;
    {
        World fieldScene;
        ASSERT_TRUE(Scene::ReadSceneInto(fieldScene, field));
        other = LayerGuid(fieldScene, PlanetOfRadius(fieldScene, 2300.0f));
    }
    const std::vector<char> otherSculpt = ReadAllBytes(FileOf(other));
    // The bytes of a sculpt depend on the order of its pages, and a load can change the order.
    TerrainService::Get().DropPlanetSculpt(planet);
    DrawSculpt(world, planet);
    RecordedPixelError(run.History, world, planet, 20.0f);
    const auto start = run.History.GetCurrentNodeId();
    // One branch: a stroke, then the paste. The other branch: the paste, then a stroke.
    RecordedDab(run.History, world, planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::vector<char> stroke = SculptBytes(planet);
    const auto strokeStep = run.History.GetCurrentNodeId();
    RecordedLayer(run.History, world, planet, other);
    const auto pasteAfterStroke = run.History.GetCurrentNodeId();
    ASSERT_TRUE(run.History.Checkout(start));
    DrawSculpt(world, planet);
    RecordedLayer(run.History, world, planet, other);
    const auto pasteAlone = run.History.GetCurrentNodeId();
    RecordedDab(run.History, world, planet, {0.4f, 1.0f, -0.2f}, 1.0f);
    const std::vector<char> strokeOnOther = SculptBytes(planet);
    const auto strokeAfterPaste = run.History.GetCurrentNodeId();
    ASSERT_TRUE(run.History.Checkout(pasteAlone));

    const auto jump = [&](Editor::UndoRedoService::NodeId from, Editor::UndoRedoService::NodeId to)
    {
        ASSERT_TRUE(run.History.Checkout(from));
        DrawSculpt(world, planet);
        ASSERT_TRUE(run.History.Checkout(to));
        ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
        DrawSculpt(world, planet);
    };
    ASSERT_NO_FATAL_FAILURE(jump(pasteAlone, pasteAfterStroke)); // redoes the stroke
    EXPECT_TRUE(ReadAllBytes(FileOf(other)) == otherSculpt) << "a stroke went into the file of the other scene";
    EXPECT_TRUE(SculptBytes(planet) == otherSculpt);
    ASSERT_NO_FATAL_FAILURE(jump(pasteAfterStroke, pasteAlone)); // undoes the stroke
    EXPECT_TRUE(ReadAllBytes(FileOf(other)) == otherSculpt) << "a stroke went into the file of the other scene";
    EXPECT_TRUE(SculptBytes(planet) == otherSculpt);
    ASSERT_NO_FATAL_FAILURE(jump(start, strokeAfterPaste));
    EXPECT_TRUE(SculptBytes(planet) == strokeOnOther) << "the history shows a stroke that the planet does not have";
    ASSERT_NO_FATAL_FAILURE(jump(pasteAlone, strokeStep));
    EXPECT_TRUE(SculptBytes(planet) == stroke);
}

// The paste of a Terrain takes the strokes that no file has out of memory, and its undo does not bring them back. The
// undo and the redo of each stroke do, also on a planet that has no sculpt file yet. Two strokes on one side of the
// planet share its coarser pages, and a save after each step writes the ground that the planet shows.
TEST_F(SceneSaveAsPayloadTests, TheHistoryBringsBackTheStrokesThatAPasteTookOutOfMemory)
{
    struct Row
    {
        const char* Name;
        bool HasFile;
        Mathematics::Vector3 SecondStroke; // the first one is at (0.2, 1, 0.1)
        bool FileWasDeleted = false;       // the second stroke is of a file that a save of the emptied sculpt deleted
    };
    for (const Row& row : {Row{"a saved sculpt, one place", true, {0.2f, 1.0f, 0.1f}},
                           Row{"a saved sculpt, two places", true, {-0.3f, 1.0f, 0.4f}},
                           Row{"no sculpt file, one place", false, {0.2f, 1.0f, 0.1f}},
                           Row{"no sculpt file, two places", false, {-0.3f, 1.0f, 0.4f}},
                           Row{"a deleted sculpt file", false, {0.2f, 1.0f, 0.1f}, true},
                           Row{"a deleted sculpt file, two sides", false, {0.2f, -1.0f, 0.1f}, true}})
    {
        SCOPED_TRACE(row.Name);
        const bool hasFile = row.HasFile;
        const bool onePlace = row.SecondStroke.x > 0.0f;
        const bool twoSides = row.SecondStroke.y < 0.0f;
        const std::filesystem::path field = SaveSceneWithPlanet("Field", 2300.0f);
        GUID other;
        {
            World fieldScene;
            ASSERT_TRUE(Scene::ReadSceneInto(fieldScene, field));
            other = LayerGuid(fieldScene, PlanetOfRadius(fieldScene, 2300.0f));
        }
        EditorRun run;
        World& world = run.Scene;
        const ECS::EntityHandle planet = MakeSculptedPlanet(world);
        if (hasFile)
            ASSERT_TRUE(run.Document.SaveAs(m_Source)) << run.Document.GetLastSaveFailure().value_or("");
        TerrainService& service = TerrainService::Get();
        service.DropPlanetSculpt(planet);
        DrawSculpt(world, planet);
        ASSERT_EQ(service.FindPlanetPageOverlay(planet)->Layer != nullptr, hasFile);
        RecordedDab(run.History, world, planet, {0.2f, 1.0f, 0.1f}, 1.5f);
        const std::vector<char> oneStroke = SculptBytes(planet);
        if (row.FileWasDeleted)
            ASSERT_TRUE(run.Document.SaveAs(m_Source)) << run.Document.GetLastSaveFailure().value_or("");
        RecordedDab(run.History, world, planet, row.SecondStroke, 1.0f);
        const std::vector<char> bothStrokes = SculptBytes(planet);
        if (row.FileWasDeleted)
        {
            const std::filesystem::path file = FileOf(LayerGuid(world, planet));
            run.History.Undo();
            run.History.Undo();
            ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
            ASSERT_FALSE(std::filesystem::exists(file));
            run.History.Redo();
            run.History.Redo();
        }
        RecordedLayer(run.History, world, planet, other);
        run.History.Undo();
        DrawSculpt(world, planet);

        Editor::TestStubs::LastSceneViewNotice().clear();
        run.History.Undo();
        EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "");
        ASSERT_EQ(service.FindPlanetPageOverlay(planet)->Layer != nullptr, !twoSides) << "the first stroke is gone";
        if (twoSides)
        {
            EXPECT_TRUE(LayerGuid(world, planet).IsNull()) << "the planet names a file that a save deleted";
            DrawSculpt(world, planet);
        }
        else if (onePlace)
        {
            EXPECT_TRUE(SculptBytes(planet) == oneStroke) << "the undo of the second stroke hides the first one";
        }
        else
        {
            EXPECT_TRUE(hasFile ? run.Document.Save() : run.Document.SaveAs(m_Source))
                << run.Document.GetLastSaveFailure().value_or("");
            std::shared_ptr<PageStreaming::HeightPageLayer> saved;
            if (hasFile)
                ASSERT_EQ(PageStreaming::LoadHeightLayer(FileOf(LayerGuid(world, planet)), saved), "");
            const std::vector<float32> shown = FarView(*service.FindPlanetPageOverlay(planet)->Layer);
            EXPECT_TRUE(shown == (saved ? FarView(*saved) : std::vector<float32>(shown.size())))
                << "the far view shows a stroke that the sculpt does not have";
        }
        run.History.Undo();
        run.History.Redo();
        run.History.Redo();
        ASSERT_TRUE(hasFile ? run.Document.Save() : run.Document.SaveAs(m_Source))
            << run.Document.GetLastSaveFailure().value_or("");
        EXPECT_TRUE(ReopenedSculpts(m_Source)[2000.0f] == bothStrokes) << "the save does not have the strokes";
        TerrainService::Shutdown();
        TerrainService::Initialize();
    }
}

// One copy of a subscene has the Terrain of another scene when a save writes the strokes on the other copy. The undo of
// the paste shows these strokes, and an undo of its own older stroke does not take them away. Its strokes after the
// save come back as those of each other planet.
TEST_F(SceneSaveAsPayloadTests, AnUndoAfterAPasteKeepsTheNewerStrokesOfTheOtherCopy)
{
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    const std::filesystem::path field = SaveSceneWithPlanet("Field", 2300.0f);
    GUID other;
    {
        World fieldScene;
        ASSERT_TRUE(Scene::ReadSceneInto(fieldScene, field));
        other = LayerGuid(fieldScene, PlanetOfRadius(fieldScene, 2300.0f));
    }
    EditorRun run;
    World& world = run.Scene;
    const std::vector<ECS::EntityHandle> planets = OpenWithSubscenes(world, run.Document, {yard, yard});
    const std::filesystem::path file = FileOf(LayerGuid(world, planets.front()));
    RecordedDab(run.History, world, planets.front(), {0.4f, 1.0f, -0.2f}, 1.0f);
    RecordedLayer(run.History, world, planets.front(), other);
    Dab(planets.back(), {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::vector<char> newest = SculptBytes(planets.back());
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    run.History.Undo();
    DrawSculpt(world, planets.front());
    ASSERT_TRUE(SculptBytes(planets.front()) == newest);

    Editor::TestStubs::LastSceneViewNotice().clear();
    run.History.Undo();
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("changed nothing"), std::string::npos);
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    EXPECT_TRUE(ReadAllBytes(file) == newest) << "the undo of an older stroke replaced newer ones";

    run.History.Redo();
    RecordedDab(run.History, world, planets.front(), {-0.3f, 1.0f, 0.4f}, 0.5f);
    const std::vector<char> oneStroke = SculptBytes(planets.front());
    RecordedDab(run.History, world, planets.front(), {-0.3f, 1.0f, 0.4f}, 0.25f);
    const std::vector<char> bothStrokes = SculptBytes(planets.front());
    RecordedLayer(run.History, world, planets.front(), other);
    run.History.Undo();
    DrawSculpt(world, planets.front());
    Editor::TestStubs::LastSceneViewNotice().clear();
    run.History.Undo();
    EXPECT_TRUE(SculptBytes(planets.front()) == oneStroke) << "a stroke that is newer than the save does not come back";
    run.History.Undo();
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "");
    // Over the save and back.
    run.History.Undo();
    run.History.Redo();
    run.History.Redo();
    run.History.Redo();
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    EXPECT_TRUE(ReadAllBytes(file) == bothStrokes) << "the save does not have the newer strokes";
}

// The sculpt of a planet has the pages of one Planet Radius. A jump from a stroke at another radius makes the sculpt
// for the radius of the stroke that comes back.
TEST_F(SceneSaveAsPayloadTests, AJumpOverAChangeOfTheRadiusPutsNoStrokeIntoPagesOfAnotherRadius)
{
    constexpr uint32 kOtherFaceSamples = 2 * (kFaceSamples - 1) + 1;
    EditorRun run;
    World& world = run.Scene;
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    TerrainService& service = TerrainService::Get();
    service.DropPlanetSculpt(planet);
    RecordedPixelError(run.History, world, planet, 20.0f);
    RecordedDab(run.History, world, planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::vector<char> stroke = SculptBytes(planet);
    const auto strokeStep = run.History.GetCurrentNodeId();
    run.History.Undo();
    RecordedDab(run.History, world, planet, {0.4f, 1.0f, -0.2f}, 1.0f, kOtherFaceSamples);
    ASSERT_EQ(service.FindPlanetPageOverlay(planet)->Layer->Levels()[0].SamplesX, kOtherFaceSamples);

    ASSERT_TRUE(run.History.Checkout(strokeStep));
    EXPECT_EQ(service.FindPlanetPageOverlay(planet)->Layer->Levels()[0].SamplesX, kFaceSamples);
    EXPECT_TRUE(SculptBytes(planet) == stroke);
}

// A save moves the former sculpt of a planet to a new file, because a subscene writes the old one. A jump back over the
// paste and the stroke before it loads the new file and not the strokes of the subscene.
TEST_F(SceneSaveAsPayloadTests, AJumpInTheHistoryLoadsTheFileThatASaveGaveToThePlanet)
{
    EditorRun run;
    World& world = run.Scene;
    const std::vector<ECS::EntityHandle> planets = OpenWithSubscenes(
        world, run.Document, {SaveSceneWithPlanet("Yard"), SaveSceneWithPlanet("Field", 2100.0f)});
    const ECS::EntityHandle home = planets.front();
    const ECS::EntityHandle copy = CopyPlanet(world, home, 2200.0f);
    const std::vector<char> savedSculpt = LayerBytes(world, home);
    RecordedPixelError(run.History, world, copy, 20.0f);
    const auto start = run.History.GetCurrentNodeId();
    RecordedDab(run.History, world, copy, {0.4f, 1.0f, -0.2f}, 1.0f);
    RecordedLayer(run.History, world, copy, LayerGuid(world, planets.back()));
    Dab(home, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    DrawSculpt(world, copy);

    ASSERT_TRUE(run.History.Checkout(start));
    EXPECT_NE(LayerGuid(world, copy), LayerGuid(world, home));
    DrawSculpt(world, copy);
    EXPECT_TRUE(SculptBytes(copy) == savedSculpt) << "the planet shows the strokes of the subscene";
}

// A save with strokes on one copy writes the file that the other copy names. Strokes on the other copy after that begin
// from the written file, so the question after a crash does not say that the file was saved after they began.
TEST_F(SceneSaveAsPayloadTests, StrokesAfterTheSaveOfAnotherCopyOfASubsceneBeginFromTheSavedFile)
{
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    EditorRun run;
    const std::vector<ECS::EntityHandle> planets = OpenWithSubscenes(run.Scene, run.Document, {yard, yard});
    Dab(planets.front(), {0.4f, 1.0f, -0.2f}, 1.0f);
    ASSERT_TRUE(run.Document.Save()) << run.Document.GetLastSaveFailure().value_or("");
    DrawSculpt(run.Scene, planets.back());
    Dab(planets.back(), {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    EXPECT_TRUE(scan.ChangedLivePayloads.empty());
    const std::filesystem::path file = FileOf(LayerGuid(run.Scene, planets.back()));
    std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + std::chrono::seconds(2));
    EXPECT_EQ(Editor::ScanForSceneRecovery(m_Source).ChangedLivePayloads.size(), 1u) << "control: the entry has a time";
}

// The staged copy of the file of two copies has the strokes of the copy that autosave wrote last. When that copy is
// deleted, autosave writes the strokes of the other copy again.
TEST_F(SceneSaveAsPayloadTests, AutosaveWritesTheStrokesOfACopyAgainWhenTheOtherCopyIsDeleted)
{
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    EditorRun run;
    const std::vector<ECS::EntityHandle> planets = OpenWithSubscenes(run.Scene, run.Document, {yard, yard});
    const GUID layer = LayerGuid(run.Scene, planets.front());
    const std::filesystem::path staged = Editor::StagedZonePayloadPathFor(m_Source, layer, FileOf(layer));
    Dab(planets.back(), {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    Dab(planets.front(), {0.4f, 1.0f, -0.2f}, 1.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::MissesSculpt);
    run.Delete(planets.front());
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    EXPECT_TRUE(ReadAllBytes(staged) == SculptBytes(planets.back()))
        << "a restore gives the strokes of a deleted planet";
}

// A save of the scene keeps no strokes on a planet of a subscene that has no sculpt file, or whose file takes the
// strokes of another copy. The notice sends the user to the scene of the subscene and does not ask for a save.
TEST_F(SceneSaveAsPayloadTests, AutosaveNamesAPlanetOfASubsceneWhoseStrokesASaveDoesNotKeep)
{
    using enum Editor::SculptBackupGap;
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    AutosavedEditor editor;
    const std::vector<ECS::EntityHandle> planets =
        OpenWithSubscenes(editor.Scene, *editor.Controller.GetDocument(),
                          {yard, yard, SaveSceneWithPlanet("Bare", 2100.0f, true)});
    const ECS::EntityHandle bare = PlanetOfRadius(editor.Scene, 2100.0f);
    editor.Name(bare, "Bare");
    Dab(bare, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_NO_FATAL_FAILURE(editor.ExpectNoticeAtTheNextAutosave(m_Source, {{"Bare", FileOfSubscene}}));
    std::vector<ECS::EntityHandle> copies = planets;
    std::erase(copies, bare);
    for (const ECS::EntityHandle copy : copies)
        Dab(copy, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_NO_FATAL_FAILURE(editor.ExpectNoticeAtTheNextAutosave(m_Source, {{"Home", FileOfSubscene}}));

    const std::string alone = Editor::SceneBackupMissesSculptText(
        m_Source, std::vector<Editor::NamedSculptBackupGap>{{"Bare", FileOfSubscene}});
    EXPECT_EQ(alone.find("Save the scene"), std::string::npos) << alone;
    EXPECT_NE(alone.find("open the scene of the subscene and make them there"), std::string::npos) << alone;
    const std::string both = Editor::SceneBackupMissesSculptText(
        m_Source, std::vector<Editor::NamedSculptBackupGap>{{"Bare", FileOfSubscene}, {"Moon", FileOfAnotherPlanet}});
    EXPECT_NE(both.find("Save the scene to keep the strokes on \"Moon\"."), std::string::npos) << both;
}

// A person can add a component to the root of a subscene, and a save writes none of it. No scene would name a file for
// its ground, so the strokes stay unsaved and the autosave says that it misses them.
TEST_F(SceneSaveAsPayloadTests, AModifierOnTheRootOfASubsceneGetsNoFileThatNoSceneNames)
{
    EditorRun run;
    World& world = run.Scene;
    const ECS::EntityHandle inYard = OpenWithSubscenes(world, run.Document, {SaveSceneWithPlanet("Yard")}).front();
    const ECS::EntityHandle root = world.GetComponent<Components::Parent>(inYard)->Entity;
    const ECS::EntityHandle made = MakeDirtyZone(world, 1.0f);
    const Components::TerrainSculptZone zone = *world.GetComponent<Components::TerrainSculptZone>(made);
    world.DestroyEntityImmediate(made);
    world.AddComponentImmediate(root, zone);

    EXPECT_EQ(run.Autosave(), Editor::SceneBackupWrite::MissesSculpt);
    EXPECT_FALSE(run.Document.Save()) << "a quit goes on and loses the strokes";
    EXPECT_EQ(ZoneGuid(world, root), zone.PayloadRef.ToGuid()) << "the save made a file that only the open world names";
    EXPECT_TRUE(TerrainService::Get().GetZonePayload(zone.PayloadRef.ToGuid())->NeedsSave);
    EXPECT_TRUE(FilesUnder(Editor::SceneZonesFolderFor(m_Source)).empty());
}

TEST_F(SceneSaveAsPayloadTests, AutosaveMissesTheStrokesOnAPlanetOnTheRootOfASubscene)
{
    EditorRun run;
    World& world = run.Scene;
    const ECS::EntityHandle inYard = OpenWithSubscenes(world, run.Document, {SaveSceneWithPlanet("Yard")}).front();
    const ECS::EntityHandle root = world.GetComponent<Components::Parent>(inYard)->Entity;
    Components::Terrain planet = *world.GetComponent<Components::Terrain>(inYard);
    planet.HeightLayerGuid.Clear();
    world.AddComponentImmediate(root, planet);
    DrawSculpt(world, root);
    Dab(root, {-0.3f, 1.0f, 0.4f}, 1.5f);

    EXPECT_EQ(run.Autosave(), Editor::SceneBackupWrite::MissesSculpt) << "no restored scene has this planet";
}

// The first strokes on a planet of a saved scene have no sculpt file until a save. A restore after a crash makes it.
TEST_F(SceneSaveAsPayloadTests, TheFirstStrokesOnAPlanetComeBackAfterACrash)
{
    ASSERT_EQ(SaveSceneWithPlanet("Source", 2000.0f, true), m_Source);
    EditorRun run;
    ASSERT_TRUE(run.Document.OpenSceneReplace(m_Source));
    const ECS::EntityHandle home = PlanetOfRadius(run.Scene, 2000.0f);
    Dab(home, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::map<float32, std::vector<char>> strokes = {{2000.0f, SculptBytes(home)}};
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    EXPECT_TRUE(LayerGuid(run.Scene, home).IsNull()) << "the autosave changed the open scene";
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Source).OlderThanLastChanges);
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneZonesFolderFor(m_Source))) << "an autosave made a live file";
    EXPECT_EQ(run.Document.SaveBackupCopy(Editor::SceneBackupRequest::WriteIfChanged),
              Editor::SceneBackupWrite::UpToDate);

    EditorRun afterTheCrash;
    ASSERT_NO_FATAL_FAILURE(Restore(afterTheCrash));
    EXPECT_EQ(SculptFiles(afterTheCrash.Scene), strokes);
    ASSERT_TRUE(afterTheCrash.Document.Save());
    EXPECT_EQ(ReopenedSculpts(m_Source), strokes);
}

// Autosave has the last strokes on a planet for its file, and then the user copies the planet, which has the saved
// sculpt. The next autosave has the strokes for a file of their own, so a restore gives each planet its sculpt.
TEST_F(SceneSaveAsPayloadTests, ACopyOfAPlanetAfterItsAutosaveKeepsItsSculptInARestore)
{
    EditorRun run;
    const ECS::EntityHandle planet = MakeSculptedPlanet(run.Scene);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const std::vector<char> savedSculpt = LayerBytes(run.Scene, planet);
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    CopyPlanet(run.Scene, planet, 2100.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    EXPECT_EQ(Editor::ScanForSceneRecovery(m_Source).StagedPayloads.size(), 1u);
    const std::map<float32, std::vector<char>> expected = {{2000.0f, SculptBytes(planet)}, {2100.0f, savedSculpt}};

    EditorRun afterTheCrash;
    ASSERT_NO_FATAL_FAILURE(Restore(afterTheCrash));
    EXPECT_EQ(SculptFiles(afterTheCrash.Scene), expected);
}

// Two new modifiers show one payload that no save wrote. A restore gives them one file with the last strokes.
TEST_F(SceneSaveAsPayloadTests, TwoNewModifiersWithOnePayloadComeBackAfterACrash)
{
    EditorRun run;
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const ECS::EntityHandle zone = MakeDirtyZone(run.Scene, 1.0f);
    const ECS::EntityHandle twin = run.Scene.CreateEntity();
    run.Scene.AddComponentImmediate(twin, Components::Transform{});
    run.Scene.AddComponentImmediate(twin, *run.Scene.GetComponent<Components::TerrainSculptZone>(zone));
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    Stroke(ZoneGuid(run.Scene, zone), 2.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);

    EditorRun afterTheCrash;
    ASSERT_NO_FATAL_FAILURE(Restore(afterTheCrash));
    const std::vector<ECS::EntityHandle> restored = SculptZones(afterTheCrash.Scene);
    ASSERT_EQ(restored.size(), 2u);
    EXPECT_EQ(ZoneGuid(afterTheCrash.Scene, restored[0]), ZoneGuid(afterTheCrash.Scene, restored[1]));
    EXPECT_EQ(FilesUnder(Editor::SceneZonesFolderFor(m_Source)).size(), 1u);
    ASSERT_TRUE(afterTheCrash.Document.Save());
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Source, zoneFile), std::optional<float32>(2.0f));
}

// An undo after a Save As brings back a modifier that names the file of the first scene. A restore of its strokes makes
// a file of the new scene and leaves the file of the first scene as it is.
TEST_F(SceneSaveAsPayloadTests, StrokesOnAModifierWithTheFileOfAnotherSceneComeBackAfterACrash)
{
    EditorRun run;
    const ECS::EntityHandle zone = MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_TRUE(run.Document.SaveAs(m_Copy));
    run.Delete(zone);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    run.History.Undo();
    Stroke(ZoneGuid(run.Scene, zone), 2.0f);
    const FileBytes filesOfTheFirstScene = FilesUnder(Editor::SceneZonesFolderFor(m_Copy));
    ASSERT_EQ(filesOfTheFirstScene.size(), 1u);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);

    EditorRun afterTheCrash;
    ASSERT_NO_FATAL_FAILURE(Restore(afterTheCrash));
    ASSERT_TRUE(afterTheCrash.Document.Save());
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Source, zoneFile), std::optional<float32>(2.0f));
    EXPECT_TRUE(IsInFolder(zoneFile, Editor::SceneZonesFolderFor(m_Source))) << PathToUtf8(zoneFile);
    ExpectUnchanged(filesOfTheFirstScene);
}

// The scene of an autosave cannot be written, so the backup before it stays. A restore gives the strokes of that backup.
// It makes no file for the later strokes, which no scene names, and the question says that the backup is older.
TEST_F(SceneSaveAsPayloadTests, ARefusedAutosaveKeepsTheBackupBeforeIt)
{
    EditorRun run;
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    (void)MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    const std::filesystem::path backup = Editor::SceneBackupPathFor(m_Source);
    const std::vector<char> backupScene = ReadAllBytes(backup);
    const std::vector<std::filesystem::path> staged = Editor::ScanForSceneRecovery(m_Source).StagedPayloads;
    ASSERT_EQ(staged.size(), 1u);

    (void)MakeDirtyZone(run.Scene, 2.0f);
    SetWritable(backup, false);
    EXPECT_EQ(run.Autosave(), Editor::SceneBackupWrite::Failed);
    SetWritable(backup, true);
    EXPECT_TRUE(ReadAllBytes(backup) == backupScene);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
    EXPECT_TRUE(scan.OlderThanLastChanges);

    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    ASSERT_TRUE(restore.OpenedFromBackup);
    ASSERT_EQ(restore.UnpromotedPayloads.size(), 1u) << "the log names the strokes that do not come back";
    EXPECT_NE(restore.UnpromotedPayloads, staged);
    EXPECT_EQ(FilesUnder(Editor::SceneZonesFolderFor(m_Source)).size(), 1u);
    EditorRun afterTheCrash;
    ASSERT_TRUE(afterTheCrash.Document.OpenSceneRecovered(restore.ContentPathToOpen, m_Source));
    ASSERT_TRUE(afterTheCrash.Document.Save());
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Source, zoneFile), std::optional<float32>(1.0f));
}

// Autosave stages the strokes on a copied planet for a new file, and the backup scene cannot be written. Then the copy
// is gone, so the next autosave stages the strokes for the file of the planet again, and that staged copy stays.
TEST_F(SceneSaveAsPayloadTests, StrokesThatAreStagedAgainAfterARefusedAutosaveComeBackAfterACrash)
{
    EditorRun run;
    const ECS::EntityHandle planet = MakeSculptedPlanet(run.Scene);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const std::filesystem::path sculptFile = FileOf(LayerGuid(run.Scene, planet));
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    const ECS::EntityHandle copy = CopyPlanet(run.Scene, planet, 2100.0f);
    const std::filesystem::path backup = Editor::SceneBackupPathFor(m_Source);
    SetWritable(backup, false);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Failed);
    SetWritable(backup, true);
    run.Delete(copy);

    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    EXPECT_EQ(Editor::ScanForSceneRecovery(m_Source).LivePayloads, std::vector{sculptFile});
    const std::map<float32, std::vector<char>> strokes = {{2000.0f, SculptBytes(planet)}};
    EditorRun afterTheCrash;
    ASSERT_NO_FATAL_FAILURE(Restore(afterTheCrash));
    EXPECT_EQ(SculptFiles(afterTheCrash.Scene), strokes);
}

// The first strokes on two planets, which are no change of the scene, so only the staged copies are a reason to write
// the backup scene. That write fails after the strokes on the second planet, or another editor writes its own scene.
TEST_F(SceneSaveAsPayloadTests, ABackupSceneThatDoesNotNameANewSculptIsWrittenAtTheNextAutosave)
{
    for (const bool writeFails : {true, false})
    {
        SCOPED_TRACE(writeFails ? "the write failed" : "another editor wrote its backup scene");
        const std::filesystem::path scene = SaveSceneWithPlanet(writeFails ? "Failed" : "Replaced", 2000.0f, true);
        EditorRun run;
        ASSERT_TRUE(run.Document.OpenSceneReplace(scene));
        const ECS::EntityHandle first = PlanetOfRadius(run.Scene, 2000.0f);
        const ECS::EntityHandle second = CopyPlanet(run.Scene, first, 2100.0f);
        ASSERT_TRUE(run.Document.Save());
        Dab(first, {-0.3f, 1.0f, 0.4f}, 1.5f);
        ASSERT_EQ(run.Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        const std::filesystem::path backup = Editor::SceneBackupPathFor(scene);
        const std::vector<char> withoutTheSecond = ReadAllBytes(backup);
        Dab(second, {0.4f, 1.0f, -0.2f}, 1.0f);
        SetWritable(backup, !writeFails);
        ASSERT_EQ(run.Document.SaveBackupCopy(),
                  writeFails ? Editor::SceneBackupWrite::Failed : Editor::SceneBackupWrite::Written);
        SetWritable(backup, true);
        if (!writeFails)
        {
            std::ofstream(backup, std::ios::binary)
                .write(withoutTheSecond.data(), static_cast<std::streamsize>(withoutTheSecond.size()));
            const auto written = std::filesystem::last_write_time(backup);
            std::filesystem::last_write_time(backup, written + std::chrono::seconds(2));
        }

        EXPECT_EQ(run.Document.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        EXPECT_EQ(run.Document.SaveBackupCopy(), Editor::SceneBackupWrite::Skipped) << "nothing is new";
        const std::map<float32, std::vector<char>> strokes = {{2000.0f, SculptBytes(first)},
                                                              {2100.0f, SculptBytes(second)}};
        const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
            Editor::ScanForSceneRecovery(scene), Editor::SceneBackupChoice::Restore);
        EditorRun afterTheCrash;
        ASSERT_TRUE(afterTheCrash.Document.OpenSceneRecovered(restore.ContentPathToOpen, scene));
        EXPECT_EQ(SculptFiles(afterTheCrash.Scene), strokes);
    }
}

// The scene file got newer than its backup, as after a pull. The backup scene names the new modifier, so a restore still
// brings its strokes back.
TEST_F(SceneSaveAsPayloadTests, StrokesOnANewModifierComeBackAlsoWhenTheSceneFileIsNewer)
{
    EditorRun run;
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    (void)MakeDirtyZone(run.Scene, 2.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    std::filesystem::last_write_time(m_Source, std::filesystem::file_time_type::clock::now() + std::chrono::hours(1));

    EditorRun afterTheCrash;
    ASSERT_NO_FATAL_FAILURE(Restore(afterTheCrash));
    ASSERT_TRUE(afterTheCrash.Document.Save());
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Source, zoneFile), std::optional<float32>(2.0f));
}

// The backup scene is the only file that names the new modifier, so the open takes it also without a scene file.
TEST_F(SceneSaveAsPayloadTests, StrokesOnANewModifierComeBackWhenTheSceneFileWentAwayAfterTheQuestion)
{
    EditorRun run;
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    (void)MakeDirtyZone(run.Scene, 2.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryScan question = Editor::ScanForSceneRecovery(m_Source);
    ASSERT_TRUE(std::filesystem::remove(m_Source));

    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(question, Editor::SceneBackupChoice::Restore);
    EXPECT_FALSE(restore.AsksAgain) << "only a Discard would end the question";
    ASSERT_TRUE(restore.OpenedFromBackup);
    EditorRun afterTheCrash;
    ASSERT_TRUE(afterTheCrash.Document.OpenSceneRecovered(restore.ContentPathToOpen, m_Source));
    ASSERT_TRUE(afterTheCrash.Document.Save());
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Source, zoneFile), std::optional<float32>(2.0f));
}

// The backup scene is gone, so a restore opens the scene file, which does not have the new modifier. The strokes stay in
// the backup, and the project gets no file that no scene names.
TEST_F(SceneSaveAsPayloadTests, ARestoreThatOpensTheSceneFileKeepsTheStrokesOfANewModifierInTheBackup)
{
    EditorRun run;
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    (void)MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(m_Source)));

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
    ASSERT_FALSE(scan.BackupSceneUsable);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    const Editor::SceneRecoveryResolution answer =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(answer.ContentPathToOpen, m_Source);
    EXPECT_EQ(answer.UnpromotedPayloads, scan.StagedPayloads) << "the person must know that strokes are missing";
    EXPECT_TRUE(std::filesystem::exists(scan.StagedPayloads.front()));
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneZonesFolderFor(m_Source)));

    const std::string cannot =
        "\nRestore cannot bring back the strokes on terrain that had no file yet: the backup is not complete. Choose "
        "Discard Autosaved Changes to open the scene without these strokes.";
    EXPECT_TRUE(Editor::SceneRecoveryPromptText(scan, {}).ends_with("open the last saved version?" + cannot))
        << Editor::SceneRecoveryPromptText(scan, {});
    EXPECT_EQ(Editor::SceneRecoveryPromptText(scan, answer.UnpromotedPayloads),
              "The autosaved changes to 1 file in \"" + PathToUtf8(m_Source.stem()) +
                  "_Zones\" could not be restored. The log has the reason.\n"
                  "What was not restored is in the folder \"" + PathToUtf8(scan.Folder) + "\". Discard deletes it." + cannot)
        << "a second Restore does not help";
}

// No save writes a new reference of a modifier that came with a subscene. The notice of the autosave names it and the
// scene to open. A save makes no file for its strokes and says so, also when nobody can answer a question.
TEST_F(SceneSaveAsPayloadTests, AutosaveNamesAModifierOfASubsceneThatHasNoFileAndASaveMakesNone)
{
    AutosavedEditor editor;
    const ECS::EntityHandle planet =
        OpenWithSubscenes(editor.Scene, *editor.Controller.GetDocument(), {SaveSceneWithPlanet("Yard")}).front();
    const ECS::EntityHandle zone = MakeDirtyZone(editor.Scene, 1.0f);
    // As a loaded subscene gives it: an id of its own under the root, and a place there.
    const std::string planetId(editor.Scene.GetComponent<Components::SceneEntityTag>(planet)->View());
    const Components::Parent place = *editor.Scene.GetComponent<Components::Parent>(planet);
    editor.Scene.AddComponentImmediate(zone, Components::MakeSceneEntityTag(planetId + "_dune"));
    editor.Scene.AddComponentImmediate(zone, place);
    editor.Name(zone, "Dune");
    ASSERT_NO_FATAL_FAILURE(
        editor.ExpectNoticeAtTheNextAutosave(m_Source, {{"Dune", Editor::SculptBackupGap::FileOfSubscene}}));
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Source).StagedPayloads.empty());

    const std::string notSaved =
        "'" + PathToUtf8(m_Source) + "' was saved, but the strokes on \"Dune\" were not saved: it came with a subscene";
    EXPECT_FALSE(editor.Controller.GetDocument()->Save()) << "a quit goes on and loses the strokes";
    const std::string failure = editor.Controller.GetDocument()->GetLastSaveFailure().value_or("");
    EXPECT_EQ(failure.find(notSaved), 0u) << failure;
    std::string answer;
    EXPECT_FALSE(editor.Controller.SaveActiveScene(&answer));
    EXPECT_EQ(answer, failure) << "a tool that saves the scene does not get the reason";
    const std::string text = editor.Controller.SaveAllWithoutAScreen({});
    EXPECT_EQ(text.find(notSaved), 0u) << text;
    EXPECT_NE(text.find("The editor still has unsaved work."), std::string::npos) << text;
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneZonesFolderFor(m_Source))) << "no scene names a file from there";
    EXPECT_TRUE(TerrainService::Get().AnyZonePayloadNeedsSave()) << "the strokes are in no file";
}

// Another program changed the sculpt file of a subscene. When nobody can answer a question, the save writes the scene,
// leaves that file and says that the strokes for it are not saved.
TEST_F(SceneSaveAsPayloadTests, WithoutAScreenAChangedSculptFileOfASubsceneStays)
{
    AutosavedEditor editor;
    const ECS::EntityHandle planet =
        OpenWithSubscenes(editor.Scene, *editor.Controller.GetDocument(), {SaveSceneWithPlanet("Yard")}).front();
    editor.Name(editor.Scene.CreateEntity(), "Lamp");
    editor.Controller.MarkSceneDirty();
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::filesystem::path file = FileOf(LayerGuid(editor.Scene, planet));
    std::ofstream(file, std::ios::binary | std::ios::app) << "of another program";
    std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + std::chrono::seconds(2));
    const std::vector<char> changed = ReadAllBytes(file);

    const std::string text = editor.Controller.SaveAllWithoutAScreen({});
    EXPECT_NE(text.find("the strokes on \"Home\" were not saved: another program changed"), std::string::npos) << text;
    EXPECT_TRUE(ReadAllBytes(file) == changed) << "the save replaced the change of the other program";
    const std::vector<char> scene = ReadAllBytes(m_Source);
    EXPECT_NE(std::string(scene.begin(), scene.end()).find("Lamp"), std::string::npos) << "the scene is not saved";
    EXPECT_TRUE(editor.Controller.IsSceneDirty()) << "the strokes are in no file";
}

// A Save As moves the one file of a planet and its copy to two files. An undo that brings back both references from
// before the save gives each planet its own new file, and the next save writes only those.
TEST_F(SceneSaveAsPayloadTests, AnUndoAfterASaveAsGivesAPlanetAndItsCopyTheirOwnFilesOfTheNewScene)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const ECS::EntityHandle deleted = world.CreateEntity();
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const ECS::EntityHandle copy = CopyPlanet(world, planet, 2100.0f);
    const Components::Terrain planetBefore = *world.GetComponent<Components::Terrain>(planet);
    const Components::Terrain copyBefore = *world.GetComponent<Components::Terrain>(copy);
    history.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete", &world, nullptr,
                                                                    std::vector<ECS::EntityHandle>{deleted}));
    ASSERT_TRUE(doc.SaveAs(m_Copy));
    const FileBytes sourceFiles = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
    const GUID planetLayer = LayerGuid(world, planet);
    const GUID copyLayer = LayerGuid(world, copy);
    ASSERT_NE(planetLayer, copyLayer);

    world.AddComponentImmediate(planet, planetBefore);
    world.AddComponentImmediate(copy, copyBefore);
    history.Undo();
    EXPECT_EQ(LayerGuid(world, planet), planetLayer);
    EXPECT_EQ(LayerGuid(world, copy), copyLayer);

    Dab(planet, {0.4f, 1.0f, -0.2f}, 1.0f);
    Dab(copy, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_TRUE(doc.Save());
    ExpectUnchanged(sourceFiles);
    EXPECT_EQ(LayerBytes(world, planet), SculptBytes(planet));
    EXPECT_EQ(LayerBytes(world, copy), SculptBytes(copy));
    EXPECT_EQ(LayerGuid(world, planet), planetLayer) << "a planet that alone names its file keeps it";
}

// A planet is deleted and its copy, sculpted or emptied, is saved. An undo brings the planet back with its sculpt.
TEST_F(SceneSaveAsPayloadTests, ACopyDoesNotWriteOverOrDeleteTheSculptOfADeletedPlanet)
{
    for (const bool emptied : {false, true})
    {
        SCOPED_TRACE(emptied ? "emptied copy" : "sculpted copy");
        Editor::UndoRedoService history;
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        doc.SetUndoRedoService(&history);
        const ECS::EntityHandle planet = MakeSculptedPlanet(world);
        ASSERT_TRUE(doc.SaveAs(emptied ? m_Copy : m_Source));
        const std::vector<char> savedSculpt = SculptBytes(planet);
        const ECS::EntityHandle copy = CopyPlanet(world, planet, 2100.0f);
        Dab(copy, {-0.3f, 1.0f, 0.4f}, 1.5f);
        if (emptied)
            TerrainService::Get().ClearPlanetPageLayer(copy);

        history.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete planet", &world, nullptr,
                                                                        std::vector<ECS::EntityHandle>{planet}));
        ASSERT_TRUE(doc.Save());
        history.Undo();

        ASSERT_TRUE(world.IsValid(planet));
        EXPECT_EQ(LayerBytes(world, planet), savedSculpt);
    }
}

// The layer file of the second planet does not write, so the save stops. The file of the first planet, whose sculpt is
// emptied, stays until a save has written the scene.
TEST_F(SceneSaveAsPayloadTests, ASaveThatStopsAtALayerFileKeepsTheFileOfAnEmptiedPlanet)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle emptied = MakeSculptedPlanet(world);
    const ECS::EntityHandle sculpted = MakeSculptedPlanet(world);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const GUID emptiedLayer = LayerGuid(world, emptied);
    const std::filesystem::path emptiedFile = FileOf(emptiedLayer);
    const std::vector<char> savedSculpt = ReadAllBytes(emptiedFile);
    Dab(sculpted, {-0.3f, 1.0f, 0.4f}, 1.5f);
    TerrainService::Get().ClearPlanetPageLayer(emptied);
    const std::filesystem::path blocked = FileOf(LayerGuid(world, sculpted));
    ASSERT_TRUE(std::filesystem::remove(blocked));
    ASSERT_TRUE(std::filesystem::create_directories(blocked / "a folder where the layer file goes"));

    EXPECT_FALSE(doc.Save());
    EXPECT_EQ(ReadAllBytes(emptiedFile), savedSculpt) << "the scene on disk names this file";
    EXPECT_EQ(LayerGuid(world, emptied), emptiedLayer);
    EXPECT_TRUE(NeedsSave(world, emptied));
    EXPECT_TRUE(NeedsSave(world, sculpted));

    std::filesystem::remove_all(blocked);
    ASSERT_TRUE(doc.Save());
    EXPECT_FALSE(std::filesystem::exists(emptiedFile));
    EXPECT_EQ(LayerBytes(world, sculpted), SculptBytes(sculpted));
}

// The scene file does not write. Each sculpt and each zone stroke is on the disk or still asks for a save, and no
// planet wrote over the file that two planets name.
TEST_F(SceneSaveAsPayloadTests, ASaveWhoseSceneIsNotWrittenKeepsEverySculptAndItsUnsavedMark)
{
    const TerrainService& service = TerrainService::Get();
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    const ECS::EntityHandle single = CopyPlanet(world, planet, 2200.0f);
    Dab(single, {0.1f, 1.0f, 0.1f}, 2.0f);
    const ECS::EntityHandle zone = MakeDirtyZone(world, 1.0f);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const std::vector<char> savedSculpt = LayerBytes(world, planet);
    const ECS::EntityHandle copy = CopyPlanet(world, planet, 2100.0f);
    Dab(planet, {0.4f, 1.0f, -0.2f}, 1.0f);
    Dab(copy, {-0.3f, 1.0f, 0.4f}, 1.5f);
    Dab(single, {0.4f, 1.0f, -0.2f}, 1.0f);
    Stroke(ZoneGuid(world, zone), 2.0f);
    using std::filesystem::perms;
    std::filesystem::permissions(m_Source, perms::owner_write | perms::group_write | perms::others_write,
                                 std::filesystem::perm_options::remove);

    EXPECT_FALSE(doc.Save());
    std::filesystem::permissions(m_Source, perms::owner_write, std::filesystem::perm_options::add);
    EXPECT_EQ(LayerBytes(world, planet), savedSculpt) << "the scene on disk names this file for the planet";
    EXPECT_EQ(LayerGuid(world, copy), LayerGuid(world, planet));
    for (const ECS::EntityHandle unsaved : {planet, copy, single})
        EXPECT_TRUE(NeedsSave(world, unsaved))
            << world.GetComponent<Components::Terrain>(unsaved)->PlanetRadius;
    EXPECT_TRUE(service.AnyZonePayloadNeedsSave());

    ASSERT_TRUE(doc.Save());
    std::map<float32, std::vector<char>> expected;
    for (const ECS::EntityHandle saved : {planet, copy, single})
        expected[world.GetComponent<Components::Terrain>(saved)->PlanetRadius] = SculptBytes(saved);
    EXPECT_EQ(ReopenedSculpts(m_Source), expected);
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Source, zoneFile), std::optional<float32>(2.0f));
}

// Autosave kept a sculpt for the file of a planet, and the save moved that planet to a new file or deleted it. A
// restore after a crash does not write the autosave over the file, which the copy of the planet names now.
TEST_F(SceneSaveAsPayloadTests, ARestoreAfterASaveKeepsTheSculptOfACopy)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle moved = MakeSculptedPlanet(world);
    const ECS::EntityHandle deleted = MakeSculptedPlanet(world);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const std::vector<char> savedSculpt = SculptBytes(moved);
    Dab(moved, {-0.3f, 1.0f, 0.4f}, 1.5f);
    Dab(deleted, {-0.3f, 1.0f, 0.4f}, 1.5f);
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_EQ(Editor::ScanForSceneRecovery(m_Source).StagedPayloads.size(), 2u);
    const ECS::EntityHandle copyOfMoved = CopyPlanet(world, moved, 2100.0f);
    const ECS::EntityHandle copyOfDeleted = CopyPlanet(world, deleted, 2200.0f);
    history.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete planet", &world, nullptr,
                                                                    std::vector<ECS::EntityHandle>{deleted}));
    ASSERT_TRUE(doc.Save());

    const Editor::SceneRecoveryScan saved = Editor::ScanForSceneRecovery(m_Source);
    EXPECT_FALSE(saved.RecoveryPending()) << "the save holds everything that the autosave kept";
    (void)Editor::ResolveRecoveryDecision(saved, Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(LayerBytes(world, copyOfMoved), savedSculpt);
    EXPECT_EQ(LayerBytes(world, copyOfDeleted), savedSculpt);

    // The next strokes are in the autosave only when the editor ends. The restore brings them back.
    Dab(moved, {0.4f, 1.0f, -0.2f}, 1.0f);
    const std::vector<char> lastSculpt = SculptBytes(moved);
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
        Editor::ScanForSceneRecovery(m_Source), Editor::SceneBackupChoice::Restore);
    ASSERT_TRUE(restore.OpenedFromBackup);
    World recoveredWorld;
    Editor::SceneDocumentManager recovered;
    recovered.SetWorld(&recoveredWorld);
    ASSERT_TRUE(recovered.OpenSceneRecovered(restore.ContentPathToOpen, m_Source));
    ASSERT_TRUE(recovered.Save());
    const std::map<float32, std::vector<char>> expected = {
        {2000.0f, lastSculpt}, {2100.0f, savedSculpt}, {2200.0f, savedSculpt}};
    EXPECT_EQ(ReopenedSculpts(m_Source), expected);
}

// The save removes the autosave of a deleted planet. When an undo brings the planet back with its unsaved strokes, the
// next autosave has them again.
TEST_F(SceneSaveAsPayloadTests, AnAutosaveAfterAnUndoneDeleteHasTheStrokesOfThePlanet)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    history.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete planet", &world, nullptr,
                                                                    std::vector<ECS::EntityHandle>{planet}));
    ASSERT_TRUE(doc.Save());
    history.Undo();
    doc.MarkDirty();

    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    EXPECT_EQ(ReadAllBytes(scan.StagedPayloads.front()), SculptBytes(planet));
}

// Autosave runs while the original is deleted and its sculpted copy alone names the file. A restore does not write the
// sculpt of the copy over the saved sculpt of the original, which the scene on the disk names.
TEST_F(SceneSaveAsPayloadTests, ARestoreKeepsTheSavedSculptOfAPlanetThatWasDeletedAtTheAutosave)
{
    Editor::UndoRedoService history;
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&history);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const std::vector<char> savedSculpt = SculptBytes(planet);
    const ECS::EntityHandle copy = CopyPlanet(world, planet, 2100.0f);
    Dab(copy, {-0.3f, 1.0f, 0.4f}, 1.5f);
    history.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete planet", &world, nullptr,
                                                                    std::vector<ECS::EntityHandle>{planet}));
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    history.Undo();
    const std::map<float32, std::vector<char>> strokes = {{2100.0f, SculptBytes(copy)}};

    EditorRun afterTheCrash;
    ASSERT_NO_FATAL_FAILURE(Restore(afterTheCrash));
    EXPECT_EQ(LayerBytes(world, planet), savedSculpt);
    EXPECT_EQ(SculptFiles(afterTheCrash.Scene), strokes);
}

// A copy that is gone was never in the scene on the disk, so the autosave keeps the strokes of the original.
TEST_F(SceneSaveAsPayloadTests, AnAutosaveAfterAnUndoneCopyHasTheStrokesOfTheOriginal)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const ECS::EntityHandle copy = CopyPlanet(world, planet, 2100.0f);
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    world.DestroyEntityImmediatePreserveHandle(copy);
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    doc.MarkDirty();

    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    EXPECT_EQ(ReadAllBytes(scan.StagedPayloads.front()), SculptBytes(planet));
    doc.MarkBackupOlderAfterChanges();
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Source).OlderThanLastChanges) << "nothing changed after the backup";
}

// The backup has only the copy of a planet that the scene on the disk still has. A save after the Restore writes the
// layers and then fails at the scene, so the file that the scene on the disk names keeps its bytes.
TEST_F(SceneSaveAsPayloadTests, AFailedSaveAfterARestoreKeepsTheSavedSculptOfADeletedPlanet)
{
    EditorRun first;
    const std::filesystem::path layerFile = AutosaveTheCopyOfADeletedPlanet(first);
    const std::vector<char> savedSculpt = ReadAllBytes(layerFile);
    EditorRun second;
    Restore(second);
    Dab(PlanetOfRadius(second.Scene, 2100.0f), {-0.3f, 1.0f, 0.4f}, 1.5f);
    second.Document.MarkDirty();
    SetWritable(m_Source, false);

    EXPECT_FALSE(second.Document.Save());
    SetWritable(m_Source, true);
    EXPECT_EQ(ReadAllBytes(layerFile), savedSculpt);
}

// Each run restores the backup of the run before it, and the scene on the disk names the same file in all of them.
TEST_F(SceneSaveAsPayloadTests, EachRestoreKeepsTheSavedSculptOfADeletedPlanet)
{
    EditorRun first;
    const std::filesystem::path layerFile = AutosaveTheCopyOfADeletedPlanet(first);
    const std::vector<char> savedSculpt = ReadAllBytes(layerFile);
    std::vector<char> lastSculpt = savedSculpt;
    for (int run = 2; run <= 4; ++run)
    {
        SCOPED_TRACE(run);
        EditorRun next;
        Restore(next);
        EXPECT_EQ(ReadAllBytes(layerFile), savedSculpt);
        const ECS::EntityHandle copy = PlanetOfRadius(next.Scene, 2100.0f);
        EXPECT_TRUE(SculptBytes(copy) == lastSculpt) << "the restore lost the strokes of the run before it";
        Dab(copy, {-0.3f, 1.0f, 0.4f}, 1.5f);
        lastSculpt = SculptBytes(copy);
        ASSERT_EQ(next.Autosave(), Editor::SceneBackupWrite::Written);
        EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Source).OlderThanLastChanges);
    }
}

// The editor ends after a Restore and before the next autosave. The backup still says which files the scene on the disk
// names, so the next run protects the file of the deleted planet and backs up both other planets.
TEST_F(SceneSaveAsPayloadTests, ARestoreWithNoAutosaveAfterItKeepsTheListOfSavedSculpts)
{
    EditorRun first;
    const ECS::EntityHandle single = MakeSculptedPlanet(first.Scene);
    first.Scene.GetComponentForWrite<Components::Terrain>(single)->PlanetRadius = 2200.0f;
    const std::filesystem::path layerFile = AutosaveTheCopyOfADeletedPlanet(first);
    const std::vector<char> savedSculpt = ReadAllBytes(layerFile);
    EditorRun second;
    Restore(second);
    EditorRun third;
    Restore(third);
    const ECS::EntityHandle restored = PlanetOfRadius(third.Scene, 2200.0f);
    const ECS::EntityHandle copy = PlanetOfRadius(third.Scene, 2100.0f);
    Dab(restored, {-0.3f, 1.0f, 0.4f}, 1.5f);
    Dab(copy, {0.4f, 1.0f, -0.2f}, 1.0f);
    const std::map<float32, std::vector<char>> strokes = {{2200.0f, SculptBytes(restored)},
                                                          {2100.0f, SculptBytes(copy)}};
    ASSERT_EQ(third.Autosave(), Editor::SceneBackupWrite::Written);
    EditorRun last;
    ASSERT_NO_FATAL_FAILURE(Restore(last));
    EXPECT_EQ(SculptFiles(last.Scene), strokes);
    EXPECT_EQ(ReadAllBytes(layerFile), savedSculpt);
}

// The scene gets another name after its autosave, and the editor starts again. The list of saved sculpts is still the list
// of that scene.
TEST_F(SceneSaveAsPayloadTests, ARestoreOfARenamedSceneKeepsTheListOfSavedSculpts)
{
    const std::filesystem::path project = m_Dir / "Project";
    const std::filesystem::path otherProject = m_Dir / "Other";
    std::filesystem::create_directories(project / "Assets");
    std::filesystem::create_directories(otherProject / "Assets");
    const EditorTesting::ScopedProjectSource source;
    ASSERT_NO_FATAL_FAILURE(source.Open(project));
    m_Source = project / "Assets" / "House.scene";
    EditorRun first;
    const ECS::EntityHandle single = MakeSculptedPlanet(first.Scene);
    first.Scene.GetComponentForWrite<Components::Terrain>(single)->PlanetRadius = 2200.0f;
    const std::filesystem::path layerFile = AutosaveTheCopyOfADeletedPlanet(first);
    const std::vector<char> savedSculpt = ReadAllBytes(layerFile);

    const std::filesystem::path renamed = project / "Assets" / "Barn.scene";
    std::filesystem::rename(m_Source, renamed);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.RenameAssetPath(m_Source, renamed));
    ASSERT_TRUE(assets.GetRegistry().SaveToFile({}));
    ASSERT_NO_FATAL_FAILURE(source.Open(otherProject));
    ASSERT_NO_FATAL_FAILURE(source.Open(project));
    m_Source = renamed;

    EditorRun second;
    Restore(second);
    const ECS::EntityHandle restored = PlanetOfRadius(second.Scene, 2200.0f);
    const ECS::EntityHandle copy = PlanetOfRadius(second.Scene, 2100.0f);
    Dab(restored, {-0.3f, 1.0f, 0.4f}, 1.5f);
    Dab(copy, {0.4f, 1.0f, -0.2f}, 1.0f);
    const std::map<float32, std::vector<char>> strokes = {{2200.0f, SculptBytes(restored)},
                                                          {2100.0f, SculptBytes(copy)}};
    ASSERT_EQ(second.Autosave(), Editor::SceneBackupWrite::Written);
    EditorRun last;
    ASSERT_NO_FATAL_FAILURE(Restore(last));
    EXPECT_EQ(SculptFiles(last.Scene), strokes);
    EXPECT_EQ(ReadAllBytes(layerFile), savedSculpt);
}

// The backup has every planet of the scene on the disk, so the autosave after its Restore has the next strokes.
TEST_F(SceneSaveAsPayloadTests, AnAutosaveAfterARestoreHasTheStrokesOfThePlanet)
{
    EditorRun first;
    Dab(MakeSculptedPlanet(first.Scene), {0.4f, 1.0f, -0.2f}, 1.0f);
    ASSERT_TRUE(first.Document.SaveAs(m_Source));
    ASSERT_EQ(first.Autosave(), Editor::SceneBackupWrite::Written);
    EditorRun second;
    Restore(second);
    const ECS::EntityHandle planet = PlanetOfRadius(second.Scene, 2000.0f);
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);

    ASSERT_EQ(second.Autosave(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    EXPECT_EQ(ReadAllBytes(scan.StagedPayloads.front()), SculptBytes(planet));
    EXPECT_FALSE(scan.OlderThanLastChanges);
}

// The backup has a planet and its copy. The planet is deleted after the Restore, and the scene on the disk still has it.
TEST_F(SceneSaveAsPayloadTests, ARestoreKeepsTheSavedSculptOfAPlanetThatIsDeletedAfterARestore)
{
    EditorRun first;
    const ECS::EntityHandle planet = MakeSculptedPlanet(first.Scene);
    ASSERT_TRUE(first.Document.SaveAs(m_Source));
    const std::filesystem::path layerFile = FileOf(LayerGuid(first.Scene, planet));
    const std::vector<char> savedSculpt = ReadAllBytes(layerFile);
    CopyPlanet(first.Scene, planet, 2100.0f);
    ASSERT_EQ(first.Autosave(), Editor::SceneBackupWrite::Written);
    EditorRun second;
    Restore(second);
    second.Delete(PlanetOfRadius(second.Scene, 2000.0f));
    Dab(PlanetOfRadius(second.Scene, 2100.0f), {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_EQ(second.Autosave(), Editor::SceneBackupWrite::Written);

    EditorRun third;
    Restore(third);
    EXPECT_EQ(ReadAllBytes(layerFile), savedSculpt);
}

// No save wrote the terrain file, and no manifest lists it. The backup scene names it, so the restored scene has the
// stroke in a terrain file of its own.
TEST_F(SceneSaveAsPayloadTests, ARestoreWithoutAManifestBringsAStrokeThatOnlyTheBackupSceneNames)
{
    for (const bool isDamaged : {false, true})
    {
        for (const bool isGone : {false, true})
        {
            SCOPED_TRACE(isDamaged ? "the manifest is damaged" : "no manifest");
            SCOPED_TRACE(isGone ? "the scene file is gone" : "the scene file is there");
            const std::filesystem::path scene =
                m_Dir / (std::string(isDamaged ? "Damaged" : "Missing") + (isGone ? "Gone" : "There") + ".scene");
            EditorRun run;
            ASSERT_TRUE(run.Document.SaveAs(scene));
            (void)MakeDirtyZone(run.Scene, 2.0f);
            ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
            const std::filesystem::path manifest = Editor::SceneBackupFolderFor(scene) / "Manifest.json";
            ASSERT_TRUE(std::filesystem::remove(manifest));
            if (isDamaged)
                std::ofstream(manifest, std::ios::binary) << "{";

            std::filesystem::path restored;
            if (isGone)
            {
                ASSERT_TRUE(std::filesystem::remove(scene));
                const Editor::OrphanSceneBackupRestore restore =
                    Editor::ResolveOrphanSceneBackup(OrphanOfTheGoneSource(), Editor::SceneBackupChoice::Restore);
                EXPECT_TRUE(restore.NotRestored.empty());
                restored = restore.ScenePath;
            }
            else
            {
                const Editor::SceneRecoveryScan question = Editor::ScanForSceneRecovery(scene);
                const std::string text = Editor::SceneRecoveryPromptText(question, {});
                EXPECT_NE(text.find("The project has no file for some of the changed terrain. Restore writes the "
                                    "autosaved changes as a new scene"),
                          std::string::npos)
                    << text;
                restored = Editor::ResolveRecoveryDecision(question, Editor::SceneBackupChoice::Restore).DocumentPath;
            }
            std::filesystem::path zoneFile;
            EXPECT_EQ(ReopenedZoneOffset(restored, zoneFile), std::optional<float32>(2.0f));
            EXPECT_TRUE(IsInFolder(zoneFile, Editor::SceneZonesFolderFor(restored)))
                << "the restored scene names a terrain file that is not there";
        }
    }
}

// The manifest does not give the files of the scene on the disk: an entry is not a GUID, or an editor that does not know
// the list wrote the backup scene after it. No layer file is written in place until a save wrote the scene, and the
// save after that writes in place again.
TEST_F(SceneSaveAsPayloadTests, ARestoreWithoutTheListOfSavedSculptsWritesNoLayerFileInPlace)
{
    for (const bool byAnotherEditor : {false, true})
    {
        SCOPED_TRACE(byAnotherEditor);
        EditorRun first;
        const std::filesystem::path layerFile = AutosaveTheCopyOfADeletedPlanet(first);
        const std::vector<char> savedSculpt = ReadAllBytes(layerFile);
        const std::filesystem::path manifestFile = Editor::SceneBackupFolderFor(m_Source) / "Manifest.json";
        const std::vector<char> manifestBytes = ReadAllBytes(manifestFile);
        nlohmann::json manifest = nlohmann::json::parse(manifestBytes.begin(), manifestBytes.end());
        ASSERT_TRUE(manifest.contains("savedLayersNotInBackup"));
        if (byAnotherEditor)
        {
            // The list of the backup scene before this one, which had every planet.
            manifest["document"] = GUID::Generate().ToString();
            manifest["savedLayersNotInBackup"]["layers"] = nlohmann::json::array();
        }
        else
            manifest["savedLayersNotInBackup"]["layers"] = {"not a GUID"};
        std::ofstream(manifestFile, std::ios::binary) << manifest.dump();
        EditorRun second;
        std::vector<std::string> warnings;
        {
            TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
            Restore(second);
        }
        EXPECT_EQ(TestLog::CountLinesContaining(warnings, "autosave does not back up a changed sculpt of a planet that "
                                                          "came with a subscene, and that save writes the changed "
                                                          "sculpt of each other planet to a new file."),
                  1u);
        const ECS::EntityHandle stroked = PlanetOfRadius(second.Scene, 2100.0f);
        Dab(stroked, {-0.3f, 1.0f, 0.4f}, 1.5f);
        const std::vector<char> strokes = SculptBytes(stroked);
        ASSERT_EQ(second.Autosave(), Editor::SceneBackupWrite::Written);

        EditorRun third;
        Restore(third);
        const ECS::EntityHandle copy = PlanetOfRadius(third.Scene, 2100.0f);
        EXPECT_TRUE(SculptBytes(copy) == strokes);
        Dab(copy, {-0.3f, 1.0f, 0.4f}, 1.5f);
        ASSERT_TRUE(third.Document.Save());
        EXPECT_EQ(ReadAllBytes(layerFile), savedSculpt);
        const GUID savedLayer = LayerGuid(third.Scene, copy);
        EXPECT_NE(FileOf(savedLayer), layerFile);
        Dab(copy, {0.4f, 1.0f, -0.2f}, 1.0f);
        third.Document.MarkDirty();
        ASSERT_TRUE(third.Document.Save());
        EXPECT_EQ(LayerGuid(third.Scene, copy), savedLayer);
    }
}

// The planet of a subscene shares its file with a copy in the open scene, so autosave leaves out its strokes. The user
// sees one notice for each planet until the next save, and a notice waits for the end of a brush stroke.
TEST_F(SceneSaveAsPayloadTests, AutosaveNamesEachPlanetThatItLeavesOutOnceUntilTheNextSave)
{
    using enum Editor::SculptBackupGap;
    AutosavedEditor editor;
    Editor::SceneDocumentManager* doc = editor.Controller.GetDocument();
    OpenWithSubscenes(editor.Scene, *doc, {SaveSceneWithPlanet("Yard"), SaveSceneWithPlanet("Barn", 3000.0f)});
    const ECS::EntityHandle home = PlanetOfRadius(editor.Scene, 2000.0f);
    const ECS::EntityHandle barn = PlanetOfRadius(editor.Scene, 3000.0f);
    editor.Name(barn, "Barn");
    const auto expectNoticeAfterAStroke =
        [&](ECS::EntityHandle sculpted, const std::vector<Editor::NamedSculptBackupGap>& planets)
    {
        Dab(sculpted, {-0.3f, 1.0f, 0.4f}, 1.5f);
        editor.ExpectNoticeAtTheNextAutosave(m_Source, planets);
    };

    CopyPlanet(editor.Scene, home, 2100.0f);
    {
        const Editor::HeldGesture heldBrush = editor.History.OpenHeldGesture([] {});
        ASSERT_NO_FATAL_FAILURE(expectNoticeAfterAStroke(home, {}));
    }
    {
        // A tool that only stays open for a long time does not hold the notice back.
        const Editor::HeldGesture openTool = editor.History.OpenHeldGesture([] {}, Editor::GestureHold::OpenTool);
        ASSERT_NO_FATAL_FAILURE(expectNoticeAfterAStroke(home, {{"Home", FileOfAnotherPlanet}}));
    }
    ASSERT_NO_FATAL_FAILURE(expectNoticeAfterAStroke(home, {}));
    CopyPlanet(editor.Scene, barn, 3100.0f);
    ASSERT_NO_FATAL_FAILURE(expectNoticeAfterAStroke(barn, {{"Barn", FileOfAnotherPlanet}}));
    ASSERT_TRUE(doc->Save()) << doc->GetLastSaveFailure().value_or("");
    ASSERT_NO_FATAL_FAILURE(expectNoticeAfterAStroke(home, {})) << "the save gave the copy a file of its own";
    CopyPlanet(editor.Scene, home, 2200.0f);
    ASSERT_NO_FATAL_FAILURE(expectNoticeAfterAStroke(home, {{"Home", FileOfAnotherPlanet}}));
}

// A new planet has no sculpt file, and the planet that an undo brings back after a Save As names the file of the first
// scene. Autosave has the strokes on both, with no notice, and leaves the file of the first scene as it is.
TEST_F(SceneSaveAsPayloadTests, AutosaveHasTheStrokesOfAPlanetWithNoSculptFileInTheScene)
{
    AutosavedEditor editor;
    Editor::SceneDocumentManager* doc = editor.Controller.GetDocument();
    const ECS::EntityHandle planet = MakeSculptedPlanet(editor.Scene);
    ASSERT_TRUE(doc->SaveAs(m_Copy));
    editor.History.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete planet", &editor.Scene, nullptr,
                                                                           std::vector<ECS::EntityHandle>{planet}));
    ASSERT_TRUE(doc->SaveAs(m_Source));
    editor.History.Undo();
    const ECS::EntityHandle fresh = MakeSculptedPlanet(editor.Scene, 2100.0f);
    TerrainService::Get().ClearPlanetPageLayer(fresh);
    doc->MarkDirty();
    ASSERT_NO_FATAL_FAILURE(editor.ExpectNoticeAtTheNextAutosave(m_Source, {})) << "there are no strokes to lose";
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Source).StagedPayloads.empty()) << "an empty sculpt has no strokes";
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    Dab(fresh, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const FileBytes filesOfTheFirstScene = FilesUnder(Editor::SceneZonesFolderFor(m_Copy));
    ASSERT_NO_FATAL_FAILURE(editor.ExpectNoticeAtTheNextAutosave(m_Source, {}));
    const std::map<float32, std::vector<char>> strokes = {{2000.0f, SculptBytes(planet)},
                                                          {2100.0f, SculptBytes(fresh)}};

    EditorRun afterTheCrash;
    ASSERT_NO_FATAL_FAILURE(Restore(afterTheCrash));
    EXPECT_EQ(SculptFiles(afterTheCrash.Scene), strokes);
    ExpectUnchanged(filesOfTheFirstScene);
}

// A stroke changes no component, and no backup holds one on a planet of a subscene that has no sculpt file. The tick
// after it stages nothing and writes the backup again, which marks it as older.
TEST_F(SceneSaveAsPayloadTests, AStrokeThatNothingReportsAndAutosaveLeavesOutMarksTheBackupOlder)
{
    const std::filesystem::path bare = SaveSceneWithPlanet("Bare", 2000.0f, true);
    EditorRun run;
    const ECS::EntityHandle planet = OpenWithSubscenes(run.Scene, run.Document, {bare}).at(0);
    run.Document.MarkDirty();
    const auto tick = [&run] { return run.Document.SaveBackupCopy(Editor::SceneBackupRequest::WriteIfChanged); };
    ASSERT_EQ(tick(), Editor::SceneBackupWrite::Written);
    ASSERT_EQ(tick(), Editor::SceneBackupWrite::UpToDate);

    Dab(planet, {0.4f, 1.0f, -0.2f}, 1.0f);
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::MissesSculpt);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Source).OlderThanLastChanges);
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::UpToDate) << "the backup misses the same planet";
}

// Autosave leaves out a planet, and nothing else changes. The scene is written at the first tick and then once for each
// ten minutes, not at each tick.
TEST_F(SceneSaveAsPayloadTests, APlanetThatAutosaveLeavesOutDoesNotWriteTheSceneAtEachTick)
{
    constexpr float32 kTickSeconds = 120.0f;
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    AutosavedEditor editor;
    editor.Controller.SetAutoSaveIntervalSeconds(kTickSeconds);
    Editor::SceneDocumentManager& doc = *editor.Controller.GetDocument();
    for (const ECS::EntityHandle planet : OpenWithSubscenes(editor.Scene, doc, {yard, yard}))
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    doc.MarkDirty();
    int writeCount = 0;
    doc.SetHierarchyUiCaptureForSave(
        [&writeCount]
        {
            ++writeCount;
            return Scene::SceneHierarchyUi{};
        });
    for (int tick = 1; tick <= 7; ++tick)
    {
        editor.Controller.TickAutoSave(kTickSeconds, /*inhibitWhileNotEditing*/ false);
        EXPECT_EQ(writeCount, 1 + (tick - 1) / 5) << "tick " << tick;
    }
}

// The notice about a planet waits while another dialog is open. It comes at the next tick, also when that tick has
// nothing to write.
TEST_F(SceneSaveAsPayloadTests, ANoticeAboutAPlanetThatWaitedForADialogComesWhenNothingElseChanged)
{
    constexpr float32 kTickSeconds = 120.0f;
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    AutosavedEditor editor;
    Editor::SceneEditorController& controller = editor.Controller;
    controller.SetAutoSaveIntervalSeconds(kTickSeconds);
    for (const ECS::EntityHandle planet : OpenWithSubscenes(editor.Scene, *controller.GetDocument(), {yard, yard}))
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    controller.GetDocument()->MarkDirty();
    controller.RequestOpenScene(m_Source, /*additive*/ false);
    controller.Update(nullptr);
    ASSERT_EQ(controller.GetActiveModalKind(), "saveChanges");
    controller.TickAutoSave(kTickSeconds, false);
    ASSERT_EQ(controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(controller.RespondToActiveModal("cancel", nullptr));

    controller.TickAutoSave(kTickSeconds, false);
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* message = dynamic_cast<const Label*>(editor.Root.FindById("confirm-action-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_NE(message->GetText().find("\"Home\""), std::string::npos) << message->GetText();
    ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
    controller.TickAutoSave(kTickSeconds, false);
    EXPECT_EQ(controller.GetActiveModalKind(), "") << "the planet has its notice";
}

// An autosave stops before it writes the backup scene, so the old one stays. It does not have the planet that the undo
// brought back, and its manifest still says so.
TEST_F(SceneSaveAsPayloadTests, AnAutosaveThatStopsKeepsTheListOfTheBackupSceneThatStays)
{
    EditorRun first;
    const std::filesystem::path layerFile = AutosaveTheCopyOfADeletedPlanet(first);
    const std::vector<char> savedSculpt = ReadAllBytes(layerFile);
    first.History.Undo();
    const std::filesystem::path backupScene = Editor::SceneBackupPathFor(m_Source);
    SetWritable(backupScene, false);
    ASSERT_EQ(first.Autosave(), Editor::SceneBackupWrite::Failed);
    SetWritable(backupScene, true);
    EditorRun second;
    Restore(second);
    ASSERT_EQ(PlanetOfRadius(second.Scene, 2000.0f), ECS::EntityHandle{});
    Dab(PlanetOfRadius(second.Scene, 2100.0f), {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_EQ(second.Autosave(), Editor::SceneBackupWrite::Written);

    EditorRun third;
    Restore(third);
    EXPECT_EQ(ReadAllBytes(layerFile), savedSculpt);
}

// An undo brings back the planet that the last backup did not have, and the manifest does not take its new list. The
// next tick writes the backup and its list again, also when nothing changed.
TEST_F(SceneSaveAsPayloadTests, AListOfSavedSculptsThatWasNotWrittenIsWrittenAtTheNextAutosave)
{
    EditorRun run;
    const std::filesystem::path layerFile = AutosaveTheCopyOfADeletedPlanet(run);
    run.History.Undo();
    const std::filesystem::path manifest = Editor::SceneBackupFolderFor(m_Source) / "Manifest.json";
    // The capture runs after the first write of the manifest in a tick and before the last one.
    run.Document.SetHierarchyUiCaptureForSave(
        [&manifest]
        {
            SetWritable(manifest, false);
            return Scene::SceneHierarchyUi{};
        });
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    SetWritable(manifest, true);
    run.Document.SetHierarchyUiCaptureForSave(nullptr);
    const std::optional<std::vector<GUID>> listBefore = SavedLayersInBackup();
    ASSERT_TRUE(listBefore && listBefore->size() == 1u) << "this case tests nothing";
    ASSERT_EQ(FileOf(listBefore->front()), layerFile);

    const auto tick = [&run] { return run.Document.SaveBackupCopy(Editor::SceneBackupRequest::WriteIfChanged); };
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::Written);
    const std::optional<std::vector<GUID>> list = SavedLayersInBackup();
    EXPECT_TRUE(list && list->empty()) << "the backup has every planet of the scene on the disk";
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::UpToDate);
}

// A write through a pointer that was taken before the backup stamps no component. When it takes the saved sculpt from a
// planet, the next tick writes the backup, and its list names that sculpt.
TEST_F(SceneSaveAsPayloadTests, AChangeOfTheListOfSavedSculptsThatNothingReportsIsWrittenAtTheNextAutosave)
{
    EditorRun run;
    const ECS::EntityHandle planet = MakeSculptedPlanet(run.Scene);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const GUID savedLayer = LayerGuid(run.Scene, planet);
    auto* kept = run.Scene.GetComponentForWrite<Components::Terrain>(planet);
    run.Document.MarkDirty();
    const auto tick = [&run] { return run.Document.SaveBackupCopy(Editor::SceneBackupRequest::WriteIfChanged); };
    ASSERT_EQ(tick(), Editor::SceneBackupWrite::Written);
    ASSERT_EQ(tick(), Editor::SceneBackupWrite::UpToDate);

    kept->HeightLayerGuid.Clear();
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::Written);
    const std::optional<std::vector<GUID>> list = SavedLayersInBackup();
    EXPECT_TRUE(list && *list == std::vector{savedLayer});
    EXPECT_EQ(tick(), Editor::SceneBackupWrite::UpToDate);
}

// A start kept the backup, and the next save gave the file of its planet to the copy of that planet. The saved scene is
// newer than the backup, so a Restore leaves its files alone.
TEST_F(SceneSaveAsPayloadTests, ARestoreOfAKeptBackupThatIsOlderThanASaveChangesNoFileOfThatSave)
{
    EditorRun first;
    const ECS::EntityHandle planet = MakeSculptedPlanet(first.Scene);
    ASSERT_TRUE(first.Document.SaveAs(m_Source));
    const std::vector<char> savedSculpt = LayerBytes(first.Scene, planet);
    ASSERT_EQ(first.Autosave(), Editor::SceneBackupWrite::Written);
    ASSERT_TRUE(Editor::KeepSceneBackup(Editor::ScanForSceneRecovery(m_Source)));
    EditorRun second;
    ASSERT_TRUE(second.Document.OpenSceneReplace(m_Source));
    const ECS::EntityHandle opened = PlanetOfRadius(second.Scene, 2000.0f);
    CopyPlanet(second.Scene, opened, 2100.0f);
    second.Delete(opened);
    ASSERT_TRUE(second.Document.Save());
    const FileBytes savedFiles = FilesUnder(m_Dir);
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Source);
    ASSERT_EQ(kept.size(), 1u);
    ASSERT_TRUE(Editor::ReturnKeptSceneBackup(kept.front()));

    EditorRun third;
    const std::filesystem::path recovered = RestoreBeside(third);
    EXPECT_EQ(SculptFiles(third.Scene), (std::map<float32, std::vector<char>>{{2000.0f, savedSculpt}}));
    const ECS::EntityHandle restored = PlanetOfRadius(third.Scene, 2000.0f);
    Dab(restored, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::map<float32, std::vector<char>> strokes = {{2000.0f, SculptBytes(restored)}};
    third.Document.MarkDirty();
    ASSERT_TRUE(third.Document.Save());
    ExpectUnchanged(savedFiles);
    EXPECT_EQ(ReopenedSculpts(recovered), strokes);
}

// After a crash another program writes a newer scene file. The new scene has all terrain of the backup in files of its
// own, also the terrain without new strokes, so no save of it changes a file of the other scene.
TEST_F(SceneSaveAsPayloadTests, ARestoreBesideANewerSceneFileChangesNoFileOfThatScene)
{
    EditorRun run;
    const ECS::EntityHandle planet = MakeSculptedPlanet(run.Scene);
    const ECS::EntityHandle zone = MakeDirtyZone(run.Scene, 1.0f);
    (void)MakeDirtyZone(run.Scene, 2.0f); // gets no new stroke
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    Stroke(ZoneGuid(run.Scene, zone), 3.0f);
    (void)MakeDirtyZone(run.Scene, 4.0f); // has no file
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    PullAnotherScene();
    const std::map<float32, std::vector<char>> strokes = {{2000.0f, SculptBytes(planet)}};
    const FileBytes pulledFiles = FilesUnder(m_Dir);

    EditorRun afterTheCrash;
    const std::filesystem::path recovered = RestoreBeside(afterTheCrash);
    ExpectUnchanged(pulledFiles);
    EXPECT_FALSE(afterTheCrash.Document.IsDirty());
    EXPECT_EQ(SculptFiles(afterTheCrash.Scene), strokes);
    EXPECT_EQ(ZoneOffsets(afterTheCrash.Scene), (std::vector{2.0f, 3.0f, 4.0f}));
    for (const ECS::EntityHandle restored : SculptZones(afterTheCrash.Scene))
    {
        const GUID payload = ZoneGuid(afterTheCrash.Scene, restored);
        EXPECT_TRUE(IsInFolder(FileOf(payload), Editor::SceneZonesFolderFor(recovered)));
        Stroke(payload, 7.0f);
    }
    Dab(PlanetOfRadius(afterTheCrash.Scene, 2000.0f), {0.4f, 1.0f, -0.2f}, 1.0f);
    afterTheCrash.Document.MarkDirty();
    ASSERT_TRUE(afterTheCrash.Document.Save());
    ExpectUnchanged(pulledFiles);

    EditorRun nextStart;
    ASSERT_TRUE(nextStart.Document.OpenSceneReplace(recovered));
    EXPECT_EQ(ZoneOffsets(nextStart.Scene), (std::vector{7.0f, 7.0f, 7.0f}));
}

// The new scene has a backup of its own. The first backup is gone, so an open of the first scene asks nothing.
TEST_F(SceneSaveAsPayloadTests, ACrashInTheRecoveredSceneOffersTheBackupOfThatScene)
{
    EditorRun run;
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    (void)MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    PullAnotherScene();
    EditorRun second;
    const std::filesystem::path recovered = RestoreBeside(second);
    Stroke(ZoneGuid(second.Scene, Only<Components::TerrainSculptZone>(second.Scene)), 2.0f);
    ASSERT_EQ(second.Autosave(), Editor::SceneBackupWrite::Written);

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(recovered);
    EXPECT_TRUE(scan.BackupSceneUsable);
    EXPECT_EQ(scan.StagedPayloads.size(), 1u);
    EXPECT_FALSE(Editor::RestoresAsNewScene(scan)) << "nothing changed the recovered scene since then";
    EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Source).RecoveryPending());
}

// Another program writes the scene file while the scene is open here with unsaved changes. The autosaves after that are
// newer than the file, but they do not have its changes.
TEST_F(SceneSaveAsPayloadTests, ASceneFileThatChangedBeforeTheLastAutosaveStaysInARestore)
{
    EditorRun run;
    const ECS::EntityHandle zone = MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    Stroke(ZoneGuid(run.Scene, zone), 2.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    PullAnotherScene();
    const FileBytes pulledFiles = FilesUnder(m_Dir);
    Stroke(ZoneGuid(run.Scene, zone), 3.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    std::filesystem::last_write_time(m_Source, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));

    EditorRun afterTheCrash;
    RestoreBeside(afterTheCrash);
    ExpectUnchanged(pulledFiles);
    EXPECT_EQ(ZoneOffsets(afterTheCrash.Scene), std::vector{3.0f});
}

// A branch switch there and back can write the scene file with other line ends.
TEST_F(SceneSaveAsPayloadTests, ASceneFileWithOtherLineEndsIsTheSceneThatTheBackupBeganFrom)
{
    EditorRun run;
    (void)MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    run.Document.MarkDirty();
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    const std::vector<char> saved = ReadAllBytes(m_Source);
    std::ofstream file(m_Source, std::ios::binary);
    for (const char character : saved)
        character == '\n' ? file << "\r\n" : file << character;
    file.close();
    ASSERT_GT(ReadAllBytes(m_Source).size(), saved.size());

    EXPECT_FALSE(Editor::RestoresAsNewScene(Editor::ScanForSceneRecovery(m_Source)));
    PullAnotherScene();
    EXPECT_TRUE(Editor::RestoresAsNewScene(Editor::ScanForSceneRecovery(m_Source)));
}

// The terrain file has no strokes in the backup, so the new scene gets a copy of the read-only file itself.
TEST_F(SceneSaveAsPayloadTests, ARestoreBesideANewerSceneFileMakesWritableCopiesOfReadOnlyTerrainFiles)
{
    EditorRun run;
    const ECS::EntityHandle zone = MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const std::filesystem::path file = FileOf(ZoneGuid(run.Scene, zone));
    run.Document.MarkDirty();
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    PullAnotherScene();
    SetWritable(file, false);

    EditorRun afterTheCrash;
    const std::filesystem::path newZones = Editor::SceneZonesFolderFor(RestoreBeside(afterTheCrash));
    SetWritable(file, true);
    size_t copies = 0;
    for (const std::filesystem::directory_entry& copy : std::filesystem::directory_iterator(newZones))
    {
        ++copies;
        EXPECT_NE(copy.status().permissions() & std::filesystem::perms::owner_write, std::filesystem::perms::none);
    }
    EXPECT_EQ(copies, 1u);
}

// Another program writes a terrain file of the scene, before or after the last autosave. The scene file is as it was,
// and still no Restore writes over the later ground. The question and the notice name the file.
TEST_F(SceneSaveAsPayloadTests, ATerrainFileThatWasSavedLaterStaysInARestore)
{
    for (const bool beforeTheLastAutosave : {true, false})
    {
        SCOPED_TRACE(beforeTheLastAutosave ? "before the last autosave" : "after it");
        ASSERT_NO_FATAL_FAILURE(TearDown());
        ASSERT_NO_FATAL_FAILURE(SetUp());
        EditorRun run;
        const ECS::EntityHandle zone = MakeDirtyZone(run.Scene, 1.0f);
        ASSERT_TRUE(run.Document.SaveAs(m_Source));
        const GUID payload = ZoneGuid(run.Scene, zone);
        const std::filesystem::path file = FileOf(payload);
        Stroke(payload, 2.0f);
        ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
        ASSERT_NO_FATAL_FAILURE(ReplaceZoneFile(payload, 5.0f));
        std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + std::chrono::seconds(2));
        const FileBytes laterFiles = FilesUnder(m_Dir);
        if (beforeTheLastAutosave)
        {
            Stroke(payload, 3.0f);
            ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
        }

        const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
        const std::string name = PathToUtf8(file.filename());
        const std::string question = Editor::SceneRecoveryPromptText(scan, {});
        EXPECT_NE(question.find("saved after the autosaved changes to them began"), std::string::npos) << question;
        EXPECT_NE(question.find(name), std::string::npos) << question;
        const Editor::SceneRecoveryResolution restore =
            Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
        EXPECT_NE(restore.DocumentPath, m_Source);
        EXPECT_NE(restore.Notice.find(name + "\", open \"Source.scene\"."), std::string::npos) << restore.Notice;
        ExpectUnchanged(laterFiles);
        EditorRun afterTheCrash;
        ASSERT_TRUE(afterTheCrash.Document.OpenSceneReplace(restore.DocumentPath));
        EXPECT_EQ(ZoneOffsets(afterTheCrash.Scene), std::vector{beforeTheLastAutosave ? 3.0f : 2.0f});
    }
}

// A terrain file of the new scene cannot be written: a file has the name of its folder. Then no scene is written, no
// new file stays, and the question says why it comes again.
TEST_F(SceneSaveAsPayloadTests, ARestoreThatCannotWriteTheNewSceneKeepsTheBackup)
{
    EditorRun run;
    (void)MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    PullAnotherScene();
    const std::filesystem::path blocker = Editor::SceneZonesFolderFor(m_Dir / "Source (Recovered).scene");
    std::ofstream(blocker, std::ios::binary) << "a file, not a folder";
    const FileBytes files = FilesUnder(m_Dir);

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(restore.DocumentPath, m_Source);
    EXPECT_FALSE(restore.OpenedFromBackup);
    EXPECT_EQ(FilesUnder(m_Dir), files);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Source).BackupSceneUsable);
    const std::string again = Editor::SceneRecoveryPromptText(scan, restore.UnpromotedPayloads);
    EXPECT_NE(again.find("The autosaved changes of \"Source.scene\" could not be restored."), std::string::npos)
        << again;

    ASSERT_TRUE(std::filesystem::remove(blocker));
    EditorRun afterTheCrash;
    RestoreBeside(afterTheCrash);
    EXPECT_EQ(ZoneOffsets(afterTheCrash.Scene), std::vector{1.0f});
}

// The new scene cannot get a copy of its second terrain file. The first copy and its folder go again.
TEST_F(SceneSaveAsPayloadTests, ARestoreThatCannotCopyATerrainFileLeavesNoNewFile)
{
    EditorRun run;
    (void)MakeDirtyZone(run.Scene, 1.0f);
    const ECS::EntityHandle second = MakeDirtyZone(run.Scene, 2.0f);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const std::filesystem::path file = FileOf(ZoneGuid(run.Scene, second));
    run.Document.MarkDirty();
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    PullAnotherScene();
    // A folder has the name of the file.
    ASSERT_TRUE(std::filesystem::remove(file));
    ASSERT_TRUE(std::filesystem::create_directory(file));
    const FileBytes files = FilesUnder(m_Dir);

    const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
        Editor::ScanForSceneRecovery(m_Source), Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(restore.DocumentPath, m_Source);
    EXPECT_FALSE(restore.UnpromotedPayloads.empty());
    EXPECT_EQ(FilesUnder(m_Dir), files);
    EXPECT_FALSE(std::filesystem::exists(Editor::SceneZonesFolderFor(m_Dir / "Source (Recovered).scene")));
    EXPECT_TRUE(Editor::ScanForSceneRecovery(m_Source).BackupSceneUsable);
}

// The backup of a scene whose path belongs to another scene now. That scene can name the same terrain files.
TEST_F(SceneSaveAsPayloadTests, ARestoreBesideTheSceneThatTookThePathChangesNoTerrainFileOfThatScene)
{
    EditorRun run;
    const ECS::EntityHandle zone = MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    Stroke(ZoneGuid(run.Scene, zone), 2.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    const FileBytes files = FilesUnder(m_Dir);

    const Editor::OrphanSceneBackupRestore restore =
        Editor::ResolveOrphanSceneBackup(OrphanWithTheSourcePathTaken(), Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(restore.NotRestored.empty());
    ExpectUnchanged(files);
    EditorRun afterTheCrash;
    ASSERT_TRUE(afterTheCrash.Document.OpenSceneReplace(restore.ScenePath));
    EXPECT_EQ(ZoneOffsets(afterTheCrash.Scene), std::vector{2.0f});
}

// Strokes on the planet of a subscene, and another program saves its sculpt file later. A new scene does not help,
// because only the subscene names the file. So the scene opens with its other changes, and the strokes wait in a kept
// backup, also after a save and a second crash.
TEST_F(SceneSaveAsPayloadTests, StrokesOnTheChangedFileOfASubsceneStayInTheBackup)
{
    const std::filesystem::path yard = SaveSceneWithPlanet("Yard");
    EditorRun run;
    const ECS::EntityHandle planet = OpenWithSubscenes(run.Scene, run.Document, {yard}).front();
    const std::filesystem::path file = FileOf(LayerGuid(run.Scene, planet));
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + std::chrono::seconds(2));
    const std::vector<char> laterSculpt = ReadAllBytes(file);

    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    const std::vector<char> strokes = ReadAllBytes(scan.StagedPayloads.front());
    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    ASSERT_TRUE(restore.OpenedFromBackup);
    EXPECT_EQ(restore.DocumentPath, m_Source);
    EXPECT_NE(restore.Notice.find(PathToUtf8(file.filename())), std::string::npos) << restore.Notice;
    EXPECT_EQ(ReadAllBytes(file), laterSculpt);
    {
        EditorRun afterTheCrash;
        ASSERT_TRUE(afterTheCrash.Document.OpenSceneRecovered(restore.ContentPathToOpen, m_Source));
        for (const Editor::SceneRecoveryScan& strokesOnly : Editor::ScanKeptSceneBackups(m_Source))
            EXPECT_FALSE(Editor::ReturnKeptSceneBackup(strokesOnly))
                << "before the save, the folder has the recovered scene";
        EXPECT_TRUE(std::filesystem::exists(restore.ContentPathToOpen));
        ASSERT_TRUE(afterTheCrash.Document.Save());
    } // the second crash: no clean close

    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Source);
    ASSERT_EQ(kept.size(), 1u) << "the save deleted the only copy of the strokes";
    ASSERT_EQ(kept.front().StagedPayloads.size(), 1u);
    EXPECT_EQ(ReadAllBytes(kept.front().StagedPayloads.front()), strokes);
    EXPECT_NE(restore.Notice.find(PathToUtf8(kept.front().Folder)), std::string::npos) << restore.Notice;
    ASSERT_TRUE(Editor::ReturnKeptSceneBackup(kept.front()));
    (void)Editor::ResolveRecoveryDecision(Editor::ScanForSceneRecovery(m_Source), Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(ReadAllBytes(file), laterSculpt) << "the next Restore writes over the later sculpt";
}

#ifndef _WIN32
// The same strokes on a full disk, where they get no folder of their own. The next save deletes what is in the folder
// of the scene, so the whole backup leaves it, and the scene opens from there.
TEST_F(SceneSaveAsPayloadTests, ARestoreOnAFullDiskLeavesNoStrokesToTheNextSave)
{
    EditorRun run;
    (void)AutosaveStrokesOnASubscene(run);
    const std::filesystem::path file = FileOf(LayerGuid(run.Scene, PlanetOfRadius(run.Scene, 2000.0f)));
    std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + std::chrono::seconds(2));
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
    ASSERT_EQ(scan.StagedPayloads.size(), 1u);
    const std::vector<char> strokes = ReadAllBytes(scan.StagedPayloads.front());

    Editor::SceneRecoveryResolution restore;
    {
        const TestUtils::ScopedFileSizeLimit noByteFits(0);
        restore = Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    }
    ASSERT_TRUE(restore.OpenedFromBackup);
    EXPECT_EQ(restore.DocumentPath, m_Source);
    {
        EditorRun afterTheCrash;
        ASSERT_TRUE(afterTheCrash.Document.OpenSceneRecovered(restore.ContentPathToOpen, m_Source));
        ASSERT_TRUE(afterTheCrash.Document.Save());
    }

    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Source);
    ASSERT_EQ(kept.size(), 1u) << "the save deleted the only copy of the strokes";
    ASSERT_EQ(kept.front().StagedPayloads.size(), 1u);
    EXPECT_EQ(ReadAllBytes(kept.front().StagedPayloads.front()), strokes);
    EXPECT_NE(restore.Notice.find("are kept in the folder \"" + PathToUtf8(kept.front().Folder) + "\""),
              std::string::npos)
        << restore.Notice;
}
#endif

// The scene is gone, and its backup has strokes on the planet of a subscene. While the question about it waits, a pull
// writes the sculpt file, or brings back one that was deleted, so the question comes again. No scene but the subscene
// names that file, so the pulled sculpt stays, and the strokes wait in the backup of the scene that the Restore wrote.
TEST_F(SceneSaveAsPayloadTests, ARestoreOfAGoneSceneWritesOverNoSculptThatCameAfterTheQuestion)
{
    for (const bool isDeletedFirst : {false, true})
    {
        SCOPED_TRACE(isDeletedFirst);
        EditorRun run;
        (void)AutosaveStrokesOnASubscene(run);
        const std::filesystem::path file = FileOf(LayerGuid(run.Scene, PlanetOfRadius(run.Scene, 2000.0f)));
        const std::vector<char> pulled = ReadAllBytes(file);
        ASSERT_TRUE(std::filesystem::remove(m_Source));
        if (isDeletedFirst)
        {
            ASSERT_TRUE(std::filesystem::remove(file));
        }
        const Editor::OrphanSceneBackup question = OrphanOfTheGoneSource();
        ASSERT_EQ(question.Scan.StagedPayloads.size(), 1u);
        const std::vector<char> strokes = ReadAllBytes(question.Scan.StagedPayloads.front());
        ASSERT_NE(strokes, pulled);
        std::ofstream(file, std::ios::binary).write(pulled.data(), static_cast<std::streamsize>(pulled.size()));
        std::filesystem::last_write_time(file,
                                         std::filesystem::file_time_type::clock::now() + std::chrono::seconds(2));

        const Editor::OrphanSceneBackupRestore refused =
            Editor::ResolveOrphanSceneBackup(question, Editor::SceneBackupChoice::Restore);
        EXPECT_FALSE(refused.AsksAgainNotice.empty());
        ASSERT_FALSE(std::filesystem::exists(m_Source));
        const Editor::OrphanSceneBackupRestore restore =
            Editor::ResolveOrphanSceneBackup(OrphanOfTheGoneSource(), Editor::SceneBackupChoice::Restore);

        EXPECT_EQ(ReadAllBytes(file), pulled) << "the Restore wrote over the pulled sculpt";
        EXPECT_EQ(restore.ScenePath.filename(), m_Source.filename());
        const Editor::SceneRecoveryScan left = Editor::ScanForSceneRecovery(m_Source);
        ASSERT_EQ(left.StagedPayloads.size(), 1u) << "the next open does not offer the strokes";
        EXPECT_EQ(ReadAllBytes(left.StagedPayloads.front()), strokes);
        EXPECT_TRUE(Editor::OrphanSceneBackupNotRestoredText(question).ends_with(
            "when you next open \"" + PathToUtf8(m_Source.filename()) + "\"."))
            << "another scene does not offer them";
        Editor::DiscardSceneBackups(left);
    }
}

// The scene file changed on the disk, and the strokes are on the planet of its subscene. The new scene has the subscene
// too, so the strokes go into the sculpt file of the subscene.
TEST_F(SceneSaveAsPayloadTests, ARestoreBesideANewerSceneFileBringsBackTheStrokesOnASubscene)
{
    EditorRun run;
    const std::map<float32, std::vector<char>> strokes = AutosaveStrokesOnASubscene(run);
    PullAnotherScene();
    const std::string sculptFile =
        PathToUtf8(FileOf(LayerGuid(run.Scene, PlanetOfRadius(run.Scene, 2000.0f))).filename());
    const std::string question = Editor::NewSceneText(Editor::ScanForSceneRecovery(m_Source));
    EXPECT_NE(question.find(sculptFile), std::string::npos) << question;

    EditorRun afterTheCrash;
    (void)RestoreBeside(afterTheCrash);
    EXPECT_EQ(SculptFiles(afterTheCrash.Scene), strokes);
}

// The same strokes, and another scene has the path of the scene now.
TEST_F(SceneSaveAsPayloadTests, ARestoreBesideTheSceneThatTookThePathBringsBackTheStrokesOnASubscene)
{
    EditorRun run;
    const std::map<float32, std::vector<char>> strokes = AutosaveStrokesOnASubscene(run);

    const Editor::OrphanSceneBackupRestore restore =
        Editor::ResolveOrphanSceneBackup(OrphanWithTheSourcePathTaken(), Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(restore.NotRestored.empty());
    EditorRun afterTheCrash;
    ASSERT_TRUE(afterTheCrash.Document.OpenSceneReplace(restore.ScenePath));
    EXPECT_EQ(SculptFiles(afterTheCrash.Scene), strokes);
}

// The scene is gone, and the file of a new modifier cannot be written: a file has the name of its folder. A scene
// without that file would take the path, so no scene is written, and the next Restore has all.
TEST_F(SceneSaveAsPayloadTests, ARestoreOfAGoneSceneWritesNoSceneWithoutItsNewTerrainFile)
{
    EditorRun run;
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    (void)MakeDirtyZone(run.Scene, 2.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    ASSERT_TRUE(std::filesystem::remove(m_Source));
    const std::filesystem::path blocker = Editor::SceneZonesFolderFor(m_Source);
    std::ofstream(blocker, std::ios::binary) << "a file, not a folder";

    const Editor::OrphanSceneBackupRestore refused =
        Editor::ResolveOrphanSceneBackup(OrphanOfTheGoneSource(), Editor::SceneBackupChoice::Restore);
    EXPECT_TRUE(refused.ScenePath.empty());
    EXPECT_FALSE(refused.NotRestored.empty());
    ASSERT_TRUE(std::filesystem::remove(blocker));
    const Editor::OrphanSceneBackupRestore restore =
        Editor::ResolveOrphanSceneBackup(OrphanOfTheGoneSource(), Editor::SceneBackupChoice::Restore);
    ASSERT_EQ(restore.ScenePath.filename(), m_Source.filename()) << "the refused Restore wrote a scene";
    EditorRun afterTheCrash;
    ASSERT_TRUE(afterTheCrash.Document.OpenSceneReplace(m_Source));
    EXPECT_EQ(ZoneOffsets(afterTheCrash.Scene), std::vector{2.0f});
}

// Another program takes the backup scene away between the question and the answer. The restore changes nothing, because
// it cannot see whether the scene file is the one that the changes began from.
TEST_F(SceneSaveAsPayloadTests, ARestoreWhoseBackupSceneDoesNotReadChangesNothing)
{
    EditorRun run;
    const ECS::EntityHandle zone = MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    Stroke(ZoneGuid(run.Scene, zone), 2.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    const FileBytes files = FilesUnder(m_Dir);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
    ASSERT_TRUE(std::filesystem::remove(scan.BackupScenePath));

    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
    EXPECT_FALSE(restore.OpenedFromBackup);
    EXPECT_TRUE(restore.AsksAgain);
    EXPECT_NE(restore.Notice.find("The backup has only changes to the terrain now."), std::string::npos) << restore.Notice;
    EXPECT_TRUE(std::filesystem::exists(scan.StagedPayloads.at(0)));
    ExpectUnchanged(files);
}

// The manifest of the backup is damaged, so nothing says which file the strokes on a new modifier are for. The new
// scene names them.
TEST_F(SceneSaveAsPayloadTests, ARestoreBesideANewerSceneFileHasTheStrokesThatADamagedManifestDoesNotPlace)
{
    EditorRun run;
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    (void)MakeDirtyZone(run.Scene, 2.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    std::ofstream(Editor::SceneBackupFolderFor(m_Source) / "Manifest.json", std::ios::binary) << "{";
    std::filesystem::last_write_time(m_Source, std::filesystem::file_time_type::clock::now() + std::chrono::hours(1));

    EditorRun afterTheCrash;
    (void)RestoreBeside(afterTheCrash);
    EXPECT_EQ(ZoneOffsets(afterTheCrash.Scene), std::vector{2.0f});
}

// A read-only terrain file and a damaged manifest: the strokes get no folder of their own. The next save deletes what is
// in the folder of the scene, so the whole backup leaves it.
TEST_F(SceneSaveAsPayloadTests, AStrokeThatADamagedManifestCannotMoveOutlivesTheNextSave)
{
    EditorRun run;
    const ECS::EntityHandle zone = MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const std::filesystem::path file = FileOf(ZoneGuid(run.Scene, zone));
    Stroke(ZoneGuid(run.Scene, zone), 2.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    std::ofstream(Editor::SceneBackupFolderFor(m_Source) / "Manifest.json", std::ios::binary) << "{";
    SetWritable(file, false);

    const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
        Editor::ScanForSceneRecovery(m_Source), Editor::SceneBackupChoice::Restore);
    SetWritable(file, true);
    ASSERT_TRUE(restore.OpenedFromBackup);
    ASSERT_EQ(restore.UnpromotedPayloads.size(), 1u);
    {
        EditorRun afterTheCrash;
        ASSERT_TRUE(afterTheCrash.Document.OpenSceneRecovered(restore.ContentPathToOpen, m_Source));
        ASSERT_TRUE(afterTheCrash.Document.Save());
    }
    const std::vector<Editor::SceneRecoveryScan> kept = Editor::ScanKeptSceneBackups(m_Source);
    ASSERT_EQ(kept.size(), 1u) << "the save deleted the only copy of the strokes";
    EXPECT_EQ(kept.front().StagedPayloads.size(), 1u);
    EXPECT_NE(restore.Notice.find("are kept in the folder \"" + PathToUtf8(kept.front().Folder) + "\""),
              std::string::npos)
        << restore.Notice;
}

// The backup scene is gone, so there is nothing to write as a new scene. The strokes go into the terrain file of the
// scene, which nothing changed since they began.
TEST_F(SceneSaveAsPayloadTests, StrokesWithoutABackupSceneGoIntoTheFileOfANewerScene)
{
    EditorRun run;
    const ECS::EntityHandle zone = MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    Stroke(ZoneGuid(run.Scene, zone), 2.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    ASSERT_TRUE(std::filesystem::remove(Editor::SceneBackupPathFor(m_Source)));
    PullAnotherScene();

    const Editor::SceneRecoveryResolution restore = Editor::ResolveRecoveryDecision(
        Editor::ScanForSceneRecovery(m_Source), Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(restore.DocumentPath, m_Source);
    EXPECT_TRUE(restore.UnpromotedPayloads.empty());
    std::filesystem::path zoneFile;
    EXPECT_EQ(ReopenedZoneOffset(m_Source, zoneFile), std::optional<float32>(2.0f));
}

// The file watcher reports a file that a Restore wrote after the scene opened. The new stroke on it stays.
TEST_F(SceneSaveAsPayloadTests, AStrokeAfterARestoreStaysWhenTheRestoredFileIsReported)
{
    EditorRun run;
    const ECS::EntityHandle zone = MakeDirtyZone(run.Scene, 1.0f);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const GUID payload = ZoneGuid(run.Scene, zone);
    Stroke(payload, 2.0f);
    ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    EditorRun afterTheCrash;
    ASSERT_NO_FATAL_FAILURE(Restore(afterTheCrash));
    ASSERT_NO_FATAL_FAILURE(Stroke(payload, 3.0f));

    TerrainService::Get().EvictChangedZonePayload(payload);
    EXPECT_EQ(ZoneOffsets(afterTheCrash.Scene), std::vector{3.0f});
}

// The models of an opened scene load across frames, and that work can end early. Autosave knows the planets of the scene
// file from the open on.
TEST_F(SceneSaveAsPayloadTests, AnAutosaveDuringASceneBuildKeepsTheSavedSculptOfADeletedPlanet)
{
    EditorRun first;
    MakeSculptedPlanet(first.Scene);
    Components::MeshRenderer unresolved{};
    unresolved.modelAssetGuid.Set(GUID::Generate());
    first.Scene.AddComponentImmediate(first.Scene.CreateEntity(), unresolved);
    ASSERT_TRUE(first.Document.SaveAs(m_Source));
    Engine::Renderer::RenderServices renderServices;
    EditorTesting::ScopedRenderingLoop renderingLoop(renderServices);
    ASSERT_TRUE(renderingLoop.IsEnabled());
    EditorRun second;
    ASSERT_TRUE(second.Document.OpenSceneReplace(m_Source));
    ASSERT_TRUE(second.Document.IsSceneBuildInProgress());
    const ECS::EntityHandle planet = PlanetOfRadius(second.Scene, 2000.0f);
    const std::filesystem::path layerFile = FileOf(LayerGuid(second.Scene, planet));
    Dab(CopyPlanet(second.Scene, planet, 2100.0f), {-0.3f, 1.0f, 0.4f}, 1.5f);
    second.Scene.DestroyEntityImmediatePreserveHandle(planet);

    ASSERT_EQ(second.Autosave(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_Source);
    ASSERT_EQ(scan.LivePayloads.size(), 1u);
    EXPECT_NE(scan.LivePayloads.front(), layerFile);
}

// The layer file of an unchanged planet is missing, so the Save As cannot copy it. The notice names that file.
TEST_F(SceneSaveAsPayloadTests, ASaveAsNamesThePayloadFileThatItCannotRead)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const ECS::EntityHandle planet = MakeSculptedPlanet(world);
    ASSERT_TRUE(doc.SaveAs(m_Source));
    const std::filesystem::path layer = FileOf(LayerGuid(world, planet));
    ASSERT_TRUE(std::filesystem::remove(layer));

    EXPECT_FALSE(doc.SaveAs(m_Copy));

    ASSERT_TRUE(doc.GetLastSaveFailure().has_value());
    EXPECT_NE(doc.GetLastSaveFailure()->find(PathToUtf8(layer)), std::string::npos) << *doc.GetLastSaveFailure();
}

// A save of the outer scene writes the stroke into the data file that the subscene's zone names, and nothing else of
// the subscene. The stroke goes over the zone's edge: data for a larger zone would show stretched over the saved size.
TEST_F(SceneSaveAsPayloadTests, AStrokeOverTheEdgeOfASubscenesZoneIsTheSameInBothScenesAfterASave)
{
    const std::filesystem::path part = m_Dir / "Part.scene";
    {
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        MakeSculptedTerrain(world);
        ASSERT_TRUE(doc.SaveAs(part));
    }
    std::ofstream(m_Source, std::ios::binary)
        << "[scene name=\"Outer\" version=1]\n[resource id=\"part\" path=\"" << part.generic_string()
        << "\"]\n[subscene id=\"yard\" source=\"part\"]\n";
    const FileBytes before = FilesUnder(m_Dir);

    std::vector<float32> stroked;
    {
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        ASSERT_TRUE(doc.OpenSceneReplace(m_Source));
        const ECS::EntityHandle zone = Only<Components::TerrainSculptZone>(world);
        const ECS::EntityHandle terrain = Only<Components::Terrain>(world);
        for (const ECS::EntityHandle entity : {terrain, zone})
            world.AddComponentImmediate(entity, Components::ComputeWorldPose(world, entity));
        const GUID data = ZoneGuid(world, zone);
        ASSERT_NE(TerrainService::Get().ResolveZonePayload(data), nullptr);

        Editor::UndoRedoService undo;
        Editor::EditorChangeNotifications notifications;
        Editor::SceneTools::TerrainBrushSettings settings;
        Editor::SceneTools::TerrainHandZoneStroke stroke(world, TerrainService::Get(), &undo, &notifications);
        ASSERT_TRUE(stroke.Begin(terrain, {}, Mathematics::WorldPosition{}, settings, 0.25f));
        stroke.Dab(terrain, Mathematics::WorldPosition{30.0, 0.0, 0.0}, settings, 0.25f);
        ASSERT_TRUE(stroke.End(settings));
        stroked = TestZoneTexels::Rows<float32>(*TerrainService::Get().GetZonePayload(data));
        ASSERT_NE(stroked, std::vector<float32>(stroked.size(), 2.0f)) << "the stroke painted nothing";
        ASSERT_TRUE(doc.Save());
    }
    const FileBytes after = FilesUnder(m_Dir);
    EXPECT_EQ(after.size(), before.size()) << "the save made a file that no scene names";
    EXPECT_EQ(ReadAllBytes(part), before.at(part));

    for (const std::filesystem::path& scene : {m_Source, part})
    {
        TerrainService::Shutdown();
        TerrainService::Initialize();
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        ASSERT_TRUE(doc.OpenSceneReplace(scene));
        const ECS::EntityHandle zone = Only<Components::TerrainSculptZone>(world);
        const TerrainZonePayload* data = TerrainService::Get().ResolveZonePayload(ZoneGuid(world, zone));
        ASSERT_NE(data, nullptr);
        EXPECT_EQ(data->Width(), 8u) << PathToUtf8(scene.filename()) << " shows the data of a larger zone";
        EXPECT_EQ(TestZoneTexels::Rows<float32>(*data), stroked) << PathToUtf8(scene.filename());
    }
}

// A duplicate names the data file of the original, so the file must stay for the last of the two.
TEST_F(SceneSaveAsPayloadTests, TheFileOfADeletedZoneStaysForItsDuplicate)
{
    FileBytes data;
    {
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        const ECS::EntityHandle original = MakeSculptedTerrain(world);
        ASSERT_TRUE(doc.SaveAs(m_Source));
        data = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
        ASSERT_EQ(data.size(), 1u);
        const ECS::EntityHandle copy = Editor::DuplicateEntitySubtreeRoots(world, {original}).NewRoots.at(0);
        ASSERT_EQ(ZoneGuid(world, copy), ZoneGuid(world, original));

        Editor::UndoRedoService history;
        history.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete Entity", &world, nullptr,
                                                                        std::vector<ECS::EntityHandle>{original}));
        ASSERT_FALSE(world.IsValid(original));
        ASSERT_TRUE(doc.Save());
    }
    EXPECT_EQ(FilesUnder(Editor::SceneZonesFolderFor(m_Source)), data);
    const std::vector<SavedZone> zones = ReadSavedZones(m_Source);
    ASSERT_EQ(zones.size(), 1u);
    EXPECT_EQ(zones[0].Heights, std::vector<float32>(64, 2.0f));
}

// The save gives a new zone its file, under another GUID. The stroke ends there, so its step is in the saved history.
TEST_F(SceneSaveAsPayloadTests, ASaveDuringTheFirstStrokeOnATerrainEndsTheStrokeWithItsStep)
{
    EditorRun run;
    Editor::EditorChangeNotifications notifications;
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const ECS::EntityHandle terrain = MakeTerrain(run.Scene);
    run.Scene.AddComponentImmediate(terrain, Components::ComputeWorldPose(run.Scene, terrain));
    Editor::SceneTools::TerrainBrushSettings settings;
    Editor::SceneTools::TerrainHandZoneStroke stroke(run.Scene, TerrainService::Get(), &run.History, &notifications);
    ASSERT_TRUE(stroke.Begin(terrain, {}, Mathematics::WorldPosition{}, settings, 0.25f));
    ASSERT_TRUE(run.Document.Save());
    EXPECT_FALSE(run.Document.IsDirty()) << "the step of the stroke came after the save";
    stroke.Dab(terrain, Mathematics::WorldPosition{2.0, 0.0, 0.0}, settings, 0.25f);
    (void)stroke.End(settings);

    EXPECT_FALSE(TerrainService::Get().AnyZonePayloadNeedsSave()) << "the stroke went on after its step";
    ASSERT_EQ(SculptZones(run.Scene).size(), 1u);
    run.History.Undo();
    EXPECT_TRUE(SculptZones(run.Scene).empty()) << "the stroke has no step";
}

// The copied component names the data that the stroke made. A paste brings values and never another data file.
TEST_F(SceneSaveAsPayloadTests, AComponentCopiedBeforeTheUndoOfItsStrokeIsPastedWithoutTheStroke)
{
    FileBytes data;
    {
        EditorRun run;
        Editor::EditorChangeNotifications notifications;
        const ECS::EntityHandle original = MakeSculptedTerrain(run.Scene);
        const ECS::EntityHandle copy = Editor::DuplicateEntitySubtreeRoots(run.Scene, {original}).NewRoots.at(0);
        ASSERT_TRUE(run.Document.SaveAs(m_Source));
        data = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
        ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, copy));
        const ECS::ComponentTypeId typeId = ECS::GetComponentTypeId<Components::TerrainSculptZone>();
        std::vector<std::uint8_t> bytes;
        ASSERT_TRUE(run.Scene.CaptureComponentBytes(copy, typeId, bytes));

        run.History.Undo();
        ASSERT_EQ(ZoneGuid(run.Scene, copy), ZoneGuid(run.Scene, original));
        EXPECT_FALSE(Editor::AnyZoneNeedsSave(run.Scene, TerrainService::Get())) << "a copied component counts";
        const Editor::ComponentPasteResult paste =
            Editor::CommitComponentPaste(run.Scene, &run.History, &notifications, copy, "Paste Terrain Sculpt Zone",
                                         {{typeId, std::move(bytes)}}, nullptr, &run.Document);
        EXPECT_TRUE(paste.Pasted);
        EXPECT_NE(paste.Notice.find("without the sculpted or painted ground"), std::string::npos) << paste.Notice;
        EXPECT_EQ(ZoneGuid(run.Scene, copy), ZoneGuid(run.Scene, original));
        EXPECT_FALSE(Editor::AnyZoneNeedsSave(run.Scene, TerrainService::Get())) << "the undone stroke counts";
        ASSERT_TRUE(run.Document.Save());
    }
    ExpectUnchanged(data);
    EXPECT_EQ(ReadSavedZones(m_Source).size(), 2u);
}

// After the undo nobody names the data that the stroke made. A new object can take it, and it then counts again.
TEST_F(SceneSaveAsPayloadTests, AComponentCopiedBeforeTheUndoOfItsStrokeIsPastedOnANewObjectAndSavedWithItsGround)
{
    {
        EditorRun run;
        Editor::EditorChangeNotifications notifications;
        const ECS::EntityHandle original = MakeSculptedTerrain(run.Scene);
        const ECS::EntityHandle copy = Editor::DuplicateEntitySubtreeRoots(run.Scene, {original}).NewRoots.at(0);
        ASSERT_TRUE(run.Document.SaveAs(m_Source));
        ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, copy));
        const Editor::PastedComponent copied = CopySculpt(run.Scene, copy);
        run.History.Undo();
        ASSERT_FALSE(Editor::AnyZoneNeedsSave(run.Scene, TerrainService::Get())) << "a copied component counts";

        const ECS::EntityHandle pasted = NewZoneEntity(run.Scene);
        EXPECT_EQ(Paste(run, pasted, copied), "");
        EXPECT_TRUE(Editor::AnyZoneNeedsSave(run.Scene, TerrainService::Get())) << "the pasted ground is not saved";
        run.History.Undo();
        EXPECT_FALSE(TerrainService::Get().HoldsStrokesWithoutTerrain(run.Scene)) << "the undone stroke counts";
        run.History.Redo();
        run.Delete(pasted);
        EXPECT_TRUE(TerrainService::Get().HoldsStrokesWithoutTerrain(run.Scene)) << "the pasted strokes do not count";
        run.History.Undo();
        ASSERT_TRUE(run.Document.Save());
    }
    const std::vector<SavedZone> zones = ReadSavedZones(m_Source);
    ASSERT_EQ(zones.size(), 3u);
    for (const SavedZone& zone : zones)
        EXPECT_EQ(zone.Heights, std::vector<float32>(64, 2.0f)) << PathToUtf8(zone.File);
}

// The copied component can come from another scene in the same folder, and then its data file is one of that scene.
TEST_F(SceneSaveAsPayloadTests, AStrokeAfterAPasteFromAnotherSceneLeavesTheGroundThere)
{
    Editor::PastedComponent copied;
    {
        EditorRun run;
        const ECS::EntityHandle zone = MakeSculptedTerrain(run.Scene);
        ASSERT_TRUE(run.Document.SaveAs(m_Source));
        copied = CopySculpt(run.Scene, zone);
    }
    const FileBytes there = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
    ASSERT_EQ(there.size(), 1u);
    for (const bool isNew : {false, true})
    {
        SCOPED_TRACE(isNew ? "a new component" : "over a component");
        const std::filesystem::path scene = m_Dir / (isNew ? "New.scene" : "Over.scene");
        {
            TerrainService::Shutdown();
            TerrainService::Initialize();
            EditorRun run;
            Editor::EditorChangeNotifications notifications;
            const ECS::EntityHandle zone = MakeSculptedTerrain(run.Scene);
            ASSERT_TRUE(run.Document.SaveAs(scene));
            const ECS::EntityHandle target = isNew ? NewZoneEntity(run.Scene) : zone;
            const std::string notice = Paste(run, target, copied);
            EXPECT_EQ(notice.empty(), isNew) << notice;
            EXPECT_NE(FileOf(ZoneGuid(run.Scene, target)), there.begin()->first) << "two scenes write one file";
            ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, target));
            ASSERT_TRUE(run.Document.Save());
        }
        ExpectUnchanged(there);
        const std::vector<SavedZone> zones = ReadSavedZones(scene);
        ASSERT_EQ(zones.size(), isNew ? 2u : 1u);
        for (const SavedZone& zone : zones)
            EXPECT_TRUE(IsInFolder(zone.File, Editor::SceneZonesFolderFor(scene))) << PathToUtf8(zone.File);
    }
}

// Copy, Remove Component and Paste is how a person moves a component to another object. The ground comes along, also
// when no save wrote it, and when a save after the copy gave it a file.
TEST_F(SceneSaveAsPayloadTests, AMoveByCopyRemoveAndPasteKeepsTheGround)
{
    enum class Save
    {
        BeforeTheCopy,
        AfterTheCopy,
        Never,
    };
    for (const Save save : {Save::BeforeTheCopy, Save::AfterTheCopy, Save::Never})
    {
        SCOPED_TRACE(static_cast<int>(save));
        const std::filesystem::path scene = m_Dir / ("Moved" + std::to_string(static_cast<int>(save)) + ".scene");
        {
            EditorRun run;
            const ECS::EntityHandle zone = MakeSculptedTerrain(run.Scene);
            ASSERT_TRUE(save != Save::BeforeTheCopy || run.Document.SaveAs(scene));
            const Editor::PastedComponent copied = CopySculpt(run.Scene, zone);
            ASSERT_TRUE(save != Save::AfterTheCopy || run.Document.SaveAs(scene));
            const GUID ground = ZoneGuid(run.Scene, zone);
            RemoveSculpt(run.Scene, run.History, zone);
            const ECS::EntityHandle moved = NewZoneEntity(run.Scene);
            EXPECT_EQ(Paste(run, moved, copied), "");
            EXPECT_EQ(ZoneGuid(run.Scene, moved), ground) << "the move lost the ground, or left it behind";

            run.History.Undo();
            run.History.Undo();
            EXPECT_EQ(ZoneGuid(run.Scene, zone), ground);
            EXPECT_TRUE(ZoneGuid(run.Scene, moved).IsNull());
            run.History.Redo();
            run.History.Redo();
            ASSERT_TRUE(run.Document.SaveAs(scene));
        }
        const std::vector<SavedZone> zones = ReadSavedZones(scene);
        ASSERT_EQ(zones.size(), 1u);
        EXPECT_EQ(zones[0].Heights, std::vector<float32>(64, 2.0f));
        EXPECT_EQ(FilesUnder(Editor::SceneZonesFolderFor(scene)).size(), 1u) << "the move left a file that is not used";
    }
}

// The close of a scene asks about strokes that no file has and that no terrain shows.
TEST_F(SceneSaveAsPayloadTests, AMoveAndAnUndonePasteOfAModifierLeaveNothingToAskAbout)
{
    enum class Way
    {
        Move,
        UndonePaste,
        UndonePasteAfterASave, // the save gives the pasted ground another GUID
    };
    for (const Way way : {Way::Move, Way::UndonePaste, Way::UndonePasteAfterASave})
    {
        SCOPED_TRACE(static_cast<int>(way));
        TerrainService::Shutdown();
        TerrainService::Initialize();
        AutosavedEditor editor;
        Editor::SceneDocumentManager& document = *editor.Controller.GetDocument();
        const ECS::EntityHandle zone = MakeSculptedTerrain(editor.Scene);
        ASSERT_TRUE(document.SaveAs(m_Source));
        ASSERT_NO_FATAL_FAILURE(Brush(editor.History, editor.Notifications, editor.Scene, zone));
        const Editor::PastedComponent copied = CopySculpt(editor.Scene, zone);
        if (way == Way::Move)
        {
            RemoveSculpt(editor.Scene, editor.History, zone);
            EXPECT_TRUE(TerrainService::Get().HoldsStrokesWithoutTerrain(editor.Scene))
                << "the removed strokes do not count";
        }
        const ECS::EntityHandle pasted = NewZoneEntity(editor.Scene);
        EXPECT_EQ(Paste(editor.Scene, editor.History, document, pasted, copied), "");
        if (way == Way::Move)
        {
            editor.History.Undo();
            EXPECT_TRUE(TerrainService::Get().HoldsStrokesWithoutTerrain(editor.Scene))
                << "the undo of the paste hides strokes that no file has";
            editor.History.Redo();
        }
        if (way == Way::UndonePasteAfterASave)
        {
            ASSERT_TRUE(document.Save());
            ASSERT_NO_FATAL_FAILURE(Brush(editor.History, editor.Notifications, editor.Scene, pasted));
            editor.History.Undo();
        }
        if (way != Way::Move)
            editor.History.Undo();
        ASSERT_EQ(SculptZones(editor.Scene).size(), 1u);
        ASSERT_TRUE(document.Save());
        EXPECT_FALSE(editor.Controller.IsSceneDirty()) << "a save cannot take the mark away";
        EXPECT_FALSE(editor.Controller.ClosingLosesWork()) << "each close asks about strokes that are not lost";
        editor.Controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
    }
}

// The first paste after the removal takes the ground. The next one finds an object that names it, also one that is
// switched off.
TEST_F(SceneSaveAsPayloadTests, OfTwoPastesOfARemovedModifierOneTakesTheGroundAndOneGetsACopy)
{
    const std::vector<float32> heights(64, 2.0f);
    {
        EditorRun run;
        Editor::EditorChangeNotifications notifications;
        const ECS::EntityHandle zone = MakeSculptedTerrain(run.Scene);
        ASSERT_TRUE(run.Document.SaveAs(m_Source));
        const GUID ground = ZoneGuid(run.Scene, zone);
        const Editor::PastedComponent copied = CopySculpt(run.Scene, zone);
        RemoveSculpt(run.Scene, run.History, zone);
        const ECS::EntityHandle first = NewZoneEntity(run.Scene);
        EXPECT_EQ(Paste(run, first, copied), "");
        EXPECT_EQ(ZoneGuid(run.Scene, first), ground);
        run.Scene.AddComponentImmediate(first, ECS::Disabled{});
        const ECS::EntityHandle second = NewZoneEntity(run.Scene);
        EXPECT_EQ(Paste(run, second, copied), "");
        EXPECT_FALSE(ZoneGuid(run.Scene, second).IsNull());
        EXPECT_NE(ZoneGuid(run.Scene, second), ground) << "two modifiers name one file";
        run.Scene.RemoveComponentImmediate<ECS::Disabled>(first);
        ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, first));
        ASSERT_TRUE(run.Document.Save());
    }
    const std::vector<SavedZone> zones = ReadSavedZones(m_Source); // the grown one is the last
    ASSERT_EQ(zones.size(), 2u);
    EXPECT_EQ(zones[0].Heights, heights);
    EXPECT_NE(zones[1].Heights, heights);
}

// Create Prefab makes the object an instance, and the prefab names the file that the scene wrote. The first stroke on
// the instance makes a copy (TerrainHandZones::SharesPayload), so a stroke after a move must not change the prefab.
TEST_F(SceneSaveAsPayloadTests, AMoveOutOfAnObjectThatBecameAPrefabLeavesTheGroundOfThePrefab)
{
    for (const bool deletesTheObject : {false, true})
    {
        SCOPED_TRACE(deletesTheObject ? "the object is deleted" : "the component is removed");
        const std::filesystem::path scene = m_Dir / (deletesTheObject ? "Deleted.scene" : "Removed.scene");
        FileBytes ofPrefab;
        {
            EditorRun run;
            Editor::EditorChangeNotifications notifications;
            const ECS::EntityHandle zone = MakeSculptedTerrain(run.Scene);
            ASSERT_TRUE(run.Document.SaveAs(scene));
            ofPrefab = FilesUnder(Editor::SceneZonesFolderFor(scene));
            ASSERT_EQ(ofPrefab.size(), 1u);
            std::filesystem::create_directories(m_AssetRootDir);
            std::string error;
            const std::filesystem::path prefab =
                m_AssetRootDir / (deletesTheObject ? "Deleted.prefab" : "Removed.prefab");
            ASSERT_FALSE(Scene::CreatePrefab(run.Scene, zone, prefab, error).Prefab.IsNull()) << error;
            const Editor::PastedComponent copied = CopySculpt(run.Scene, zone);
            const ECS::EntityHandle moved = NewZoneEntity(run.Scene);
            if (deletesTheObject)
                run.Delete(zone);
            else
                RemoveSculpt(run.Scene, run.History, zone);
            EXPECT_EQ(Paste(run, moved, copied), "");
            ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, moved));
            ASSERT_TRUE(run.Document.Save());
        }
        ExpectUnchanged(ofPrefab);
    }
}

// A save writes no component of a subscene, so it would keep neither a copy nor a moved ground.
TEST_F(SceneSaveAsPayloadTests, APasteOnAnObjectOfASubsceneBringsNoGround)
{
    EditorRun run;
    const ECS::EntityHandle zone = MakeSculptedTerrain(run.Scene);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const Editor::PastedComponent copied = CopySculpt(run.Scene, zone);
    const ECS::EntityHandle target = NewZoneEntity(run.Scene);
    run.Scene.AddComponentImmediate(target, Components::SceneSubsceneInstance{});
    EXPECT_NE(Paste(run, target, copied).find("without the sculpted or painted ground"), std::string::npos);
    EXPECT_TRUE(ZoneGuid(run.Scene, target).IsNull());
    EXPECT_FALSE(TerrainService::Get().AnyZonePayloadNeedsSave()) << "no save writes the copy";
}

TEST_F(SceneSaveAsPayloadTests, AStrokeOnOneOfTwoPastesLeavesTheGroundOfTheOther)
{
    const std::vector<float32> ground(64, 2.0f);
    FileBytes data;
    {
        EditorRun run;
        Editor::EditorChangeNotifications notifications;
        const ECS::EntityHandle zone = MakeSculptedTerrain(run.Scene);
        ASSERT_TRUE(run.Document.SaveAs(m_Source));
        data = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
        const Editor::PastedComponent copied = CopySculpt(run.Scene, zone);
        const ECS::EntityHandle first = NewZoneEntity(run.Scene);
        Paste(run, first, copied);
        Paste(run, NewZoneEntity(run.Scene), copied);
        ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, first));
        ASSERT_TRUE(run.Document.Save());
    }
    ExpectUnchanged(data);
    const std::vector<SavedZone> zones = ReadSavedZones(m_Source); // the grown one is the last
    ASSERT_EQ(zones.size(), 3u);
    EXPECT_EQ(zones[0].Heights, ground);
    EXPECT_EQ(zones[1].Heights, ground);
    EXPECT_NE(zones[2].Heights, ground);
    EXPECT_NE(zones[0].File, zones[1].File);
}

// "Unpack" leaves the object the payload reference of the prefab.
TEST_F(SceneSaveAsPayloadTests, AStrokeOnAnUnpackedModifierLeavesTheGroundOfThePrefab)
{
    EditorRun run;
    Editor::EditorChangeNotifications notifications;
    const ECS::EntityHandle zone = MakeSculptedTerrain(run.Scene);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const FileBytes ofPrefab = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
    ASSERT_EQ(ofPrefab.size(), 1u);
    std::filesystem::create_directories(m_AssetRootDir);
    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(run.Scene, zone, m_AssetRootDir / "Pad.prefab", error).Prefab.IsNull()) << error;
    ASSERT_FALSE(Scene::UnpackPrefabInstance(run.Scene, zone, Scene::PrefabUnpackDepth::Outer, error).empty())
        << error;
    ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, zone));
    ASSERT_TRUE(run.Document.Save());
    ExpectUnchanged(ofPrefab);
}

// The modifier lies in a prefab of a package.
TEST_F(SceneSaveAsPayloadTests, AStrokeOnAModifierOfAPackageLeavesTheGroundOfThePackage)
{
    SaveSculptedTerrain(m_Source);
    const FileBytes ofScene = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
    ASSERT_EQ(ofScene.size(), 1u);
    const std::vector<char> ground = ReadAllBytes(ofScene.begin()->first);
    MountedPackage package;
    const std::filesystem::path file = package.Add("Pad.tzone", ground);
    const GUID prefab = AddPrefabOfModifier(package, file);
    EditorRun run;
    Editor::EditorChangeNotifications notifications;
    const ECS::EntityHandle terrain = MakeTerrain(run.Scene);
    ASSERT_TRUE(run.Document.SaveAs(m_Copy));
    const std::filesystem::path ownFolder = Editor::SceneZonesFolderFor(m_Copy);
    for (const bool isUnpacked : {false, true, true})
    {
        SCOPED_TRACE(isUnpacked ? "after Unpack" : "an instance");
        Components::Transform at{};
        at.SetIdentity();
        const ECS::EntityHandle zone = Scene::PlacePrefab(run.Scene, prefab, at, terrain);
        ASSERT_TRUE(zone.IsValid());
        run.History.CommitAlreadyApplied(std::make_unique<Editor::SceneViewDropUndoCommand>(
            "Place Pad", &run.Scene, nullptr, std::vector{zone}, std::vector<UI::Interaction::ItemId>{}, 0,
            std::vector<UI::Interaction::ItemId>{}, 0, Editor::SceneViewDropUndoCommand::ApplySelectionFn{}));
        ASSERT_EQ(FileOf(ZoneGuid(run.Scene, zone)), FileOf(Registry().GetAssetGUID(file)))
            << "a new object shows the ground of an object that left the package before";
        ASSERT_TRUE(run.Document.Save());
        std::string error;
        if (isUnpacked)
            ASSERT_FALSE(Scene::UnpackPrefabInstance(run.Scene, zone, Scene::PrefabUnpackDepth::Outer, error).empty())
                << error;
        const FileBytes before = FilesUnder(ownFolder);
        ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, zone));
        ASSERT_TRUE(run.Document.Save());
        EXPECT_EQ(ReadAllBytes(file), ground);
        EXPECT_EQ(FilesUnder(ownFolder).size(), before.size() + 1);
        EXPECT_TRUE(IsInFolder(FileOf(ZoneGuid(run.Scene, zone)), ownFolder));
        ExpectUnchanged(before);
    }
}

// A crash comes after the autosave of the stroke.
TEST_F(SceneSaveAsPayloadTests, ARestoreOfAStrokeOnAModifierOfAPackageLeavesTheGroundOfThePackage)
{
    SaveSculptedTerrain(m_Source);
    const std::vector<char> ground = ReadAllBytes(FilesUnder(Editor::SceneZonesFolderFor(m_Source)).begin()->first);
    MountedPackage package;
    const std::filesystem::path file = package.Add("Pad.tzone", ground);
    const GUID prefab = AddPrefabOfModifier(package, file);
    {
        EditorRun run;
        Editor::EditorChangeNotifications notifications;
        Components::Transform at{};
        at.SetIdentity();
        const ECS::EntityHandle zone = Scene::PlacePrefab(run.Scene, prefab, at, MakeTerrain(run.Scene));
        std::string error;
        ASSERT_FALSE(Scene::UnpackPrefabInstance(run.Scene, zone, Scene::PrefabUnpackDepth::Outer, error).empty())
            << error;
        ASSERT_TRUE(run.Document.SaveAs(m_Copy));
        ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, zone));
        ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    }
    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(Editor::ScanForSceneRecovery(m_Copy), Editor::SceneBackupChoice::Restore);
    ASSERT_TRUE(restore.OpenedFromBackup);
    EXPECT_EQ(ReadAllBytes(file), ground);
    EditorRun afterTheCrash;
    ASSERT_TRUE(afterTheCrash.Document.OpenSceneRecovered(restore.ContentPathToOpen, m_Copy));
    const std::vector<ECS::EntityHandle> zones = SculptZones(afterTheCrash.Scene);
    ASSERT_EQ(zones.size(), 1u);
    const std::filesystem::path restored = FileOf(ZoneGuid(afterTheCrash.Scene, zones.front()));
    EXPECT_TRUE(IsInFolder(restored, Editor::SceneZonesFolderFor(m_Copy))) << PathToUtf8(restored);
    EXPECT_NE(ReadAllBytes(restored), ground) << "the restore lost the stroke";
}

// The moved modifier names the ground of the prefab until its first stroke, as an instance does.
TEST_F(SceneSaveAsPayloadTests, AStrokeOnAMovedModifierOrOnAnInstanceLeavesTheOther)
{
    std::filesystem::path ofPrefab;
    {
        EditorRun run;
        const ECS::EntityHandle zone = MakeSculptedTerrain(run.Scene);
        ASSERT_TRUE(run.Document.SaveAs(m_Source));
        ofPrefab = FileOf(ZoneGuid(run.Scene, zone));
        std::filesystem::create_directories(m_AssetRootDir);
        std::string error;
        const GUID prefab = Scene::CreatePrefab(run.Scene, zone, m_AssetRootDir / "Pad.prefab", error).Prefab;
        ASSERT_FALSE(prefab.IsNull()) << error;
        const Editor::PastedComponent copied = CopySculpt(run.Scene, zone);
        run.Delete(zone);
        const ECS::EntityHandle moved = NewZoneEntity(run.Scene);
        EXPECT_EQ(Paste(run, moved, copied), "");
        EXPECT_EQ(FileOf(ZoneGuid(run.Scene, moved)), ofPrefab);
        Components::Transform at{};
        at.SetIdentity();
        ASSERT_TRUE(Scene::PlacePrefab(run.Scene, prefab, at, Only<Components::Terrain>(run.Scene)).IsValid());
        ASSERT_TRUE(run.Document.Save());
    }
    const std::vector<char> ground = ReadAllBytes(ofPrefab);
    const std::vector<char> scene = ReadAllBytes(m_Source);
    for (const bool strokesTheCopy : {false, true})
    {
        SCOPED_TRACE(strokesTheCopy ? "a stroke on the moved modifier" : "a stroke on the instance");
        std::ofstream(m_Source, std::ios::binary).write(scene.data(), static_cast<std::streamsize>(scene.size()));
        EditorRun run;
        Editor::EditorChangeNotifications notifications;
        ASSERT_TRUE(run.Document.OpenSceneReplace(m_Source));
        const auto [moved, instance] = CopyAndInstance<Components::TerrainSculptZone>(run.Scene);
        ASSERT_TRUE(moved.IsValid() && instance.IsValid());
        ASSERT_EQ(FileOf(ZoneGuid(run.Scene, moved)), ofPrefab) << "control";
        ASSERT_EQ(FileOf(ZoneGuid(run.Scene, instance)), ofPrefab) << "control";
        ASSERT_NO_FATAL_FAILURE(
            BrushOverTheEdge(run.History, notifications, run.Scene, strokesTheCopy ? moved : instance));
        ASSERT_TRUE(run.Document.Save());
        EXPECT_EQ(ReadAllBytes(ofPrefab), ground);
        EXPECT_EQ(FileOf(ZoneGuid(run.Scene, strokesTheCopy ? instance : moved)), ofPrefab);
        EXPECT_NE(FileOf(ZoneGuid(run.Scene, strokesTheCopy ? moved : instance)), ofPrefab);
    }
}

// The modifier of a prefab instance shows the ground of the prefab.
TEST_F(SceneSaveAsPayloadTests, AMoveOutOfAPrefabInstanceLeavesTheGroundOfThePrefab)
{
    SaveSculptedTerrain(m_Source);
    const FileBytes ofPrefab = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
    ASSERT_EQ(ofPrefab.size(), 1u);
    std::filesystem::create_directories(m_AssetRootDir);
    const std::filesystem::path prefab = m_AssetRootDir / "Pad.prefab";
    std::ofstream(prefab, std::ios::binary)
        << "[prefab version=1]\n[entity id=\"root\"]\nTerrainSculptZone.extentX = 16\nTerrainSculptZone.extentZ = 16\n"
        << "TerrainSculptZone.payload = \"" << Registry().GetOrCreateAssetGUID(ofPrefab.begin()->first).ToString()
        << "\"\n";
    ASSERT_TRUE(Registry().RegisterAssetByPath(prefab).IsOk());
    {
        EditorRun run;
        Editor::EditorChangeNotifications notifications;
        Components::Transform at{};
        at.SetIdentity();
        const ECS::EntityHandle instance =
            Scene::PlacePrefab(run.Scene, Registry().GetAssetGUID(prefab), at, MakeTerrain(run.Scene));
        ASSERT_TRUE(instance.IsValid());
        ASSERT_TRUE(run.Document.SaveAs(m_Copy));
        const Editor::PastedComponent copied = CopySculpt(run.Scene, instance);
        Editor::CommitComponentRemoval(run.Scene, &run.History, nullptr, instance, copied.TypeId, "Remove");
        const ECS::EntityHandle moved = NewZoneEntity(run.Scene);
        EXPECT_EQ(Paste(run, moved, copied), "");
        ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, moved));
        ASSERT_TRUE(run.Document.Save());
        EXPECT_TRUE(IsInFolder(FileOf(ZoneGuid(run.Scene, moved)), Editor::SceneZonesFolderFor(m_Copy)));
    }
    ExpectUnchanged(ofPrefab);
}

// One planet has one sculpt file. A move takes the file along, and a paste beside a planet that has it does not.
TEST_F(SceneSaveAsPayloadTests, AMoveOfAPlanetByCopyRemoveAndPasteKeepsTheSculpt)
{
    EditorRun run;
    const ECS::EntityHandle planet = MakeSculptedPlanet(run.Scene);
    ASSERT_TRUE(run.Document.SaveAs(m_Source));
    const GUID sculpt = LayerGuid(run.Scene, planet);
    const std::vector<char> bytes = LayerBytes(run.Scene, planet);
    ASSERT_FALSE(bytes.empty());
    Editor::PastedComponent copied{ECS::GetComponentTypeId<Components::Terrain>(), {}};
    ASSERT_TRUE(run.Scene.CaptureComponentBytes(planet, copied.TypeId, copied.Bytes));
    const auto expectValuesOnly = [&]
    {
        const ECS::EntityHandle entity = run.Scene.CreateEntity();
        EXPECT_NE(Paste(run, entity, copied).find("without the sculpted or painted ground"), std::string::npos);
        EXPECT_TRUE(LayerGuid(run.Scene, entity).IsNull()) << "two planets name one sculpt file";
        run.History.Undo();
    };
    expectValuesOnly();
    run.Scene.AddComponentImmediate(planet, ECS::Disabled{});
    expectValuesOnly();
    run.Scene.RemoveComponentImmediate<ECS::Disabled>(planet);

    Editor::CommitComponentRemoval(run.Scene, &run.History, nullptr, planet, copied.TypeId, "Remove");
    const ECS::EntityHandle moved = run.Scene.CreateEntity();
    EXPECT_EQ(Paste(run, moved, copied), "");
    EXPECT_EQ(LayerGuid(run.Scene, moved), sculpt) << "the move lost the sculpt";
    expectValuesOnly();
    ASSERT_TRUE(run.Document.Save());
    EXPECT_EQ(LayerBytes(run.Scene, moved), bytes);

    run.History.Undo();
    run.History.Undo();
    EXPECT_EQ(LayerGuid(run.Scene, planet), sculpt);
    EXPECT_FALSE(run.Scene.HasComponent(moved, copied.TypeId));

    // The file is not one of the scene that is open now, so nobody knows here whether a planet names it.
    ASSERT_TRUE(run.Document.SaveAs(m_Copy));
    Editor::CommitComponentRemoval(run.Scene, &run.History, nullptr, planet, copied.TypeId, "Remove");
    expectValuesOnly();
}

// The scene of the copied component closed without a save, or its data file is gone.
TEST_F(SceneSaveAsPayloadTests, APasteWhoseGroundIsNotFoundBringsTheValuesAndSaysSo)
{
    EditorRun run;
    (void)MakeTerrain(run.Scene);
    const ECS::EntityHandle source = run.Scene.CreateEntity();
    Components::TerrainColorZone zone{};
    zone.ExtentX = 77.0f;
    zone.PayloadRef.Set(GUID::Generate());
    run.Scene.AddComponentImmediate(source, zone);
    Editor::PastedComponent copied{ECS::GetComponentTypeId<Components::TerrainColorZone>(), {}};
    ASSERT_TRUE(run.Scene.CaptureComponentBytes(source, copied.TypeId, copied.Bytes));

    const ECS::EntityHandle target = NewZoneEntity(run.Scene);
    const std::string notice = Paste(run, target, copied);
    EXPECT_NE(notice.find("ground was not found"), std::string::npos) << notice;
    const auto* pasted = run.Scene.GetComponent<Components::TerrainColorZone>(target);
    ASSERT_NE(pasted, nullptr);
    EXPECT_EQ(pasted->ExtentX, 77.0f);
    EXPECT_TRUE(pasted->PayloadRef.IsNull()) << "the modifier names a file that is not there";
}

// Version control left a pointer in place of the ground file, so the file is there and does not read.
TEST_F(SceneSaveAsPayloadTests, APastedModifierNeverReplacesAGroundFileThatDoesNotRead)
{
    SaveSculptedTerrain(m_Source);
    const std::vector<char> scene = ReadAllBytes(m_Source);
    const std::filesystem::path file = FilesUnder(Editor::SceneZonesFolderFor(m_Source)).begin()->first;
    const std::vector<char> ground = ReadAllBytes(file);
    const std::string pointer = "version https://git-lfs.github.com/spec/v1\nsize 12345\n";
    const auto write = [](const std::filesystem::path& target, const auto& bytes)
    { std::ofstream(target, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size())); };
    for (const bool isMoved : {false, true})
    {
        SCOPED_TRACE(isMoved ? "Copy, Remove Component and Paste" : "Copy and Paste");
        write(m_Source, scene);
        write(file, pointer);
        EditorRun run;
        Editor::EditorChangeNotifications notifications;
        ASSERT_TRUE(run.Document.OpenSceneReplace(m_Source));
        const ECS::EntityHandle zone = Only<Components::TerrainSculptZone>(run.Scene);
        const GUID original = ZoneGuid(run.Scene, zone);
        const Editor::PastedComponent copied = CopySculpt(run.Scene, zone);
        if (isMoved)
            RemoveSculpt(run.Scene, run.History, zone);
        const ECS::EntityHandle pasted = NewZoneEntity(run.Scene);
        const std::string notice = Paste(run, pasted, copied);
        EXPECT_EQ(notice.find("cannot be read") != std::string::npos, !isMoved) << notice;
        EXPECT_EQ(ZoneGuid(run.Scene, pasted).IsNull(), !isMoved);

        // The moved modifier names the file, so it takes no stroke. The copy has no ground and starts a new one.
        const ECS::EntityHandle terrain = Only<Components::Terrain>(run.Scene);
        UpdateWorldPoses(run.Scene, terrain);
        {
            Editor::SceneTools::TerrainBrushSettings settings;
            Editor::SceneTools::TerrainHandZoneStroke stroke(run.Scene, TerrainService::Get(), &run.History,
                                                             &notifications);
            const std::vector<ECS::EntityHandle> selection{pasted};
            EXPECT_EQ(stroke.Begin(terrain, selection, Mathematics::WorldPosition{}, settings, 0.25f), !isMoved);
            stroke.End(settings);
        }
        EXPECT_EQ(TerrainService::Get().AnyZonePayloadNeedsSave(), !isMoved);
        ASSERT_TRUE(run.Document.Save());
        EXPECT_EQ(ReadAllBytes(file), std::vector<char>(pointer.begin(), pointer.end()));

        // Version control gets the content, and the next stroke on the moved modifier is on that ground.
        write(file, ground);
        if (isMoved)
        {
            ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, pasted));
            EXPECT_EQ(ZoneGuid(run.Scene, pasted), original) << "the stroke goes to the same file";
        }
    }
}

// The strokes give the duplicate data of its own. After the undo no zone names that data, with a save before it or not.
TEST_F(SceneSaveAsPayloadTests, ASaveAfterTheUndoOfTheStrokesOnADuplicateLeavesNothingUnsaved)
{
    for (const bool savesBetween : {false, true})
    {
        SCOPED_TRACE(savesBetween ? "a save between the strokes" : "no save between the strokes");
        TerrainService::Shutdown();
        TerrainService::Initialize();
        AutosavedEditor editor;
        Editor::SceneDocumentManager& document = *editor.Controller.GetDocument();
        const ECS::EntityHandle original = MakeSculptedTerrain(editor.Scene);
        const ECS::EntityHandle copy = Editor::DuplicateEntitySubtreeRoots(editor.Scene, {original}).NewRoots.at(0);
        ASSERT_TRUE(document.SaveAs(m_Source));
        ASSERT_FALSE(editor.Controller.ClosingLosesWork()) << "strokes of an earlier pass are left";
        ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(editor.History, editor.Notifications, editor.Scene, copy));
        EXPECT_TRUE(editor.Controller.IsSceneDirty());
        if (savesBetween)
        {
            ASSERT_TRUE(document.Save());
            ASSERT_NO_FATAL_FAILURE(Brush(editor.History, editor.Notifications, editor.Scene, copy));
            editor.Scene.AddComponentImmediate(copy, ECS::Disabled{});
            document.MarkClean();
            EXPECT_TRUE(editor.Controller.IsSceneDirty()) << "the strokes on a zone that is switched off do not count";
            editor.History.Undo();
        }
        editor.History.Undo();
        ASSERT_EQ(ZoneGuid(editor.Scene, copy), ZoneGuid(editor.Scene, original));
        ASSERT_TRUE(document.Save());
        EXPECT_FALSE(editor.Controller.IsSceneDirty()) << "a save cannot take the mark away";
        EXPECT_FALSE(editor.Controller.ClosingLosesWork()) << "each close asks about strokes that were undone";
        editor.Controller.SetPlayModeProbe([]() { return true; });
        EXPECT_FALSE(editor.Controller.IsSceneDirty()) << "Play marks the scene for strokes that were undone";
        editor.Controller.SetPlayModeProbe({});

        editor.History.Redo();
        editor.History.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
            "Delete terrain", &editor.Scene, nullptr, std::vector<ECS::EntityHandle>{copy}));
        ASSERT_TRUE(document.Save());
        EXPECT_TRUE(editor.Controller.ClosingLosesWork()) << "the redo brought the strokes back";
        editor.Controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
    }
}

// The undo of a stroke that made its zone, and of the step that made its planet. A save between the strokes gives their
// data a file.
TEST_F(SceneSaveAsPayloadTests, TheUndoOfEachStrokeAndOfItsTerrainLeavesNothingToAskAbout)
{
    for (const bool isPlanet : {false, true})
    {
        for (const bool savesBetween : {false, true})
        {
            SCOPED_TRACE(isPlanet ? "planet" : "zone");
            SCOPED_TRACE(savesBetween ? "a save between the strokes" : "no save between the strokes");
            TerrainService::Shutdown();
            TerrainService::Initialize();
            AutosavedEditor editor;
            Editor::SceneDocumentManager& document = *editor.Controller.GetDocument();
            const ECS::EntityHandle flat = MakeTerrain(editor.Scene);
            ASSERT_TRUE(document.SaveAs(m_Source));
            std::vector<std::uint8_t> before = editor.Scene.SerializeWorld();
            const ECS::EntityHandle planet = isPlanet ? MakePlanet(editor.Scene) : ECS::EntityHandle{};
            if (isPlanet)
            {
                editor.History.CommitAlreadyApplied(std::make_unique<Editor::WorldSnapshotCommand>(
                    "Create Planet", &editor.Scene, nullptr, std::move(before), editor.Scene.SerializeWorld()));
                RecordedDab(editor.History, editor.Scene, planet, {0.2f, 1.0f, 0.1f}, 2.0f);
            }
            else
                ASSERT_NO_FATAL_FAILURE(BrushANewZone(editor.History, editor.Notifications, editor.Scene, flat));
            if (savesBetween)
                ASSERT_TRUE(document.Save());
            if (isPlanet)
                RecordedDab(editor.History, editor.Scene, planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
            else
                ASSERT_NO_FATAL_FAILURE(Brush(editor.History, editor.Notifications, editor.Scene,
                                              SculptZones(editor.Scene).at(0)));

            while (editor.History.CanUndo())
                editor.History.Undo();
            ASSERT_TRUE(SculptZones(editor.Scene).empty());
            ASSERT_FALSE(isPlanet && editor.Scene.HasComponent<Components::Terrain>(planet));
            ASSERT_TRUE(document.Save());
            EXPECT_FALSE(editor.Controller.IsSceneDirty());
            EXPECT_FALSE(editor.Controller.ClosingLosesWork()) << "each close asks about strokes that were undone";
            editor.Controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
        }
    }
}

// An undo can still bring the terrain and its strokes back, so whatever closes the scene asks, also after a save.
TEST_F(SceneSaveAsPayloadTests, AnOpenAndAQuitAskAboutStrokesOnTerrainThatIsNoLongerInTheScene)
{
    enum class Gone { Deleted, DeletedAndSaved, OtherDataAndSaved, PlanetDeletedAndSaved };
    for (const Gone gone : {Gone::Deleted, Gone::DeletedAndSaved, Gone::OtherDataAndSaved, Gone::PlanetDeletedAndSaved})
    {
        SCOPED_TRACE(static_cast<int>(gone));
        TerrainService::Shutdown();
        TerrainService::Initialize();
        AutosavedEditor editor;
        Editor::SceneDocumentManager& document = *editor.Controller.GetDocument();
        ASSERT_TRUE(document.SaveAs(m_Copy));
        const bool isPlanet = gone == Gone::PlanetDeletedAndSaved;
        const ECS::EntityHandle terrain =
            isPlanet ? MakeSculptedPlanet(editor.Scene) : MakeSculptedTerrain(editor.Scene);
        ASSERT_TRUE(document.SaveAs(m_Source));
        if (isPlanet)
            Dab(terrain, {-0.3f, 1.0f, 0.4f}, 1.5f);
        else
            ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(editor.History, editor.Notifications, editor.Scene, terrain));
        if (gone == Gone::OtherDataAndSaved)
        {
            Components::TerrainSculptZone zone = *editor.Scene.GetComponent<Components::TerrainSculptZone>(terrain);
            zone.PayloadRef.Set(GUID::Null());
            editor.Scene.AddComponentImmediate(terrain, zone);
            document.MarkDirty();
        }
        else
        {
            editor.History.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
                "Delete terrain", &editor.Scene, nullptr, std::vector<ECS::EntityHandle>{terrain}));
            document.MarkDirty();
        }
        if (gone != Gone::Deleted)
        {
            ASSERT_TRUE(document.Save());
            EXPECT_FALSE(editor.Controller.IsSceneDirty()) << "a save cannot take the mark away";
        }

        int quits = 0;
        editor.Controller.PromptSaveBefore("quitting", [&quits](bool) { ++quits; }, {});
        ASSERT_EQ(quits, 0) << "the strokes go without a question";
        ASSERT_TRUE(editor.Controller.RespondToActiveModal("cancel", nullptr));

        editor.Controller.RequestOpenScene(m_Copy, /*additive*/ false);
        editor.Controller.Update(nullptr);
        ASSERT_EQ(editor.Controller.GetActiveModalKind(), "saveChanges") << "the strokes go without a question";
        const auto* message = dynamic_cast<const Label*>(editor.Root.FindById("scene-save-changes-message"_sid));
        ASSERT_NE(message, nullptr);
        EXPECT_NE(message->GetText().find("a save does not keep them"), std::string::npos) << message->GetText();

        ASSERT_TRUE(editor.Controller.RespondToActiveModal("save", nullptr));
        editor.Controller.Update(nullptr);
        EXPECT_EQ(document.GetScenePath(), m_Copy) << "the question that the person answered came again";
        EXPECT_FALSE(editor.Controller.ClosingLosesWork());
        editor.Controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
    }
}

// An added scene closes nothing, so the undo that brings the terrain back is still there after it.
TEST_F(SceneSaveAsPayloadTests, AnAddedSceneAsksNothingAboutStrokesOnRemovedTerrain)
{
    AutosavedEditor editor;
    Editor::SceneDocumentManager& document = *editor.Controller.GetDocument();
    ASSERT_TRUE(document.SaveAs(m_Copy));
    const ECS::EntityHandle terrain = MakeSculptedTerrain(editor.Scene);
    ASSERT_TRUE(document.SaveAs(m_Source));
    ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(editor.History, editor.Notifications, editor.Scene, terrain));
    editor.History.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
        "Delete terrain", &editor.Scene, nullptr, std::vector<ECS::EntityHandle>{terrain}));
    document.MarkDirty();
    ASSERT_TRUE(document.Save());

    editor.Controller.RequestOpenScene(m_Copy, /*additive*/ true);
    editor.Controller.Update(nullptr);
    EXPECT_EQ(editor.Controller.GetActiveModalKind(), "") << "the question names a loss that does not come";
    EXPECT_TRUE(TerrainService::Get().HoldsStrokesWithoutTerrain(editor.Scene)) << "an undo finds no strokes";

    document.MarkDirty();
    editor.Controller.RequestOpenScene(m_Copy, /*additive*/ true);
    editor.Controller.Update(nullptr);
    ASSERT_EQ(editor.Controller.GetActiveModalKind(), "saveChanges");
    const auto* message = dynamic_cast<const Label*>(editor.Root.FindById("scene-save-changes-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetText().find("no longer in the scene"), std::string::npos) << message->GetText();
    ASSERT_TRUE(editor.Controller.RespondToActiveModal("cancel", nullptr));
    editor.Controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
}

// The autosave holds strokes on a terrain that the person removes after it. Don't Save ends them in memory and on disk.
TEST_F(SceneSaveAsPayloadTests, DiscardedStrokesOnRemovedTerrainComeBackInNoScene)
{
    for (const bool isPlanet : {false, true})
    {
        SCOPED_TRACE(isPlanet);
        TerrainService::Shutdown();
        TerrainService::Initialize();
        AutosavedEditor editor;
        Editor::SceneDocumentManager& document = *editor.Controller.GetDocument();
        ASSERT_TRUE(document.SaveAs(m_Copy));
        const ECS::EntityHandle terrain =
            isPlanet ? MakeSculptedPlanet(editor.Scene) : MakeSculptedTerrain(editor.Scene);
        ASSERT_TRUE(document.SaveAs(m_Source));
        if (isPlanet)
            Dab(terrain, {-0.3f, 1.0f, 0.4f}, 1.5f);
        else
            ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(editor.History, editor.Notifications, editor.Scene, terrain));
        editor.Controller.TickAutoSave(kOneAutoSaveTickSeconds, false);
        ASSERT_TRUE(Editor::ScanForSceneRecovery(m_Source).RecoveryPending()) << "the autosave has no strokes";
        editor.History.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
            "Delete terrain", &editor.Scene, nullptr, std::vector<ECS::EntityHandle>{terrain}));
        document.MarkDirty();

        for (const std::filesystem::path& scene : {m_Copy, m_Source})
        {
            editor.Controller.RequestOpenScene(scene, /*additive*/ false);
            editor.Controller.Update(nullptr);
            if (scene == m_Copy)
            {
                ASSERT_TRUE(editor.Controller.RespondToActiveModal("dontSave", nullptr));
                editor.Controller.Update(nullptr);
            }
            EXPECT_EQ(editor.Controller.GetActiveModalKind(), "") << "a scene offers the strokes again";
            EXPECT_EQ(document.GetScenePath(), scene);
            EXPECT_FALSE(editor.Controller.ClosingLosesWork());
            editor.Controller.TickAutoSave(kOneAutoSaveTickSeconds, false);
            EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Source).RecoveryPending());
            EXPECT_FALSE(Editor::ScanForSceneRecovery(m_Copy).RecoveryPending());
        }
        editor.Controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
    }
}

TEST_F(SceneSaveAsPayloadTests, StrokesOnASubscenesTerrainCountUntilASaveWritesThem)
{
    EditorRun run;
    Editor::EditorChangeNotifications notifications;
    const std::filesystem::path part = m_Dir / "Part.scene";
    SaveSculptedTerrain(m_Source);
    SaveSculptedTerrain(part);
    const SceneAndPartZones zones = OpenWithSubscene(run, part);
    ASSERT_NE(ZoneGuid(run.Scene, zones.Own), ZoneGuid(run.Scene, zones.OfPart));
    EXPECT_FALSE(Editor::AnyZoneNeedsSave(run.Scene, TerrainService::Get()));
    ASSERT_NO_FATAL_FAILURE(Brush(run.History, notifications, run.Scene, zones.OfPart));
    EXPECT_TRUE(Editor::AnyZoneNeedsSave(run.Scene, TerrainService::Get())) << "a quit would ask nothing";
    ASSERT_TRUE(run.Document.Save());
    EXPECT_FALSE(Editor::AnyZoneNeedsSave(run.Scene, TerrainService::Get()));
}

TEST_F(SceneSaveAsPayloadTests, StrokesOnADeletedTerrainAreUnsavedAgainAfterTheUndo)
{
    {
        AutosavedEditor editor;
        Editor::SceneDocumentManager& document = *editor.Controller.GetDocument();
        const ECS::EntityHandle zone = MakeSculptedTerrain(editor.Scene);
        ASSERT_TRUE(document.SaveAs(m_Source));
        ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(editor.History, editor.Notifications, editor.Scene, zone));
        editor.History.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
            "Delete terrain", &editor.Scene, nullptr, std::vector<ECS::EntityHandle>{zone}));
        ASSERT_TRUE(document.Save());
        EXPECT_FALSE(editor.Controller.IsSceneDirty()) << "a save cannot take the mark away";

        editor.History.Undo();
        EXPECT_TRUE(editor.Controller.IsSceneDirty()) << "a quit would lose the strokes without a question";
        ASSERT_TRUE(document.Save());
        EXPECT_FALSE(editor.Controller.IsSceneDirty());
        editor.Controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
    }
    const std::vector<SavedZone> zones = ReadSavedZones(m_Source);
    ASSERT_EQ(zones.size(), 1u);
    EXPECT_NE(zones.front().Heights, std::vector<float32>(64, 2.0f)) << "the strokes are lost";
}

// Stop brings the terrain back with its strokes, and no save runs before that.
TEST_F(SceneSaveAsPayloadTests, InPlayStrokesOnATerrainThatTheGameDestroysStayUnsaved)
{
    AutosavedEditor editor;
    Editor::SceneDocumentManager& document = *editor.Controller.GetDocument();
    const ECS::EntityHandle zone = MakeSculptedTerrain(editor.Scene);
    ASSERT_TRUE(document.SaveAs(m_Source));
    ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(editor.History, editor.Notifications, editor.Scene, zone));
    editor.Controller.SetPlayModeProbe([]() { return true; });
    document.MarkClean();
    editor.Scene.DestroyEntityImmediate(zone);
    EXPECT_TRUE(editor.Controller.IsSceneDirty()) << "a quit in Play would lose the strokes without a question";
    editor.Controller.PromptSaveBefore("quitting", [](bool) {}, {});
    const auto* message = dynamic_cast<const Label*>(editor.Root.FindById("scene-save-changes-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->GetText().find("no longer in the scene"), std::string::npos) << message->GetText();
    ASSERT_TRUE(editor.Controller.RespondToActiveModal("cancel", nullptr));
    editor.Controller.SetPlayModeProbe({});
    editor.Controller.ShutdownForQuit(/*unsavedChangesDiscarded*/ true);
}

TEST_F(SceneSaveAsPayloadTests, TheUndoOfAStrokedDuplicateLeavesTheFileOfTheOriginal)
{
    FileBytes data;
    {
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        const ECS::EntityHandle original = MakeSculptedTerrain(world);
        ASSERT_TRUE(doc.SaveAs(m_Source));
        data = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
        const ECS::EntityHandle copy = Editor::DuplicateEntitySubtreeRoots(world, {original}).NewRoots.at(0);
        Editor::EditorChangeNotifications notifications;
        Editor::UndoRedoService history;
        BrushOverTheEdge(history, notifications, world, copy);
        ASSERT_TRUE(doc.Save());
        ExpectUnchanged(data);

        history.Undo();
        world.DestroyEntityImmediate(copy); // what the undo of a duplicate does
        ASSERT_TRUE(doc.Save());
    }
    ExpectUnchanged(data);
    const std::vector<SavedZone> zones = ReadSavedZones(m_Source);
    ASSERT_EQ(zones.size(), 1u);
    EXPECT_EQ(zones[0].ExtentX, 16.0f);
    EXPECT_EQ(zones[0].Heights, std::vector<float32>(64, 2.0f));
}

// The scene on the disk already has two zones that name one file, as a duplicate leaves them.
TEST_F(SceneSaveAsPayloadTests, AStrokeOnOneOfTwoSavedZonesWithOneFileGivesItAFileOfItsOwnAlsoInASaveAs)
{
    {
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        const ECS::EntityHandle original = MakeSculptedTerrain(world);
        Editor::DuplicateEntitySubtreeRoots(world, {original});
        ASSERT_TRUE(doc.SaveAs(m_Source));
    }
    const FileBytes data = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
    ASSERT_EQ(data.size(), 1u) << "the two zones do not name one file";
    FileBytes saved;
    {
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        ASSERT_TRUE(doc.OpenSceneReplace(m_Source));
        const std::vector<ECS::EntityHandle> zones = SculptZones(world);
        ASSERT_EQ(zones.size(), 2u);
        ASSERT_EQ(ZoneGuid(world, zones[0]), ZoneGuid(world, zones[1]));
        Editor::EditorChangeNotifications notifications;
        Editor::UndoRedoService history;
        BrushOverTheEdge(history, notifications, world, zones[0]);
        ASSERT_TRUE(doc.Save());
        ExpectUnchanged(data);
        saved = FilesUnder(Editor::SceneZonesFolderFor(m_Source));
        EXPECT_EQ(saved.size(), 2u);
        ASSERT_TRUE(doc.SaveAs(m_Copy));
    }
    EXPECT_EQ(FilesUnder(Editor::SceneZonesFolderFor(m_Source)), saved) << "the Save As changed the first scene";
    for (const std::filesystem::path& scene : {m_Source, m_Copy})
    {
        SCOPED_TRACE(PathToUtf8(scene.filename()));
        const std::vector<SavedZone> zones = ReadSavedZones(scene);
        ASSERT_EQ(zones.size(), 2u);
        EXPECT_EQ(zones[0].ExtentX, 16.0f);
        EXPECT_EQ(zones[0].Heights, std::vector<float32>(64, 2.0f)) << "the stroke changed the other zone";
        EXPECT_GT(zones[1].ExtentX, 16.0f);
        EXPECT_NE(zones[1].Heights.size(), zones[0].Heights.size());
        for (const SavedZone& zone : zones)
            EXPECT_TRUE(IsInFolder(zone.File, Editor::SceneZonesFolderFor(scene))) << PathToUtf8(zone.File);
    }
}

// Both zones show the stroke, because they name one file. The Save As gives the zone of the open scene its own file, and
// the subscene's file takes the stroke too: the subscene shows it at the next open.
TEST_F(SceneSaveAsPayloadTests, ASaveAsWritesAStrokeOnASubscenesZoneIntoTheFileThatTheSubsceneNames)
{
    SceneAndPartZones zones;
    std::filesystem::path ownFile;
    {
        EditorRun run;
        zones = OpenWithItsCopyAsSubscene(run);
        RecordedStroke(run.History, run.Scene, zones.OfPart, 9.0f);
        ASSERT_TRUE(run.Document.SaveAs(m_Copy));
        EXPECT_EQ(FileOf(ZoneGuid(run.Scene, zones.OfPart)), zones.File) << "the save gave the zone another file";
        ownFile = FileOf(ZoneGuid(run.Scene, zones.Own));
        EXPECT_FALSE(TerrainService::Get().AnyZonePayloadNeedsSave());
    }
    const std::map<std::filesystem::path, float32> ground{{zones.File, 9.0f}, {ownFile, 9.0f}};
    EXPECT_EQ(ground.size(), 2u);
    EXPECT_EQ(SavedGround(m_Copy), ground);
}

// After the Save As, the autosave and the save write a stroke on the subscene's zone for the file that the subscene
// names. The zone of the open scene keeps the ground of its own file.
TEST_F(SceneSaveAsPayloadTests, AStrokeOnASubscenesZoneAfterASaveAsStaysOutOfTheOpenScenesFile)
{
    SceneAndPartZones zones;
    std::filesystem::path ownFile;
    std::size_t files = 0;
    {
        EditorRun run;
        zones = OpenWithItsCopyAsSubscene(run);
        const GUID payload = ZoneGuid(run.Scene, zones.OfPart);
        ASSERT_TRUE(run.Document.SaveAs(m_Copy));
        ownFile = FileOf(ZoneGuid(run.Scene, zones.Own));
        files = FilesUnder(m_Dir).size();

        RecordedStroke(run.History, run.Scene, zones.OfPart, 9.0f);
        ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
        EXPECT_EQ(Editor::ScanForSceneRecovery(m_Copy).StagedPayloads,
                  std::vector<std::filesystem::path>{Editor::StagedZonePayloadPathFor(m_Copy, payload, zones.File)});
        ASSERT_TRUE(run.Document.Save());
    }
    EXPECT_EQ(FilesUnder(m_Dir).size(), files) << "the save made a file that no scene names";
    const std::map<std::filesystem::path, float32> ground{{zones.File, 9.0f}, {ownFile, 2.0f}};
    EXPECT_EQ(SavedGround(m_Copy), ground);
}

// An undo takes back a saved stroke on the subscene's zone, and the next one brings back the reference that the zone of
// the open scene had before the Save As. That zone gets its own file again, and the undone stroke stays unsaved.
TEST_F(SceneSaveAsPayloadTests, AnUndoPastASaveAsLeavesTheZoneOfASubsceneItsFile)
{
    SceneAndPartZones zones;
    std::filesystem::path ownFile;
    {
        EditorRun run;
        zones = OpenWithItsCopyAsSubscene(run);
        ASSERT_TRUE(Editor::CommitEntityComponentsEdit(run.Scene, zones.Own, &run.History, nullptr, "Edit Falloff", [&] {
            Components::TerrainSculptZone edited = *run.Scene.GetComponent<Components::TerrainSculptZone>(zones.Own);
            edited.Falloff = 8.0f;
            run.Scene.AddComponentImmediate(zones.Own, edited);
            return true;
        }));
        ASSERT_TRUE(run.Document.SaveAs(m_Copy));
        const GUID ownPayload = ZoneGuid(run.Scene, zones.Own);
        ownFile = FileOf(ownPayload);
        RecordedStroke(run.History, run.Scene, zones.OfPart, 9.0f);
        ASSERT_TRUE(run.Document.Save());

        run.History.Undo();
        run.History.Undo();

        ASSERT_EQ(run.Scene.GetComponent<Components::TerrainSculptZone>(zones.Own)->Falloff, 4.0f);
        EXPECT_EQ(ZoneGuid(run.Scene, zones.Own), ownPayload);
        EXPECT_EQ(FileOf(ZoneGuid(run.Scene, zones.OfPart)), zones.File);
        const TerrainZonePayload* own = TerrainService::Get().GetZonePayload(ownPayload);
        EXPECT_FALSE(own && own->NeedsSave) << "the zone of the open scene took the texels of the subscene's zone";
        ASSERT_TRUE(run.Document.Save());
    }
    const std::map<std::filesystem::path, float32> ground{{zones.File, 2.0f}, {ownFile, 2.0f}};
    EXPECT_EQ(SavedGround(m_Copy), ground);
}

// The first brush stroke on the zone of the open scene gives it its own copy of the shared data. The subscene's file
// keeps its bytes, and the Save As makes one data file: that of the painted zone.
TEST_F(SceneSaveAsPayloadTests, AStrokeOnTheOpenScenesZoneLeavesTheFileOfTheSubscene)
{
    Editor::EditorChangeNotifications notifications;
    EditorRun run;
    const SceneAndPartZones zones = OpenWithItsCopyAsSubscene(run);
    const std::vector<char> saved = ReadAllBytes(zones.File);

    ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, zones.Own));
    ASSERT_TRUE(run.Document.SaveAs(m_Copy));

    EXPECT_TRUE(ReadAllBytes(zones.File) == saved) << "the stroke changed the subscene's ground";
    EXPECT_EQ(FileOf(ZoneGuid(run.Scene, zones.OfPart)), zones.File) << "the save gave the zone another file";
    EXPECT_EQ(FilesUnder(Editor::SceneZonesFolderFor(m_Copy)).size(), 1u) << "the save made a file that no scene names";
}

TEST_F(SceneSaveAsPayloadTests, AnUndoPastASaveAsTakesAStrokeOnTheSubsceneFromBothScenes)
{
    ExpectTheGroundOfEachSceneAfterAnUndo(/*saveAs*/ true, /*redo*/ false);
}

TEST_F(SceneSaveAsPayloadTests, ARedoPastASaveAsGivesAStrokeOnTheSubsceneToTheSubsceneOnly)
{
    ExpectTheGroundOfEachSceneAfterAnUndo(/*saveAs*/ true, /*redo*/ true);
}

TEST_F(SceneSaveAsPayloadTests, ARedoOfAStrokeOnTheSubsceneGivesTheOpenSceneItsCopyAgain)
{
    ExpectTheGroundOfEachSceneAfterAnUndo(/*saveAs*/ false, /*redo*/ true);
}

TEST_F(SceneSaveAsPayloadTests, AStrokeOnASubscenesZoneWithAFileOfItsOwnMakesNoFileForTheOpenScene)
{
    const std::filesystem::path part = m_Dir / "Part.scene";
    SaveSculptedTerrain(m_Source);
    SaveSculptedTerrain(part);
    Editor::EditorChangeNotifications notifications;
    EditorRun run;
    const SceneAndPartZones zones = OpenWithSubscene(run, part);
    const GUID own = ZoneGuid(run.Scene, zones.Own);
    ASSERT_NE(FileOf(own), zones.File);
    const std::size_t files = FilesUnder(m_Dir).size();
    const std::vector<char> ground = ReadAllBytes(FileOf(own));

    ASSERT_NO_FATAL_FAILURE(Brush(run.History, notifications, run.Scene, zones.OfPart));
    ASSERT_TRUE(run.Document.Save());

    EXPECT_EQ(ZoneGuid(run.Scene, zones.Own), own);
    EXPECT_EQ(FilesUnder(m_Dir).size(), files);
    EXPECT_TRUE(ReadAllBytes(FileOf(own)) == ground);
}

// The lines in the log about sculpt files with unsaved strokes that another scene uses too.
class SharedSculptLineTests : public SceneSaveAsPayloadTests
{
protected:
    static constexpr std::string_view kWhatASaveDoes = "A save of your strokes on it changes the terrain there too.";

    // Writes a scene or prefab file of the project that no editor opens.
    std::filesystem::path AddFile(const char* name, std::string_view text) const
    {
        const std::filesystem::path file = m_AssetRootDir / name;
        std::filesystem::create_directories(m_AssetRootDir);
        std::ofstream(file, std::ios::binary) << text;
        EXPECT_TRUE(Registry().RegisterAssetByPath(file).IsOk());
        return file;
    }

    // Another scene of the project with everything that `scene` has, so it names the same sculpt files.
    std::filesystem::path AddCopy(const std::filesystem::path& scene, const char* name) const
    {
        const std::vector<char> bytes = ReadAllBytes(scene);
        return AddFile(name, {bytes.data(), bytes.size()});
    }

    // Saves the open scene of the editor as `name`.
    std::filesystem::path SaveOpenScene(const char* name)
    {
        std::filesystem::path scene = m_AssetRootDir / name;
        Editor::SceneDocumentManager& document = *m_Editor.Controller.GetDocument();
        EXPECT_TRUE(document.SaveAs(scene)) << document.GetLastSaveFailure().value_or("");
        EXPECT_TRUE(Registry().RegisterAssetByPath(scene).IsOk());
        return scene;
    }

    static std::string NameOf(const GUID& sculpt) { return PathToUtf8(FileOf(sculpt).filename()); }

    // A terrain modifier with unsaved ground, named as a person names it.
    ECS::EntityHandle MakeNamedZone(const char* name, float32 fill)
    {
        const ECS::EntityHandle zone = MakeDirtyZone(m_Editor.Scene, fill);
        m_Editor.Name(zone, name);
        return zone;
    }

    // The end of a line about the file `sculpt` of the object `owner`.
    static std::string EndOfLine(const GUID& sculpt) { return std::format("{}). {}", NameOf(sculpt), kWhatASaveDoes); }

    // Runs frames of the editor until it has a line about the file of `sculpt`. One search runs at a time, so each sculpt
    // that had its strokes before has its answer then too.
    void WaitForLineAbout(const GUID& sculpt, std::size_t lines = 1)
    {
        const std::string name = NameOf(sculpt);
        ASSERT_TRUE(Tests::HoldsBeforeHangGuard(
            [&]
            {
                m_Editor.Controller.Update(nullptr);
                Logger::Log::Flush();
                return TestLog::CountLinesContaining(m_Lines, name) >= lines;
            }));
    }

    std::vector<std::string> m_Lines;
    TestLog::ScopedEngineLogCapture m_Capture{&m_Lines, Logger::LogLevel::Warning};
    AutosavedEditor m_Editor;
};

// One line while the project is open, also when the scene opens again.
TEST_F(SharedSculptLineTests, TheFirstStrokeOnASculptNamesTheOtherSceneOnce)
{
    const ECS::EntityHandle hill = MakeNamedZone("Hill", 1.0f);
    const ECS::EntityHandle lake = MakeNamedZone("Lake", 2.0f);
    const std::filesystem::path house = SaveOpenScene("House.scene");
    AddCopy(house, "Barn.scene");
    const GUID hillSculpt = ZoneGuid(m_Editor.Scene, hill);
    const GUID lakeSculpt = ZoneGuid(m_Editor.Scene, lake);

    Stroke(hillSculpt, 3.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(hillSculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, "Barn.scene also uses \"Hill\" ("), 1u)
        << TestLog::FirstLineContaining(m_Lines, NameOf(hillSculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, EndOfLine(hillSculpt)), 1u);

    Stroke(hillSculpt, 4.0f);
    m_Editor.Controller.Update(nullptr);
    ASSERT_TRUE(m_Editor.Controller.GetDocument()->OpenSceneReplace(house));
    Stroke(hillSculpt, 5.0f);
    m_Editor.Controller.Update(nullptr);
    Stroke(lakeSculpt, 3.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(lakeSculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, NameOf(hillSculpt)), 1u);
}

// The line names a prefab as well as a scene, and three files at most.
TEST_F(SharedSculptLineTests, TheLineNamesThreeFilesAndCountsTheOthers)
{
    const ECS::EntityHandle zone = MakeNamedZone("Hill", 1.0f);
    const std::filesystem::path house = SaveOpenScene("House.scene");
    for (const char* copy : {"Mill.scene", "Barn.scene", "Farm.scene", "Yard.scene"})
        AddCopy(house, copy);
    const GUID sculpt = ZoneGuid(m_Editor.Scene, zone);
    AddFile("Dock.prefab",
            "[prefab version=1]\n[entity id=\"root\"]\nTerrainSculptZone.payload = \"" + sculpt.ToString() + "\"\n");

    Stroke(sculpt, 3.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(sculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(
                  m_Lines, "Barn.scene, Dock.prefab, Farm.scene and 2 more also use \"Hill\" ("),
              1u)
        << TestLog::FirstLineContaining(m_Lines, NameOf(sculpt));
}

// The file of a sculpt can lie in the zones folder of the other scene. A save writes it there.
TEST_F(SharedSculptLineTests, OnlyASculptThatAnotherSceneUsesGivesALine)
{
    GUID barnSculpt;
    {
        EditorRun barn;
        const ECS::EntityHandle zone = MakeDirtyZone(barn.Scene, 1.0f);
        ASSERT_TRUE(barn.Document.SaveAs(m_AssetRootDir / "Barn.scene"));
        barnSculpt = ZoneGuid(barn.Scene, zone);
    }
    ASSERT_TRUE(Registry().RegisterAssetByPath(m_AssetRootDir / "Barn.scene").IsOk());
    const ECS::EntityHandle own = MakeDirtyZone(m_Editor.Scene, 2.0f);
    const ECS::EntityHandle shared = MakeDirtyZone(m_Editor.Scene, 2.0f);
    m_Editor.Scene.GetComponentForWrite<Components::TerrainSculptZone>(shared)->PayloadRef.Set(barnSculpt);
    SaveOpenScene("House.scene");
    ASSERT_EQ(ZoneGuid(m_Editor.Scene, shared), barnSculpt);
    const GUID ownSculpt = ZoneGuid(m_Editor.Scene, own);

    Stroke(ownSculpt, 3.0f);
    m_Editor.Controller.Update(nullptr);
    Stroke(barnSculpt, 3.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(barnSculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, NameOf(ownSculpt)), 0u);
}

TEST_F(SharedSculptLineTests, AStrokeOnTheSculptOfAPlanetNamesTheOtherScene)
{
    const ECS::EntityHandle planet = MakeSculptedPlanet(m_Editor.Scene);
    m_Editor.Name(planet, "Moon");
    AddCopy(SaveOpenScene("House.scene"), "Barn.scene");
    const GUID sculpt = LayerGuid(m_Editor.Scene, planet);

    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(sculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, "Barn.scene also uses \"Moon\" ("), 1u);
}

// Two planets of the open scene name one sculpt file. The save gives the planet with the strokes a file of its own, so
// the other scene keeps its terrain.
TEST_F(SharedSculptLineTests, AStrokeThatTheSaveWritesIntoANewFileGivesNoLine)
{
    const ECS::EntityHandle planet = MakeSculptedPlanet(m_Editor.Scene);
    const ECS::EntityHandle zone = MakeDirtyZone(m_Editor.Scene, 1.0f);
    AddCopy(SaveOpenScene("House.scene"), "Barn.scene");
    const GUID planetSculpt = LayerGuid(m_Editor.Scene, planet);
    const GUID zoneSculpt = ZoneGuid(m_Editor.Scene, zone);
    CopyPlanet(m_Editor.Scene, planet, 2100.0f);

    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    m_Editor.Controller.Update(nullptr);
    Stroke(zoneSculpt, 3.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(zoneSculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, NameOf(planetSculpt)), 0u);
    const std::vector<char> before = LayerBytes(m_Editor.Scene, planet);
    ASSERT_TRUE(m_Editor.Controller.GetDocument()->Save());
    EXPECT_NE(LayerGuid(m_Editor.Scene, planet), planetSculpt);
    EXPECT_EQ(ReadAllBytes(FileOf(planetSculpt)), before);
}

// The strokes on the terrain of a subscene change that scene.
TEST_F(SharedSculptLineTests, AStrokeOnTheTerrainOfASubsceneNamesTheSubscene)
{
    GUID sculpt;
    {
        EditorRun yard;
        const ECS::EntityHandle zone = MakeDirtyZone(yard.Scene, 1.0f);
        ASSERT_TRUE(yard.Document.SaveAs(m_AssetRootDir / "Yard.scene"));
        sculpt = ZoneGuid(yard.Scene, zone);
    }
    ASSERT_TRUE(Registry().RegisterAssetByPath(m_AssetRootDir / "Yard.scene").IsOk());
    const std::filesystem::path outer = m_AssetRootDir / "House.scene";
    WriteSceneWithSubscenes(outer, {m_AssetRootDir / "Yard.scene"});
    ASSERT_TRUE(m_Editor.Controller.GetDocument()->OpenSceneReplace(outer));

    Stroke(sculpt, 3.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(sculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, "Yard.scene also uses "), 1u);
}

// The answer of a search can come when another scene is open. The strokes that it is about are gone then.
TEST_F(SharedSculptLineTests, AnAnswerForASceneThatIsClosedGivesNoLine)
{
    const ECS::EntityHandle hill = MakeDirtyZone(m_Editor.Scene, 1.0f);
    const ECS::EntityHandle lake = MakeDirtyZone(m_Editor.Scene, 2.0f);
    const std::filesystem::path barn = AddCopy(SaveOpenScene("House.scene"), "Barn.scene");
    const GUID hillSculpt = ZoneGuid(m_Editor.Scene, hill);
    const GUID lakeSculpt = ZoneGuid(m_Editor.Scene, lake);

    Stroke(hillSculpt, 3.0f);
    m_Editor.Controller.Update(nullptr);
    ASSERT_TRUE(m_Editor.Controller.GetDocument()->OpenSceneReplace(barn));
    Stroke(lakeSculpt, 3.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(lakeSculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, "House.scene also uses "), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, NameOf(hillSculpt)), 0u);
}

// The Save As writes the strokes into a new file, so the other scenes keep their terrain.
TEST_F(SharedSculptLineTests, ASaveAsBeforeTheAnswerGivesNoLine)
{
    const ECS::EntityHandle hill = MakeNamedZone("Hill", 1.0f);
    const ECS::EntityHandle lake = MakeNamedZone("Lake", 2.0f);
    AddCopy(SaveOpenScene("House.scene"), "Barn.scene");
    const GUID hillSculpt = ZoneGuid(m_Editor.Scene, hill);

    Stroke(hillSculpt, 3.0f);
    m_Editor.Controller.Update(nullptr);
    AddCopy(SaveOpenScene("Shed.scene"), "Shop.scene");
    ASSERT_NE(ZoneGuid(m_Editor.Scene, hill), hillSculpt);
    const GUID lakeSculpt = ZoneGuid(m_Editor.Scene, lake);
    Stroke(lakeSculpt, 3.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(lakeSculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, "Shop.scene also uses \"Lake\" ("), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, NameOf(hillSculpt)), 0u);
}

// At the first stroke no other scene used the file. The copy is made after the save, while the scene stays open.
TEST_F(SharedSculptLineTests, ACopyOfTheOpenSceneGivesTheLineAtTheNextStroke)
{
    const ECS::EntityHandle hill = MakeNamedZone("Hill", 1.0f);
    const std::filesystem::path house = SaveOpenScene("House.scene");
    const GUID sculpt = ZoneGuid(m_Editor.Scene, hill);
    Stroke(sculpt, 3.0f);
    m_Editor.Controller.Update(nullptr);
    ASSERT_TRUE(m_Editor.Controller.GetDocument()->Save());
    m_Editor.Controller.Update(nullptr);

    AddCopy(house, "Barn.scene");
    Stroke(sculpt, 4.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(sculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, "Barn.scene also uses \"Hill\" ("), 1u);
}

// A copy of a project has the same asset ids, and its files are other ones.
TEST_F(SharedSculptLineTests, AnotherProjectGivesItsOwnLine)
{
    const ECS::EntityHandle hill = MakeNamedZone("Hill", 1.0f);
    const std::filesystem::path house = SaveOpenScene("House.scene");
    AddCopy(house, "Barn.scene");
    const GUID sculpt = ZoneGuid(m_Editor.Scene, hill);
    Stroke(sculpt, 3.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(sculpt));

    m_Editor.Controller.CloseSceneForProjectSwitch(m_Dir / "OtherProject", /*changesDiscarded*/ true);
    ASSERT_TRUE(m_Editor.Controller.GetDocument()->OpenSceneReplace(house));
    Stroke(sculpt, 4.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(sculpt, 2));
}

// No save runs in Play, and Stop puts the terrain back.
TEST_F(SharedSculptLineTests, AStrokeInPlayGivesNoLine)
{
    bool playing = false;
    m_Editor.Controller.SetPlayModeProbe([&playing] { return playing; });
    const ECS::EntityHandle hill = MakeDirtyZone(m_Editor.Scene, 1.0f);
    const ECS::EntityHandle lake = MakeDirtyZone(m_Editor.Scene, 2.0f);
    AddCopy(SaveOpenScene("House.scene"), "Barn.scene");
    const GUID hillSculpt = ZoneGuid(m_Editor.Scene, hill);
    const GUID lakeSculpt = ZoneGuid(m_Editor.Scene, lake);

    playing = true;
    Stroke(hillSculpt, 3.0f);
    m_Editor.Controller.Update(nullptr);
    TerrainService::Get().MarkZonePayloadSaved(hillSculpt);
    playing = false;
    Stroke(lakeSculpt, 3.0f);
    ASSERT_NO_FATAL_FAILURE(WaitForLineAbout(lakeSculpt));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, NameOf(hillSculpt)), 0u);
}

// Each instance of a prefab with a planet shows the sculpt file that the prefab names.
class PrefabPlanetSaveTests : public SceneSaveAsPayloadTests
{
protected:
    // Saves a scene with a sculpted planet and makes a prefab of it. The planet is an instance then, and it is open in
    // `run`.
    ECS::EntityHandle MakePrefabOfPlanet(EditorRun& run)
    {
        const ECS::EntityHandle planet = MakeSculptedPlanet(run.Scene);
        EXPECT_TRUE(run.Document.SaveAs(m_Source));
        m_PrefabSculpt = FileOf(LayerGuid(run.Scene, planet));
        m_PrefabBytes = ReadAllBytes(m_PrefabSculpt);
        std::filesystem::create_directories(m_AssetRootDir);
        std::string error;
        m_Prefab = Scene::CreatePrefab(run.Scene, planet, m_AssetRootDir / "Moon.prefab", error).Prefab;
        EXPECT_FALSE(m_Prefab.IsNull()) << error;
        return planet;
    }

    // Saves the scene m_Copy with one instance of the prefab, open in `run`.
    ECS::EntityHandle PlaceInstance(EditorRun& run) const
    {
        Components::Transform at{};
        at.SetIdentity();
        const ECS::EntityHandle planet = Scene::PlacePrefab(run.Scene, m_Prefab, at, {});
        EXPECT_TRUE(run.Document.SaveAs(m_Copy));
        EXPECT_EQ(FileOf(LayerGuid(run.Scene, planet)), m_PrefabSculpt) << "control";
        DrawSculpt(run.Scene, planet);
        return planet;
    }

    // "Revert" in the row of the height layer in the overrides list of the instance `planet`.
    static void RevertTheSculpt(EditorRun& run, ECS::EntityHandle planet)
    {
        const Scene::PrefabOverrideTarget layer{planet, {Scene::PrefabOverrideKind::Field, "Terrain", "heightLayer"}};
        Editor::RevertPrefabOverridesAsOneStep(run.Scene, std::span(&layer, 1), &run.History, nullptr, "Revert");
    }

    GUID m_Prefab;
    std::filesystem::path m_PrefabSculpt;
    std::vector<char> m_PrefabBytes;
};

TEST_F(PrefabPlanetSaveTests, AStrokeOnTheObjectOfANewPrefabLeavesTheSculptOfThePrefab)
{
    EditorRun run;
    const ECS::EntityHandle planet = MakePrefabOfPlanet(run);
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    const std::vector<char> strokes = SculptBytes(planet);
    ASSERT_TRUE(run.Document.Save());
    EXPECT_EQ(ReadAllBytes(m_PrefabSculpt), m_PrefabBytes);
    EXPECT_EQ(LayerBytes(run.Scene, planet), strokes);
}

// The file of the prefab is in the folder where the save deletes the file of an emptied sculpt.
TEST_F(PrefabPlanetSaveTests, AnEmptiedSculptOfTheObjectOfANewPrefabLeavesTheFileOfThePrefab)
{
    EditorRun run;
    const ECS::EntityHandle planet = MakePrefabOfPlanet(run);
    ASSERT_TRUE(IsInFolder(m_PrefabSculpt, Editor::SceneZonesFolderFor(m_Source)));
    TerrainService::Get().ClearPlanetPageLayer(planet);
    ASSERT_TRUE(run.Document.Save());
    EXPECT_EQ(ReadAllBytes(m_PrefabSculpt), m_PrefabBytes);
    EXPECT_TRUE(LayerGuid(run.Scene, planet).IsNull());
}

TEST_F(PrefabPlanetSaveTests, AStrokeOnAnInstanceGivesItAFileOfItsOwn)
{
    {
        EditorRun first;
        MakePrefabOfPlanet(first);
    }
    std::vector<char> strokes;
    {
        EditorRun run;
        const ECS::EntityHandle planet = PlaceInstance(run);
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        ASSERT_TRUE(run.Document.Save());
        EXPECT_EQ(ReadAllBytes(m_PrefabSculpt), m_PrefabBytes) << "each other instance has the stroke too";
        const std::filesystem::path file = FileOf(LayerGuid(run.Scene, planet));
        EXPECT_TRUE(IsInFolder(file, Editor::SceneZonesFolderFor(m_Copy)));

        Dab(planet, {0.5f, 1.0f, 0.4f}, 1.5f);
        strokes = SculptBytes(planet);
        ASSERT_TRUE(run.Document.Save());
        EXPECT_EQ(FileOf(LayerGuid(run.Scene, planet)), file) << "each save leaves one more file";
    }
    EditorRun reopened;
    ASSERT_TRUE(reopened.Document.OpenSceneReplace(m_Copy));
    EXPECT_EQ(LayerBytes(reopened.Scene, PlanetOfRadius(reopened.Scene, 2000.0f)), strokes);
}

// The instance came with a subscene, so no save of the open scene can give it a file of its own.
TEST_F(PrefabPlanetSaveTests, AStrokeOnAnInstanceInASubsceneLeavesTheSculptOfThePrefabAndTheSaveSaysSo)
{
    {
        EditorRun first;
        MakePrefabOfPlanet(first);
    }
    {
        EditorRun inner;
        PlaceInstance(inner);
    }
    AutosavedEditor editor;
    Editor::SceneDocumentManager& document = *editor.Controller.GetDocument();
    const ECS::EntityHandle planet = OpenWithSubscenes(editor.Scene, document, {m_Copy}).front();
    ASSERT_EQ(FileOf(LayerGuid(editor.Scene, planet)), m_PrefabSculpt) << "control";
    editor.Name(planet, "Moon");
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);

    ASSERT_NO_FATAL_FAILURE(
        editor.ExpectNoticeAtTheNextAutosave(m_Source, {{"Moon", Editor::SculptBackupGap::FileOfSubscene}}));
    EXPECT_FALSE(document.Save());
    EXPECT_EQ(ReadAllBytes(m_PrefabSculpt), m_PrefabBytes) << "each other instance has the stroke too";
    EXPECT_TRUE(NeedsSave(editor.Scene, planet)) << "the stroke is lost without a word";
    const std::string failure = document.GetLastSaveFailure().value_or("");
    EXPECT_NE(failure.find("belongs to a prefab or a package"), std::string::npos) << failure;
}

TEST_F(PrefabPlanetSaveTests, ARestoreOfStrokesOnAnInstanceLeavesTheSculptOfThePrefab)
{
    {
        EditorRun first;
        MakePrefabOfPlanet(first);
    }
    std::vector<char> strokes;
    {
        EditorRun run;
        const ECS::EntityHandle planet = PlaceInstance(run);
        Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        strokes = SculptBytes(planet);
        ASSERT_EQ(run.Autosave(), Editor::SceneBackupWrite::Written);
    } // the crash
    const Editor::SceneRecoveryResolution restore =
        Editor::ResolveRecoveryDecision(Editor::ScanForSceneRecovery(m_Copy), Editor::SceneBackupChoice::Restore);
    ASSERT_TRUE(restore.OpenedFromBackup);
    EXPECT_EQ(ReadAllBytes(m_PrefabSculpt), m_PrefabBytes);
    EditorRun afterTheCrash;
    ASSERT_TRUE(afterTheCrash.Document.OpenSceneRecovered(restore.ContentPathToOpen, m_Copy));
    EXPECT_EQ(LayerBytes(afterTheCrash.Scene, PlanetOfRadius(afterTheCrash.Scene, 2000.0f)), strokes);
}

// The moved planet names the sculpt of the prefab until its first stroke, as an instance does.
TEST_F(PrefabPlanetSaveTests, AStrokeOnAMovedPlanetOrOnAnInstanceLeavesTheOther)
{
    {
        EditorRun run;
        const ECS::EntityHandle planet = MakePrefabOfPlanet(run);
        Editor::PastedComponent copied{ECS::GetComponentTypeId<Components::Terrain>(), {}};
        ASSERT_TRUE(run.Scene.CaptureComponentBytes(planet, copied.TypeId, copied.Bytes));
        run.Delete(planet);
        const ECS::EntityHandle moved = run.Scene.CreateEntity();
        run.Scene.AddComponentImmediate(moved, Components::Transform{});
        EXPECT_EQ(Paste(run, moved, copied), "");
        EXPECT_EQ(FileOf(LayerGuid(run.Scene, moved)), m_PrefabSculpt);
        Components::Transform at{};
        at.SetIdentity();
        ASSERT_TRUE(Scene::PlacePrefab(run.Scene, m_Prefab, at, {}).IsValid());
        ASSERT_TRUE(run.Document.Save());
    }
    const std::vector<char> scene = ReadAllBytes(m_Source);
    for (const bool strokesTheCopy : {false, true})
    {
        SCOPED_TRACE(strokesTheCopy ? "a stroke on the moved planet" : "a stroke on the instance");
        std::ofstream(m_Source, std::ios::binary).write(scene.data(), static_cast<std::streamsize>(scene.size()));
        EditorRun run;
        ASSERT_TRUE(run.Document.OpenSceneReplace(m_Source));
        const auto [moved, instance] = CopyAndInstance<Components::Terrain>(run.Scene);
        ASSERT_TRUE(moved.IsValid() && instance.IsValid());
        ASSERT_EQ(FileOf(LayerGuid(run.Scene, moved)), m_PrefabSculpt) << "control";
        ASSERT_EQ(FileOf(LayerGuid(run.Scene, instance)), m_PrefabSculpt) << "control";
        DrawSculpt(run.Scene, moved);
        DrawSculpt(run.Scene, instance);
        const ECS::EntityHandle stroked = strokesTheCopy ? moved : instance;
        Dab(stroked, {-0.3f, 1.0f, 0.4f}, 1.5f);
        const std::vector<char> strokes = SculptBytes(stroked);
        ASSERT_TRUE(run.Document.Save());
        EXPECT_EQ(ReadAllBytes(m_PrefabSculpt), m_PrefabBytes);
        EXPECT_EQ(FileOf(LayerGuid(run.Scene, strokesTheCopy ? instance : moved)), m_PrefabSculpt);
        EXPECT_EQ(LayerBytes(run.Scene, stroked), strokes);
    }
}

// The planet lies in a prefab of a package. A project scene writes no file of a package, also after "Unpack".
TEST_F(PrefabPlanetSaveTests, AStrokeOnAPlanetOfAPackageLeavesTheSculptOfThePackage)
{
    {
        EditorRun first;
        MakePrefabOfPlanet(first);
    }
    MountedPackage package;
    m_PrefabSculpt = FileOf(Registry().GetAssetGUID(package.Add("Moon.gepage", m_PrefabBytes)));
    m_Prefab = package.AddPrefab("PackageMoon.prefab",
                                 "Terrain.domain = 1\nTerrain.planetRadius = 2000\nTerrain.heightLayer = \"" +
                                     Registry().GetAssetGUID(m_PrefabSculpt).ToString() + "\"\n");
    for (const bool isUnpacked : {false, true})
    {
        SCOPED_TRACE(isUnpacked ? "after Unpack" : "an instance");
        EditorRun run;
        const ECS::EntityHandle planet = PlaceInstance(run);
        std::string error;
        if (isUnpacked)
            ASSERT_FALSE(
                Scene::UnpackPrefabInstance(run.Scene, planet, Scene::PrefabUnpackDepth::Outer, error).empty())
                << error;
        RecordedDab(run.History, run.Scene, planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        ASSERT_TRUE(run.Document.Save());
        EXPECT_EQ(ReadAllBytes(m_PrefabSculpt), m_PrefabBytes);
        EXPECT_TRUE(IsInFolder(FileOf(LayerGuid(run.Scene, planet)), Editor::SceneZonesFolderFor(m_Copy)));
    }
}

// A person works on the scene of a package. Its terrain files are its own, as those of a project scene.
TEST_F(PrefabPlanetSaveTests, ASceneOfAPackageKeepsWritingItsOwnTerrainFiles)
{
    MountedPackage package;
    EditorRun run;
    Editor::EditorChangeNotifications notifications;
    const ECS::EntityHandle planet = MakeSculptedPlanet(run.Scene);
    const ECS::EntityHandle zone = MakeSculptedTerrain(run.Scene);
    const std::filesystem::path level = package.Path() / "Level.scene";
    ASSERT_TRUE(run.Document.SaveAs(level));
    const FileBytes before = FilesUnder(Editor::SceneZonesFolderFor(level));
    ASSERT_EQ(before.size(), 2u);

    RecordedDab(run.History, run.Scene, planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_NO_FATAL_FAILURE(BrushOverTheEdge(run.History, notifications, run.Scene, zone));
    ASSERT_TRUE(run.Document.Save());
    const FileBytes after = FilesUnder(Editor::SceneZonesFolderFor(level));
    EXPECT_EQ(after.size(), 2u) << "the save made a new file";
    for (const auto& [file, bytes] : before)
        EXPECT_NE(ReadAllBytes(file), bytes) << PathToUtf8(file) << " did not take the stroke";
}

// "Unpack" leaves the object the layer reference of the prefab.
TEST_F(PrefabPlanetSaveTests, AStrokeOnAnUnpackedPlanetLeavesTheSculptOfThePrefab)
{
    {
        EditorRun first;
        MakePrefabOfPlanet(first);
    }
    for (const bool isEmptied : {false, true})
    {
        SCOPED_TRACE(isEmptied ? "every stroke is removed" : "one more stroke");
        EditorRun run;
        const ECS::EntityHandle planet = PlaceInstance(run);
        std::string error;
        ASSERT_FALSE(Scene::UnpackPrefabInstance(run.Scene, planet, Scene::PrefabUnpackDepth::Outer, error).empty())
            << error;
        if (isEmptied)
            TerrainService::Get().ClearPlanetPageLayer(planet);
        else
            Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        ASSERT_TRUE(run.Document.Save());
        EXPECT_EQ(ReadAllBytes(m_PrefabSculpt), m_PrefabBytes);
    }
}

// The save gave the instance a file in place of the one of the prefab. A Revert after it chooses the file of the prefab
// again, and the history gives each of the two.
TEST_F(PrefabPlanetSaveTests, ARevertOfASavedStrokeGivesTheSculptOfThePrefabBack)
{
    {
        EditorRun first;
        MakePrefabOfPlanet(first);
    }
    {
        EditorRun run;
        const ECS::EntityHandle planet = PlaceInstance(run);
        RecordedDab(run.History, run.Scene, planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
        const std::vector<char> strokes = SculptBytes(planet);
        ASSERT_TRUE(run.Document.Save());
        const std::filesystem::path own = FileOf(LayerGuid(run.Scene, planet));

        ASSERT_NO_FATAL_FAILURE(RevertTheSculpt(run, planet));
        EXPECT_EQ(FileOf(LayerGuid(run.Scene, planet)), m_PrefabSculpt) << "the revert did nothing";
        run.History.Undo();
        EXPECT_EQ(FileOf(LayerGuid(run.Scene, planet)), own);
        EXPECT_EQ(LayerBytes(run.Scene, planet), strokes);
        run.History.Redo();
        EXPECT_EQ(FileOf(LayerGuid(run.Scene, planet)), m_PrefabSculpt) << "the redo of the revert did nothing";
        DrawSculpt(run.Scene, planet);
        EXPECT_EQ(SculptBytes(planet), m_PrefabBytes);
        ASSERT_TRUE(run.Document.Save());
        EXPECT_EQ(ReadAllBytes(m_PrefabSculpt), m_PrefabBytes);
    }
    EditorRun reopened;
    ASSERT_TRUE(reopened.Document.OpenSceneReplace(m_Copy));
    EXPECT_EQ(FileOf(LayerGuid(reopened.Scene, PlanetOfRadius(reopened.Scene, 2000.0f))), m_PrefabSculpt);
}

// The sculpt of the prefab would take the place of the strokes in memory, and an undo reads only the saved ones.
TEST_F(PrefabPlanetSaveTests, ARevertOfTheSculptWithUnsavedStrokesIsRefused)
{
    {
        EditorRun first;
        MakePrefabOfPlanet(first);
    }
    EditorRun run;
    const ECS::EntityHandle planet = PlaceInstance(run);
    RecordedDab(run.History, run.Scene, planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_TRUE(run.Document.Save());
    const GUID own = LayerGuid(run.Scene, planet);
    RecordedDab(run.History, run.Scene, planet, {0.5f, 1.0f, 0.4f}, 1.5f);
    const std::vector<char> strokes = SculptBytes(planet);

    Editor::TestStubs::LastSceneViewNotice().clear();
    ASSERT_NO_FATAL_FAILURE(RevertTheSculpt(run, planet));
    EXPECT_EQ(LayerGuid(run.Scene, planet), own);
    EXPECT_EQ(run.History.GetUndoCount(), 2u);
    EXPECT_EQ(SculptBytes(planet), strokes);
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("strokes that are not saved"), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
}

// "Revert all" passes by the terrain of the planet, also by its other values, and takes the rest of the object back.
TEST_F(PrefabPlanetSaveTests, ARevertOfAllLeavesATerrainWithUnsavedStrokes)
{
    {
        EditorRun first;
        MakePrefabOfPlanet(first);
    }
    EditorRun run;
    const ECS::EntityHandle planet = PlaceInstance(run);
    RecordedDab(run.History, run.Scene, planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_TRUE(run.Document.Save());
    const GUID own = LayerGuid(run.Scene, planet);
    RecordedDab(run.History, run.Scene, planet, {0.5f, 1.0f, 0.4f}, 1.5f);
    const std::vector<char> strokes = SculptBytes(planet);
    run.Scene.GetComponentForWrite<Components::Terrain>(planet)->StreamingRadius = 1234.0f;
    run.Scene.AddComponentImmediate(planet, Components::ReflectionProbe{});

    Editor::TestStubs::LastSceneViewNotice().clear();
    const std::array targets{
        Scene::PrefabOverrideTarget{planet, {Scene::PrefabOverrideKind::Field, "Terrain", "streamingRadius"}},
        Scene::PrefabOverrideTarget{planet, {Scene::PrefabOverrideKind::Field, "Terrain", "heightLayer"}},
        Scene::PrefabOverrideTarget{planet, {Scene::PrefabOverrideKind::AddedComponent, "ReflectionProbe", {}}}};
    Editor::RevertPrefabOverridesAsOneStep(run.Scene, targets, &run.History, nullptr, "Revert all overrides");
    EXPECT_EQ(LayerGuid(run.Scene, planet), own);
    EXPECT_EQ(SculptBytes(planet), strokes);
    EXPECT_FLOAT_EQ(run.Scene.GetComponent<Components::Terrain>(planet)->StreamingRadius, 1234.0f);
    EXPECT_FALSE(run.Scene.HasComponent<Components::ReflectionProbe>(planet));
    EXPECT_EQ(run.History.GetUndoCount(), 3u);
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("strokes that are not saved"), std::string::npos) << notice;
    EXPECT_NE(notice.find("The other overrides went back to the prefab."), std::string::npos) << notice;
}

// After "Clear" of the undo history, a state says nothing about the saves before it.
TEST_F(PrefabPlanetSaveTests, ARevertStaysAfterTheHistoryIsCleared)
{
    {
        EditorRun first;
        MakePrefabOfPlanet(first);
    }
    EditorRun run;
    const ECS::EntityHandle planet = PlaceInstance(run);
    RecordedDab(run.History, run.Scene, planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_TRUE(run.Document.Save());
    ASSERT_NO_FATAL_FAILURE(RevertTheSculpt(run, planet));
    run.History.Clear();
    EXPECT_EQ(FileOf(LayerGuid(run.Scene, planet)), m_PrefabSculpt);

    run.Delete(NewZoneEntity(run.Scene));
    run.History.Undo();
    EXPECT_EQ(FileOf(LayerGuid(run.Scene, planet)), m_PrefabSculpt) << "an undo of another step takes the revert back";
    ASSERT_TRUE(run.Document.Save());
    EXPECT_EQ(FileOf(LayerGuid(run.Scene, planet)), m_PrefabSculpt) << "the save takes the revert back";
}

// The copied values are from before the save. They hold the layer of that time, and a paste brings no sculpt.
TEST_F(PrefabPlanetSaveTests, APasteOfOlderValuesOfThePlanetKeepsItsSavedStrokes)
{
    {
        EditorRun first;
        MakePrefabOfPlanet(first);
    }
    EditorRun run;
    const ECS::EntityHandle planet = PlaceInstance(run);
    Editor::PastedComponent copied{ECS::GetComponentTypeId<Components::Terrain>(), {}};
    ASSERT_TRUE(run.Scene.CaptureComponentBytes(planet, copied.TypeId, copied.Bytes));
    Dab(planet, {-0.3f, 1.0f, 0.4f}, 1.5f);
    ASSERT_TRUE(run.Document.Save());
    const std::filesystem::path own = FileOf(LayerGuid(run.Scene, planet));
    ASSERT_NE(own, m_PrefabSculpt);

    (void)Paste(run, planet, copied);
    EXPECT_EQ(FileOf(LayerGuid(run.Scene, planet)), own);
}

TEST(PlanetLayerReferencesTests, AReferenceOfTheRootOfASubsceneIsOneThatNoSaveReplaces)
{
    World world;
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, Components::SceneSubsceneInstance{});
    Components::Terrain terrain{};
    terrain.HeightLayerGuid.Set(GUID::Generate());
    world.AddComponentImmediate(root, terrain);
    Editor::PlanetLayerReferences references;
    references.Observe(world);
    world.RemoveComponentImmediate<Components::Terrain>(root);
    const std::vector<Editor::PlanetLayerReferences::FormerLayer> former = references.FormerLayers(world);
    ASSERT_EQ(former.size(), 1u);
    EXPECT_TRUE(former.front().InSubscene);
}

// A planet that names the layer P gets N at the first save. It gets P again in the state 6, and M at the second save.
TEST(PlanetLayerReferencesTests, AReplacedReferenceMeansTheFileOfTheFirstSaveAfterItsState)
{
    World world;
    const ECS::EntityHandle planet = world.CreateEntity();
    const GUID p = GUID::Generate();
    const GUID n = GUID::Generate();
    const GUID m = GUID::Generate();
    const GUID last = GUID::Generate();
    const auto name = [&](const GUID& layer)
    {
        Components::Terrain terrain{};
        terrain.HeightLayerGuid.Set(layer);
        world.AddComponentImmediate(planet, terrain);
    };
    Editor::PlanetLayerReferences references;
    const auto save = [&](const GUID& before, const GUID& after, uint64 newestState)
    {
        const Editor::PlacedScenePayload placed{.Entity = planet,
                                                .Kind = ECS::GetComponentTypeId<Components::Terrain>(),
                                                .Before = before,
                                                .After = after};
        references.Record(std::span(&placed, 1), newestState);
    };
    name(p);
    references.Observe(world);
    save(p, n, 5);
    EXPECT_EQ(references.Resolve(planet, p, 5), n);
    EXPECT_EQ(references.Resolve(planet, p, 6), p) << "a new step chose the replaced layer";

    name(p);
    references.Observe(world);
    save(p, m, 7);
    EXPECT_EQ(references.Resolve(planet, p, 5), n);
    EXPECT_EQ(references.Resolve(planet, p, 7), m);
    EXPECT_EQ(references.Resolve(planet, p, 8), p);

    save(n, last, 9);
    EXPECT_EQ(references.Resolve(planet, p, 5), last) << "a Save As moved the file of the first save";
    EXPECT_EQ(references.Resolve(planet, p, 7), m);
    EXPECT_EQ(references.Resolve(planet, n, 9), last);
    EXPECT_EQ(references.Resolve(planet, last, 9), last);
}

} // namespace
