// The order in which the scene resolve asks for model files and binds models: what is spawned meanwhile, then what is
// animated, then the largest on screen. The order must not follow the order of the scene file or of the loads.

#include "HeldAssetImportFixture.h"
#include "Jobs/HeldWorkers.h"

#include "AssetCore/AssetEvents.h"
#include "AssetDatabase/AssetDbCache_Sqlite.h"
#include "Assets/RecordedMeshBounds.h"
#include "Components/Animation/Animator.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/SceneBuildPump.h"
#include "Engine/Rendering/SceneResolveOrder.h"
#include "Engine/Rendering/SceneResolveService.h"
#include "Memory/AllocationCountScope.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "SceneLoadTrackerTestAccess.h"
#include "Tests/ScopedEnvVar.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Engine::Renderer
{
namespace
{
using Mathematics::Vector3;
using Mathematics::WorldPosition;
using namespace std::chrono_literals;

ECS::EntityHandle CreateAt(ECS::World& world, const Vector3& position)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Transform transform{};
    transform.Position = WorldPosition::FromVector3(position);
    world.AddComponentImmediate(entity, transform);
    return entity;
}

ECS::EntityHandle CreateCamera(ECS::World& world, const Vector3& position)
{
    const ECS::EntityHandle entity = CreateAt(world, position);
    world.AddComponentImmediate(entity, Components::Camera{});
    return entity;
}

void MoveTo(ECS::World& world, ECS::EntityHandle entity, const Vector3& position)
{
    world.GetComponentForWrite<Components::Transform>(entity)->Position = WorldPosition::FromVector3(position);
}

float32 UrgencyAt(const ResolveViewPoints& points, const Vector3& center, float32 size)
{
    return points.UrgencyOf({.Size = size, .Center = WorldPosition::FromVector3(center)});
}

class SceneResolveOrderTest : public Testing::HeldAssetImportFixture
{
  protected:
    void SetUp() override
    {
        AssetRegistry::SetAssetDbCacheFactory([] { return std::make_unique<AssetDatabase::AssetDbCache_Sqlite>(); });
        HeldAssetImportFixture::SetUp();
    }

    void TearDown() override
    {
        HeldAssetImportFixture::TearDown();
        AssetRegistry::SetAssetDbCacheFactory({});
    }

    // The registry opens the derived cache of a project that has an asset database file.
    void WriteWorkspaceFiles() override
    {
        std::ofstream(m_Root / kDefaultAssetDatabaseFile) << "{\"format\":\"assetdb\",\"version\":2}\n";
    }

    // A model whose import waits at the gate, with a recorded box of `size` meters.
    GUID RegisterModelOfSize(const std::string& name, float32 size, bool fails = false)
    {
        const GUID model = RegisterHeldModel(fails, false, (name + ".gltf").c_str());
        const float32 half = 0.5f * size;
        const RecordedMeshBounds box{Components::HashMeshName("Tri"), {{0.0f, 0.0f, 0.0f}, {half, half, half}}};
        EXPECT_TRUE(Registry().SetDerivedValue(model, kMeshBoundsDerivedKey, EncodeMeshBounds({&box, 1})))
            << "the project has no derived cache";
        m_LastModel = model;
        return model;
    }

    static ECS::EntityHandle Show(ECS::World& world, const GUID& model, const Vector3& position)
    {
        const ECS::EntityHandle entity = CreateAt(world, position);
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(model);
        world.AddComponentImmediate(entity, renderer);
        return entity;
    }

    static bool IsBound(const ECS::World& world, ECS::EntityHandle entity)
    {
        return world.GetComponent<Components::MeshRenderer>(entity)->meshGpuHandleId != 0;
    }

    // One item of the resolve, after the asset manager gave out what landed.
    void StepOnce(ECS::World& world, SceneResolveService& resolves)
    {
        EngineCore::GetInstance().GetAssetManager().Update();
        resolves.Step(world, &*m_Services, 0us);
    }

    // Whether every model loads: `awaited` of them, and `inLine` behind these.
    static testing::AssertionResult AreLoading(const SceneResolveService& resolves, std::size_t awaited,
                                               std::size_t inLine)
    {
        const SceneResolveCounts counts = resolves.Counts();
        if (counts.LoadingModels == awaited + inLine && counts.ModelsInLine == inLine)
            return testing::AssertionSuccess();
        return testing::AssertionFailure() << counts.LoadingModels << " models load, " << counts.ModelsInLine
                                           << " of these in line";
    }

    // Steps until the order holds the recorded sizes and AreLoading is true.
    testing::AssertionResult StepUntilOrdered(ECS::World& world, SceneResolveService& resolves, std::size_t awaited,
                                              std::size_t inLine)
    {
        const testing::AssertionResult held = Tests::HoldsBeforeHangGuard([&] {
            StepOnce(world, resolves);
            return !resolves.Counts().IsReadingSizes && AreLoading(resolves, awaited, inLine);
        });
        if (held)
            return held;
        return testing::AssertionFailure() << AreLoading(resolves, awaited, inLine).message()
                                           << (resolves.Counts().IsReadingSizes ? "; no size is read" : "");
    }

    // Opens the gate and waits, with no step of the resolve in between, until every load has landed and the surface
    // that all the models share is parsed: from here on no job decides the order of the binds.
    void LandEveryLoad()
    {
        m_Gate.Release();
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        ASSERT_TRUE(Tests::HoldsBeforeHangGuard([&assets] {
            assets.Update();
            return assets.GetInFlightLoadCount() == 0;
        }));
        const SharedPtr<Asset> landed = assets.GetAsset(m_LastModel);
        ASSERT_TRUE(landed);
        if (JobSystem::TaskHandle parse = ParseModelSurfacesOffThread(*m_Services, *landed); parse.IsValid())
            parse.Wait();
    }

    // The estimate that a tracker gives for the work of `resolves`, with no rate measured yet.
    static double SecondsRemaining(SceneResolveService& resolves, SceneLoadTracker& tracker)
    {
        resolves.ReportLoadingWork(tracker);
        SceneLoadTrackerTestAccess::Tick(tracker, std::chrono::steady_clock::now());
        double seconds = 0.0;
        for (const SceneLoadTracker::CategoryStatus& row : tracker.GetStatus().Categories)
            seconds += row.SecondsRemaining;
        return seconds;
    }

    // The names of `entities` in the order in which they bind, one item in each step.
    template <typename Step>
    static std::string OrderOfBinds(const ECS::World& world,
                                    const std::vector<std::pair<const char*, ECS::EntityHandle>>& entities, Step step)
    {
        std::string order;
        std::vector<bool> isBound(entities.size(), false);
        std::size_t left = entities.size();
        const bool allBound = static_cast<bool>(Tests::HoldsBeforeHangGuard([&] {
            step();
            for (std::size_t index = 0; index < entities.size(); ++index)
            {
                if (isBound[index] || !IsBound(world, entities[index].second))
                    continue;
                isBound[index] = true;
                --left;
                order += std::string(order.empty() ? "" : ", ") + entities[index].first;
            }
            return left == 0;
        }));
        return allBound ? order : order + ", and " + std::to_string(left) + " never";
    }

    GUID m_LastModel;
};
} // namespace

