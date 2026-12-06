// A renderer that a simulation system moves by its Transform stays in the answer of a scene ray on
// every frame of the move and after it, also when the move takes it over a sector plane of the
// scene TLAS (x = 0 is one).

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Mathematics/WorldRay.h"
#include "Scene/SceneRaycast.h"
#include "Scene/SceneTlas.h"

#include <gtest/gtest.h>

#include <vector>

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;
using GameEngine::float32;
using GameEngine::uint32;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::Mathematics::WorldRay;
using GameEngine::Scene::PickHit;
using GameEngine::Scene::PickOptions;
using GameEngine::Scene::RaycastScene;
using GameEngine::Scene::RaycastSceneAll;

namespace Components = GameEngine::Components;
namespace ECS = GameEngine::ECS;

namespace
{
constexpr uint32 kMoveSteps = 30;
// Frames after the last move, so a ray is cast at the place where the cube stays.
constexpr uint32 kFramesAtRest = 3;
constexpr float32 kCubeZ = 5.0f;

WorldRay DownAt(float32 x)
{
    return WorldRay{WorldPosition{x, 50.0, kCubeZ}, Vector3(0.0f, -1.0f, 0.0f)};
}

// Adds `step` to the x of one entity's Transform on each of the first kMoveSteps simulation steps.
class StepMoveSystem : public ECS::ISystem
{
  public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;

    StepMoveSystem(EntityHandle entity, float32 step) : m_Entity(entity), m_Step(step) {}

    void Update(World& world, float32 /*deltaTime*/) override
    {
        if (m_Moves == kMoveSteps)
            return;
        ++m_Moves;
        world.GetComponentForWrite<Components::Transform>(m_Entity)->Position.X += m_Step;
    }
    const char* GetName() const override { return "StepMoveSystem"; }
    uint32 GetMoves() const { return m_Moves; }

  private:
    EntityHandle m_Entity;
    float32 m_Step;
    uint32 m_Moves = 0;
};

// A world with a ground slab under the origin and the systems of a frame: the mover, then the
// transform hierarchy. The engine is initialized because the raycast reaches the asset manager.
class SceneRaycastMovedRendererTests : public ::testing::Test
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
        m_World.SetJobSystem(&EngineCore::GetInstance().GetJobSystem());
        m_Ground = CreateCube(Vector3(0.0f, -0.05f, 0.0f), Vector3(40.0f, 0.1f, 40.0f));
    }

    void TearDown() override { GameEngine::Scene::ReleaseSceneTlas(m_World); }

    // A built-in cube at `center`, scaled per axis by `scale`, placed by its Transform.
    EntityHandle CreateCube(const Vector3& center, const Vector3& scale)
    {
        const EntityHandle cube = m_World.CreateEntity();
        Components::Transform transform{};
        transform.Basis[0].x = scale.x;
        transform.Basis[1].y = scale.y;
        transform.Basis[2].z = scale.z;
        transform.Position = WorldPosition::FromVector3(center);
        m_World.AddComponentImmediate(cube, transform);
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(GameEngine::Engine::Renderer::PrimitiveGenerator::CubeGuid());
        m_World.AddComponentImmediate(cube, renderer);
        Components::LocalBounds bounds{};
        bounds.Box.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
        m_World.AddComponentImmediate(cube, bounds);
        return cube;
    }

    // The entities a ray straight down at `x` hits, front to back, the terrain left out.
    std::vector<EntityHandle> EntitiesUnder(float32 x)
    {
        PickOptions options;
        options.IncludeTerrain = false;
        std::vector<PickHit> hits;
        RaycastSceneAll(DownAt(x), m_World, hits, options);
        std::vector<EntityHandle> entities;
        for (const PickHit& hit : hits)
            entities.push_back(hit.Entity);
        return entities;
    }

    // Makes a unit cube on the ground at `startX`, lets a simulation system move it to `endX` in
    // kMoveSteps steps, one step a frame, and casts a ray down at the cube after every frame.
    // Returns the cube; m_FramesThatMissed counts the frames whose ray did not hit it.
    EntityHandle MoveACubeUnderARay(float32 startX, float32 endX)
    {
        const EntityHandle cube = CreateCube(Vector3(startX, 0.5f, kCubeZ), Vector3(1.0f, 1.0f, 1.0f));
        ECS::SystemManager systems(m_World.GetJobSystem());
        const StepMoveSystem* mover =
            systems.AddSystem<StepMoveSystem>(cube, (endX - startX) / static_cast<float32>(kMoveSteps));
        systems.AddSystem<GameEngine::Engine::Renderer::TransformHierarchySystem>();

        // A little over one step, so rounding never leaves a frame without its step.
        const float32 frameSeconds = static_cast<float32>(ECS::SimulationClock::kDefaultFixedDeltaSeconds * 1.001);
        m_FramesThatMissed = 0;
        for (uint32 frame = 0; frame < kMoveSteps + kFramesAtRest; ++frame)
        {
            systems.Update(m_World, frameSeconds);
            const float32 x = static_cast<float32>(m_World.GetComponent<Components::WorldTransform>(cube)->Position.X);
            const std::vector<EntityHandle> under = EntitiesUnder(x);
            if (under.empty() || under.front() != cube)
                ++m_FramesThatMissed;
        }
        EXPECT_EQ(mover->GetMoves(), kMoveSteps);
        EXPECT_NEAR(m_World.GetComponent<Components::WorldTransform>(cube)->Position.X, endX, 1e-3);
        return cube;
    }

    World m_World;
    EntityHandle m_Ground{};
    uint32 m_FramesThatMissed = 0;
};
} // namespace

// The control: a move that stays in one sector.
TEST_F(SceneRaycastMovedRendererTests, ARendererMovedInsideOneSectorIsHitOnEveryFrame)
{
    const EntityHandle cube = MoveACubeUnderARay(5.0f, 8.0f);
    EXPECT_EQ(m_FramesThatMissed, 0u);
    EXPECT_EQ(EntitiesUnder(8.0f), (std::vector<EntityHandle>{cube, m_Ground}));
}

// From x = -3 to x = +3 the cube leaves the sector on the negative side of the plane x = 0. The
// move is far shorter than the distance over which the TLAS keeps an entity in the sectors it had.
TEST_F(SceneRaycastMovedRendererTests, ARendererMovedOverASectorPlaneIsHitOnEveryFrame)
{
    const EntityHandle cube = MoveACubeUnderARay(-3.0f, 3.0f);
    EXPECT_EQ(m_FramesThatMissed, 0u) << "the ray at the cube's own place did not hit it";
    EXPECT_EQ(EntitiesUnder(3.0f), (std::vector<EntityHandle>{cube, m_Ground}));
    EXPECT_EQ(EntitiesUnder(-3.0f), (std::vector<EntityHandle>{m_Ground})) << "the place the cube left";

    PickOptions options;
    options.IncludeTerrain = false;
    const auto nearest = RaycastScene(DownAt(3.0f), m_World, options);
    ASSERT_TRUE(nearest.Hit);
    EXPECT_EQ(nearest.Best.Entity, cube);
    EXPECT_NEAR(nearest.Best.Point.Y, 1.0, 1e-4) << "not on the top of the cube";
}
