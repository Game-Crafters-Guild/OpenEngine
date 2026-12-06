#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "SceneView/SceneViewFraming.h"
#include "SceneView/SceneViewCameraRig.h"
#include "SceneView/SceneViewController.h"

#include "Components/Hierarchy.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/VectorOps.h"

using GameEngine::ECS::Entity;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;

using GameEngine::Components::LocalBounds;
using GameEngine::Components::Parent;
using GameEngine::Components::Transform;
using GameEngine::Components::WorldTransform;

using GameEngine::Editor::ComputeSubtreeWorldBounds;
using GameEngine::Editor::SubtreeWorldBounds;

using GameEngine::Mathematics::BoundingBox;
using GameEngine::Mathematics::Vector3;

namespace
{

constexpr float kEpsilon = 1.0e-4f;

WorldTransform MakeTranslation(float x, float y, float z)
{
    WorldTransform xf{};
    xf.Position = GameEngine::Mathematics::WorldPosition{x, y, z};
    return xf;
}

LocalBounds MakeBounds(const Vector3& center, const Vector3& halfExtents)
{
    LocalBounds bounds{};
    bounds.Box = BoundingBox{center, halfExtents};
    return bounds;
}

class SceneViewFramingTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        World* world = GetWorld();
        ASSERT_NE(world, nullptr);
        world->Clear();
    }

    World* GetWorld() const
    {
        static World world;
        return &world;
    }
};

TEST_F(SceneViewFramingTests, SingleEntityWithBoundsUsesWorldSpaceBox)
{
    World* world = GetWorld();

    Entity entity = world->Create();
    entity.Set(MakeTranslation(10.0f, 0.0f, 0.0f));
    entity.Set(MakeBounds(Vector3(1.0f, 2.0f, 3.0f), Vector3(2.0f, 3.0f, 4.0f)));
    world->ProcessCommands();

    SubtreeWorldBounds result{};
    ASSERT_TRUE(ComputeSubtreeWorldBounds(*world, entity.GetHandle(), result));
    ASSERT_TRUE(result.HasBounds);

    EXPECT_NEAR(result.Box.min.x, 9.0f, kEpsilon);
    EXPECT_NEAR(result.Box.min.y, -1.0f, kEpsilon);
    EXPECT_NEAR(result.Box.min.z, -1.0f, kEpsilon);
    EXPECT_NEAR(result.Box.max.x, 13.0f, kEpsilon);
    EXPECT_NEAR(result.Box.max.y, 5.0f, kEpsilon);
    EXPECT_NEAR(result.Box.max.z, 7.0f, kEpsilon);

    const Vector3 center = result.Center() - GameEngine::Mathematics::WorldPosition{};
    EXPECT_NEAR(center.x, 11.0f, kEpsilon);
    EXPECT_NEAR(center.y, 2.0f, kEpsilon);
    EXPECT_NEAR(center.z, 3.0f, kEpsilon);
    EXPECT_NEAR(result.Radius(), std::sqrt(4.0f + 9.0f + 16.0f), kEpsilon);
}

TEST_F(SceneViewFramingTests, SubtreeUnionCoversChildrenWhenRootHasNoBounds)
{
    World* world = GetWorld();

    // Model-root shape: the root carries only a transform, geometry (and
    // therefore LocalBounds) lives on submesh children.
    Entity root = world->Create();
    root.Set(MakeTranslation(5.0f, 0.0f, 0.0f));

    Entity childA = world->Create();
    childA.Set(Parent{root.GetHandle()});
    childA.Set(MakeTranslation(0.0f, 0.0f, 0.0f));
    childA.Set(MakeBounds(Vector3(0.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f)));

    Entity childB = world->Create();
    childB.Set(Parent{root.GetHandle()});
    childB.Set(MakeTranslation(10.0f, 0.0f, 0.0f));
    childB.Set(MakeBounds(Vector3(0.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f)));

    world->ProcessCommands();

    SubtreeWorldBounds result{};
    ASSERT_TRUE(ComputeSubtreeWorldBounds(*world, root.GetHandle(), result));
    ASSERT_TRUE(result.HasBounds);

    EXPECT_NEAR(result.Box.min.x, -1.0f, kEpsilon);
    EXPECT_NEAR(result.Box.max.x, 11.0f, kEpsilon);
    EXPECT_NEAR(result.Box.min.y, -1.0f, kEpsilon);
    EXPECT_NEAR(result.Box.max.y, 1.0f, kEpsilon);
    EXPECT_NEAR(result.Box.min.z, -1.0f, kEpsilon);
    EXPECT_NEAR(result.Box.max.z, 1.0f, kEpsilon);

    const Vector3 center = result.Center() - GameEngine::Mathematics::WorldPosition{};
    EXPECT_NEAR(center.x, 5.0f, kEpsilon);
    EXPECT_NEAR(center.y, 0.0f, kEpsilon);
    EXPECT_NEAR(center.z, 0.0f, kEpsilon);
    EXPECT_NEAR(result.Radius(), std::sqrt(36.0f + 1.0f + 1.0f), kEpsilon);
}