TEST(ResolveViewPoints, TheUrgencyIsTheSizeOverTheDistanceToTheNearestCamera)
{
    ECS::World world;
    ResolveViewPoints points;
    points.Read(world, {});
    EXPECT_GT(UrgencyAt(points, {900.0f, 0.0f, 0.0f}, 3.0f), UrgencyAt(points, {1.0f, 0.0f, 0.0f}, 2.0f))
        << "with no camera the size alone counts";
    EXPECT_EQ(UrgencyAt(points, {}, std::numeric_limits<float32>::quiet_NaN()), 0.0f);

    CreateCamera(world, {0.0f, 0.0f, 0.0f});
    points.Read(world, {});
    const float32 tower = UrgencyAt(points, {1000.0f, 0.0f, 0.0f}, 100.0f);
    const float32 crate = UrgencyAt(points, {0.0f, 0.0f, 100.0f}, 1.0f);
    EXPECT_FLOAT_EQ(tower, 0.1f);
    EXPECT_FLOAT_EQ(crate, 0.01f);
    EXPECT_GE(tower, kVisibleUrgency);
    EXPECT_LT(crate, kVisibleUrgency);

    // A split screen: the second camera stands beside the crate.
    CreateCamera(world, {0.0f, 0.0f, 98.0f});
    points.Read(world, {});
    EXPECT_FLOAT_EQ(UrgencyAt(points, {0.0f, 0.0f, 100.0f}, 1.0f), 0.5f);

    points.SetOnly(WorldPosition::FromVector3({1000.0f, 0.0f, 0.0f}));
    points.Read(world, {});
    EXPECT_FLOAT_EQ(UrgencyAt(points, {0.0f, 0.0f, 0.0f}, 100.0f), 0.1f)
        << "the owner's place did not replace the cameras";
}

