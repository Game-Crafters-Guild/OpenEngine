// The scene ray far from the world origin. The same small cube stands at the origin and 300 km out
// in X and Z; a ray that starts at the same offset from each cube hits at the same distance, and
// each hit lies at the exact point of the face, within 1 mm.

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Mathematics/WorldPosition.h"
#include "Mathematics/WorldRay.h"
#include "Scene/SceneRaycast.h"
#include "Scene/SceneTlas.h"

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;
using GameEngine::float32;
using GameEngine::float64;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::Mathematics::WorldRay;
using GameEngine::Scene::PickableKind;
using GameEngine::Scene::PickHit;
using GameEngine::Scene::PickOptions;
using GameEngine::Scene::PickResult;
using GameEngine::Scene::RaycastScene;
using GameEngine::Scene::RaycastSceneAll;

namespace Components = GameEngine::Components;

namespace
{
constexpr float32 kCubeSize = 0.1f;
constexpr float64 kBoundMeters = 1.0e-3;

// Far in X and Z, as a planar world is. The two coordinates differ, so an axis swap does not cancel.
constexpr WorldPosition kOriginBase{0.0, 0.0, 0.0};
constexpr WorldPosition kFarBase{300000.0, 0.0, -300000.0};

// The cube's center from its base. Far out, neither offset is a 32-bit value: the nearest ones are
// 10 mm and 4 mm away.
const Vector3 kCubeOffset(0.010f, 0.0f, -0.004f);

// The ray origins from the base. The first two are 32-bit values 300 km out (multiples of 1/32 m);
// the third lies between two of them.
const Vector3 kDownOrigin(0.03125f, 10.0f, 0.0f);
const Vector3 kSlantedOrigin(-7.4375f, 10.01f, 0.0f);
const Vector3 kDownOriginOffGrid(0.0275f, 10.0f, 0.0f);

const Vector3 kDown(0.0f, -1.0f, 0.0f);
const Vector3 kSlanted(0.6f, -0.8f, 0.0f);

// The box of the renderer with no mesh: 1 m, its center from the base, not a 32-bit value far out.
constexpr float64 kBoxHalfSize = 0.5;
const Vector3 kBoxOffset(2.010f, 0.0f, -0.004f);
// The origin of the slanted ray onto the box, from the base: 10 mm from a 32-bit value 300 km out.
// The ray enters the box 10 m along, through the side that faces -x.
const Vector3 kBoxRayOrigin(-4.49f, 8.1f, 0.0f);

// The axis-aligned boxes of the scene index tests stand 1 m along +z from the base, clear of the
// turned cubes. Far out, their x faces are not 32-bit values.
constexpr float32 kIndexTestZ = 1.0f;

// Past the int32 sector range on x (about 2.2e12 m), which WorldPosition::ToSector cannot split.
constexpr WorldPosition kOutsideSectorRange{1.0e13, 0.0, 0.0};

// One built-in cube of kCubeSize at each base, turned 45 degrees about +z: its face of local +x
// has the outward normal (1, 1, 0) / sqrt(2), so a ray from above lands on a slope of 1 and the
// height of the hit shows the cube's sideways placement.
class SceneRaycastFarFromOriginTests : public ::testing::Test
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
        m_OriginCube = CreateTurnedCube(kOriginBase + kCubeOffset);
        m_FarCube = CreateTurnedCube(kFarBase + kCubeOffset);
    }

    void TearDown() override { GameEngine::Scene::ReleaseSceneTlas(m_World); }

    EntityHandle CreateTurnedCube(const WorldPosition& center)
    {
        const EntityHandle cube = m_World.CreateEntity();
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(GameEngine::Engine::Renderer::PrimitiveGenerator::CubeGuid());
        m_World.AddComponentImmediate(cube, renderer);

        // Column-major: the columns are the world images of the local axes.
        const float32 axis = kCubeSize * std::sqrt(0.5f);
        Components::WorldTransform transform{};
        transform.Basis[0].x = axis;
        transform.Basis[0].y = axis;
        transform.Basis[1].x = -axis;
        transform.Basis[1].y = axis;
        transform.Basis[2].z = kCubeSize;
        transform.Position = center;
        m_World.AddComponentImmediate(cube, transform);

        Components::LocalBounds bounds{};
        bounds.Box.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
        m_World.AddComponentImmediate(cube, bounds);
        return cube;
    }

    // A 1 m box at `center` with a renderer that names no model, so the ray can only hit its bounds.
    EntityHandle CreateBoxWithNoMesh(const WorldPosition& center)
    {
        const EntityHandle box = m_World.CreateEntity();
        m_World.AddComponentImmediate(box, Components::MeshRenderer{});
        Components::WorldTransform transform{};
        transform.Position = center;
        m_World.AddComponentImmediate(box, transform);
        Components::LocalBounds bounds{};
        const float32 halfSize = static_cast<float32>(kBoxHalfSize);
        bounds.Box.halfExtents = Vector3(halfSize, halfSize, halfSize);
        m_World.AddComponentImmediate(box, bounds);
        return box;
    }

    // A built-in cube at `center` with the edge lengths `size`, its faces on the world axes.
    EntityHandle CreateAxisAlignedBox(const WorldPosition& center, const Vector3& size)
    {
        const EntityHandle box = m_World.CreateEntity();
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(GameEngine::Engine::Renderer::PrimitiveGenerator::CubeGuid());
        m_World.AddComponentImmediate(box, renderer);
        Components::WorldTransform transform{};
        transform.Basis[0].x = size.x;
        transform.Basis[1].y = size.y;
        transform.Basis[2].z = size.z;
        transform.Position = center;
        m_World.AddComponentImmediate(box, transform);
        Components::LocalBounds bounds{};
        bounds.Box.halfExtents = Vector3(0.5f, 0.5f, 0.5f);
        m_World.AddComponentImmediate(box, bounds);
        return box;
    }

    static PickOptions MeshesOnly()
    {
        PickOptions options;
        options.IncludeTerrain = false;
        return options;
    }

    // The distance along the ray to the plane of the cube's local +x face, in double.
    static float64 DistanceToSlope(const WorldRay& ray, const WorldPosition& center)
    {
        const float64 halfDiagonal = 0.5 * static_cast<float64>(kCubeSize) * std::sqrt(2.0);
        const float64 along = (ray.Origin.X - center.X) + (ray.Origin.Y - center.Y);
        return (halfDiagonal - along) / (static_cast<float64>(ray.Direction.x) + static_cast<float64>(ray.Direction.y));
    }

    // The hit lies at `distance` along the ray, within the bound on each axis.
    static void ExpectHitAt(const PickHit& hit, EntityHandle entity, PickableKind kind, const WorldRay& ray,
                            float64 distance)
    {
        EXPECT_EQ(hit.Entity, entity);
        EXPECT_EQ(hit.Kind, kind);
        EXPECT_NEAR(hit.Distance, distance, kBoundMeters);
        EXPECT_NEAR(hit.Point.X, ray.Origin.X + ray.Direction.x * distance, kBoundMeters);
        EXPECT_NEAR(hit.Point.Y, ray.Origin.Y + ray.Direction.y * distance, kBoundMeters);
        EXPECT_NEAR(hit.Point.Z, ray.Origin.Z + ray.Direction.z * distance, kBoundMeters);
    }

    // The hit lies on the slope of the cube at `base`, at the exact point of the ray.
    static void ExpectExactSlopeHit(const PickHit& hit, EntityHandle cube, const WorldPosition& base,
                                    const WorldRay& ray)
    {
        ExpectHitAt(hit, cube, PickableKind::Primitive, ray, DistanceToSlope(ray, base + kCubeOffset));
    }

    // Casts the same ray at both bases: each hit is exact, and the two distances agree.
    void ExpectTheSameExactHitAtBothBases(const Vector3& originOffset, const Vector3& direction)
    {
        const WorldRay nearRay{kOriginBase + originOffset, direction};
        const WorldRay farRay{kFarBase + originOffset, direction};
        const PickResult atOrigin = RaycastScene(nearRay, m_World, MeshesOnly());
        const PickResult farOut = RaycastScene(farRay, m_World, MeshesOnly());
        ASSERT_TRUE(atOrigin.Hit);
        ASSERT_TRUE(farOut.Hit) << "the ray 300 km out missed the cube";
        ExpectExactSlopeHit(atOrigin.Best, m_OriginCube, kOriginBase, nearRay);
        ExpectExactSlopeHit(farOut.Best, m_FarCube, kFarBase, farRay);
        EXPECT_NEAR(farOut.Best.Distance, atOrigin.Best.Distance, kBoundMeters);
    }

    World m_World;
    EntityHandle m_OriginCube{};
    EntityHandle m_FarCube{};
};
} // namespace

