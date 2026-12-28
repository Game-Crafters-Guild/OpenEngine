// Prefab instances at runtime: the entity order of a spawn and a subscene that takes its instances
// with it. Each test boots a headless engine, whose prefab library the scene loads and the spawns use.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineNetworkOverrides.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Engine/Rendering/Camera.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabSpawn.h"
#include "Scene/SceneIO.h"
#include "Scripting/ScriptsConfig.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{

// Four entities in file order whose archetypes interleave: "arm" and "hand" share one, so a copy
// grouped by archetype creates them out of file order.
constexpr std::string_view kSquadPrefab = "[prefab version=1]\n"
                                          "[entity id=\"root\"]\n"
                                          "Name.value = \"0\"\n"
                                          "[entity id=\"arm\" parent=\"root\"]\n"
                                          "Name.value = \"1\"\n"
                                          "Light.type = 1\n"
                                          "[entity id=\"pack\" parent=\"root\"]\n"
                                          "Name.value = \"2\"\n"
                                          "[entity id=\"hand\" parent=\"arm\"]\n"
                                          "Name.value = \"3\"\n"
                                          "Light.type = 1\n";

constexpr std::string_view kFencePrefab = "[prefab version=1]\n"
                                          "[entity id=\"root\"]\n"
                                          "Spline.pointCount = 2\n"
                                          "Spline.point0.position = (1, 0, 0)\n"
                                          "Spline.point1.position = (2, 0, 0)\n"
                                          "[entity id=\"post\" parent=\"root\"]\n"
                                          "[entity id=\"rail\" parent=\"post\"]\n"
                                          "Spline.pointCount = 1\n"
                                          "Spline.point0.position = (3, 0, 0)\n";

class PrefabSpawnTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_OriginalWorkingDirectory = std::filesystem::current_path();
        m_Workspace = TestUtils::MakeUniqueTempDirectory("PrefabSpawnTests");

        ApplicationConfig config{};
        config.WorkspaceDirectory = m_Workspace.string();
        config.AssetDirectory = "Assets";
        ScriptsConfig scriptsConfig{};
        scriptsConfig.disableClr = true;
        scriptsConfig.enableHotReload = false;
        scriptsConfig.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
        ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
        // The rendering loop starts it, and the engine's shutdown ends it.
        if (!SplineECS::SplineService::IsInitialized())
            SplineECS::SplineService::Initialize();
        m_Resolver.emplace(EngineCore::GetInstance().GetAssetManager(), EngineCore::GetInstance().GetResolvedAssetRoot(),
                           Scene::AssetManagerSceneResolver::UnknownFile::Register);
    }

    void TearDown() override
    {
        m_Resolver.reset();
        EngineCore::GetInstance().Shutdown();
        std::error_code ec;
        std::filesystem::current_path(m_OriginalWorkingDirectory, ec);
        std::filesystem::remove_all(m_Workspace, ec);
    }

    std::filesystem::path Write(const std::string& file, std::string_view text)
    {
        const auto path = (EngineCore::GetInstance().GetResolvedAssetRoot() / file).lexically_normal();
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
        return path;
    }

    Scene::SceneInstantiateResult Load(ECS::World& world, const std::string& file, std::string_view text)
    {
        Scene::SceneReadOptions options{};
        options.AssetResolver = &*m_Resolver;
        options.AssetRootOverride = m_Resolver->GetAssetRoot();
        return Scene::ReadSceneInto(world, Write(file, text), options);
    }

    // Gives the squad's prefab. A scene in `holder` places it: a spawn takes only a prefab that a loaded scene holds.
    void HoldSquad(ECS::World& holder, GUID& squad)
    {
        const auto registered = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(
            Write("Squad.prefab", kSquadPrefab));
        ASSERT_TRUE(registered.IsOk());
        squad = registered.Value();
        const auto readResult = Load(holder, "Holder.scene",
                                     "[scene name=\"Holder\" version=1]\n[resource id=\"p\" path=\"Squad.prefab\"]\n"
                                     "[prefab id=\"held\" source=\"p\"]\n");
        ASSERT_TRUE(readResult) << readResult.Error->message;
    }

    static GUID Register(const std::filesystem::path& file)
    {
        const auto registered = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(file);
        EXPECT_TRUE(registered.IsOk());
        return registered.IsOk() ? registered.Value() : GUID::Null();
    }

    // Loads a scene with the prefab instances of `sections` into `world`. The scene names Fence.prefab "p".
    void LoadYard(ECS::World& world, const std::string& sections)
    {
        const auto read = Load(world, "Yard.scene",
                               "[scene name=\"Yard\" version=1]\n"
                               "[resource id=\"p\" path=\"Fence.prefab\"]\n" +
                                   sections);
        ASSERT_TRUE(read) << read.Error->message;
    }

    std::filesystem::path m_OriginalWorkingDirectory;
    std::filesystem::path m_Workspace;
    std::optional<Scene::AssetManagerSceneResolver> m_Resolver;
};

