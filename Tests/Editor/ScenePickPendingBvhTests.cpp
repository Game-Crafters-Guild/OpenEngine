// The editor's pick over a mesh whose BVH is pending. A Scene View drop reports a point or a mesh
// that is only a pending stand-in, so the drop can refuse it; a mark-up region's knot lands on the
// ground beneath; a mesh the Scene View eye hides draws in no Scene View pass, so no pick hits it;
// a pick provider's mesh, which has no MeshRenderer, is hit like a renderer's. 300 km out a drop lands on the
// exact hit, a region's knot lands on the exact ground, and a click selects a 10 mm object.

#include "Components/SceneViewHidden.h"
#include "Markups/MarkupTool.h"
#include "Components/TransformDirtyFeed.h"
#include "Mathematics/Matrix3x3.h"
#include "Picking/EditorPickProviders.h"
#include "Picking/ScenePick.h"
#include "SceneView/SceneViewDropPlacement.h"
#include "SceneView/SceneViewProjection.h"

#include "PendingBvhGrid.h"

#include <optional>
#include <vector>

#include <gtest/gtest.h>

using namespace PendingBvhGrid;
using GameEngine::Editor::Picking::PickScene;
using GameEngine::Editor::Picking::PickSceneAll;

namespace
{
namespace Picking = GameEngine::Editor::Picking;

// A component type id no component uses: the provider below is this suite's alone.
constexpr GameEngine::ECS::ComponentTypeId kScenePickTestProviderType = 0xC0F0'4D00'0000'0002ull;

// The world the test provider enumerates in; null outside the provider test, so the registered
// provider offers nothing to any other test.
GameEngine::ECS::World* s_ProviderWorld = nullptr;
GameEngine::ECS::EntityHandle s_ProviderEntity{};
GUID s_ProviderModel{};

void EnumerateTestProvider(GameEngine::ECS::World& world,
                           const std::function<void(GameEngine::ECS::EntityHandle,
                                                    const Picking::SyntheticMeshPick&)>& emit)
{
    if (&world != s_ProviderWorld)
        return;
    Picking::SyntheticMeshPick pick;
    pick.MeshGpuHandleId = 1u;
    pick.ModelAssetGuid = s_ProviderModel;
    emit(s_ProviderEntity, pick);
}

class ScenePickPendingBvhTests : public PendingBvhGridTest
{
  protected:
    void TearDown() override
    {
        s_ProviderWorld = nullptr;
        PendingBvhGridTest::TearDown();
    }
};
} // namespace

TEST_F(ScenePickPendingBvhTests, ADropPointOnAPendingMeshIsMarkedSoPlacementRefusesIt)
{
    const WorldRay ray = WorldRayDownAt(3.1f, -2.7f);
    const auto whilePending = GameEngine::Editor::ResolveSceneViewDropPoint(ray, m_World);
    EXPECT_TRUE(whilePending.OnPendingMesh) << "a model would be placed on the bounds";
    EXPECT_NEAR(whilePending.Position.Y, 0.5f, 1e-4f);

    ASSERT_NE(MeshBvhCache::Instance().GetOrBuild(m_Guid, 0, Grid()), nullptr);
    const auto published = GameEngine::Editor::ResolveSceneViewDropPoint(ray, m_World);
    EXPECT_FALSE(published.OnPendingMesh);
    EXPECT_NEAR(published.Position.Y, SurfaceHeight(3.1f, -2.7f), 0.01f);
}

// A building that still loads is only a recorded box, which can be of an older file. A model is not placed on it, and
// a texture or a material is not assigned through it. From inside the box, a drop goes to what is behind it.
TEST_F(ScenePickPendingBvhTests, ADropOnAModelThatStillLoadsIsMarkedSoItIsRefused)
{
    const GameEngine::ECS::EntityHandle building = m_World.CreateEntity();
    Components::WorldTransform place{};
    place.Position.X = 100.0;
    m_World.AddComponentImmediate(building, place);
    m_World.AddComponentImmediate(building, Components::MeshRenderer{});
    constexpr float kHalfHeight = 5.0f;
    const GameEngine::Mathematics::BoundingBox recorded{Vector3{}, Vector3(kHalfHeight, kHalfHeight, kHalfHeight)};
    GameEngine::Scene::GetSceneTlas(m_World).SetRecordedBounds(m_World, building, recorded);

    const WorldRay fromAbove = WorldRayDownAt(100.0f, 0.0f);
    const auto point = GameEngine::Editor::ResolveSceneViewDropPoint(fromAbove, m_World);
    EXPECT_NEAR(point.Position.Y, kHalfHeight, 1e-4f);
    EXPECT_TRUE(point.OnPendingMesh) << "a model would be placed on the recorded box";
    const auto mesh = GameEngine::Editor::PickSceneViewDropMesh(fromAbove, m_World);
    EXPECT_EQ(mesh.Entity, building);
    EXPECT_TRUE(mesh.Pending) << "a texture or material would be assigned through the recorded box";

    const WorldRay fromInside{WorldPosition{100.0, 2.0, 0.0}, kDown};
    const auto ground = GameEngine::Editor::ResolveSceneViewDropPoint(fromInside, m_World);
    EXPECT_FALSE(ground.OnPendingMesh);
    EXPECT_NEAR(ground.Position.Y, 0.0f, 1e-4f) << "the drop stayed at the camera";
}