TEST(ResolveViewPoints, AnOrderIsOldWhenAViewPointIsFarFromItsPlaceAndNotBefore)
{
    const std::chrono::steady_clock::time_point start{1h};
    ECS::World world;
    const ECS::EntityHandle camera = CreateCamera(world, {0.0f, 0.0f, 0.0f});
    ResolveViewPoints points;
    points.Read(world, start);
    EXPECT_FALSE(points.HaveMoved(world, start + 2s)) << "the camera stands";

    MoveTo(world, camera, {500.0f, 0.0f, 0.0f});
    EXPECT_FALSE(points.HaveMoved(world, start + 2500ms)) << "read more than once a second";
    EXPECT_TRUE(points.HaveMoved(world, start + 4s));
    EXPECT_FALSE(points.HaveMoved(world, start + 6s)) << "the camera stands at its new place";

    // A walk of 6 m a second: no step is far, their sum is.
    int newOrders = 0;
    for (int second = 1; second <= 6; ++second)
    {
        MoveTo(world, camera, {500.0f + 6.0f * static_cast<float32>(second), 0.0f, 0.0f});
        newOrders += points.HaveMoved(world, start + 6s + second * 2s);
    }
    EXPECT_EQ(newOrders, 2);
}

TEST(ResolveViewPoints, AnEntityIsPlacedAtTheBoxOfItsMeshOrIsSeenFrom200MetersWithNoRecord)
{
    ECS::World world;
    const ECS::EntityHandle entity = CreateAt(world, {10.0f, 0.0f, 0.0f});
    world.GetComponentForWrite<Components::Transform>(entity)->SetScale(2.0f, 2.0f, 2.0f);
    world.AddComponentImmediate(entity, Components::MeshRenderer{});
    const RecordedMeshBounds box{0, {{0.0f, 3.0f, 0.0f}, {1.0f, 3.0f, 1.0f}}};
    WaitingEntity waiting{.Entity = entity};
    PlaceWaitingEntity(world, {&box, 1}, waiting);
    EXPECT_FLOAT_EQ(waiting.Size, 12.0f);
    EXPECT_FLOAT_EQ((waiting.Center - WorldPosition::FromVector3({10.0f, 6.0f, 0.0f})).Length(), 0.0f);

    CreateCamera(world, {0.0f, 0.0f, 0.0f});
    ResolveViewPoints points;
    points.Read(world, {});
    WaitingEntity noRecord{.Entity = entity};
    PlaceWaitingEntity(world, {}, noRecord);
    EXPECT_GE(UrgencyAt(points, {199.0f, 0.0f, 0.0f}, noRecord.Size), kVisibleUrgency);
    EXPECT_LT(UrgencyAt(points, {201.0f, 0.0f, 0.0f}, noRecord.Size), kVisibleUrgency);
}

TEST(AnimatedHierarchy, AnEntityUnderAnAnimatorIsAnimatedAndACycleOfParentsEnds)
{
    ECS::World world;
    const ECS::EntityHandle character = world.CreateEntity();
    const ECS::EntityHandle hand = world.CreateEntity();
    const ECS::EntityHandle sword = world.CreateEntity();
    const ECS::EntityHandle first = world.CreateEntity();
    const ECS::EntityHandle second = world.CreateEntity();
    world.AddComponentImmediate(character, Components::Animator{});
    world.AddComponentImmediate(hand, Components::Parent{character});
    world.AddComponentImmediate(sword, Components::Parent{hand});
    world.AddComponentImmediate(first, Components::Parent{second});
    world.AddComponentImmediate(second, Components::Parent{first});

    AnimatedHierarchy animated(world);
    EXPECT_TRUE(animated.Holds(character));
    EXPECT_TRUE(animated.Holds(sword));
    EXPECT_TRUE(animated.Holds(hand)) << "the answer kept for the parent is wrong";
    EXPECT_FALSE(animated.Holds(first));
}

