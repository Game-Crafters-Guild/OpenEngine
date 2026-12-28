// NavigationSurface's baked data: a mesh surface saved as a .navsurface file and opened again
// loads its tiles instead of baking them, agents walk them while the bake waits for its sources, and
// the tiles whose ground changed since are stale until their rebake.
#include "NavigationSourceCollector.h"
#include "NavigationTestModels.h"
#include "NavigationTestSurfaces.h"

#include "EngineLogCapture.h"
#include "ImportGate.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationMovementSystem.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/SceneResolveService.h"
#include "Memory/AllocationCountScope.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/NavSurfaceFile.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "TerrainECS/TerrainService.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;

namespace
{

using Components::NavigationBakePhase;
using Components::NavigationBakeWait;
using Components::NavigationSurface;
using GameEngine::Testing::ImportGate;

constexpr float32 kFrame = 1.0f / 60.0f;

// The ground of the tests with banks reaches this far from the origin.
constexpr float32 kOwnBankHalfExtent = 20.0f;
// A surface over the 96 m box about the origin: 3 x 3 tiles of 32 m from (-48, -48).
constexpr float32 kSurfaceHalfExtent = 48.0f;
constexpr uint32 kSurfaceTiles = 9;

// A model whose decode waits at the gate.
class HeldModelAsset final : public ModelAsset
{
public:
    HeldModelAsset(const GUID& guid, const std::filesystem::path& path, ImportGate& gate)
        : ModelAsset(guid, path), m_Gate(gate)
    {
    }

    bool Load() override
    {
        m_Gate.Hold(AssetType::Model);
        return ModelAsset::Load();
    }
    bool LoadFromData(std::span<const uint8> data) override
    {
        m_Gate.Hold(AssetType::Model);
        return ModelAsset::LoadFromData(data);
    }

private:
    ImportGate& m_Gate;
};

class NavigationSurfaceBakedDataTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        // Engine::Initialize moves the CWD to WorkspaceDirectory, and Windows refuses to remove a
        // directory containing the CWD.
        originalCwd = std::filesystem::current_path();
        testDir = std::filesystem::temp_directory_path() /
                  ("ge_nav_baked_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(testDir);

        engine = std::make_unique<EngineCore>();
        ApplicationConfig config;
        config.WorkspaceDirectory = testDir.string();
        config.AssetDirectory = testDir.string();
        config.AssetDatabaseFile = "AssetDatabase.assetdb";
        config.AssetDatabaseCacheDirectory = ".Cache/AssetDatabase";
        ASSERT_TRUE(engine->Initialize(config));
        assetRoot = engine->GetAssetManager().GetAssetRoot();
        ASSERT_FALSE(assetRoot.empty());
        NavigationService::Initialize();
    }

    void TearDown() override
    {
        // A held decode runs on a worker that the shutdown joins.
        modelGate.Release();
        if (engine)
            engine->DisableRenderingLoop();
        worlds.clear();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
        if (engine)
        {
            engine->Shutdown();
            engine.reset();
        }
        std::error_code ec;
        std::filesystem::current_path(originalCwd, ec);
        std::filesystem::remove_all(testDir, ec);
    }

    // A scene: level ground, a static 4 m crate centred at (crateX, crateZ) and a mesh surface,
    // whose BakedData is `bakedData` when that is not null.
    std::pair<ECS::World*, ECS::Entity> OpenScene(float32 crateX, float32 crateZ, const GUID& bakedData = GUID{},
                                                  float32 surfaceHalfExtent = kSurfaceHalfExtent,
                                                  float32 groundHalfExtent = 1000.0f)
    {
        ECS::World& world = *worlds.emplace_back(std::make_unique<ECS::World>());
        RegisterNavigationWorldHooks(world);
        PathfindingECS::Testing::CreateGroundPlane(world, groundHalfExtent);

        AddStaticBox(world, {crateX, 2.0, crateZ}, {2.0f, 2.0f, 2.0f});

        auto entity = world.Create();
        NavigationSurface surface{};
        surface.FitBounds = false;
        surface.Extent = {surfaceHalfExtent, 50.0f, surfaceHalfExtent};
        if (!bakedData.IsNull())
            surface.BakedData.Set(bakedData);
        entity.Set(surface);
        world.ProcessCommands();
        return {&world, entity};
    }

    static ECS::Entity AddStaticBox(ECS::World& world, const Mathematics::WorldPosition& center,
                                    const Mathematics::Vector3& halfExtents)
    {
        ECS::Entity entity = world.Create();
        Components::PhysicsBody body{};
        body.motionType = Physics::MotionType::Static;
        entity.Set(body);
        entity.Set(Components::PhysicsCollider{});
        Components::BoxColliderShape box{};
        box.halfExtentsX = halfExtents.x;
        box.halfExtentsY = halfExtents.y;
        box.halfExtentsZ = halfExtents.z;
        entity.Set(box);
        entity.Set(Components::Transform{});
        Components::WorldTransform placed{};
        placed.Position = center;
        placed.Version = 1u;
        entity.Set(placed);
        world.ProcessCommands();
        return entity;
    }

    // What the bake of a surface with saved tiles found stale. The update that ends the bake also starts the rebake
    // and takes in each tile that is ready, so the tiles built so far count too.
    struct FirstBaked
    {
        uint32 StaleTiles = 0;
        int32 NamedX = 0;
        int32 NamedZ = 0;
    };

    // Updates a NavigationSurfaceSystem until the surface's bake and its rebakes settle: tile jobs
    // run on the engine's workers, and the baked data loads through the asset manager.
    static FirstBaked Settle(ECS::World& world, ECS::Entity& entity)
    {
        NavigationSurfaceSystem system;
        return Settle(system, world, entity);
    }