// The slope turns the cube's sideways placement into the height of the hit: a cube tested 10 mm
// from its place answers 10 mm off.
TEST_F(SceneRaycastFarFromOriginTests, ARayStraightDownHitsTheSlopeAtTheSameExactPointAtTheOriginAnd300KilometersOut)
{
    ExpectTheSameExactHitAtBothBases(kDownOrigin, kDown);
}

// A slanted ray keeps its direction: 12.5 m along it, a direction off by one 32-bit step of the
// origin lands 78 mm aside.
TEST_F(SceneRaycastFarFromOriginTests, ASlantedRayHitsTheSlopeAtTheSameExactPointAtTheOriginAnd300KilometersOut)
{
    ExpectTheSameExactHitAtBothBases(kSlantedOrigin, kSlanted);
}

// An origin that no 32-bit value holds 300 km out reaches the ray as it is.
TEST_F(SceneRaycastFarFromOriginTests, ARayFromAnOriginBetweenTwo32BitValuesHitsAtItsExactPoint)
{
    ExpectTheSameExactHitAtBothBases(kDownOriginOffGrid, kDown);
}

// The restricted ray and the list of every hit run the same test of the entity as the nearest hit.
TEST_F(SceneRaycastFarFromOriginTests, TheRestrictedRayAndTheListOfHitsAreExact300KilometersOut)
{
    PickOptions restricted = MeshesOnly();
    restricted.RestrictToEntity = m_FarCube;
    const WorldRay ray{kFarBase + kSlantedOrigin, kSlanted};
    const PickResult onlyTheCube = RaycastScene(ray, m_World, restricted);
    ASSERT_TRUE(onlyTheCube.Hit);
    ExpectExactSlopeHit(onlyTheCube.Best, m_FarCube, kFarBase, ray);

    std::vector<PickHit> hits;
    RaycastSceneAll(ray, m_World, hits, MeshesOnly());
    ASSERT_FALSE(hits.empty());
    ExpectExactSlopeHit(hits.front(), m_FarCube, kFarBase, ray);
}