// The largest on screen is the farthest away and second in the scene, so neither the distance, nor the scene, nor the
// order in which the files land gives this order. All files are in before the first bind.
TEST_F(SceneResolveOrderTest, AScenesLargestOnScreenBindsFirst)
{
    ECS::World world;
    CreateCamera(world, {0.0f, 0.0f, 0.0f});
    const ECS::EntityHandle farCrate = Show(world, RegisterModelOfSize("far_crate", 1.0f), {0.0f, 0.0f, 100.0f});
    const ECS::EntityHandle tower = Show(world, RegisterModelOfSize("tower", 300.0f), {1000.0f, 0.0f, 0.0f});
    const ECS::EntityHandle nearCrate = Show(world, RegisterModelOfSize("near_crate", 1.0f), {0.0f, 0.0f, 5.0f});
    SceneResolveService resolves;
    resolves.EnqueueWorld(world, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(world, resolves, 3, 0));
    LandEveryLoad();

    EXPECT_EQ(OrderOfBinds(world, {{"far crate", farCrate}, {"tower", tower}, {"near crate", nearCrate}},
                           [&] { StepOnce(world, resolves); }),
              "tower, near crate, far crate");
}

// One model, one far entity and one near one: the far one does not come with the near one.
TEST_F(SceneResolveOrderTest, AFarEntityOfANearModelWaitsForWhatIsLarger)
{
    ECS::World world;
    CreateCamera(world, {0.0f, 0.0f, 0.0f});
    const GUID crate = RegisterModelOfSize("crate", 1.0f);
    const ECS::EntityHandle farCrate = Show(world, crate, {0.0f, 0.0f, 100.0f});
    const ECS::EntityHandle nearCrate = Show(world, crate, {0.0f, 0.0f, 5.0f});
    const ECS::EntityHandle tower = Show(world, RegisterModelOfSize("tower", 100.0f), {1000.0f, 0.0f, 0.0f});
    SceneResolveService resolves;
    resolves.EnqueueWorld(world, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(world, resolves, 2, 0));
    LandEveryLoad();

    EXPECT_EQ(OrderOfBinds(world, {{"far crate", farCrate}, {"near crate", nearCrate}, {"tower", tower}},
                           [&] { StepOnce(world, resolves); }),
              "near crate, tower, far crate");
}

// 256 entities that wait cost as much as one model. Once the near crate is bound, no model is left to register.
TEST_F(SceneResolveOrderTest, TheLoadEstimateLeavesOutAModelThatIsRegistered)
{
    constexpr int kFarCrates = 256;
    SceneLoadTracker beforeTheBind;
    SceneLoadTracker afterTheBind;
    ECS::World world;
    CreateCamera(world, {0.0f, 0.0f, 0.0f});
    const GUID crate = RegisterModelOfSize("crate", 1.0f);
    const ECS::EntityHandle nearCrate = Show(world, crate, {0.0f, 0.0f, 5.0f});
    for (int index = 0; index < kFarCrates; ++index)
        Show(world, crate, {static_cast<float32>(index), 0.0f, 900.0f});
    SceneResolveService resolves;
    resolves.EnqueueWorld(world, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(world, resolves, 1, 0));
    const double whole = SecondsRemaining(resolves, beforeTheBind);
    ASSERT_GT(whole, 0.0);

    LandEveryLoad();
    StepOnce(world, resolves);
    ASSERT_TRUE(IsBound(world, nearCrate));
    ASSERT_EQ(resolves.Counts().HeldEntities, static_cast<std::size_t>(kFarCrates));
    ASSERT_EQ(resolves.Counts().PendingMaterials, 0u);
    EXPECT_NEAR(SecondsRemaining(resolves, afterTheBind) / whole, 1.0 / (1.0 + 257.0 / 256.0), 1e-9);
}

TEST_F(SceneResolveOrderTest, AnAnimatedEntityBindsBeforeTheLargestOnScreen)
{
    ECS::World world;
    CreateCamera(world, {0.0f, 0.0f, 0.0f});
    const ECS::EntityHandle tower = Show(world, RegisterModelOfSize("tower", 100.0f), {200.0f, 0.0f, 0.0f});
    const ECS::EntityHandle walker = Show(world, RegisterModelOfSize("walker", 2.0f), {0.0f, 0.0f, 900.0f});
    const ECS::EntityHandle character = world.CreateEntity();
    world.AddComponentImmediate(character, Components::Animator{});
    world.AddComponentImmediate(walker, Components::Parent{character});
    SceneResolveService resolves;
    resolves.EnqueueWorld(world, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(world, resolves, 2, 0));
    LandEveryLoad();

    EXPECT_EQ(OrderOfBinds(world, {{"tower", tower}, {"walker", walker}}, [&] { StepOnce(world, resolves); }),
              "walker, tower");
}