    static FirstBaked Settle(NavigationSurfaceSystem& system, ECS::World& world, ECS::Entity& entity)
    {
        FirstBaked first;
        bool baked = false;
        const auto deadline = std::chrono::steady_clock::now() + Tests::kHangGuard;
        while (std::chrono::steady_clock::now() < deadline)
        {
            system.Update(world, kFrame);
            world.ProcessCommands();
            const NavigationSurface& state = *entity.Get<NavigationSurface>();
            if (state.BakePhase == NavigationBakePhase::Baking || state.BakePhase == NavigationBakePhase::Waiting)
                continue;
            if (!baked)
            {
                baked = true;
                first = {state.StaleTiles + state.TilesBuilt, state.BlockingTileX, state.BlockingTileZ};
            }
            if (state.BakePhase != NavigationBakePhase::Baked || state.TilesDirty + state.TilesBaking == 0)
                return first;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return first;
    }

    // Writes the surface's baked tiles beside the scene and returns the file's asset; `damage`, when
    // given, changes the file's data before it is written.
    GUID SaveBakedData(ECS::World& world, ECS::Entity& entity, std::vector<uint8>& outBytes,
                       void (*damage)(Pathfinding::NavSurfaceData&) = nullptr)
    {
        EXPECT_TRUE(Navigation::WriteBakedSurface(world, entity.GetHandle(), outBytes));
        if (damage)
        {
            Pathfinding::NavSurfaceData data;
            std::string error;
            EXPECT_TRUE(Pathfinding::ReadNavSurface(outBytes, data, error)) << error;
            damage(data);
            EXPECT_TRUE(Pathfinding::WriteNavSurface(data, outBytes));
        }
        const std::filesystem::path file = assetRoot / "Level.navsurface";
        std::ofstream(file, std::ios::binary)
            .write(reinterpret_cast<const char*>(outBytes.data()), static_cast<std::streamsize>(outBytes.size()));
        const auto registered = engine->GetAssetManager().GetRegistry().RegisterAssetByPath(file);
        EXPECT_TRUE(registered.IsOk());
        return registered.IsOk() ? registered.Value() : GUID{};
    }

    // Registers a model whose every load waits at `modelGate`, and shows it at the origin of `world`: a floor
    // over tile (1, 1) that the scene of OpenScene does not hold.
    ECS::Entity ShowHeldModel(ECS::World& world, GUID& outModel, const std::string& file = "NavigationFloor.obj")
    {
        AssetTypeRegistry& types = engine->GetAssetManager().GetRegistry().GetTypeRegistry();
        AssetTypeRegistration held;
        EXPECT_TRUE(types.TryGetAssetTypeRegistration(AssetType::Model, held));
        types.UnregisterAssetType(AssetType::Model);
        held.factory = [this](const AssetMetadata& metadata) -> SharedPtr<Asset> {
            return std::make_shared<HeldModelAsset>(metadata.Guid, metadata.Path, modelGate);
        };
        EXPECT_TRUE(types.RegisterAssetType(held));
        outModel = PathfindingECS::Testing::RegisterFloorModel(engine->GetAssetManager(), file);
        EXPECT_FALSE(outModel.IsNull());
        ECS::Entity renderer = PathfindingECS::Testing::CreateModelRenderer(world, outModel);
        world.ProcessCommands();
        return renderer;
    }

    // Bakes the scene of OpenScene over 96 m and saves its tiles, then opens the scene again with the tiles over a
    // surface of `halfExtent` for an agent of `agentRadius` and with a held model in it, and updates `system` until
    // the bake waits for the model.
    std::pair<ECS::World*, ECS::Entity> ReopenAndWaitForTheModel(NavigationSurfaceSystem& system,
                                                                 float32 halfExtent = kSurfaceHalfExtent,
                                                                 float32 agentRadius = NavigationSurface{}.AgentRadius)
    {
        auto [baked, bakedSurface] = OpenScene(8.0f, 8.0f);
        Settle(*baked, bakedSurface);
        EXPECT_EQ(bakedSurface.Get<NavigationSurface>()->BakePhase, NavigationBakePhase::Baked);
        std::vector<uint8> saved;
        const GUID file = SaveBakedData(*baked, bakedSurface, saved);

        auto [reopened, surface] = OpenScene(8.0f, 8.0f, file, halfExtent);
        reopened->GetComponentForWrite<NavigationSurface>(surface.GetHandle())->AgentRadius = agentRadius;
        GUID model;
        ShowHeldModel(*reopened, model);
        UpdateUntilItWaitsForAModel(system, *reopened, surface);
        return {reopened, surface};
    }

    // Two banks beside the ground of OpenScene, each over a gap of 10 m, baked and saved. Then the scene opens again
    // with the tiles, with a bridge over the gap at +X that the save does not hold, and with a held model. Updates
    // `system` until the bake waits for the model.
    std::pair<ECS::World*, ECS::Entity> ReopenBanksWithABridge(NavigationSurfaceSystem& system)
    {
        const auto openBanks = [this](const GUID& bakedData) {
            auto scene = OpenScene(8.0f, 8.0f, bakedData, kSurfaceHalfExtent, kOwnBankHalfExtent);
            AddStaticBox(*scene.first, {38.0, -0.5, -8.0}, {8.0f, 0.5f, 8.0f});
            AddStaticBox(*scene.first, {-38.0, -0.5, -8.0}, {8.0f, 0.5f, 8.0f});
            return scene;
        };
        auto [baked, bakedSurface] = openBanks(GUID{});
        Settle(*baked, bakedSurface);
        std::vector<uint8> saved;
        const GUID file = SaveBakedData(*baked, bakedSurface, saved);

        auto [reopened, surface] = openBanks(file);
        AddStaticBox(*reopened, {25.0, -0.5, -8.0}, {6.0f, 0.5f, 4.0f});
        GUID model;
        ShowHeldModel(*reopened, model);
        UpdateUntilItWaitsForAModel(system, *reopened, surface);
        EXPECT_TRUE(surface.Get<NavigationSurface>()->MapHoldsBake);
        return {reopened, surface};
    }

    static void Update(NavigationSurfaceSystem& system, ECS::World& world, uint32 updates = 1)
    {
        for (uint32 update = 0; update < updates; ++update)
        {
            system.Update(world, kFrame);
            world.ProcessCommands();
        }
    }

    static void UpdateUntilItWaitsForAModel(NavigationSurfaceSystem& system, ECS::World& world, ECS::Entity& surface)
    {
        EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] {
            Update(system, world);
            return WaitsForAModel(surface);
        })) << Navigation::FormatBakeStatus(*surface.Get<NavigationSurface>());
    }

    // An agent at (x, 0, z) with an order to `destination`.
    static ECS::EntityHandle OrderAnAgent(ECS::World& world, float32 x, float32 z,
                                          const Mathematics::WorldPosition& destination)
    {
        auto agent = world.Create();
        agent.Set(Components::NavigationAgent{});
        Components::Transform transform{};
        transform.Position = Mathematics::WorldPosition{x, 0.0, z};
        agent.Set(transform);
        Components::WorldTransform placed{};
        placed.Position = transform.Position;
        placed.Version = 1u;
        agent.Set(placed);
        world.ProcessCommands();
        EXPECT_TRUE(Navigation::SetDestination(world, agent.GetHandle(), destination));
        return agent.GetHandle();
    }

    // The systems that solve the paths of a world's agents and move the agents.
    struct WalkingAgents
    {
        ECS::World& World;
        NavigationPathfindingSystem Paths{};
        NavigationMovementSystem Movement{};

        void Step(uint32 steps)
        {
            for (uint32 step = 0; step < steps; ++step)
            {
                Paths.Update(World, kFrame);
                Movement.Update(World, kFrame);
                World.ProcessCommands();
            }
        }
    };

    static bool WaitsForAModel(ECS::Entity& surface)
    {
        const NavigationSurface& state = *surface.Get<NavigationSurface>();
        return state.BakePhase == NavigationBakePhase::Waiting && state.BakeWait == NavigationBakeWait::Model;
    }

    // Updates `system` until its bake waits for `model`.
    static testing::AssertionResult UpdateUntilItWaitsFor(NavigationSurfaceSystem& system, ECS::World& world,
                                                          ECS::Entity& surface, const GUID& model)
    {
        return Tests::HoldsBeforeHangGuard([&] {
            Update(system, world);
            return WaitsForAModel(surface) && surface.Get<NavigationSurface>()->BlockingModel.ToGuid() == model;
        });
    }

    static uint32 TileCount(ECS::World& world, ECS::Entity& entity)
    {
        const auto* mesh = ResolveNavigationSurfaceMesh(world, *entity.Get<NavigationSurface>());
        return mesh ? mesh->GetTileCount() : 0u;
    }

    std::filesystem::path testDir;
    std::filesystem::path originalCwd;
    std::filesystem::path assetRoot;
    ImportGate modelGate;
    std::unique_ptr<EngineCore> engine;
    std::vector<std::unique_ptr<ECS::World>> worlds;
};

} // namespace