// A renderer with no CPU mesh answers with its box. The ray enters through a side of the box, so
// the distance shows the box's sideways placement and the point shows the ray's origin.
TEST_F(SceneRaycastFarFromOriginTests, TheBoundsAnswerIsExactAtTheOriginAnd300KilometersOut)
{
    const EntityHandle nearBox = CreateBoxWithNoMesh(kOriginBase + kBoxOffset);
    const EntityHandle farBox = CreateBoxWithNoMesh(kFarBase + kBoxOffset);
    const WorldRay nearRay{kOriginBase + kBoxRayOrigin, kSlanted};
    const WorldRay farRay{kFarBase + kBoxRayOrigin, kSlanted};
    // Both boxes have the same offset from their ray, so one distance in double serves both.
    const float64 distance = (static_cast<float64>(kBoxOffset.x) - kBoxHalfSize - kBoxRayOrigin.x) / kSlanted.x;

    PickOptions options = MeshesOnly();
    options.IncludeBoundsFallback = true;
    const PickResult atOrigin = RaycastScene(nearRay, m_World, options);
    const PickResult farOut = RaycastScene(farRay, m_World, options);
    ASSERT_TRUE(atOrigin.Hit);
    ASSERT_TRUE(farOut.Hit) << "the ray 300 km out missed the box";
    ExpectHitAt(atOrigin.Best, nearBox, PickableKind::Bounds, nearRay, distance);
    ExpectHitAt(farOut.Best, farBox, PickableKind::Bounds, farRay, distance);
}