// A spawn during the load comes before the whole scene, also when its model belongs to the scene. The walk over the
// changed renderers hands over the entities of the scene too, and those keep their place.
TEST_F(SceneResolveOrderTest, OnlyAnEntitySpawnedDuringTheLoadBindsBeforeTheScene)
{
    ECS::World world;
    CreateCamera(world, {0.0f, 0.0f, 0.0f});
    const GUID crate = RegisterModelOfSize("crate", 1.0f);
    const ECS::EntityHandle farCrate = Show(world, crate, {0.0f, 0.0f, 100.0f});
    const ECS::EntityHandle tower = Show(world, RegisterModelOfSize("tower", 100.0f), {1000.0f, 0.0f, 0.0f});
    SceneResolveService resolves;
    resolves.EnqueueWorld(world, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(world, resolves, 2, 0));
    const ECS::EntityHandle spawned = Show(world, crate, {0.0f, 0.0f, 500.0f});
    for (const ECS::EntityHandle entity : {farCrate, tower, spawned})
        resolves.Enqueue(world, &*m_Services, entity);
    LandEveryLoad();

    EXPECT_EQ(OrderOfBinds(world, {{"far crate", farCrate}, {"tower", tower}, {"spawned", spawned}},
                           [&] { StepOnce(world, resolves); }),
              "spawned, tower, far crate");
}

namespace
{
// A scene of models that are 1 m wide. From 900 m nobody sees them well.
class FarSceneResolveOrderTest : public SceneResolveOrderTest
{
  protected:
    static constexpr std::size_t kGroup = 64;

    // Each model is a little farther away than the one before.
    void ShowModels(std::size_t count, float32 distance, bool filesFail = false)
    {
        m_Camera = CreateCamera(m_World, {0.0f, 0.0f, 0.0f});
        for (std::size_t index = 0; index < count; ++index)
        {
            m_Models.push_back(RegisterModelOfSize(std::format("model_{}", index), 1.0f, filesFail));
            m_Entities.push_back(
                Show(m_World, m_Models.back(), {static_cast<float32>(index) * distance / 900.0f, 0.0f, distance}));
        }
    }
    void ShowFarModels(std::size_t count, bool filesFail = false) { ShowModels(count, 900.0f, filesFail); }

    bool AreAllBound() const
    {
        return std::ranges::all_of(m_Entities, [this](ECS::EntityHandle entity) { return IsBound(m_World, entity); });
    }

    ECS::World m_World;
    ECS::EntityHandle m_Camera;
    std::vector<GUID> m_Models;
    std::vector<ECS::EntityHandle> m_Entities;
};

// The engine decodes one file at a time, so the files reach the gate in the order in which the file queue gives them.
class OneDecodeSceneResolveOrderTest : public FarSceneResolveOrderTest
{
  private:
    const GameEngine::Rendering::Tests::ScopedEnvVar m_OneDecode{"GE_ASSET_DECODE_MAX", "1"};
};
} // namespace

// The frame of the hand-over can take seconds and runs no other step, so no file may wait for one.
TEST_F(FarSceneResolveOrderTest, TheHandOverAsksForEveryFile)
{
    ShowFarModels(kGroup + 6);
    SceneResolveService resolves;
    resolves.EnqueueWorld(m_World, &*m_Services);
    EXPECT_TRUE(AreLoading(resolves, kGroup, 6));
    EXPECT_EQ(EngineCore::GetInstance().GetAssetManager().GetInFlightLoadCount(), kGroup + 6);
}

// The textures of a model that is bound and the files that a game asks for load at the default priority.
TEST_F(OneDecodeSceneResolveOrderTest, AFileOfTheDefaultPriorityOvertakesTheLine)
{
    ShowFarModels(kGroup + 6);
    const GUID material = RegisterHeldMaterial(false);
    SceneResolveService resolves;
    resolves.EnqueueWorld(m_World, &*m_Services);
    ASSERT_TRUE(AreLoading(resolves, kGroup, 6));
    (void)EngineCore::GetInstance().GetAssetManager().LoadAssetAsync(material);
    m_Gate.Release();
    ASSERT_TRUE(m_Gate.WaitForEntered(static_cast<int>(kGroup + 7)));
    EXPECT_TRUE(m_Gate.DecodeOrder()[kGroup] == AssetType::Material) << "a far model of the scene came first";
}