// The scene opened again in a fresh world loads every tile from the file: no tile is built, none is
// stale, and the surface would save the same bytes. Red when anything but content (a counter, a
// handle) feeds a tile's hash.
TEST_F(NavigationSurfaceBakedDataTest, AReopenedSceneLoadsItsTilesWithoutABake)
{
    auto [baked, bakedSurface] = OpenScene(0.0f, 0.0f);
    Settle(*baked, bakedSurface);
    ASSERT_EQ(bakedSurface.Get<NavigationSurface>()->BakePhase, NavigationBakePhase::Baked);
    std::vector<uint8> saved;
    const GUID file = SaveBakedData(*baked, bakedSurface, saved);

    auto [reopened, surface] = OpenScene(0.0f, 0.0f, file);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        Settle(*reopened, surface);
        Logger::Log::Flush();
    }

    const NavigationSurface& state = *surface.Get<NavigationSurface>();
    ASSERT_EQ(state.BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(state);
    EXPECT_EQ(state.TilesBuilt, 0u);
    EXPECT_EQ(state.StaleTiles, 0u);
    const std::string prefix =
        "[PathfindingECS] Navigation surface on entity " + surface.GetHandle().ToString() + ": ";
    const size_t startLine = TestLog::FindLogLineIndex(lines, prefix + "Baking: 0 of 9 tiles, from saved data");
    const size_t finishLine = TestLog::FindLogLineIndex(lines, prefix + "Baked: 9 tiles,");
    EXPECT_LT(startLine, lines.size()) << "expected start log to say the tiles load from saved data";
    EXPECT_LT(finishLine, lines.size()) << "expected completion log";
    if (startLine < lines.size() && finishLine < lines.size())
        EXPECT_LT(startLine, finishLine);
    EXPECT_EQ(TileCount(*reopened, surface), TileCount(*baked, bakedSurface));
    std::vector<uint8> resaved;
    ASSERT_TRUE(Navigation::WriteBakedSurface(*reopened, surface.GetHandle(), resaved));
    EXPECT_EQ(resaved, saved);
}