// A region's knot is ground, never refused for a mesh whose picking is still being prepared: the
// Mark-up tool's Region click over a road's fresh mesh lands on the ground beneath (here no
// terrain, so the ground plane), where a drop would refuse it.
TEST_F(ScenePickPendingBvhTests, ARegionClickOverAPendingMeshLandsOnTheGround)
{
    const WorldRay ray = WorldRayDownAt(3.1f, -2.7f);
    ASSERT_TRUE(GameEngine::Editor::ResolveSceneViewDropPoint(ray, m_World).OnPendingMesh);
    const std::optional<Vector3> ground = GameEngine::Editor::ResolveMarkupRegionGround(ray, WorldPosition{}, m_World);
    ASSERT_TRUE(ground.has_value()) << "the click was dropped";
    EXPECT_NEAR(ground->x, 3.1f, 1e-4f);
    EXPECT_NEAR(ground->y, 0.0f, 1e-4f);
    EXPECT_NEAR(ground->z, -2.7f, 1e-4f);
}

// Texture and material drops both assign to this query's mesh.
TEST_F(ScenePickPendingBvhTests, ADropMeshStillPendingIsMarkedSoAssignmentRefusesIt)
{
    const WorldRay ray = WorldRayDownAt(-4.3f, 6.2f);
    const auto whilePending = GameEngine::Editor::PickSceneViewDropMesh(ray, m_World);
    EXPECT_EQ(whilePending.Entity, m_Entity);
    EXPECT_TRUE(whilePending.Pending) << "a texture or material would be assigned through the bounds";

    ASSERT_NE(MeshBvhCache::Instance().GetOrBuild(m_Guid, 0, Grid()), nullptr);
    const auto published = GameEngine::Editor::PickSceneViewDropMesh(ray, m_World);
    EXPECT_EQ(published.Entity, m_Entity);
    EXPECT_FALSE(published.Pending);
}

TEST_F(ScenePickPendingBvhTests, AMeshTheSceneViewEyeHidesIsNotHit)
{
    ASSERT_NE(MeshBvhCache::Instance().GetOrBuild(m_Guid, 0, Grid()), nullptr);
    ASSERT_TRUE(PickScene(WorldRayDownAt(1.0f, 1.0f), m_World, PickOptions{}).Hit) << "the control pick";
    m_World.AddComponentImmediate<Components::SceneViewHidden>(m_Entity, {});
    EXPECT_FALSE(PickScene(WorldRayDownAt(1.0f, 1.0f), m_World, PickOptions{}).Hit);
    EXPECT_FALSE(PickScene(WorldRayDownAt(1.0f, 1.0f), m_World, RestrictedToGrid()).Hit);
    std::vector<GameEngine::Scene::PickHit> hits;
    PickSceneAll(WorldRayDownAt(1.0f, 1.0f), m_World, hits, PickOptions{});
    EXPECT_TRUE(hits.empty());
}

TEST_F(ScenePickPendingBvhTests, APickProviderMeshIsHitByTheEditorPick)
{
    ASSERT_NE(MeshBvhCache::Instance().GetOrBuild(m_Guid, 0, Grid()), nullptr);
    const GameEngine::ECS::EntityHandle bare = m_World.CreateEntity();
    Components::WorldTransform transform{};
    transform.Position.X = 100.0;
    m_World.AddComponentImmediate(bare, transform);
    Components::LocalBounds bounds{};
    bounds.Box.halfExtents = Vector3(kGridSize * 0.5f, 0.5f, kGridSize * 0.5f);
    m_World.AddComponentImmediate(bare, bounds);
    s_ProviderEntity = bare;
    s_ProviderModel = m_Guid;
    s_ProviderWorld = &m_World;
    Picking::EditorPickProvider provider;
    provider.Enumerate = &EnumerateTestProvider;
    Picking::EditorPickProviderRegistry::Get().Register(kScenePickTestProviderType, std::move(provider));

    const auto pick = PickScene(WorldRayDownAt(101.0f, 1.0f), m_World, PickOptions{});
    ASSERT_TRUE(pick.Hit) << "the editor pick did not test the provider's mesh";
    EXPECT_EQ(pick.Best.Entity, bare);
    EXPECT_EQ(pick.Best.Kind, GameEngine::Scene::PickableKind::Mesh);
    std::vector<GameEngine::Scene::PickHit> hits;
    PickSceneAll(WorldRayDownAt(101.0f, 1.0f), m_World, hits, PickOptions{});
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].Entity, bare);
}

namespace
{
// 300 km out, with x and z 15.6 mm from a 32-bit value.
const WorldPosition kFarGrid{300000.0156, 0.0, 300000.0156};

WorldRay FarRayDownAt(float x, float z, double height)
{
    return WorldRay{WorldPosition{kFarGrid.X + x, kFarGrid.Y + height, kFarGrid.Z + z}, kDown};
}
} // namespace