// Every named entity of `world` in creation order (handle index), as its Name.
std::vector<std::string> NamesInCreationOrder(ECS::World& world)
{
    std::vector<std::pair<std::uint32_t, std::string>> named;
    world.Query<ECS::Read<Components::Name>>().Each(
        [&named](ECS::EntityHandle entity, const Components::Name& name)
        { named.emplace_back(static_cast<std::uint32_t>(entity.Index), std::string(name.View())); });
    std::sort(named.begin(), named.end());
    std::vector<std::string> names;
    for (auto& [index, name] : named)
        names.push_back(std::move(name));
    return names;
}

ECS::EntityHandle FindTagged(ECS::World& world, std::string_view tag)
{
    ECS::EntityHandle found{};
    world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&found, tag](ECS::EntityHandle entity, const Components::SceneEntityTag& held)
        {
            if (held.View() == tag)
                found = entity;
        });
    return found;
}

Spline::SplineData* SplineOf(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* spline = world.GetComponent<Components::SplineComponent>(entity);
    if (!spline)
        return nullptr;
    return SplineECS::SplineService::Get().GetSplineData({spline->SplineDataIndex, spline->SplineDataGeneration});
}

// The X of each point of the spline of `entity`. Empty when it has no spline.
std::vector<float> PointsOf(ECS::World& world, ECS::EntityHandle entity)
{
    std::vector<float> points;
    if (const Spline::SplineData* spline = SplineOf(world, entity))
    {
        for (const Spline::SplineControlPoint& point : spline->Points)
            points.push_back(point.Position.x);
    }
    return points;
}

// Design 3.3: the k-th entity a spawn creates is the prefab's k-th entity in file order, so a save
// game or a network layer can key a member on (root, ordinal).
TEST_F(PrefabSpawnTests, TheKthEntityOfASpawnIsThePrefabsKthEntityInFileOrder)
{
    ECS::World holder;
    GUID squad;
    ASSERT_NO_FATAL_FAILURE(HoldSquad(holder, squad));

    ECS::World world;
    const ECS::EntityHandle root = Scene::SpawnPrefab(world, squad, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid());
    EXPECT_EQ(NamesInCreationOrder(world), (std::vector<std::string>{"0", "1", "2", "3"}));
}

// The file gives its parts no places. The slot of a destroyed entity gives "arm" a higher handle than "pack", which is
// behind it in the file, and "arm" stands first all the same.
TEST_F(PrefabSpawnTests, ThePartsOfASpawnStandInTheOrderOfTheFile)
{
    ECS::World holder;
    GUID squad;
    ASSERT_NO_FATAL_FAILURE(HoldSquad(holder, squad));
    ECS::World world;
    const ECS::EntityHandle gone[] = {world.CreateEntity(), world.CreateEntity()};
    for (const ECS::EntityHandle entity : gone)
        world.DestroyEntityImmediate(entity);
    ASSERT_TRUE(Scene::SpawnPrefab(world, squad, Components::Transform{}, {}).IsValid());

    ECS::EntityHandle arm;
    ECS::EntityHandle pack;
    world.Query<ECS::Read<Components::Name>>().Each(
        [&arm, &pack](ECS::EntityHandle entity, const Components::Name& name)
        {
            if (name.View() == "1")
                arm = entity;
            else if (name.View() == "2")
                pack = entity;
        });
    ASSERT_TRUE(pack < arm) << "the handles do not test the order";
    EXPECT_TRUE(Components::PrecedesInHierarchy(world, arm, pack));
}