// The scene index finds a 10 mm cube for a ray 1 mm inside its +x face, 300 km out as at the origin.
// The cube spans [0.007, 0.017] m past the base, and the ray comes straight down at 0.016 m.
TEST_F(SceneRaycastFarFromOriginTests, ARayOneMillimeterInsideASmallCubeFindsItAtTheOriginAnd300KilometersOut)
{
    const Vector3 cubeOffset(0.012f, 0.0f, kIndexTestZ);
    const Vector3 rayOffset(0.016f, 10.0f, kIndexTestZ);
    for (const WorldPosition& base : {kOriginBase, kFarBase})
    {
        const EntityHandle cube = CreateAxisAlignedBox(base + cubeOffset, Vector3(0.01f, 0.01f, 0.01f));
        const WorldRay ray{base + rayOffset, kDown};
        const PickResult result = RaycastScene(ray, m_World, MeshesOnly());
        ASSERT_TRUE(result.Hit) << "base x " << base.X;
        ExpectHitAt(result.Best, cube, PickableKind::Primitive, ray, 10.0 - 0.005);
    }
}

// A ray from the origin finds a box 1,100 km away along it, past 1,024 sectors of its path.
TEST_F(SceneRaycastFarFromOriginTests, ARayFindsABox1100KilometersAway)
{
    const EntityHandle box = CreateAxisAlignedBox(WorldPosition{1100000.0, 0.0, 5.0}, Vector3(1.0f, 1.0f, 1.0f));
    const WorldRay ray{WorldPosition{0.0, 0.0, 5.0}, Vector3(1.0f, 0.0f, 0.0f)};
    const PickResult result = RaycastScene(ray, m_World, MeshesOnly());
    ASSERT_TRUE(result.Hit);
    EXPECT_EQ(result.Best.Entity, box);
    EXPECT_NEAR(result.Best.Distance, 1100000.0 - 0.5, 0.25);
}

// A ray's reach holds a surface that lies inside it, 300 km out as at the origin: the panel's front
// face is 10.011 m from the ray's origin, inside a reach of 10.02 m.
TEST_F(SceneRaycastFarFromOriginTests, ASurfaceInsideTheReachIsFoundAtTheOriginAnd300KilometersOut)
{
    const Vector3 panelOffset(0.028f, 0.0f, kIndexTestZ);
    const Vector3 rayOffset(-9.985f, 0.0f, kIndexTestZ);
    PickOptions options = MeshesOnly();
    options.MaxDistance = 10.02f;
    for (const WorldPosition& base : {kOriginBase, kFarBase})
    {
        const EntityHandle panel = CreateAxisAlignedBox(base + panelOffset, Vector3(0.004f, 1.0f, 1.0f));
        const WorldRay ray{base + rayOffset, Vector3(1.0f, 0.0f, 0.0f)};
        const PickResult result = RaycastScene(ray, m_World, options);
        ASSERT_TRUE(result.Hit) << "base x " << base.X;
        ExpectHitAt(result.Best, panel, PickableKind::Primitive, ray, 10.011);
    }
}

// An origin that the sector split cannot hold gives no hit; the scene holds the fixture's cubes.
TEST_F(SceneRaycastFarFromOriginTests, ARayFromAnOriginOutsideTheSectorRangeGivesNoHit)
{
    const WorldRay ray{kOutsideSectorRange, Vector3(-1.0f, 0.0f, 0.0f)};
    ASSERT_FALSE(ray.Origin.IsInSectorRange());
    EXPECT_FALSE(RaycastScene(ray, m_World, PickOptions{}).Hit);
}

// The list of hits along a ray from an origin that the sector split cannot hold is empty, and nothing is pending.
TEST_F(SceneRaycastFarFromOriginTests, TheHitsAlongARayFromAnOriginOutsideTheSectorRangeAreNone)
{
    const WorldRay ray{kOutsideSectorRange, Vector3(-1.0f, 0.0f, 0.0f)};
    std::vector<PickHit> hits;
    EXPECT_FALSE(RaycastSceneAll(ray, m_World, hits, PickOptions{}));
    EXPECT_TRUE(hits.empty());
}