// No worker is free to read the sizes. The scene lists its nearest model first, and the line is served from its end.
TEST_F(FarSceneResolveOrderTest, TheNearestModelIsAwaitedBeforeTheSizesAreRead)
{
    const GUID crate = RegisterModelOfSize("crate", 1.0f);
    Show(m_World, crate, {0.0f, 0.0f, 300.0f});
    ShowFarModels(kGroup + 6);
    SceneResolveService resolves;
    const Tests::HeldWorkers workers(EngineCore::GetInstance().GetJobSystem());
    resolves.EnqueueWorld(m_World, &*m_Services);
    StepOnce(m_World, resolves);
    ASSERT_TRUE(resolves.Counts().IsReadingSizes);
    ASSERT_TRUE(AreLoading(resolves, kGroup, 7));

    const ECS::EntityHandle spawned = Show(m_World, crate, {0.0f, 0.0f, 900.0f});
    resolves.Enqueue(m_World, &*m_Services, spawned);
    EXPECT_TRUE(AreLoading(resolves, kGroup, 7)) << "the model stood in line, so its spawn took it out";
}

TEST_F(FarSceneResolveOrderTest, EveryVisibleModelIsAwaitedOnceTheSizesAreRead)
{
    ShowModels(kGroup + 6, 10.0f);
    SceneResolveService resolves;
    {
        const Tests::HeldWorkers workers(EngineCore::GetInstance().GetJobSystem());
        resolves.EnqueueWorld(m_World, &*m_Services);
        StepOnce(m_World, resolves);
        EXPECT_TRUE(AreLoading(resolves, kGroup, 6)) << "nobody knows the sizes yet";
    }
    EXPECT_TRUE(StepUntilOrdered(m_World, resolves, kGroup + 6, 0));
}

// A game can make its camera in a script, some frames after the hand-over.
TEST_F(FarSceneResolveOrderTest, WithNoCameraOnlyTheFirstFilesAreAwaited)
{
    ShowModels(kGroup + 6, 10.0f);
    m_World.DestroyEntityImmediate(m_Camera);
    SceneResolveService resolves;
    resolves.EnqueueWorld(m_World, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(m_World, resolves, kGroup, 6)) << "nobody knows what is visible";

    CreateCamera(m_World, {0.0f, 0.0f, 0.0f});
    EXPECT_TRUE(StepUntilOrdered(m_World, resolves, kGroup + 6, 0)) << "the order did not see the new camera";
}

// The files of the first group are not in the project, so their loads end at once.
TEST_F(FarSceneResolveOrderTest, TheNextFilesAreAwaitedWhenTheFirstOnesEnd)
{
    ShowFarModels(kGroup + 6);
    for (std::size_t index = 0; index < kGroup; ++index)
        Show(m_World, GUID::Generate(), {0.0f, 0.0f, 500.0f});
    SceneResolveService resolves;
    resolves.EnqueueWorld(m_World, &*m_Services);
    ASSERT_TRUE(AreLoading(resolves, kGroup, kGroup + 6));
    EXPECT_TRUE(StepUntilOrdered(m_World, resolves, kGroup, 6));
}

TEST_F(FarSceneResolveOrderTest, FilesThatNobodySeesWellStandInLineAndASpawnDoesNot)
{
    constexpr std::size_t kModels = 140;
    ShowFarModels(kModels);
    SceneResolveService resolves;
    resolves.EnqueueWorld(m_World, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(m_World, resolves, kGroup, kModels - kGroup));
    for (int step = 0; step < 8; ++step)
        StepOnce(m_World, resolves);
    EXPECT_TRUE(AreLoading(resolves, kGroup, kModels - kGroup)) << "a step took more out of the line";

    const ECS::EntityHandle spawned = Show(m_World, m_Models.back(), {0.0f, 0.0f, 900.0f});
    resolves.Enqueue(m_World, &*m_Services, spawned);
    EXPECT_TRUE(AreLoading(resolves, kGroup + 1, kModels - kGroup - 1)) << "the spawned entity stands in line";

    LandEveryLoad();
    StepOnce(m_World, resolves);
    EXPECT_TRUE(AreLoading(resolves, 0, 0));
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        StepOnce(m_World, resolves);
        return AreAllBound();
    }));
}