// A prefab file that the editor saved gives its root the place 0. A car with a camera that comes into the running game
// stands after the scene's camera all the same, so it does not take the picture.
TEST_F(PrefabSpawnTests, ASpawnedCameraDoesNotTakeThePicture)
{
    const auto registered = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(
        Write("Car.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Car\"\n"
                            "HierarchyOrder.order = 0\nCamera.fovY = 60\n"));
    ASSERT_TRUE(registered.IsOk());
    ECS::World world;
    const auto readResult = Load(world, "Road.scene",
                                 "[scene name=\"Road\" version=1]\n[resource id=\"p\" path=\"Car.prefab\"]\n"
                                 "[entity id=\"cam\"]\nName.value = \"Scene camera\"\nHierarchyOrder.order = 30\n"
                                 "Camera.fovY = 60\n[prefab id=\"parked\" source=\"p\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle car = Scene::SpawnPrefab(world, registered.Value(), Components::Transform{}, {});
    ASSERT_TRUE(car.IsValid());

    const auto camera = Engine::Renderer::FindActiveCamera(world);
    ASSERT_TRUE(camera.has_value());
    EXPECT_EQ(world.GetComponent<Components::Name>(camera->entity)->View(), "Scene camera");
    EXPECT_FALSE(world.HasComponent<Components::HierarchyOrder>(car));
}

// Two enemies that the game spawned are in the game save with their swords. The second one keeps its id, and so does
// its sword, when the first one is gone at the next save.
TEST_F(PrefabSpawnTests, ASpawnKeepsTheIdsOfItsFirstGameSave)
{
    const auto registered = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(
        Write("Enemy.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Enemy\"\n"
                              "[entity id=\"sword\" parent=\"root\"]\nName.value = \"Sword\"\n"));
    ASSERT_TRUE(registered.IsOk());
    ECS::World world;
    const auto readResult = Load(world, "Level.scene",
                                 "[scene name=\"Level\" version=1]\n[resource id=\"p\" path=\"Enemy.prefab\"]\n"
                                 "[prefab id=\"first\" source=\"p\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle gone = Scene::SpawnPrefab(world, registered.Value(), Components::Transform{}, {});
    const ECS::EntityHandle stays = Scene::SpawnPrefab(world, registered.Value(), Components::Transform{}, {});
    ASSERT_TRUE(gone.IsValid() && stays.IsValid());

    // The ids of the file, each with the id of its parent. The spawns have none in the world, before and after.
    const auto gameSave = [&]
    {
        Scene::SceneWriteOptions options;
        options.writeSimulationTick = true;
        options.assetResolver = &*m_Resolver;
        const auto path = EngineCore::GetInstance().GetResolvedAssetRoot() / "Game.scene";
        const auto written = Scene::WriteSceneFile(world, path, options);
        EXPECT_TRUE(written) << written.Error->message;
        EXPECT_FALSE(world.HasComponent<Components::SceneEntityTag>(stays));
        std::ifstream file(path, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        ECS::World opened;
        const auto read = Load(opened, "Opened.scene", text);
        EXPECT_TRUE(read) << read.Error->message;
        EXPECT_EQ(opened.GetEntityCount(), world.GetEntityCount()) << text;
        std::vector<std::string> ids;
        opened.Query<ECS::Read<Components::SceneEntityTag>>().Each(
            [&](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
            {
                const auto* parent = opened.GetComponent<Components::Parent>(entity);
                const auto* above = parent ? opened.GetComponent<Components::SceneEntityTag>(parent->Entity) : nullptr;
                ids.push_back((above ? std::string(above->View()) + " > " : std::string()) + std::string(tag.View()));
            });
        std::sort(ids.begin(), ids.end());
        return ids;
    };
    EXPECT_EQ(gameSave(), (std::vector<std::string>{"enemy", "enemy > sword", "enemy_2", "enemy_2 > sword_2", "first",
                                                    "first > first.sword"}));
    Scene::DespawnPrefab(world, gone);
    world.ProcessCommands();
    EXPECT_EQ(gameSave(),
              (std::vector<std::string>{"enemy_2", "enemy_2 > sword_2", "first", "first > first.sword"}));
}

// A load refuses a file with a line in a [prefab] section that is no override, so a name on two lines would close the
// whole scene.
TEST_F(PrefabSpawnTests, AnInstanceWithALineBreakInItsNameOpensAsItWasSaved)
{
    Write("Squad.prefab", kSquadPrefab);
    ECS::World world;
    const auto placed = Load(world, "Level.scene",
                             "[scene name=\"Level\" version=1]\n[resource id=\"p\" path=\"Squad.prefab\"]\n"
                             "[prefab id=\"held\" source=\"p\"]\n");
    ASSERT_TRUE(placed) << placed.Error->message;
    world.AddComponentImmediate(FindTagged(world, "held"), Components::MakeName("Squad\nof the north"));

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const auto path = EngineCore::GetInstance().GetResolvedAssetRoot() / "Level.scene";
    const auto written = Scene::WriteSceneFile(world, path, options);
    ASSERT_TRUE(written) << written.Error->message;
    std::ifstream file(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    ECS::World opened;
    const auto read = Load(opened, "Opened.scene", text);
    ASSERT_TRUE(read) << read.Error->message << "\n" << text;
    EXPECT_NE(text.find("[prefab id=\"held\""), std::string::npos) << "the instance is saved as one\n" << text;
    EXPECT_EQ(NamesInCreationOrder(opened), (std::vector<std::string>{"Squad\nof the north", "1", "2", "3"}));
}

// Design 3.2: a subscene's prefab instances hang under the subscene root, so destroying that root
// unloads the instances with the subscene and leaves the rest of the scene.
TEST_F(PrefabSpawnTests, ASubsceneUnloadDestroysItsInstancesAndNothingElse)
{
    Write("Squad.prefab", kSquadPrefab);
    Write("Cell.scene", "[scene name=\"Cell\" version=1]\n"
                        "[resource id=\"p\" path=\"Squad.prefab\"]\n"
                        "[entity id=\"rock\"]\n"
                        "Name.value = \"Rock\"\n"
                        "[prefab id=\"a\" source=\"p\"]\n"
                        "[prefab id=\"b\" source=\"p\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "World.scene",
                     "[scene name=\"World\" version=1]\n"
                     "[resource id=\"cell\" path=\"Cell.scene\"]\n"
                     "[entity id=\"sun\"]\n"
                     "Name.value = \"Sun\"\n"
                     "[subscene id=\"cell0\" source=\"cell\"]\n");
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    ECS::EntityHandle cell{};
    world.Query<ECS::Read<Components::SceneSubsceneInstance>>().Each(
        [&cell](ECS::EntityHandle entity, const Components::SceneSubsceneInstance&) { cell = entity; });
    ASSERT_TRUE(cell.IsValid());
    std::vector<ECS::EntityHandle> instanceRoots;
    world.Query<ECS::Read<Components::PrefabInstance>>().Each(
        [&instanceRoots](ECS::EntityHandle entity, const Components::PrefabInstance&) { instanceRoots.push_back(entity); });
    ASSERT_EQ(instanceRoots.size(), 2u);
    std::vector<ECS::EntityHandle> members;
    for (const ECS::EntityHandle instanceRoot : instanceRoots)
    {
        members.push_back(instanceRoot);
        std::vector<ECS::EntityHandle> below;
        Components::DescendantsOf(world, instanceRoot, below);
        members.insert(members.end(), below.begin(), below.end());
    }
    ASSERT_EQ(members.size(), 8u);
    ASSERT_EQ(world.GetEntityCount(), 11u) << "the sun, the subscene root, the rock and two instances of four";

    Components::DestroySubtree(world, cell);
    world.ProcessCommands();

    for (const ECS::EntityHandle member : members)
        EXPECT_FALSE(world.IsValid(member)) << "entity " << member.ToString() << " outlived its subscene";
    EXPECT_EQ(NamesInCreationOrder(world), (std::vector<std::string>{"Sun"}));
    EXPECT_EQ(world.GetEntityCount(), 1u);
}

// The entity at `ordinal` below `root`, a copy of kFencePrefab: its post, then its rail.
ECS::EntityHandle BelowFence(ECS::World& world, ECS::EntityHandle root, std::size_t ordinal)
{
    const std::vector<ECS::EntityHandle> below = Components::DescendantsOf(world, root);
    return ordinal < below.size() ? below[ordinal] : ECS::EntityHandle{};
}

// Two fences that a game spawns: a change of the points of one reaches neither the other one nor a later spawn, and
// the other one keeps its points when the first one is gone.
TEST_F(PrefabSpawnTests, EachSpawnHasASplineOfItsOwn)
{
    const GUID fence = Register(Write("Fence.prefab", kFencePrefab));
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(LoadYard(world, "[prefab id=\"placed\" source=\"p\"]\n"));
    const ECS::EntityHandle first = Scene::SpawnPrefab(world, fence, Components::Transform{}, {});
    const ECS::EntityHandle second = Scene::SpawnPrefab(world, fence, Components::Transform{}, {});
    ASSERT_NE(SplineOf(world, first), nullptr);
    ASSERT_EQ(PointsOf(world, second), (std::vector<float>{1, 2}));

    constexpr std::size_t kPost = 0;
    constexpr std::size_t kRail = 1;
    ASSERT_NE(SplineOf(world, BelowFence(world, first, kRail)), nullptr);

    SplineOf(world, first)->SetPointPosition(1u, {9, 0, 0});
    SplineOf(world, BelowFence(world, first, kRail))->SetPointPosition(0u, {8, 0, 0});

    EXPECT_EQ(PointsOf(world, first), (std::vector<float>{1, 9}));
    EXPECT_EQ(PointsOf(world, second), (std::vector<float>{1, 2}));
    EXPECT_EQ(PointsOf(world, BelowFence(world, second, kRail)), (std::vector<float>{3}));
    EXPECT_FALSE(world.HasComponent<Components::SplineComponent>(BelowFence(world, second, kPost)));
    EXPECT_EQ(PointsOf(world, FindTagged(world, "placed")), (std::vector<float>{1, 2}));
    const ECS::EntityHandle later = Scene::SpawnPrefab(world, fence, Components::Transform{}, {});
    EXPECT_EQ(PointsOf(world, later), (std::vector<float>{1, 2}));

    Scene::DespawnPrefab(world, first);
    world.ProcessCommands();
    EXPECT_EQ(PointsOf(world, second), (std::vector<float>{1, 2}));
}

// A game that spawns and despawns one fence after the other keeps the points of no fence that is gone.
TEST_F(PrefabSpawnTests, AnInstanceThatGoesTakesItsPointsAndNoOthers)
{
    const GUID fence = Register(Write("Fence.prefab", kFencePrefab));
    ECS::World world;
    SplineECS::SplineService::RegisterWorldHooks(world);
    ASSERT_NO_FATAL_FAILURE(LoadYard(world, "[prefab id=\"placed\" source=\"p\"]\n"));
    const ECS::EntityHandle stays = Scene::SpawnPrefab(world, fence, Components::Transform{}, {});
    ASSERT_EQ(PointsOf(world, stays), (std::vector<float>{1, 2}));
    const uint32 kept = SplineECS::SplineService::Get().GetActiveSplineCount();
    for (int i = 0; i < 10; ++i)
    {
        Scene::DespawnPrefab(world, Scene::SpawnPrefab(world, fence, Components::Transform{}, {}));
        world.ProcessCommands();
    }
    EXPECT_EQ(SplineECS::SplineService::Get().GetActiveSplineCount(), kept);
    EXPECT_EQ(PointsOf(world, stays), (std::vector<float>{1, 2}));
    const ECS::EntityHandle later = Scene::SpawnPrefab(world, fence, Components::Transform{}, {});
    EXPECT_EQ(PointsOf(world, later), (std::vector<float>{1, 2})) << "the prefab in memory lost its points";
}

// A save places each prefab of the scene in a world of its own to compare the instances with it.
TEST_F(PrefabSpawnTests, ASaveKeepsNoPointsOfThePrefabsThatItReads)
{
    Register(Write("Fence.prefab", kFencePrefab));
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(LoadYard(world, "[prefab id=\"placed\" source=\"p\"]\n"
                                            "Spline.point1.position = (7, 0, 0)\n"));
    const uint32 before = SplineECS::SplineService::Get().GetActiveSplineCount();
    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const std::filesystem::path saved = m_Resolver->GetAssetRoot() / "YardSaved.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(world, saved, options));
    EXPECT_EQ(SplineECS::SplineService::Get().GetActiveSplineCount(), before);
    EXPECT_EQ(PointsOf(world, FindTagged(world, "placed")), (std::vector<float>{1, 7}));
}

// One instance of a scene has no Spline: the line "-Spline" takes the spline of that instance, not of the prefab.
TEST_F(PrefabSpawnTests, AnInstanceThatRemovesItsSplineLeavesTheOthersTheirs)
{
    Register(Write("Fence.prefab", kFencePrefab));
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(LoadYard(world, "[prefab id=\"before\" source=\"p\"]\n"
                                            "[prefab id=\"bare\" source=\"p\"]\n-Spline\n"
                                            "[prefab id=\"after\" source=\"p\"]\n"));

    EXPECT_FALSE(world.HasComponent<Components::SplineComponent>(FindTagged(world, "bare")));
    EXPECT_EQ(PointsOf(world, FindTagged(world, "before")), (std::vector<float>{1, 2}));
    EXPECT_EQ(PointsOf(world, FindTagged(world, "after")), (std::vector<float>{1, 2}));
}

// The prefab file changes while two instances are open: each takes the new points, and keeps the point that it moved.
TEST_F(PrefabSpawnTests, AChangedPrefabKeepsTheMovedPointOfEachInstance)
{
    const GUID fence = Register(Write("Fence.prefab", kFencePrefab));
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(LoadYard(world, "[prefab id=\"moved\" source=\"p\"]\nSpline.point1.position = (7, 0, 0)\n"
                                            "[prefab id=\"other\" source=\"p\"]\nSpline.point1.position = (8, 0, 0)\n"
                                            "[prefab id=\"plain\" source=\"p\"]\n"));
    EXPECT_EQ(PointsOf(world, FindTagged(world, "moved")), (std::vector<float>{1, 7}));

    Write("Fence.prefab", "[prefab version=1]\n"
                          "[entity id=\"root\"]\n"
                          "Spline.pointCount = 3\n"
                          "Spline.point0.position = (4, 0, 0)\n"
                          "Spline.point1.position = (5, 0, 0)\n"
                          "Spline.point2.position = (6, 0, 0)\n");
    Scene::RebuildPrefab(fence);

    EXPECT_EQ(PointsOf(world, FindTagged(world, "moved")), (std::vector<float>{4, 7, 6}));
    EXPECT_EQ(PointsOf(world, FindTagged(world, "other")), (std::vector<float>{4, 8, 6}));
    EXPECT_EQ(PointsOf(world, FindTagged(world, "plain")), (std::vector<float>{4, 5, 6}));
}

// The file of a prefab changes again and again: the engine's prefab library keeps the points of the last build alone.
TEST_F(PrefabSpawnTests, APrefabThatIsBuiltAgainKeepsNoPointsOfTheBuildBefore)
{
    const GUID fence = Register(Write("Fence.prefab", kFencePrefab));
    ECS::World world;
    SplineECS::SplineService::RegisterWorldHooks(world);
    ASSERT_NO_FATAL_FAILURE(LoadYard(world, "[prefab id=\"placed\" source=\"p\"]\n"));
    Scene::PrefabLibrary& library = *EngineCore::GetInstance().TryGetPrefabLibrary();
    ASSERT_NE(library.FindByGuid(fence), nullptr);
    const std::uint64_t firstBuild = library.FindByGuid(fence)->Generation;
    std::vector<uint32> counts;
    for (int build = 0; build < 2; ++build)
    {
        Scene::RebuildPrefab(fence);
        library.CollectAtFrameBoundary();
        counts.push_back(SplineECS::SplineService::Get().GetActiveSplineCount());
    }
    ASSERT_GE(library.FindByGuid(fence)->Generation, firstBuild + 2) << "the prefab was not built again";
    EXPECT_EQ(counts.back(), counts.front());
    EXPECT_EQ(PointsOf(world, FindTagged(world, "placed")), (std::vector<float>{1, 2}));
}

// A square that leaves out a road of its prefab, and a rule for their junction: in each copy both name the road of the
// same copy, not an entity of the prefab in memory.
TEST_F(PrefabSpawnTests, AListOfStructsInACopyNamesTheEntitiesOfThatCopy)
{
    const GUID square = Register(Write("Fence.prefab", "[prefab version=1]\n"
                                                       "[entity id=\"root\"]\n"
                                                       "SplinePaving.MemberCount = 1\n"
                                                       "SplinePaving.Members0.Entity = \"road\"\n"
                                                       "SplineNetworkOverrides.Records1.Rule = AtGrade\n"
                                                       "SplineNetworkOverrides.Records1.Other = \"road\"\n"
                                                       "[entity id=\"road\" parent=\"root\"]\n"));
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(LoadYard(world, "[prefab id=\"placed\" source=\"p\"]\n"));

    for (const ECS::EntityHandle root :
         {FindTagged(world, "placed"), Scene::SpawnPrefab(world, square, Components::Transform{}, {})})
    {
        const std::vector<ECS::EntityHandle> below = Components::DescendantsOf(world, root);
        ASSERT_EQ(below.size(), 1u);
        const auto* paving = world.GetComponent<Components::SplinePaving>(root);
        const auto* rules = world.GetComponent<Components::SplineNetworkOverrides>(root);
        ASSERT_TRUE(paving && rules);
        ASSERT_EQ(paving->MemberCount, 1u);
        EXPECT_EQ(paving->Members[0].Entity, below.front());
        EXPECT_EQ(rules->Records[1].Other, below.front());
    }
}

} // namespace
} // namespace GameEngine