// The crate moved from tile (1, 1) to tile (2, 1) between the save and the reopen: exactly those
// two tiles load stale, the notice names one, and they and nothing else rebake.
TEST_F(NavigationSurfaceBakedDataTest, AMovedCrateMakesExactlyItsTilesStale)
{
    auto [baked, bakedSurface] = OpenScene(8.0f, 8.0f);
    Settle(*baked, bakedSurface);
    ASSERT_EQ(bakedSurface.Get<NavigationSurface>()->BakePhase, NavigationBakePhase::Baked);
    std::vector<uint8> saved;
    const GUID file = SaveBakedData(*baked, bakedSurface, saved);

    auto [reopened, surface] = OpenScene(40.0f, 8.0f, file);
    const FirstBaked first = Settle(*reopened, surface);

    EXPECT_EQ(first.StaleTiles, 2u);
    const std::set<std::pair<int32, int32>> expected = {{1, 1}, {2, 1}};
    EXPECT_TRUE(expected.contains({first.NamedX, first.NamedZ})) << first.NamedX << ", " << first.NamedZ;
    const NavigationSurface& state = *surface.Get<NavigationSurface>();
    ASSERT_EQ(state.BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(state);
    EXPECT_EQ(state.TilesBuilt, 2u);
    EXPECT_EQ(state.StaleTiles, 0u);
}

// A tile with no walkable area (here, the ring of tiles past the ground's edge) is saved with its
// hash like any other, so the reopened scene builds none.
TEST_F(NavigationSurfaceBakedDataTest, EmptyTilesAreSavedAndReopenWithoutABake)
{
    // 5 x 5 tiles of 32 m from -80; the ground covers -40 to 40, so the outer ring holds nothing.
    auto [baked, bakedSurface] = OpenScene(0.0f, 0.0f, GUID{}, 80.0f, 40.0f);
    Settle(*baked, bakedSurface);
    ASSERT_EQ(bakedSurface.Get<NavigationSurface>()->BakePhase, NavigationBakePhase::Baked);
    ASSERT_LT(TileCount(*baked, bakedSurface), 25u);
    std::vector<uint8> saved;
    const GUID file = SaveBakedData(*baked, bakedSurface, saved);

    auto [reopened, surface] = OpenScene(0.0f, 0.0f, file, 80.0f, 40.0f);
    Settle(*reopened, surface);

    const NavigationSurface& state = *surface.Get<NavigationSurface>();
    ASSERT_EQ(state.BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(state);
    EXPECT_EQ(state.TilesBuilt, 0u);
    EXPECT_EQ(state.StaleTiles, 0u);
}

// A saved tile whose bytes are damaged (cut to 100 bytes, its header still declaring the rest) is
// refused by the mesh, counted as stale and rebuilt; every other tile loads.
TEST_F(NavigationSurfaceBakedDataTest, ADamagedSavedTileRebakesAndTheRestLoad)
{
    auto [baked, bakedSurface] = OpenScene(0.0f, 0.0f);
    Settle(*baked, bakedSurface);
    ASSERT_EQ(bakedSurface.Get<NavigationSurface>()->BakePhase, NavigationBakePhase::Baked);
    std::vector<uint8> saved;
    const GUID file = SaveBakedData(*baked, bakedSurface, saved, [](Pathfinding::NavSurfaceData& data) {
        for (Pathfinding::NavSurfaceTile& tile : data.Profiles[0].Charts[0].Tiles)
            if (tile.Data.size() > 100)
            {
                tile.Data.resize(100);
                return;
            }
    });

    auto [reopened, surface] = OpenScene(0.0f, 0.0f, file);
    const FirstBaked first = Settle(*reopened, surface);

    EXPECT_EQ(first.StaleTiles, 1u);
    const NavigationSurface& state = *surface.Get<NavigationSurface>();
    ASSERT_EQ(state.BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(state);
    EXPECT_EQ(state.TilesBuilt, 1u);
    EXPECT_EQ(state.StaleTiles, 0u);
    EXPECT_EQ(TileCount(*reopened, surface), TileCount(*baked, bakedSurface));
}

// The saved tiles are in the map before the bake waits for a model that has not loaded: an agent gets its
// path over them while the bake waits.
TEST_F(NavigationSurfaceBakedDataTest, AnAgentWalksTheSavedTilesWhileTheBakeWaitsForAModel)
{
    NavigationSurfaceSystem surfaces;
    auto [world, surface] = ReopenAndWaitForTheModel(surfaces);

    const ECS::EntityHandle agent = OrderAnAgent(*world, -30.0f, -30.0f, {30.0f, 0.0f, 30.0f});
    NavigationPathfindingSystem paths;
    paths.Update(*world, kFrame);
    world->ProcessCommands();

    EXPECT_EQ(Navigation::GetStatus(*world, agent).State, Navigation::AgentState::Walking);
    EXPECT_EQ(TileCount(*world, surface), kSurfaceTiles);
    EXPECT_TRUE(WaitsForAModel(surface));
    EXPECT_FALSE(modelGate.IsReleased());
}

// Once the model is in, the bake checks the tiles that serve: the tile that the model lies on is stale and
// is built again, and the others stay in the map as they are.
TEST_F(NavigationSurfaceBakedDataTest, OnlyTheTileUnderAModelThatCameLateRebakes)
{
    NavigationSurfaceSystem system;
    auto [world, surface] = ReopenAndWaitForTheModel(system);
    const uint64 servedVersion = surface.Get<NavigationSurface>()->BakeVersion;
    EXPECT_EQ(servedVersion, kSurfaceTiles);

    modelGate.Release();
    const FirstBaked first = Settle(system, *world, surface);

    EXPECT_EQ(first.StaleTiles, 1u);
    EXPECT_EQ(std::pair(first.NamedX, first.NamedZ), std::pair(1, 1));
    const NavigationSurface& state = *surface.Get<NavigationSurface>();
    ASSERT_EQ(state.BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(state);
    EXPECT_EQ(state.TilesBuilt, 1u);
    EXPECT_EQ(state.StaleTiles, 0u);
    EXPECT_EQ(state.BakeVersion, servedVersion + 1) << "a tile that did not change went into the map again";
}

// Tiles saved for other bounds or for another agent do not serve while the bake waits: the surface covers other
// ground now, or a wider agent would walk through gaps that are too narrow for it.
TEST_F(NavigationSurfaceBakedDataTest, TilesSavedForOtherBoundsOrAnotherAgentDoNotServe)
{
    const std::pair<float32, float32> cases[] = {{80.0f, NavigationSurface{}.AgentRadius}, {kSurfaceHalfExtent, 1.5f}};
    for (const auto& [halfExtent, agentRadius] : cases)
    {
        SCOPED_TRACE(testing::Message() << "half extent " << halfExtent << ", agent radius " << agentRadius);
        std::vector<std::string> lines;
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        NavigationSurfaceSystem system;
        auto [world, surface] = ReopenAndWaitForTheModel(system, halfExtent, agentRadius);
        Update(system, *world, 10);

        EXPECT_FALSE(surface.Get<NavigationSurface>()->MapHoldsBake);
        EXPECT_EQ(TileCount(*world, surface), 0u);
        Logger::Log::Flush();
        const char* const reason = halfExtent != kSurfaceHalfExtent ? "made for other bounds"
                                                                    : "made for another cell size or agent";
        EXPECT_EQ(std::ranges::count_if(lines, [reason](const std::string& line) {
                      return line.find("its saved tiles are not used") != std::string::npos &&
                             line.find(reason) != std::string::npos;
                  }), 1);
    }
}

// The scene's resolve loads the models of the entities that it holds, in its own order. The bake waits for such
// a model and requests nothing: here the model left memory after the resolve loaded it, and it stays out.
TEST_F(NavigationSurfaceBakedDataTest, TheBakeDoesNotRequestAModelThatTheSceneResolveHolds)
{
    ASSERT_TRUE(engine->EnableRenderingLoop(nullptr));
    Engine::Renderer::SceneResolveService& resolves = engine->GetRenderingLoop()->GetSceneResolveService();
    AssetManager& assets = engine->GetAssetManager();
    auto [world, surface] = OpenScene(8.0f, 8.0f);
    GUID model;
    ECS::Entity renderer = ShowHeldModel(*world, model);
    modelGate.Release();
    resolves.EnqueueWorld(*world, nullptr);
    ASSERT_TRUE(Tests::HoldsBeforeHangGuard([&] { return assets.IsAssetLoaded(model); }));
    assets.UnloadAsset(model);
    ASSERT_FALSE(assets.IsAssetLoaded(model));
    ASSERT_EQ(modelGate.Entered(), 1);

    NavigationSurfaceSystem system;
    for (uint32 update = 0; update < 100; ++update)
    {
        system.Update(*world, kFrame);
        world->ProcessCommands();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(WaitsForAModel(surface)) << Navigation::FormatBakeStatus(*surface.Get<NavigationSurface>());
    EXPECT_EQ(modelGate.Entered(), 1) << "the bake requested a model that the scene's resolve loads";

    // Once the resolve lets go of the entity, the bake loads the model itself.
    ASSERT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        resolves.Step(*world, nullptr, std::chrono::milliseconds(1));
        return !resolves.IsResolving(*world, renderer.GetHandle());
    }));
    Settle(system, *world, surface);
    EXPECT_EQ(surface.Get<NavigationSurface>()->BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(*surface.Get<NavigationSurface>());
    EXPECT_TRUE(assets.IsAssetLoaded(model));
}

// The file queue decodes a few files at a time and takes them in the order of their requests. A scene requests its
// saved tiles before its models, so they serve while a model holds each place of the queue.
TEST_F(NavigationSurfaceBakedDataTest, ASceneRequestsItsSavedTilesBeforeItsModels)
{
    ASSERT_TRUE(engine->EnableRenderingLoop(nullptr));
    auto [baked, bakedSurface] = OpenScene(8.0f, 8.0f);
    Settle(*baked, bakedSurface);
    std::vector<uint8> saved;
    const GUID file = SaveBakedData(*baked, bakedSurface, saved);

    auto [world, surface] = OpenScene(8.0f, 8.0f, file);
    constexpr int kModels = 64;
    for (int model = 0; model < kModels; ++model)
    {
        GUID held;
        ShowHeldModel(*world, held, "Floor" + std::to_string(model) + ".obj");
    }
    engine->GetRenderingLoop()->GetSceneResolveService().EnqueueWorld(*world, nullptr);

    NavigationSurfaceSystem system;
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        Update(system, *world);
        return surface.Get<NavigationSurface>()->MapHoldsBake;
    })) << "the saved tiles wait behind the models";
    EXPECT_FALSE(modelGate.IsReleased());
    EXPECT_LT(modelGate.Entered(), kModels) << "the queue took every model at once, so this test shows no order";
}