TEST_F(SceneViewFramingTests, NoBoundsAnywhereFallsBackToRootPosition)
{
    World* world = GetWorld();

    Entity root = world->Create();
    root.Set(MakeTranslation(7.0f, 8.0f, 9.0f));

    Entity child = world->Create();
    child.Set(Parent{root.GetHandle()});
    child.Set(MakeTranslation(20.0f, 0.0f, 0.0f));

    world->ProcessCommands();

    SubtreeWorldBounds result{};
    ASSERT_TRUE(ComputeSubtreeWorldBounds(*world, root.GetHandle(), result));
    EXPECT_FALSE(result.HasBounds);
    EXPECT_NEAR(result.FallbackPosition.X, 7.0f, kEpsilon);
    EXPECT_NEAR(result.FallbackPosition.Y, 8.0f, kEpsilon);
    EXPECT_NEAR(result.FallbackPosition.Z, 9.0f, kEpsilon);

    // An invalid root is the only hard failure.
    SubtreeWorldBounds invalidResult{};
    EXPECT_FALSE(ComputeSubtreeWorldBounds(*world, EntityHandle{}, invalidResult));
}

TEST_F(SceneViewFramingTests, RotatedScaledChildSwapsExtents)
{
    World* world = GetWorld();

    Entity root = world->Create();
    root.Set(MakeTranslation(0.0f, 0.0f, 0.0f));

    // Child world matrix: rotate 90 degrees about Y, scale local Y by 2,
    // translate to (3, 0, 0). Basis column 0 = image of local X,
    // column 1 = image of local Y, column 2 = image of local Z.
    WorldTransform childXf{};
    childXf.Basis[0] = glm::vec3(0.0f, 0.0f, -1.0f); // local X -> world -Z
    childXf.Basis[1] = glm::vec3(0.0f, 2.0f, 0.0f);  // local Y -> world Y, scaled by 2
    childXf.Basis[2] = glm::vec3(1.0f, 0.0f, 0.0f);  // local Z -> world X
    childXf.Position = GameEngine::Mathematics::WorldPosition{3.0, 0.0, 0.0};

    Entity child = world->Create();
    child.Set(Parent{root.GetHandle()});
    child.Set(childXf);
    // Long axis is local X; after the 90-degree yaw it must map to world Z.
    // A scale-only transform of the extents would leave it on world X.
    child.Set(MakeBounds(Vector3(0.0f, 0.0f, 0.0f), Vector3(4.0f, 1.0f, 1.0f)));

    world->ProcessCommands();

    SubtreeWorldBounds result{};
    ASSERT_TRUE(ComputeSubtreeWorldBounds(*world, root.GetHandle(), result));
    ASSERT_TRUE(result.HasBounds);

    EXPECT_NEAR(result.Box.min.x, 2.0f, kEpsilon);
    EXPECT_NEAR(result.Box.max.x, 4.0f, kEpsilon);
    EXPECT_NEAR(result.Box.min.y, -2.0f, kEpsilon);
    EXPECT_NEAR(result.Box.max.y, 2.0f, kEpsilon);
    EXPECT_NEAR(result.Box.min.z, -4.0f, kEpsilon);
    EXPECT_NEAR(result.Box.max.z, 4.0f, kEpsilon);
}

void ExpectBoundsInsideFrustum(const GameEngine::Mathematics::AABB& bounds,
                               const GameEngine::SceneViewCameraPose& pose,
                               float fieldOfViewDeg, float aspect, float nearClip, float farClip)
{
    using namespace GameEngine;
    const Mathematics::Matrix4x4 view = Editor::CameraRig::BuildViewMatrixLH(
        pose.Position, pose.YawDeg, pose.PitchDeg);
    const auto projection = Mathematics::MakePerspectiveLH_ZO_ReverseZ(
        fieldOfViewDeg * Mathematics::Pi / 180.0f, aspect, nearClip, farClip);
    const auto viewProjection = projection * view;
    for (const auto& corner : bounds.Corners())
    {
        const auto clip = viewProjection.Transform(Mathematics::Vector4(corner, 1.0f));
        ASSERT_GT(clip.w, 0.0f);
        EXPECT_LT(std::abs(clip.x / clip.w), 1.0f);
        EXPECT_LT(std::abs(clip.y / clip.w), 1.0f);
        EXPECT_GE(clip.z / clip.w, 0.0f);
        EXPECT_LE(clip.z / clip.w, 1.0f + kEpsilon);
    }
}