TEST_F(FarSceneResolveOrderTest, AModelThatTheCameraComesNearLeavesTheLine)
{
    ShowFarModels(kGroup + 6);
    SceneResolveService resolves;
    resolves.EnqueueWorld(m_World, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(m_World, resolves, kGroup, 6));
    const ECS::EntityHandle crate =
        Show(m_World, RegisterModelOfSize("crate", 1.0f), {0.0f, 0.0f, -900.0f});
    resolves.EnqueueWorld(m_World, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(m_World, resolves, kGroup, 7));

    MoveTo(m_World, m_Camera, {0.0f, 0.0f, -895.0f});
    EXPECT_TRUE(StepUntilOrdered(m_World, resolves, kGroup + 1, 6)) << "the order did not follow the camera";
    LandEveryLoad();
    StepOnce(m_World, resolves);
    EXPECT_TRUE(IsBound(m_World, crate));
}

TEST_F(FarSceneResolveOrderTest, FilesThatDoNotLoadLeaveTheLine)
{
    ShowFarModels(kGroup + 6, true);
    SceneResolveService resolves;
    const SceneResolveBatch batch = resolves.EnqueueWorld(m_World, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(m_World, resolves, kGroup, 6));
    m_Gate.Release();
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        StepOnce(m_World, resolves);
        return resolves.IsBatchComplete(batch);
    }));
    EXPECT_TRUE(AreLoading(resolves, 0, 0));
}

TEST_F(FarSceneResolveOrderTest, ADrainReturnsWithTheSceneBound)
{
    ShowFarModels(kGroup + 6);
    SceneResolveService resolves;
    const SceneResolveBatch batch = resolves.EnqueueWorld(m_World, &*m_Services);
    m_Gate.Release();
    resolves.DrainNow(m_World, &*m_Services);
    EXPECT_TRUE(resolves.IsBatchComplete(batch));
    EXPECT_TRUE(AreAllBound());
}

TEST_F(FarSceneResolveOrderTest, AnInvalidatedModelInLineKeepsItsPlace)
{
    ShowFarModels(kGroup + 6);
    SceneResolveService resolves;
    resolves.EnqueueWorld(m_World, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(m_World, resolves, kGroup, 6));
    resolves.EvictModels(&*m_Services, m_Models);
    StepOnce(m_World, resolves);
    EXPECT_TRUE(AreLoading(resolves, kGroup, 6));
    m_Gate.Release();
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        StepOnce(m_World, resolves);
        return AreAllBound();
    }));
}

TEST_F(FarSceneResolveOrderTest, AStepThatWaitsAllocatesNothing)
{
    ShowFarModels(kGroup + 6);
    SceneResolveService resolves;
    resolves.EnqueueWorld(m_World, &*m_Services);
    ASSERT_TRUE(StepUntilOrdered(m_World, resolves, kGroup, 6));
    for (int warm = 0; warm < 200; ++warm)
        resolves.Step(m_World, &*m_Services, 0us);

    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    for (int step = 0; step < 100; ++step)
        resolves.Step(m_World, &*m_Services, 0us);
    EXPECT_EQ(allocations.Count(), 0u);
}

// The editor's build orders by its Scene View and not by the cameras of the game.
TEST_F(SceneResolveOrderTest, AnEditorBuildBringsFirstWhatTheSceneViewSees)
{
    ECS::World world;
    CreateCamera(world, {0.0f, 0.0f, 0.0f});
    const ECS::EntityHandle atTheCamera = Show(world, RegisterModelOfSize("camera_crate", 1.0f), {0.0f, 0.0f, 5.0f});
    const ECS::EntityHandle atTheView = Show(world, RegisterModelOfSize("view_crate", 1.0f), {0.0f, 0.0f, 700.0f});
    SceneBuildPump build;
    build.SetViewPoint(WorldPosition::FromVector3({0.0f, 0.0f, 695.0f}));
    build.Begin(world, *m_Services);
    ASSERT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        build.StepBudgeted(world, *m_Services, 0ms);
        return EngineCore::GetInstance().GetAssetManager().GetInFlightLoadCount() == 2;
    }));
    LandEveryLoad();
    const auto step = [&] {
        EngineCore::GetInstance().GetAssetManager().Update();
        build.StepBudgeted(world, *m_Services, 0ms);
    };
    EXPECT_EQ(OrderOfBinds(world, {{"at the camera", atTheCamera}, {"at the view", atTheView}}, step),
              "at the view, at the camera");
}

} // namespace GameEngine::Engine::Renderer