// The lowest height of a terrain is not final while its height modifiers load. The saved tiles of a surface that is
// fitted to it serve all the same: they keep the low height that they were saved with, so an agent on them walks at the
// height of the ground. The bake keeps them once the terrain's own height is there.
TEST_F(NavigationSurfaceBakedDataTest, AFittedSurfaceUsesItsSavedTilesBeforeTheLowestHeightIsFinal)
{
    // The engine starts its world services only with its rendering loop; its shutdown stops them.
    TerrainECS::TerrainService::Initialize();
    const auto openFitted = [this](const GUID& file) {
        auto [world, surface] = OpenScene(8.0f, 8.0f, file);
        world->GetComponentForWrite<NavigationSurface>(surface.GetHandle())->FitBounds = true;
        TerrainECS::TerrainData* terrain = PathfindingECS::Testing::CreateFlatTerrain(*world);
        return std::tuple(world, surface, terrain);
    };
    // A pit of 5 m: samples 20 to 28 are world -44 to -36 m on the 1 m lattice from -64.
    const auto digPit = [](TerrainECS::TerrainData& terrain) {
        for (uint32 z = 20; z <= 28; ++z)
            for (uint32 x = 20; x <= 28; ++x)
                terrain.Heightfield.SetSample(x, z, -0.5f);
        terrain.Quadtree.Build(terrain.Heightfield, terrain.Config.LODLevels); // the terrain's height range
        terrain.MarkRegionDirty(20, 20, 29, 29);
    };
    auto [baked, bakedSurface, bakedTerrain] = openFitted(GUID{});
    digPit(*bakedTerrain);
    Settle(*baked, bakedSurface);
    const float64 savedLow =
        ResolveNavigationSurfaceMesh(*baked, *bakedSurface.Get<NavigationSurface>())->GetChart().Origin.Y;
    ASSERT_LT(savedLow, -4.0);
    std::vector<uint8> saved;
    const GUID file = SaveBakedData(*baked, bakedSurface, saved);

    auto [world, surface, terrain] = openFitted(file);
    GUID model;
    ShowHeldModel(*world, model);
    NavigationSurfaceSystem system;
    UpdateUntilItWaitsForAModel(system, *world, surface);
    EXPECT_TRUE(surface.Get<NavigationSurface>()->MapHoldsBake);
    EXPECT_EQ(TileCount(*world, surface), TileCount(*baked, bakedSurface));
    const uint64 servedVersion = surface.Get<NavigationSurface>()->BakeVersion;
    const NavigationBounds bounds =
        NavigationSurfaceBounds(*surface.Get<NavigationSurface>(), nullptr,
                                ResolveNavigationTerrainSource(*world, nullptr), NavigationStaticGeometry{});
    EXPECT_GT(bounds.Box.Min.Y - savedLow, 4.0) << "the two low heights must differ to show which one the tiles use";

    const ECS::EntityHandle agent = OrderAnAgent(*world, -10.0f, 10.0f, {-10.0f, 0.0f, -10.0f});
    NavigationPathfindingSystem paths;
    NavigationMovementSystem movement;
    for (uint32 step = 0; step < 120; ++step)
    {
        paths.Update(*world, kFrame);
        movement.Update(*world, kFrame);
        world->ProcessCommands();
    }
    const Mathematics::WorldPosition walked =
        world->GetComponent<Components::NavigationAgentState>(agent)->StepPosition;
    EXPECT_LT(walked.Z, 8.0) << "the agent did not walk";
    EXPECT_NEAR(walked.Y, 0.0, 0.25);
    EXPECT_NEAR(world->GetComponent<Components::NavigationAgentState>(agent)->Destination.Y, 0.0, 0.25);

    digPit(*terrain);
    modelGate.Release();
    const FirstBaked first = Settle(system, *world, surface);
    const NavigationSurface& state = *surface.Get<NavigationSurface>();
    ASSERT_EQ(state.BakePhase, NavigationBakePhase::Baked) << Navigation::FormatBakeStatus(state);
    constexpr uint32 kTilesUnderTheModel = 4; // it lies on the corner of four tiles of the fitted surface
    EXPECT_EQ(first.StaleTiles, kTilesUnderTheModel);
    EXPECT_EQ(state.BakeVersion, servedVersion + kTilesUnderTheModel)
        << "the bake put a tile in again that was current";
}

// A scene that has new ground since the save, such as a bridge: an order to it waits while the surface checks its saved
// tiles and rebuilds the stale ones, and then goes on. An order to a place with no ground at all is refused at the end.
TEST_F(NavigationSurfaceBakedDataTest, AnOrderToGroundThatCameSinceTheSaveWaitsForTheCheck)
{
    constexpr float32 kSavedGroundHalfExtent = 20.0f;
    auto [baked, bakedSurface] = OpenScene(8.0f, 8.0f, GUID{}, kSurfaceHalfExtent, kSavedGroundHalfExtent);
    Settle(*baked, bakedSurface);
    std::vector<uint8> saved;
    const GUID file = SaveBakedData(*baked, bakedSurface, saved);

    auto [world, surface] = OpenScene(8.0f, 8.0f, file, kSurfaceHalfExtent, 40.0f);
    GUID model;
    ShowHeldModel(*world, model);
    NavigationSurfaceSystem surfaces;
    UpdateUntilItWaitsForAModel(surfaces, *world, surface);
    EXPECT_TRUE(surface.Get<NavigationSurface>()->MapHoldsBake);

    const ECS::EntityHandle toNewGround = OrderAnAgent(*world, -10.0f, -10.0f, {30.0f, 0.0f, 30.0f});
    const ECS::EntityHandle toNoGround = OrderAnAgent(*world, -10.0f, 10.0f, {30.0f, 0.0f, 46.0f});
    NavigationPathfindingSystem paths;
    const auto update = [&] {
        surfaces.Update(*world, kFrame);
        paths.Update(*world, kFrame);
        world->ProcessCommands();
    };
    for (uint32 count = 0; count < 5; ++count)
        update();
    for (const ECS::EntityHandle agent : {toNewGround, toNoGround})
    {
        const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent);
        EXPECT_EQ(status.State, Navigation::AgentState::Waiting);
        EXPECT_EQ(status.Reason, Navigation::StatusReason::SurfaceNotBaked);
    }

    // The rebuilt tiles come in one by one, so the way to the new ground can have a gap for some updates (PartialPath).
    modelGate.Release();
    Navigation::AgentStatus onNewGround;
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        update();
        onNewGround = Navigation::GetStatus(*world, toNewGround);
        return (onNewGround.State == Navigation::AgentState::Walking && !onNewGround.PartialPath) ||
               onNewGround.Reason == Navigation::StatusReason::DestinationOffSurface;
    }));
    EXPECT_EQ(onNewGround.State, Navigation::AgentState::Walking);
    EXPECT_FALSE(onNewGround.PartialPath);
    Navigation::AgentStatus onNoGround;
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        update();
        onNoGround = Navigation::GetStatus(*world, toNoGround);
        return onNoGround.State != Navigation::AgentState::Waiting;
    }));
    EXPECT_EQ(onNoGround.State, Navigation::AgentState::Failed);
    EXPECT_EQ(onNoGround.Reason, Navigation::StatusReason::DestinationOffSurface);
}