GameEngine::SceneViewCameraPose DefaultFramingPose()
{
    return {{0.0f, 3.0f, -10.0f}, 90.0f, 0.0f, 6.0f};
}

TEST(SceneViewPerspectiveFraming, DefaultFloorIsVisibleFromLevelView)
{
    using namespace GameEngine;
    const Mathematics::AABB bounds{{-3000.0f, 0.0f, -3000.0f}, {3000.0f, 0.0f, 3000.0f}};
    constexpr float kAspect = 16.0f / 9.0f;
    const auto pose = Editor::ComputePerspectiveFramingPose({}, bounds, DefaultFramingPose(), 60.0f, kAspect, 0.1f);
    EXPECT_GT(pose.Position.Y, 0.0);
    EXPECT_LE(pose.PitchDeg, -30.0f + kEpsilon);
    ExpectBoundsInsideFrustum(bounds, pose, 60.0f, kAspect, 0.1f,
                              Editor::ExpandFarClipForFraming(3000.0f, pose.Distance));
}

TEST(SceneViewPerspectiveFraming, FloorWithAnObjectOnItIsViewedFromAbove)
{
    using namespace GameEngine;
    const Mathematics::AABB bounds{{-3000.0f, 0.0f, -3000.0f}, {3000.0f, 50.0f, 3000.0f}};
    constexpr float kAspect = 16.0f / 9.0f;
    const auto pose = Editor::ComputePerspectiveFramingPose({}, bounds, DefaultFramingPose(), 60.0f, kAspect, 0.1f);
    EXPECT_LE(pose.PitchDeg, -30.0f + kEpsilon);
    ExpectBoundsInsideFrustum(bounds, pose, 60.0f, kAspect, 0.1f,
                              Editor::ExpandFarClipForFraming(3000.0f, pose.Distance));

    const Mathematics::AABB cube{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}};
    const auto cubePose = Editor::ComputePerspectiveFramingPose({}, cube, DefaultFramingPose(), 60.0f, kAspect, 0.1f);
    EXPECT_NEAR(cubePose.PitchDeg, 0.0f, kEpsilon);
}

TEST(SceneViewPerspectiveFraming, FitsEveryCornerAcrossFieldsOfViewAndAspectRatios)
{
    using namespace GameEngine;
    const Mathematics::AABB bounds{{-3.0f, -1.0f, -8.0f}, {3.0f, 1.0f, 8.0f}};
    auto current = DefaultFramingPose();
    current.YawDeg = 37.0f;
    current.PitchDeg = -20.0f;
    for (float aspect : {0.5f, 1.0f, 16.0f / 9.0f})
    {
        for (float fieldOfViewDeg : {20.0f, 60.0f, 120.0f})
        {
            const auto pose = Editor::ComputePerspectiveFramingPose({}, bounds, current, fieldOfViewDeg, aspect, 0.1f);
            EXPECT_NEAR(pose.YawDeg, current.YawDeg, kEpsilon);
            EXPECT_NEAR(pose.PitchDeg, current.PitchDeg, kEpsilon);
            ExpectBoundsInsideFrustum(bounds, pose, fieldOfViewDeg, aspect, 0.1f, 3000.0f);
        }
    }
}

TEST(SceneViewPerspectiveFraming, ThinSurfacesKeepTheCameraOnItsOriginalSide)
{
    using namespace GameEngine;
    for (size_t axis = 0; axis < 3; ++axis)
    {
        Mathematics::AABB bounds{{-10.0f, -10.0f, -10.0f}, {10.0f, 10.0f, 10.0f}};
        bounds.min[axis] = bounds.max[axis] = 0.0f;
        for (float side : {-1.0f, 1.0f})
        {
            auto current = DefaultFramingPose();
            Mathematics::Vector3 position = current.Position - Mathematics::WorldPosition{};
            position[axis] = side * 3.0f;
            current.Position = Mathematics::WorldPosition::FromVector3(position);
            current.YawDeg = axis == 2 ? 0.0f : 90.0f;
            const auto pose = Editor::ComputePerspectiveFramingPose({}, bounds, current, 60.0f, 1.0f, 0.1f);
            EXPECT_GT((pose.Position - Mathematics::WorldPosition{})[axis] * side, 0.0f);
            ExpectBoundsInsideFrustum(bounds, pose, 60.0f, 1.0f, 0.1f, 3000.0f);
        }
    }
}