// A drop on the grid 300 km out lands where the same drop lands on the grid at the origin, and the dropped root
// stores that exact point, within 1 mm on each axis.
TEST_F(ScenePickPendingBvhTests, AFarDropLandsOnTheExactHitAndTheRootStoresIt)
{
    ASSERT_NE(MeshBvhCache::Instance().GetOrBuild(m_Guid, 0, Grid()), nullptr);
    const auto nearPoint = GameEngine::Editor::ResolveSceneViewDropPoint(WorldRayDownAt(3.1f, -2.7f), m_World);
    auto* grid = m_World.GetComponentForWrite<Components::WorldTransform>(m_Entity);
    grid->Position = kFarGrid;
    Components::BumpWorldTransform(m_World, m_Entity, *grid);
    const auto farPoint =
        GameEngine::Editor::ResolveSceneViewDropPoint(FarRayDownAt(3.1f, -2.7f, kRayHeight), m_World);
    ASSERT_FALSE(farPoint.OnPendingMesh);
    EXPECT_NEAR(farPoint.Position.X - kFarGrid.X, nearPoint.Position.X, 1.0e-3);
    EXPECT_NEAR(farPoint.Position.Y - kFarGrid.Y, nearPoint.Position.Y, 1.0e-3);
    EXPECT_NEAR(farPoint.Position.Z - kFarGrid.Z, nearPoint.Position.Z, 1.0e-3);

    const GameEngine::ECS::EntityHandle root = m_World.CreateEntity();
    m_World.AddComponentImmediate(root, Components::Transform{});
    GameEngine::Editor::PlaceDroppedRoot(m_World, root, farPoint.Position);
    const WorldPosition stored = m_World.GetComponent<Components::Transform>(root)->GetPosition();
    EXPECT_NEAR(stored.X, farPoint.Position.X, 1.0e-3);
    EXPECT_NEAR(stored.Y, farPoint.Position.Y, 1.0e-3);
    EXPECT_NEAR(stored.Z, farPoint.Position.Z, 1.0e-3);
}

// A region click 300 km out over the pending grid lands on the ground plane at the exact point under the
// pointer: the knot is an offset from the frame of its sector, within 1 mm on each axis.
TEST_F(ScenePickPendingBvhTests, AFarRegionClickLandsOnTheExactGround)
{
    auto* grid = m_World.GetComponentForWrite<Components::WorldTransform>(m_Entity);
    grid->Position = kFarGrid;
    Components::BumpWorldTransform(m_World, m_Entity, *grid);
    const WorldRay ray = FarRayDownAt(3.1f, -2.7f, kRayHeight);
    const WorldPosition frame = GameEngine::Editor::SceneTools::PointerAnchorOf(ray.Origin);
    const std::optional<Vector3> ground = GameEngine::Editor::ResolveMarkupRegionGround(ray, frame, m_World);
    ASSERT_TRUE(ground.has_value()) << "the click was dropped";
    const WorldPosition knot = frame + *ground;
    EXPECT_NEAR(knot.X, ray.Origin.X, 1.0e-3);
    EXPECT_NEAR(knot.Y, 0.0, 1.0e-3);
    EXPECT_NEAR(knot.Z, ray.Origin.Z, 1.0e-3);
}

// The grid scaled to 10 mm, 300 km out: a click 3 mm from its center selects it, as the same click at the origin
// does. The pick reads the exact ray origin: a 32-bit origin there is up to 15.6 mm off and misses the object.
TEST_F(ScenePickPendingBvhTests, AClickFarOutSelectsATenMillimeterObject)
{
    ASSERT_NE(MeshBvhCache::Instance().GetOrBuild(m_Guid, 0, Grid()), nullptr);
    constexpr float kScale = 0.01f / kGridSize;
    auto* xf = m_World.GetComponentForWrite<Components::WorldTransform>(m_Entity);
    xf->Basis = GameEngine::Mathematics::Matrix3x3::FromRows(Vector3(kScale, 0.0f, 0.0f), Vector3(0.0f, kScale, 0.0f),
                                                             Vector3(0.0f, 0.0f, kScale));
    Components::BumpWorldTransform(m_World, m_Entity, *xf);
    PickOptions options;
    options.IncludeBoundsFallback = false;
    const WorldRay nearRay{WorldPosition{0.003, 10.0, 0.002}, kDown};
    ASSERT_TRUE(PickScene(nearRay, m_World, options).Hit) << "the click at the origin";

    // The pick may move the component storage: the pose is read again for the far placement.
    xf = m_World.GetComponentForWrite<Components::WorldTransform>(m_Entity);
    xf->Position = kFarGrid;
    Components::BumpWorldTransform(m_World, m_Entity, *xf);
    const auto far = PickScene(FarRayDownAt(0.003f, 0.002f, 10.0), m_World, options);
    ASSERT_TRUE(far.Hit);
    EXPECT_EQ(far.Best.Entity, m_Entity);
}