// A bridge that came since the save, between two banks that the save holds. A group sent over it walks to the end of its
// own bank, waits there, and crosses when the bridge is in. An agent sent to a bank with no bridge ends at its own bank.
TEST_F(NavigationSurfaceBakedDataTest, AgentsWaitAtTheGapForABridgeThatCameSinceTheSave)
{
    NavigationSurfaceSystem surfaces;
    auto [world, surface] = ReopenBanksWithABridge(surfaces);
    std::vector<ECS::EntityHandle> overTheBridge;
    for (const float32 z : {-10.0f, -8.0f, -6.0f})
        overTheBridge.push_back(OrderAnAgent(*world, 14.0f, z, {38.0f, 0.0f, -8.0f}));
    const std::vector<ECS::EntityHandle> toNoBridge{OrderAnAgent(*world, -14.0f, -8.0f, {-38.0f, 0.0f, -8.0f})};
    WalkingAgents walking{*world};
    const auto allAre = [&](const std::vector<ECS::EntityHandle>& agents, Navigation::AgentState wanted) {
        return std::all_of(agents.begin(), agents.end(), [&](ECS::EntityHandle agent) {
            const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent);
            return status.State == wanted &&
                   (wanted != Navigation::AgentState::Waiting ||
                    status.Reason == Navigation::StatusReason::SurfaceNotBaked);
        });
    };
    const auto placeOf = [&](ECS::EntityHandle agent) {
        return world->GetComponent<Components::NavigationAgentState>(agent)->StepPosition;
    };
    const auto describe = [&](const std::vector<ECS::EntityHandle>& agents) {
        std::string text;
        for (const ECS::EntityHandle agent : agents)
            text += "\n  at (" + std::to_string(placeOf(agent).X) + ", " + std::to_string(placeOf(agent).Z) +
                    "): " + Navigation::FormatAgentStatus(Navigation::GetStatus(*world, agent));
        return text;
    };
    // The walk to the end of the bank takes less than 10 s of game time.
    constexpr uint32 kStepsToTheGap = 600;
    // An agent turns toward its velocity: one that waits has none, also when the group pushes it.
    uint32 waitedWithVelocity = 0;
    for (uint32 step = 0; step < kStepsToTheGap; ++step)
    {
        walking.Step(1);
        for (const ECS::EntityHandle agent : overTheBridge)
            if (allAre({agent}, Navigation::AgentState::Waiting) &&
                world->GetComponent<Components::NavigationAgentState>(agent)->Velocity.Length() > 0.0f)
                ++waitedWithVelocity;
    }
    EXPECT_EQ(waitedWithVelocity, 0u) << "an agent that waits turns when the group pushes it";
    EXPECT_TRUE(allAre(overTheBridge, Navigation::AgentState::Waiting)) << describe(overTheBridge);
    EXPECT_TRUE(allAre(toNoBridge, Navigation::AgentState::Waiting)) << describe(toNoBridge);
    EXPECT_GT(placeOf(overTheBridge[1]).X, 17.0) << "the agent did not walk to the gap";
    EXPECT_LT(placeOf(toNoBridge[0]).X, -17.0) << "the agent did not walk to the gap";

    // A tile that lands and does not close the gap: each agent asks again and comes back to its wait, also one that
    // stands in the group beside the end of the path.
    ++world->GetComponentForWrite<NavigationSurface>(surface.GetHandle())->BakeVersion;
    walking.Step(1);
    EXPECT_FALSE(allAre(overTheBridge, Navigation::AgentState::Waiting)) << "no agent asked again";
    walking.Step(kStepsToTheGap);
    EXPECT_TRUE(allAre(overTheBridge, Navigation::AgentState::Waiting)) << describe(overTheBridge);

    modelGate.Release();
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        surfaces.Update(*world, kFrame);
        walking.Step(1);
        return allAre(overTheBridge, Navigation::AgentState::Arrived) &&
               allAre(toNoBridge, Navigation::AgentState::Arrived);
    })) << describe(overTheBridge)
        << describe(toNoBridge);
    for (const ECS::EntityHandle agent : overTheBridge)
    {
        EXPECT_FALSE(Navigation::GetStatus(*world, agent).PartialPath);
        EXPECT_NEAR(placeOf(agent).X, 38.0, 3.0);
    }
    for (const ECS::EntityHandle agent : toNoBridge)
    {
        EXPECT_TRUE(Navigation::GetStatus(*world, agent).PartialPath);
        EXPECT_NEAR(placeOf(agent).X, -kOwnBankHalfExtent, 3.0);
    }
}

// A tile that lands while an agent walks to the gap: at the gap the order asks again and does not wait for the next one.
// The test puts the destination on the agent's own bank behind the order's back: that shows when it asks.
TEST_F(NavigationSurfaceBakedDataTest, AnAgentThatWalkedWhileATileLandedAsksAgainAtTheGap)
{
    NavigationSurfaceSystem surfaces;
    auto [world, surface] = ReopenBanksWithABridge(surfaces);
    const ECS::EntityHandle agent = OrderAnAgent(*world, 5.0f, -8.0f, {38.0f, 0.0f, -8.0f});
    world->GetComponentForWrite<Components::NavigationAgent>(agent)->ReplanInterval = 0.0f;
    WalkingAgents walking{*world};
    walking.Step(60);
    ASSERT_EQ(Navigation::GetStatus(*world, agent).State, Navigation::AgentState::Walking);
    ++world->GetComponentForWrite<NavigationSurface>(surface.GetHandle())->BakeVersion;
    world->GetComponentForWrite<Components::NavigationAgentState>(agent)->Destination = {10.0, 0.0, -14.0};

    walking.Step(900); // 15 s for the 14 m to the gap and the 11 m back at 3.5 m/s
    const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent);
    EXPECT_EQ(status.State, Navigation::AgentState::Arrived) << Navigation::FormatAgentStatus(status);
    EXPECT_FALSE(status.PartialPath);
    EXPECT_NEAR(world->GetComponent<Components::NavigationAgentState>(agent)->StepPosition.X, 10.0, 0.5);
}