TEST(SceneViewPerspectiveFraming, OffsetBoundsStayAtTheOrbitPivot)
{
    using namespace GameEngine;
    const Mathematics::AABB bounds{{997.0f, 59.0f, -408.0f}, {1003.0f, 61.0f, -392.0f}};
    auto current = DefaultFramingPose();
    current.YawDeg = 37.0f;
    current.PitchDeg = -20.0f;
    const auto pose = Editor::ComputePerspectiveFramingPose({}, bounds, current, 60.0f, 1.0f, 0.1f);
    const auto pivot =
        Editor::CameraRig::OrbitPivotFromCamera(pose.Position, pose.YawDeg, pose.PitchDeg, pose.Distance);
    EXPECT_NEAR(pivot.X, 1000.0, kEpsilon);
    EXPECT_NEAR(pivot.Y, 60.0, kEpsilon);
    EXPECT_NEAR(pivot.Z, -400.0, kEpsilon);
    ExpectBoundsInsideFrustum(bounds, pose, 60.0f, 1.0f, 0.1f, 3000.0f);
}

TEST(SceneViewPerspectiveFraming, CloseFocusKeepsTheConfiguredFarClip)
{
    using namespace GameEngine;
    const Mathematics::AABB bounds{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}};
    const auto pose = Editor::ComputePerspectiveFramingPose({}, bounds, DefaultFramingPose(), 60.0f, 1.0f, 0.1f);
    EXPECT_FLOAT_EQ(Editor::ExpandFarClipForFraming(3000.0f, pose.Distance), 3000.0f);
    EXPECT_LT(pose.Distance, 2.0f);
    ExpectBoundsInsideFrustum(bounds, pose, 60.0f, 1.0f, 0.1f, 3000.0f);
}

TEST(SceneViewPerspectiveFraming, WideAngleFocusKeepsAnOrbitOutsideTheBounds)
{
    using namespace GameEngine;
    const Mathematics::AABB bounds{{-3000.0f, 0.0f, -3000.0f}, {3000.0f, 0.0f, 3000.0f}};
    auto current = DefaultFramingPose();
    current.PitchDeg = -80.0f;
    const auto pose = Editor::ComputePerspectiveFramingPose({}, bounds, current, 120.0f, 2.0f, 0.1f);
    const float radius = std::sqrt(3000.0f * 3000.0f * 2.0f);
    EXPECT_GT(pose.Distance, radius);
    EXPECT_GT(Editor::ExpandFarClipForFraming(3000.0f, pose.Distance), pose.Distance + radius);
    ExpectBoundsInsideFrustum(bounds, pose, 120.0f, 2.0f, 0.1f,
                              Editor::ExpandFarClipForFraming(3000.0f, pose.Distance));
}

// A 0.1 m box 300 km out on x: framing it from an eye at the origin works in the sector of the box, so the box
// center and the framed pivot are within 1 mm of the exact center.
TEST_F(SceneViewFramingTests, AFarBoxFramedFromTheOriginIsCentered)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const Mathematics::WorldPosition boxCenter{300000.007, 0.0, 0.0};
    Entity entity = world->Create();
    WorldTransform xf{};
    xf.Position = boxCenter;
    entity.Set(xf);
    entity.Set(MakeBounds(Vector3(0.0f, 0.0f, 0.0f), Vector3(0.05f, 0.05f, 0.05f)));
    world->ProcessCommands();

    SubtreeWorldBounds result{};
    ASSERT_TRUE(ComputeSubtreeWorldBounds(*world, entity.GetHandle(), result));
    ASSERT_TRUE(result.HasBounds);
    const Mathematics::WorldPosition center = result.Center();
    EXPECT_NEAR(center.X, boxCenter.X, 1.0e-3);
    EXPECT_NEAR(center.Y, boxCenter.Y, 1.0e-3);
    EXPECT_NEAR(center.Z, boxCenter.Z, 1.0e-3);

    const SceneViewCameraPose fromOrigin{{0.0, 2.0, 0.0}, 0.0f, 0.0f, 6.0f};
    const SceneViewCameraPose pose =
        Editor::ComputePerspectiveFramingPose(result.Anchor, result.Box, fromOrigin, 60.0f, 16.0f / 9.0f, 0.1f);
    const Mathematics::WorldPosition pivot =
        Editor::CameraRig::OrbitCameraPosition(pose.Position, pose.YawDeg, pose.PitchDeg, -pose.Distance);
    EXPECT_NEAR(pivot.X, boxCenter.X, 1.0e-3);
    EXPECT_NEAR(pivot.Y, boxCenter.Y, 1.0e-3);
    EXPECT_NEAR(pivot.Z, boxCenter.Z, 1.0e-3);
}