// Two agents that walk on their own bank get an order to ground that only the new bridge has. They stand where they are
// and do not walk on to the end of the order before. One takes the new order when the bridge is in. The order of the
// other is cancelled first: it goes on standing.
TEST_F(NavigationSurfaceBakedDataTest, AWalkingAgentStandsWhileItsNewOrderWaitsForGround)
{
    NavigationSurfaceSystem surfaces;
    auto [world, surface] = ReopenBanksWithABridge(surfaces);
    const ECS::EntityHandle keeps = OrderAnAgent(*world, -14.0f, -10.0f, {14.0f, 0.0f, -10.0f});
    const ECS::EntityHandle isCancelled = OrderAnAgent(*world, -14.0f, -6.0f, {14.0f, 0.0f, -6.0f});
    WalkingAgents walking{*world};
    walking.Step(60);
    const auto placeOf = [&](ECS::EntityHandle agent) {
        return world->GetComponent<Components::NavigationAgentState>(agent)->StepPosition;
    };
    const Mathematics::WorldPosition stopped[] = {placeOf(keeps), placeOf(isCancelled)};
    for (const ECS::EntityHandle agent : {keeps, isCancelled})
    {
        ASSERT_EQ(Navigation::GetStatus(*world, agent).State, Navigation::AgentState::Walking);
        ASSERT_TRUE(Navigation::SetDestination(*world, agent, {26.0, 0.0, -8.0}));
    }

    walking.Step(300); // 5 s, in which a walk to the first destination makes more than 15 m
    for (const ECS::EntityHandle agent : {keeps, isCancelled})
    {
        const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent);
        EXPECT_EQ(status.State, Navigation::AgentState::Waiting) << Navigation::FormatAgentStatus(status);
        EXPECT_EQ(status.Reason, Navigation::StatusReason::SurfaceNotBaked) << Navigation::FormatAgentStatus(status);
    }
    EXPECT_NEAR(placeOf(keeps).X, stopped[0].X, 1.0) << "the agent walked on to its old destination";
    EXPECT_NEAR(placeOf(isCancelled).X, stopped[1].X, 1.0) << "the agent walked on to its old destination";

    Navigation::ClearDestination(*world, isCancelled);
    modelGate.Release();
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        surfaces.Update(*world, kFrame);
        walking.Step(1);
        return Navigation::GetStatus(*world, keeps).State == Navigation::AgentState::Arrived;
    })) << Navigation::FormatAgentStatus(Navigation::GetStatus(*world, keeps));
    EXPECT_FALSE(Navigation::GetStatus(*world, keeps).PartialPath);
    EXPECT_NEAR(placeOf(keeps).X, 26.0, 0.5);
    EXPECT_EQ(Navigation::GetStatus(*world, isCancelled).State, Navigation::AgentState::Idle);
    EXPECT_NEAR(placeOf(isCancelled).X, stopped[1].X, 1.0) << "the agent went on with an order that was cancelled";
}

// A slab that lay over the ground when the bake checked the tiles, and is gone before the last of them rebakes: that
// tile matches its ground again. It does not stay stale: an order that waits for stale tiles would wait for ever.
TEST_F(NavigationSurfaceBakedDataTest, AStaleTileWhoseGroundIsBackIsCurrentAgain)
{
    static_assert(kSurfaceTiles == NavigationSurfaceSystem::kTileRebakesPerUpdate + 1u);
    auto [baked, bakedSurface] = OpenScene(8.0f, 8.0f);
    Settle(*baked, bakedSurface);
    std::vector<uint8> saved;
    const GUID file = SaveBakedData(*baked, bakedSurface, saved);

    auto [world, surface] = OpenScene(8.0f, 8.0f, file);
    ECS::Entity slab = AddStaticBox(*world, {0.0, 0.0, 0.0}, {50.0f, 0.5f, 50.0f});
    NavigationSurfaceSystem system;
    ASSERT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        Update(system, *world);
        return surface.Get<NavigationSurface>()->BakePhase == NavigationBakePhase::Baked;
    }));
    ASSERT_EQ(surface.Get<NavigationSurface>()->TilesDirty, 1u) << "the last stale tile must still wait for its rebake";

    auto* placed = slab.GetForWrite<Components::WorldTransform>();
    placed->Position = {1000.0, 0.0, 0.0};
    ++placed->Version;
    ASSERT_TRUE(Navigation::MarkDirty(*world, surface.GetHandle(), {-50.0, 0.0, -50.0}, {50.0, 1.0, 50.0}));
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        Update(system, *world);
        const NavigationSurface& state = *surface.Get<NavigationSurface>();
        return state.TilesDirty + state.TilesBaking == 0;
    }));
    EXPECT_EQ(surface.Get<NavigationSurface>()->StaleTiles, 0u)
        << Navigation::FormatBakeStatus(*surface.Get<NavigationSurface>());
}

// The saved tiles go into the map in groups, one in each update. Agents walk them when the last one is in.
TEST_F(NavigationSurfaceBakedDataTest, AMapOfMoreThanOneGroupOfTilesServesWhenItIsWhole)
{
    constexpr float32 kHalfExtent = 160.0f; // 10 x 10 tiles
    constexpr uint32 kTiles = 100;
    static_assert(kTiles > NavigationSurfaceSystem::kTileSnapshotsPerUpdate);
    auto [baked, bakedSurface] = OpenScene(8.0f, 8.0f, GUID{}, kHalfExtent);
    Settle(*baked, bakedSurface);
    ASSERT_EQ(TileCount(*baked, bakedSurface), kTiles);
    std::vector<uint8> saved;
    const GUID file = SaveBakedData(*baked, bakedSurface, saved);

    auto [world, surface] = OpenScene(8.0f, 8.0f, file, kHalfExtent);
    GUID model;
    ShowHeldModel(*world, model);
    NavigationSurfaceSystem system;
    ASSERT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        Update(system, *world);
        return TileCount(*world, surface) > 0;
    }));
    EXPECT_EQ(TileCount(*world, surface), NavigationSurfaceSystem::kTileSnapshotsPerUpdate);
    EXPECT_FALSE(surface.Get<NavigationSurface>()->MapHoldsBake) << "agents walk a part of the map";
    Update(system, *world);
    EXPECT_EQ(TileCount(*world, surface), kTiles);
    EXPECT_TRUE(surface.Get<NavigationSurface>()->MapHoldsBake);
    EXPECT_TRUE(WaitsForAModel(surface));
}