// A target in sector (0,0,0) frames from the world origin, whatever the eye: the pose has the pinned bits of
// the world-origin frame.
TEST_F(SceneViewFramingTests, ANearTargetFramesWithTheSameBitsFromAnyEye)
{
    using namespace GameEngine;
    World* world = GetWorld();
    Entity entity = world->Create();
    WorldTransform xf{};
    xf.Position = Mathematics::WorldPosition{10.3, 2.1, -7.7};
    entity.Set(xf);
    entity.Set(MakeBounds(Vector3(0.1f, 0.2f, 0.3f), Vector3(0.7f, 0.4f, 1.3f)));
    world->ProcessCommands();

    SubtreeWorldBounds result{};
    ASSERT_TRUE(ComputeSubtreeWorldBounds(*world, entity.GetHandle(), result));
    for (const Mathematics::WorldPosition eye : {Mathematics::WorldPosition{0.0, 2.0, -10.0},
                                                 Mathematics::WorldPosition{300000.013, 2.007, 299995.011}})
    {
        const SceneViewCameraPose current{eye, 35.0f, -20.0f, 6.0f};
        const SceneViewCameraPose pose =
            Editor::ComputePerspectiveFramingPose(result.Anchor, result.Box, current, 60.0f, 16.0f / 9.0f, 0.1f);
        std::uint64_t bits[3] = {};
        std::memcpy(&bits[0], &pose.Position.X, sizeof(double));
        std::memcpy(&bits[1], &pose.Position.Y, sizeof(double));
        std::memcpy(&bits[2], &pose.Position.Z, sizeof(double));
        std::uint32_t distanceBits = 0;
        std::memcpy(&distanceBits, &pose.Distance, sizeof(float));
        EXPECT_EQ(bits[0], 4620883669605902232ull);
        EXPECT_EQ(bits[1], 4614424345667786250ull);
        EXPECT_EQ(bits[2], 13844540164910252567ull);
        EXPECT_EQ(distanceBits, 1076587177u);
    }
}

// Frame All's box of a scene whose one bounded entity is 300 km out holds that entity's sector origin, so its
// center is the entity's exact center.
TEST_F(SceneViewFramingTests, AFarSceneIsFramedFromTheSectorOfItsFirstBoundedEntity)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const Mathematics::WorldPosition boxCenter{300000.007, 0.0, 0.0};
    Entity entity = world->Create();
    WorldTransform xf{};
    xf.Position = boxCenter;
    entity.Set(xf);
    entity.Set(MakeBounds(Vector3(0.0f, 0.0f, 0.0f), Vector3(0.05f, 0.05f, 0.05f)));
    world->ProcessCommands();

    const SubtreeWorldBounds scene = Editor::ComputeSceneWorldBounds(*world);
    ASSERT_TRUE(scene.HasBounds);
    const Mathematics::WorldPosition center = scene.Center();
    EXPECT_NEAR(center.X, boxCenter.X, 1.0e-3);
    EXPECT_NEAR(center.Y, boxCenter.Y, 1.0e-3);
    EXPECT_NEAR(center.Z, boxCenter.Z, 1.0e-3);
}

// A 2 km planet whose entity stands at (8192, 0, -4096): its framed box is the sphere about its entity, its center
// within 1 mm of the entity.
TEST_F(SceneViewFramingTests, APlanetAwayFromTheOriginFramesTheSphereAboutItsEntity)
{
    using namespace GameEngine;
    World* world = GetWorld();
    const Mathematics::WorldPosition center{8192.0, 0.0, -4096.0};
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = 2000.0f;
    Entity planet = world->Create();
    WorldTransform xf{};
    xf.Position = center;
    planet.Set(xf);
    planet.Set(terrain);
    world->ProcessCommands();

    SubtreeWorldBounds bounds;
    ASSERT_TRUE(ComputeSubtreeWorldBounds(*world, planet.GetHandle(), bounds));
    ASSERT_TRUE(bounds.HasBounds);
    const Mathematics::WorldPosition framed = bounds.Center();
    EXPECT_NEAR(framed.X, center.X, 1.0e-3);
    EXPECT_NEAR(framed.Y, center.Y, 1.0e-3);
    EXPECT_NEAR(framed.Z, center.Z, 1.0e-3);
    EXPECT_NEAR(bounds.Box.max.x - bounds.Box.min.x, 2.0f * terrain.PlanetRadius, 1.0e-3f);
}