// The map gives the same answer until a tile changes it, so an order that waits for ground asks it once and then only
// after a tile landed. The test puts the destination on ground behind the order's back: that shows when it asks.
TEST_F(NavigationSurfaceBakedDataTest, AnOrderThatWaitsForGroundAsksTheMapOnlyWhenATileLanded)
{
    NavigationSurfaceSystem surfaces;
    auto [world, surface] = ReopenAndWaitForTheModel(surfaces);
    ASSERT_TRUE(surface.Get<NavigationSurface>()->MapHoldsBake);
    const ECS::EntityHandle agent = OrderAnAgent(*world, -10.0f, -10.0f, {-10.0f, 0.0f, 60.0f});
    NavigationPathfindingSystem paths;
    const auto update = [&](uint32 updates) {
        for (uint32 count = 0; count < updates; ++count)
        {
            paths.Update(*world, kFrame);
            world->ProcessCommands();
        }
    };
    update(1);
    ASSERT_EQ(Navigation::GetStatus(*world, agent).Reason, Navigation::StatusReason::SurfaceNotBaked);

    world->GetComponentForWrite<Components::NavigationAgentState>(agent)->Destination = {-10.0, 0.0, 10.0};
    update(10);
    EXPECT_EQ(Navigation::GetStatus(*world, agent).Reason, Navigation::StatusReason::SurfaceNotBaked)
        << "the order asked the map again although no tile landed";
    ++world->GetComponentForWrite<NavigationSurface>(surface.GetHandle())->BakeVersion;
    update(10);
    EXPECT_EQ(Navigation::GetStatus(*world, agent).State, Navigation::AgentState::Walking);
}

namespace
{
uint32 s_ModelScans = 0;

void CountModelScans(BakeHookPoint point)
{
    s_ModelScans += point == BakeHookPoint::ModelScan;
}
} // namespace

// A scan reads every mesh renderer of the scene, so a bake that waits does not scan in each update. It scans when it
// starts to wait and each time that no model of its list is left, which is how it finds one that came in between.
TEST_F(NavigationSurfaceBakedDataTest, ABakeThatWaitsScansTheSceneOnceForEachListOfModels)
{
    auto [world, surface] = OpenScene(8.0f, 8.0f);
    GUID first, late;
    ShowHeldModel(*world, first);
    s_ModelScans = 0;
    SetBakeHookForTests(&CountModelScans);
    NavigationSurfaceSystem system;
    ASSERT_TRUE(UpdateUntilItWaitsFor(system, *world, surface, first));
    ShowHeldModel(*world, late, "LateFloor.obj");
    Update(system, *world, 50);
    EXPECT_EQ(s_ModelScans, 1u);

    modelGate.Release();
    Settle(system, *world, surface);
    SetBakeHookForTests(nullptr);
    EXPECT_EQ(surface.Get<NavigationSurface>()->BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(*surface.Get<NavigationSurface>());
    EXPECT_EQ(s_ModelScans, 3u) << "one for the first model, one for the late one, and one that finds none";
    EXPECT_TRUE(engine->GetAssetManager().IsAssetLoaded(late)) << "the bake started without the model that came late";
}

// A bake that waits does nothing in an update but look at the first model that is missing.
TEST_F(NavigationSurfaceBakedDataTest, ABakeThatWaitsForAModelAllocatesNothing)
{
    auto [world, surface] = OpenScene(8.0f, 8.0f);
    GUID model;
    ShowHeldModel(*world, model);
    NavigationSurfaceSystem system;
    ASSERT_TRUE(UpdateUntilItWaitsFor(system, *world, surface, model));
    Update(system, *world, 10);
    {
        const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
        for (uint32 update = 0; update < 10; ++update)
            system.Update(*world, kFrame);
        EXPECT_EQ(count.Count(), 0u);
    }
    EXPECT_TRUE(WaitsForAModel(surface));

    std::vector<UnloadedNavigationModel> found;
    FindUnloadedNavigationModels(*world, found);
    ASSERT_EQ(found.size(), 1u);
    const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
    FindUnloadedNavigationModels(*world, found);
    EXPECT_EQ(count.Count(), 0u) << "a second scan of the same models did not use the storage of the first";
}

// The first model that is missing never comes. The bake goes on to the next one, and bakes with it.
TEST_F(NavigationSurfaceBakedDataTest, ABakeDoesNotWaitForAModelThatNoLongerCounts)
{
    struct Case
    {
        const char* Name;
        void (*End)(ECS::World& world, ECS::Entity& renderer);
    };
    const Case cases[] = {
        {"its entity is destroyed",
         [](ECS::World& world, ECS::Entity& renderer) { world.DestroyEntityImmediate(renderer.GetHandle()); }},
        {"its entity shows another model",
         [](ECS::World& world, ECS::Entity& renderer) {
             world.GetComponentForWrite<Components::MeshRenderer>(renderer.GetHandle())
                 ->modelAssetGuid.Set(Engine::Renderer::PrimitiveGenerator::CubeGuid());
         }},
    };
    for (const Case& ended : cases)
    {
        SCOPED_TRACE(ended.Name);
        auto [world, surface] = OpenScene(8.0f, 8.0f);
        GUID first, second;
        ECS::Entity renderer = ShowHeldModel(*world, first);
        ShowHeldModel(*world, second, "SecondFloor.obj");
        NavigationSurfaceSystem system;
        ASSERT_TRUE(UpdateUntilItWaitsFor(system, *world, surface, first));

        ended.End(*world, renderer);
        EXPECT_TRUE(UpdateUntilItWaitsFor(system, *world, surface, second));
        EXPECT_FALSE(modelGate.IsReleased());
    }
}

// A model whose load fails is left out with one warning. The bake waits for the next one and then starts.
TEST_F(NavigationSurfaceBakedDataTest, ABakeGoesOnWithoutAModelThatFailsToLoad)
{
    auto [world, surface] = OpenScene(8.0f, 8.0f);
    AssetManager& assets = engine->GetAssetManager();
    GUID broken, second;
    ShowHeldModel(*world, broken, "Broken.obj");
    ASSERT_TRUE(std::filesystem::remove(assetRoot / "Broken.obj"));
    ShowHeldModel(*world, second, "SecondFloor.obj");
    NavigationSurfaceSystem system;
    ASSERT_TRUE(UpdateUntilItWaitsFor(system, *world, surface, second));
    EXPECT_FALSE(modelGate.IsReleased());

    modelGate.Release();
    Settle(system, *world, surface);
    EXPECT_EQ(surface.Get<NavigationSurface>()->BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(*surface.Get<NavigationSurface>());
    EXPECT_FALSE(assets.IsAssetLoaded(broken));
    EXPECT_TRUE(assets.IsAssetLoaded(second));
}

// A scene that closes while its bake waits leaves nothing behind: the bake of the next scene does not wait for the
// model of the first.
TEST_F(NavigationSurfaceBakedDataTest, ABakeOfTheNextSceneDoesNotWaitForAModelOfTheLast)
{
    auto [closed, closedSurface] = OpenScene(8.0f, 8.0f);
    GUID model;
    ShowHeldModel(*closed, model);
    NavigationSurfaceSystem system;
    ASSERT_TRUE(UpdateUntilItWaitsFor(system, *closed, closedSurface, model));

    worlds.clear();
    auto [world, surface] = OpenScene(8.0f, 8.0f);
    Settle(system, *world, surface);
    EXPECT_EQ(surface.Get<NavigationSurface>()->BakePhase, NavigationBakePhase::Baked)
        << Navigation::FormatBakeStatus(*surface.Get<NavigationSurface>());
    EXPECT_FALSE(modelGate.IsReleased());
}