// A planet at the world origin keeps the bits of its framed box: the sphere of its radius about the origin.
TEST_F(SceneViewFramingTests, APlanetAtTheOriginKeepsTheBitsOfItsFramedBox)
{
    using namespace GameEngine;
    World* world = GetWorld();
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = 2000.37f;
    Entity planet = world->Create();
    planet.Set(WorldTransform{});
    planet.Set(terrain);
    world->ProcessCommands();

    SubtreeWorldBounds bounds;
    ASSERT_TRUE(ComputeSubtreeWorldBounds(*world, planet.GetHandle(), bounds));
    const float outer = terrain.PlanetRadius;
    const Vector3 low = Mathematics::WorldPosition::FromVector3(Vector3(-outer, -outer, -outer)) - bounds.Anchor;
    const Vector3 high = Mathematics::WorldPosition::FromVector3(Vector3(outer, outer, outer)) - bounds.Anchor;
    EXPECT_EQ(std::memcmp(&bounds.Box.min, &low, sizeof(Vector3)), 0);
    EXPECT_EQ(std::memcmp(&bounds.Box.max, &high, sizeof(Vector3)), 0);
}

// Framing aims at the box center from 1.8 times the box's radius, at least 0.5 m, and at the root's position from
// 3 m when the subtree has no bounds.
TEST_F(SceneViewFramingTests, TheFramingTargetIsTheBoxCenterOrTheRoot)
{
    using namespace GameEngine;
    SubtreeWorldBounds bounds{};
    bounds.Anchor = Mathematics::WorldPosition{1024.0, 0.0, 0.0};
    bounds.Box = Mathematics::AABB{{1.0f, 2.0f, 3.0f}, {3.0f, 4.0f, 5.0f}};
    bounds.HasBounds = true;
    const Editor::FramingTarget large = Editor::ComputeFramingTarget(bounds);
    EXPECT_EQ(large.Target, (Mathematics::WorldPosition{1026.0, 3.0, 4.0}));
    EXPECT_NEAR(large.Distance, 1.8f * std::sqrt(3.0f), kEpsilon);

    bounds.Box = Mathematics::AABB{{0.0f, 0.0f, 0.0f}, {0.1f, 0.1f, 0.1f}};
    EXPECT_NEAR(Editor::ComputeFramingTarget(bounds).Distance, 0.5f, kEpsilon);

    bounds.HasBounds = false;
    bounds.FallbackPosition = Mathematics::WorldPosition{1030.5, 1.0, -2.0};
    const Editor::FramingTarget fallback = Editor::ComputeFramingTarget(bounds);
    EXPECT_EQ(fallback.Target, bounds.FallbackPosition);
    EXPECT_NEAR(fallback.Distance, 3.0f, kEpsilon);
}

// A pose the user sets while the camera moves (a frame, a lift, a history step) is the pose that stays: the move
// ends, so its next step does not write the camera back onto its path. The controller is zeroed storage, never
// constructed: the two calls read and write only its inline camera state.
TEST(SceneViewCameraMove, APoseTheUserSetsEndsTheMove)
{
    using namespace GameEngine;
    alignas(SceneViewController) static std::byte s_Storage[sizeof(SceneViewController)] = {};
    SceneViewController& view = *reinterpret_cast<SceneViewController*>(s_Storage);
    view.StartCameraTween({{0.0f, 87.0f, -10.0f}, 90.0f, -10.0f, 6.0f}, SceneViewController::kCameraMoveSeconds);
    ASSERT_TRUE(view.IsTweenActive());

    const SceneViewCameraPose user{{40.0f, 20.0f, 5.0f}, 45.0f, -25.0f, 8.0f};
    view.SetCameraPose(user);
    EXPECT_FALSE(view.IsTweenActive());
    EXPECT_DOUBLE_EQ(view.GetCameraPose().Position.Y, user.Position.Y);
    EXPECT_FLOAT_EQ(view.GetCameraPose().YawDeg, user.YawDeg);
}

} // namespace
