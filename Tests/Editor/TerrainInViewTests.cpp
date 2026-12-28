// Frame Selected frames a terrain's ground from outside; a view that selects a new planet frames it while the
// user leaves the camera (NewPlanetFrame), a new planar terrain does not move it; a camera that a changed
// ground reaches is lifted above that ground (TerrainGroundWatch).

#include <gtest/gtest.h>

#include "EditorChangeNotifications.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "SceneView/SceneViewCameraRig.h"
#include "SceneView/SceneViewController.h"
#include "SceneView/SceneViewFraming.h"
#include "Terrain/TerrainEntityProvisioning.h"
#include "Terrain/TerrainInView/NewPlanetFrame.h"
#include "Terrain/TerrainInView/TerrainGroundWatch.h"
#include "UndoRedo/UndoRedoService.h"

#include "CBTTerrainECS/TerrainProvisioning.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "ECS/Components.h"
#include "ECS/World.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/VectorOps.h"
#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PagedTiledTerrain.h"
#include "TerrainPagedField.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <vector>

namespace
{

using namespace GameEngine;

constexpr float kFieldOfViewDeg = 60.0f;
constexpr float kAspect = 16.0f / 9.0f;
constexpr float kNearClip = 0.1f;
constexpr float kFarClip = 3000.0f;
constexpr float kTolerance = 1.0e-3f;
// The ground under the camera after Add Relief on the 512 m terrain (issue 7453).
constexpr float kReliefGround = 84.465f;

// The pose of a new project's Scene View camera.
SceneViewCameraPose DefaultEditorPose()
{
    return {{0.0f, 3.0f, -10.0f}, 90.0f, -10.0f, 6.0f};
}

// What Frame Selected does for `terrain`: the subtree bounds, framed from `current`.
SceneViewCameraPose FrameSelected(ECS::World& world, ECS::EntityHandle terrain, const SceneViewCameraPose& current,
                                  Mathematics::AABB& outBounds)
{
    Editor::SubtreeWorldBounds bounds;
    EXPECT_TRUE(Editor::ComputeSubtreeWorldBounds(world, terrain, bounds));
    EXPECT_TRUE(bounds.HasBounds);
    outBounds = bounds.Box;
    return Editor::ComputePerspectiveFramingPose(bounds.Anchor, bounds.Box, current, kFieldOfViewDeg, kAspect, kNearClip);
}

// Every corner of `bounds` lies inside the view of `pose`.
void ExpectInView(const Mathematics::AABB& bounds, const SceneViewCameraPose& pose)
{
    const Mathematics::Matrix4x4 view =
        Editor::CameraRig::BuildViewMatrixLH(pose.Position, pose.YawDeg, pose.PitchDeg);
    const auto projection = Mathematics::MakePerspectiveLH_ZO_ReverseZ(
        kFieldOfViewDeg * Mathematics::Pi / 180.0f, kAspect, kNearClip,
        Editor::ExpandFarClipForFraming(kFarClip, pose.Distance));
    for (const Mathematics::Vector3& corner : bounds.Corners())
    {
        const auto clip = (projection * view).Transform(Mathematics::Vector4(corner, 1.0f));
        ASSERT_GT(clip.w, 0.0f);
        EXPECT_LT(std::abs(clip.x / clip.w), 1.0f);
        EXPECT_LT(std::abs(clip.y / clip.w), 1.0f);
    }
}

TEST(TerrainInView, ANewPlanetIsFramedWholeFromOutside)
{
    ECS::World world;
    const ECS::EntityHandle planet = world.CreateEntity();
    const Components::Terrain config = CBTTerrainECS::MakeTerrainPreset(CBTTerrainECS::TerrainPreset::Planet5km);
    const Components::TerrainPlanetRelief relief =
        CBTTerrainECS::MakePlanetReliefPreset(CBTTerrainECS::TerrainPreset::Planet5km);
    world.AddComponentImmediate(planet, config);
    world.AddComponentImmediate(planet, relief);
    world.AddComponentImmediate(planet, Components::WorldTransform{});

    Mathematics::AABB bounds;
    const SceneViewCameraPose pose = FrameSelected(world, planet, DefaultEditorPose(), bounds);
    const float outer = TerrainECS::PlanetReliefShellOf(config.PlanetRadius, relief).Outer;
    EXPECT_NEAR(bounds.max.x, outer, kTolerance);
    EXPECT_NEAR(bounds.min.y, -outer, kTolerance);

    // Outside the highest ground, looking at the planet's center.
    const Mathematics::Vector3 camera = pose.Position - Mathematics::WorldPosition{};
    EXPECT_GT(camera.Length(), outer);
    const auto look = Editor::CameraRig::LookDirection(pose.YawDeg, pose.PitchDeg);
    const Mathematics::Vector3 toCenter = (camera * -1.0f).Normalize();
    EXPECT_NEAR(static_cast<float>(look.X) * toCenter.x + static_cast<float>(look.Y) * toCenter.y +
                    static_cast<float>(look.Z) * toCenter.z,
                1.0f, kTolerance);
    ExpectInView(bounds, pose);
}

// A new terrain of `preset` at the origin, as the Create menu makes it before its selection reaches the views.
ECS::EntityHandle AddNewTerrain(ECS::World& world, CBTTerrainECS::TerrainPreset preset)
{
    const ECS::EntityHandle terrain = world.CreateEntity();
    world.AddComponentImmediate(terrain, CBTTerrainECS::MakeTerrainPreset(preset));
    world.AddComponentImmediate(terrain, Components::WorldTransform{});
    return terrain;
}

TEST(TerrainInView, ANewPlanarTerrainLeavesTheCameraWhereItIs)
{
    ECS::World world;
    for (const CBTTerrainECS::TerrainPreset preset :
         {CBTTerrainECS::TerrainPreset::SmallPlanar, CBTTerrainECS::TerrainPreset::LargePlanar})
    {
        const ECS::EntityHandle terrain = AddNewTerrain(world, preset);
        EXPECT_FALSE(Editor::NewPlanetFrame::Start(world, terrain, DefaultEditorPose(), {}).has_value());
    }
}

TEST(TerrainInView, ANewPlanetIsFramedWhenTheViewSelectsIt)
{
    ECS::World world;
    const ECS::EntityHandle planet = AddNewTerrain(world, CBTTerrainECS::TerrainPreset::Planet5km);
    const std::optional<Editor::NewPlanetFrame> frame =
        Editor::NewPlanetFrame::Start(world, planet, DefaultEditorPose(), {});
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->Advance(DefaultEditorPose(), {}), Editor::NewPlanetFrame::Step::Wait);
    const ECS::EntityHandle selection[] = {planet};
    EXPECT_EQ(frame->Advance(DefaultEditorPose(), selection), Editor::NewPlanetFrame::Step::Frame);
}

// The user turned the camera before the planet's selection reached the view: the view is the user's.
TEST(TerrainInView, ACameraTheUserMovedIsNotFramedOnTheNewPlanet)
{
    ECS::World world;
    const ECS::EntityHandle planet = AddNewTerrain(world, CBTTerrainECS::TerrainPreset::Planet5km);
    const std::optional<Editor::NewPlanetFrame> frame =
        Editor::NewPlanetFrame::Start(world, planet, DefaultEditorPose(), {});
    ASSERT_TRUE(frame.has_value());
    SceneViewCameraPose moved = DefaultEditorPose();
    moved.YawDeg += 15.0f;
    const ECS::EntityHandle selection[] = {planet};
    EXPECT_EQ(frame->Advance(moved, selection), Editor::NewPlanetFrame::Step::Drop);
}

// The selection held at the create waits for the planet's; a click on another entity drops the frame, so a later
// selection of the planet does not move the camera.
TEST(TerrainInView, ASelectionOfAnotherEntityDropsTheNewPlanetsFrame)
{
    ECS::World world;
    const ECS::EntityHandle planet = AddNewTerrain(world, CBTTerrainECS::TerrainPreset::Planet5km);
    const ECS::EntityHandle before[] = {world.CreateEntity()};
    const ECS::EntityHandle other[] = {world.CreateEntity()};
    const std::optional<Editor::NewPlanetFrame> frame =
        Editor::NewPlanetFrame::Start(world, planet, DefaultEditorPose(), before);
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->Advance(DefaultEditorPose(), before), Editor::NewPlanetFrame::Step::Wait);
    EXPECT_EQ(frame->Advance(DefaultEditorPose(), other), Editor::NewPlanetFrame::Step::Drop);
}

// The selection held at the create clears before the planet's selection arrives: the empty step waits.
TEST(TerrainInView, AnEmptySelectionOnTheWayToThePlanetWaits)
{
    ECS::World world;
    const ECS::EntityHandle planet = AddNewTerrain(world, CBTTerrainECS::TerrainPreset::Planet5km);
    const ECS::EntityHandle before[] = {world.CreateEntity()};
    const std::optional<Editor::NewPlanetFrame> frame =
        Editor::NewPlanetFrame::Start(world, planet, DefaultEditorPose(), before);
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->Advance(DefaultEditorPose(), {}), Editor::NewPlanetFrame::Step::Wait);
    const ECS::EntityHandle selection[] = {planet};
    EXPECT_EQ(frame->Advance(DefaultEditorPose(), selection), Editor::NewPlanetFrame::Step::Frame);
}

// A 512 m planar terrain centered on the origin whose heights are one heightfield, as the Create menu's
// terrain is once its pages stream. The ground starts flat at y = 0.
class TerrainInViewGround : public ::testing::Test
{
  protected:
    static constexpr float kSize = 512.0f;
    static constexpr float kHeightScale = 128.0f;

    void SetUp() override
    {
        if (!TerrainECS::TerrainService::IsInitialized())
            TerrainECS::TerrainService::Initialize();
        Terrain::TerrainConfig config{};
        config.HeightmapWidth = 65;
        config.HeightmapHeight = 65;
        config.WorldSizeX = kSize;
        config.WorldSizeZ = kSize;
        config.HeightScale = kHeightScale;
        config.LODLevels = 1;
        config.PatchGridSize = 8;
        m_Handle = TerrainECS::TerrainService::Get().CreateTerrain(config);
        ASSERT_NE(m_Handle.Generation, 0u);
        SetGround(0.0f);

        m_Entity = m_World.CreateEntity();
        Components::Terrain terrain{};
        terrain.SizeX = kSize;
        terrain.SizeZ = kSize;
        terrain.HeightScale = kHeightScale;
        terrain.TerrainDataHandle = m_Handle.Index;
        terrain.TerrainDataGeneration = m_Handle.Generation;
        m_World.AddComponentImmediate(m_Entity, terrain);
        m_World.AddComponentImmediate(m_Entity, Components::WorldTransform{});
    }

    void TearDown() override { TerrainECS::TerrainService::Get().DestroyTerrain(m_Handle); }

    // Sets the ground to `height` meters, as a base change does once the live terrain takes it. The last sample,
    // in the far corner, is a peak at the Height Scale: the terrain's top stays the top of its band, as on a new
    // terrain of the Create menu.
    void SetGround(float height) { WriteGround(height, kHeightScale); }

    // Sets every sample to `height` meters: the terrain's top is then the ground itself.
    void SetFlatGround(float height) { WriteGround(height, height); }

    // Sets the ground to `height` meters and the last sample to `peak` meters, then rebuilds the terrain.
    void WriteGround(float height, float peak)
    {
        TerrainECS::TerrainData* data = TerrainECS::TerrainService::Get().GetTerrainData(m_Handle);
        ASSERT_NE(data, nullptr);
        float* samples = data->Heightfield.GetMutableSamples();
        const uint32 count = data->Heightfield.GetWidth() * data->Heightfield.GetHeight();
        for (uint32 i = 0; i < count; ++i)
            samples[i] = height / kHeightScale;
        samples[count - 1] = peak / kHeightScale;
        TerrainECS::TerrainService::Get().RebuildQuadtree(m_Handle);
    }

    // The pose the watch settles on after the ground under `pose` moves to `height`; `pose` when it stays.
    SceneViewCameraPose PoseAfterGroundChange(const SceneViewCameraPose& pose, float height)
    {
        const std::optional<Editor::TerrainGroundWatch> watch = Editor::TerrainGroundWatch::Start(m_World, pose);
        EXPECT_TRUE(watch.has_value());
        SetGround(height);
        std::optional<SceneViewCameraPose> lift;
        if (!watch)
            return pose;
        EXPECT_TRUE(watch->Settle(m_World, pose, lift));
        return lift.value_or(pose);
    }

    ECS::World m_World;
    ECS::EntityHandle m_Entity;
    TerrainECS::TerrainHandle m_Handle{};
};

TEST_F(TerrainInViewGround, ANewFlatTerrainIsFramedWholeFromAbove)
{
    Mathematics::AABB bounds;
    const SceneViewCameraPose pose = FrameSelected(m_World, m_Entity, DefaultEditorPose(), bounds);
    EXPECT_NEAR(bounds.min.x, -kSize * 0.5f, kTolerance);
    EXPECT_NEAR(bounds.max.z, kSize * 0.5f, kTolerance);
    EXPECT_GT(pose.Position.Y, bounds.max.y);
    ExpectInView(bounds, pose);
}

// The ground starts at 0, so the default camera's height is its height above the ground.
TEST_F(TerrainInViewGround, AddReliefKeepsTheCameraThreeMetersOverTheNewGround)
{
    const SceneViewCameraPose before = DefaultEditorPose();
    const SceneViewCameraPose after = PoseAfterGroundChange(before, kReliefGround);
    EXPECT_NEAR(after.Position.Y, kReliefGround + before.Position.Y, kTolerance);
    EXPECT_DOUBLE_EQ(after.Position.X, before.Position.X);
    EXPECT_DOUBLE_EQ(after.Position.Z, before.Position.Z);
    EXPECT_FLOAT_EQ(after.YawDeg, before.YawDeg);
    EXPECT_FLOAT_EQ(after.PitchDeg, before.PitchDeg);
}

TEST_F(TerrainInViewGround, ACameraClearOfTheNewGroundDoesNotMove)
{
    SceneViewCameraPose high = DefaultEditorPose();
    high.Position.Y = 200.0;
    const SceneViewCameraPose after = PoseAfterGroundChange(high, kReliefGround);
    EXPECT_DOUBLE_EQ(after.Position.Y, 200.0);
}

// Undo lowers the ground under the lifted camera and Redo raises it again to the same height below the camera:
// the camera stays where the first lift put it.
TEST_F(TerrainInViewGround, UndoAndRedoOfAddReliefLeaveTheCameraAtOneHeight)
{
    SceneViewCameraPose pose = PoseAfterGroundChange(DefaultEditorPose(), kReliefGround);
    const double firstLift = pose.Position.Y;
    for (int cycle = 1; cycle <= 3; ++cycle)
    {
        pose = PoseAfterGroundChange(pose, 0.0f);
        EXPECT_DOUBLE_EQ(pose.Position.Y, firstLift) << "undo " << cycle;
        pose = PoseAfterGroundChange(pose, kReliefGround);
        EXPECT_DOUBLE_EQ(pose.Position.Y, firstLift) << "redo " << cycle;
    }
}

// A camera less than the minimum over the new ground rises to the minimum, also when it is over the terrain's top.
TEST_F(TerrainInViewGround, ACameraOverTheTerrainsTopRisesToTheMinimumOverTheNewGround)
{
    SceneViewCameraPose pose = DefaultEditorPose();
    pose.Position.Y = 85.0;
    const std::optional<Editor::TerrainGroundWatch> watch = Editor::TerrainGroundWatch::Start(m_World, pose);
    ASSERT_TRUE(watch.has_value());
    SetFlatGround(kReliefGround);
    std::optional<SceneViewCameraPose> lift;
    EXPECT_TRUE(watch->Settle(m_World, pose, lift));
    ASSERT_TRUE(lift.has_value());
    EXPECT_FLOAT_EQ(static_cast<float>(lift->Position.Y), kReliefGround + Editor::TerrainGroundWatch::kMinimumClearance);
}

// A camera that the user turned while the watch waited is the user's: the watch ends and does not lift it.
TEST_F(TerrainInViewGround, ACameraTheUserMovedIsNotLifted)
{
    const std::optional<Editor::TerrainGroundWatch> watch = Editor::TerrainGroundWatch::Start(m_World, DefaultEditorPose());
    ASSERT_TRUE(watch.has_value());
    SetGround(kReliefGround);
    SceneViewCameraPose moved = DefaultEditorPose();
    moved.YawDeg += 15.0f;
    std::optional<SceneViewCameraPose> lift;
    EXPECT_TRUE(watch->Settle(m_World, moved, lift));
    EXPECT_FALSE(lift.has_value());
}

// A 512 m tiled terrain at the origin, as the Create menu makes it: before its tiles stream, and with a tile
// that holds its full heights.
class TerrainInViewTiledGround : public ::testing::Test
{
  protected:
    static constexpr float kSize = 512.0f;
    static constexpr float kHeightScale = 128.0f;

    void SetUp() override
    {
        if (!TerrainECS::TerrainService::IsInitialized())
            TerrainECS::TerrainService::Initialize();
        TerrainECS::TiledTerrainConfig config{};
        config.WorldSizeX = kSize;
        config.WorldSizeZ = kSize;
        config.HeightScale = kHeightScale;
        m_Handle = TerrainECS::TerrainService::Get().CreateTiledTerrain(config);
        ASSERT_NE(m_Handle.Generation, 0u);

        m_Entity = m_World.CreateEntity();
        Components::Terrain terrain{};
        terrain.SizeX = kSize;
        terrain.SizeZ = kSize;
        terrain.HeightScale = kHeightScale;
        terrain.TiledTerrainHandle = m_Handle.Index;
        terrain.TiledTerrainGeneration = m_Handle.Generation;
        m_World.AddComponentImmediate(m_Entity, terrain);
        m_World.AddComponentImmediate(m_Entity, Components::WorldTransform{});
    }

    void TearDown() override { TerrainECS::TerrainService::Get().DestroyTiledTerrain(m_Handle); }

    // Streams the tile at the terrain's corner with its full heights, from `low` to `high` meters.
    void StreamTile(float low, float high)
    {
        TerrainECS::TerrainService& service = TerrainECS::TerrainService::Get();
        TerrainECS::TerrainTileData* tile = service.CreateEmptyTile(m_Handle, {0, 0});
        ASSERT_NE(tile, nullptr);
        Terrain::HeightfieldData field(tile->Config.HeightmapWidth, tile->Config.HeightmapHeight);
        service.SetTileHeightfield(m_Handle, {0, 0}, std::move(field), low / kHeightScale, high / kHeightScale);
    }

    ECS::World m_World;
    ECS::EntityHandle m_Entity;
    TerrainECS::TiledTerrainHandle m_Handle{};
};

// Before a tile streams, the ground is the footprint at the base height, not the band of 0 to Height Scale: the
// box is flat, so Frame Selected views it from 30 degrees above.
TEST_F(TerrainInViewTiledGround, BeforeItsTilesStreamATerrainIsFramedAsItsFootprintFromAbove)
{
    Mathematics::AABB bounds;
    const SceneViewCameraPose pose = FrameSelected(m_World, m_Entity, DefaultEditorPose(), bounds);
    EXPECT_FLOAT_EQ(bounds.min.y, 0.0f);
    EXPECT_FLOAT_EQ(bounds.max.y, 0.0f);
    EXPECT_NEAR(bounds.max.x - bounds.min.x, kSize, kTolerance);
    EXPECT_NEAR(bounds.max.z - bounds.min.z, kSize, kTolerance);
    EXPECT_NEAR(pose.PitchDeg, -30.0f, kTolerance);
    ExpectInView(bounds, pose);
}

TEST_F(TerrainInViewTiledGround, ATerrainWithReliefIsFramedOverTheHeightsOfItsStreamedTiles)
{
    StreamTile(10.0f, 90.0f);
    Mathematics::AABB bounds;
    const SceneViewCameraPose pose = FrameSelected(m_World, m_Entity, DefaultEditorPose(), bounds);
    EXPECT_NEAR(bounds.min.y, 10.0f, kTolerance);
    EXPECT_NEAR(bounds.max.y, 90.0f, kTolerance);
    ExpectInView(bounds, pose);
}

// Undo of Add Relief lowers the ground under a camera: the camera stays, because the step only lifts.
TEST(TerrainInView, ALowerGroundNeverMovesTheCameraDown)
{
    EXPECT_FALSE(Editor::TerrainGroundWatch::LiftedHeight(50.0f, 40.0f, 10.0f).has_value());
}

// A camera that the new ground puts under the ground, close to the ground before, rises to the minimum.
TEST(TerrainInView, ALiftLeavesAtLeastTheMinimumAboveTheNewGround)
{
    const std::optional<float> height = Editor::TerrainGroundWatch::LiftedHeight(0.5f, 0.0f, 10.0f);
    ASSERT_TRUE(height.has_value());
    EXPECT_FLOAT_EQ(*height, 10.0f + Editor::TerrainGroundWatch::kMinimumClearance);
}

// Redo of Add Relief under a camera that Undo left high: the new ground stays 3 m below the camera, so the
// camera stays, whatever its height over the ground before.
TEST(TerrainInView, ACameraTheMinimumAboveTheNewGroundDoesNotMove)
{
    EXPECT_FALSE(Editor::TerrainGroundWatch::LiftedHeight(87.465f, 0.0f, kReliefGround).has_value());
}

// A camera above the new ground but closer than the minimum rises to the minimum, not to its old height over
// the ground, so a repeat of the same change cannot make it climb.
TEST(TerrainInView, ACameraCloserThanTheMinimumRisesToTheMinimumOnly)
{
    const std::optional<float> height = Editor::TerrainGroundWatch::LiftedHeight(85.0f, 0.0f, kReliefGround);
    ASSERT_TRUE(height.has_value());
    EXPECT_FLOAT_EQ(*height, kReliefGround + Editor::TerrainGroundWatch::kMinimumClearance);
}

// A change that does not bring the ground closer leaves a camera the user put low over the ground where it is.
TEST(TerrainInView, AChangeThatBringsTheGroundNoCloserDoesNotMoveALowCamera)
{
    EXPECT_FALSE(Editor::TerrainGroundWatch::LiftedHeight(1.0f, 0.0f, 0.0f).has_value());
}

// Redo of Add Relief brings the noise volume back without the inspector: the change channel still tells the
// lift that the ground changes.
TEST(TerrainInView, RedoOfAddReliefIsAGroundChange)
{
    ECS::World world;
    Editor::UndoRedoService undo;
    Editor::EditorChangeNotifications notifications;
    ASSERT_TRUE(Editor::CreateGeneratedNoiseVolume(world, &undo, &notifications).IsValid());
    undo.Undo();

    bool groundChange = false;
    const auto token = notifications.SubscribeWorldStructureChanged(
        [&groundChange](const auto& event) { groundChange |= Editor::TerrainGroundWatch::IsGroundChange(event); });
    undo.Redo();
    notifications.Unsubscribe(token);
    EXPECT_TRUE(groundChange);
}

// A Height Scale commit, and its undo, can raise the ground under a camera; the drag before the commit does not
// move the camera.
TEST(TerrainInView, AHeightScaleCommitIsAGroundChangeAndItsPreviewIsNot)
{
    ECS::World world;
    Editor::UndoRedoService undo;
    Editor::EditorChangeNotifications notifications;
    const ECS::EntityHandle terrain = AddNewTerrain(world, CBTTerrainECS::TerrainPreset::SmallPlanar);

    std::vector<Editor::EditorChangeNotifications::ComponentChangedEvent> events;
    const auto token = notifications.SubscribeComponentChanged([&events](const auto& event) { events.push_back(event); });
    InspectorDrag::CommitComponentWithUndo<Components::Terrain>(&world, terrain, &notifications, &undo,
                                                                "Change Height Scale",
                                                                [](Components::Terrain& u) { u.HeightScale *= 2.0f; });
    undo.Undo();
    notifications.Unsubscribe(token);
    ASSERT_EQ(events.size(), 2u);
    EXPECT_TRUE(Editor::TerrainGroundWatch::IsGroundChange(events[0]));
    EXPECT_TRUE(Editor::TerrainGroundWatch::IsGroundChange(events[1]));

    Editor::EditorChangeNotifications::ComponentChangedEvent preview = events[0];
    preview.kind = Editor::EditorChangeNotifications::ChangeKind::Preview;
    EXPECT_FALSE(Editor::TerrainGroundWatch::IsGroundChange(preview));
}

// A strip or a paving grades the terrain under its spline, so an edit of the spline can raise the ground under a camera.
TEST(TerrainInView, AnEditOfASplineIsAGroundChange)
{
    using Editor::EditorChangeNotifications;
    EditorChangeNotifications::ComponentChangedEvent event{};
    event.componentType = ECS::GetComponentTypeId<Components::SplineComponent>();
    event.kind = EditorChangeNotifications::ChangeKind::Commit;
    EXPECT_TRUE(Editor::TerrainGroundWatch::IsGroundChange(event));
    event.kind = EditorChangeNotifications::ChangeKind::UndoRedo;
    EXPECT_TRUE(Editor::TerrainGroundWatch::IsGroundChange(event));
    event.kind = EditorChangeNotifications::ChangeKind::Preview;
    EXPECT_FALSE(Editor::TerrainGroundWatch::IsGroundChange(event));
}

// A terrain service of its own for a test that streams height pages, shut down when the test ends.
class TerrainInViewPagedGround : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        if (TerrainECS::TerrainService::IsInitialized())
            TerrainECS::TerrainService::Shutdown();
        TerrainECS::TerrainService::Initialize();
    }

    void TearDown() override { TerrainECS::TerrainService::Shutdown(); }
};

// Where the store has no finest page under the camera, the ground there is a coarse answer that can lie
// meters off the real ground: the watch waits and does not settle on it.
TEST_F(TerrainInViewPagedGround, TheLiftWaitsWhileTheGroundUnderTheCameraIsCoarse)
{
    TerrainECS::TerrainService& service = TerrainECS::TerrainService::Get();
    TerrainECS::Test::PagedTiledTerrain paged =
        TerrainECS::Test::CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, 128.0f);
    paged.Request.GpuPages = false; // only the CPU windows want level 0: the GPU fetches none there
    PageStreaming::GeneratedHeightLattice lattice = paged.Request.Source.Generated->Lattice();
    lattice.Source = PageStreaming::GeneratedHeightSource::Function;
    lattice.FunctionRow = TerrainECS::Test::FlatHeightsWithNoFinestPageInTheEast;
    lattice.FunctionIdentity = 1;
    paged.Request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    // The live terrain is built from its component as it is: no base or resolution change waits.
    service.GetTiledTerrainData(paged.Tiled)->Config.Base.Noise.reset();
    paged.Component.SamplesPerMeter = 1.0f;
    const Mathematics::Vector3 camera(1501.5f, 10.0f, 301.5f);
    ASSERT_TRUE(TerrainECS::Test::StreamPagesUntilTheCameraPageLands(
        service, paged, Mathematics::Vector3(camera.x - 400.0f, 50.0f, camera.z)));
    ECS::World world;
    const ECS::EntityHandle terrain = world.CreateEntity();
    world.AddComponentImmediate(terrain, paged.Component);
    world.AddComponentImmediate(terrain, Components::WorldTransform{});
    TerrainECS::SurfaceHeightSample coarse;
    ASSERT_TRUE(TerrainECS::ResolveSurfaceHeightQuery(world, Mathematics::WorldPosition::FromVector3(camera))
                    .SampleHeight(Mathematics::WorldPosition::FromVector3(camera), TerrainECS::SurfaceHeightPolicy::AcceptCoarse, coarse));
    ASSERT_EQ(coarse.Detail, TerrainECS::SurfaceHeightDetail::Coarse) << "the camera is outside every CPU window";

    SceneViewCameraPose pose = DefaultEditorPose();
    pose.Position = Mathematics::WorldPosition::FromVector3(camera);
    const std::optional<Editor::TerrainGroundWatch> watch = Editor::TerrainGroundWatch::Start(world, pose);
    ASSERT_TRUE(watch.has_value()) << "the ground before the action is read on a coarse answer";
    std::optional<SceneViewCameraPose> lift;
    EXPECT_FALSE(watch->Settle(world, pose, lift)) << "the watch settled on a coarse ground";
    EXPECT_FALSE(lift.has_value());
}

// A terrain service of its own for the far plane tests, with planar terrains before their tiles stream.
class TerrainInViewFarPlane : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        if (TerrainECS::TerrainService::IsInitialized())
            TerrainECS::TerrainService::Shutdown();
        TerrainECS::TerrainService::Initialize();
        TerrainECS::TerrainService::Get().GetTerrainPages().Update(++m_Frame, 1.0f / 60.0f, false, 2); // the fields
    }

    void TearDown() override { TerrainECS::TerrainService::Shutdown(); }

    // A tiled planar terrain of `sizeX` by `sizeZ` meters at `samplesPerMeter`: its ground is its footprint. With
    // `publishesGpuPages` its render handle publishes GPU height and surface tables, alone among the terrains.
    ECS::EntityHandle AddPlanarTerrain(float sizeX, float sizeZ, float samplesPerMeter, bool publishesGpuPages)
    {
        TerrainECS::TiledTerrainConfig config{};
        config.WorldSizeX = sizeX;
        config.WorldSizeZ = sizeZ;
        config.SamplesPerMeter = samplesPerMeter;
        config.HeightScale = 128.0f;
        TerrainECS::TerrainService& service = TerrainECS::TerrainService::Get();
        const TerrainECS::TiledTerrainHandle handle = service.CreateTiledTerrain(config);
        EXPECT_NE(handle.Generation, 0u);
        // The published pages give the ground its footprint: 257 samples across the authored size.
        constexpr uint32 kPageSamples = 257;
        TerrainECS::PagedTerrainRequest height = TerrainECS::Test::FlatTileRequest(kPageSamples);
        height.Shape.LatticeSizeX = sizeX;
        height.Shape.LatticeSizeZ = sizeZ;
        height.Terrain = ++m_RenderTerrain;
        TerrainECS::TiledTerrainData* tiled = service.GetTiledTerrainData(handle);
        tiled->GlobalGpuHandleIndex = height.Terrain;
        tiled->GlobalGpuHandleGeneration = height.TerrainGeneration;
        if (publishesGpuPages)
            TerrainECS::Test::RequestGpuPages(service.GetTerrainPages(), height, m_Surface, ++m_Frame);
        Components::Terrain terrain{};
        terrain.SizeX = sizeX;
        terrain.SizeZ = sizeZ;
        terrain.SamplesPerMeter = samplesPerMeter;
        terrain.TiledTerrainHandle = handle.Index;
        terrain.TiledTerrainGeneration = handle.Generation;
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, terrain);
        m_World.AddComponentImmediate(entity, Components::WorldTransform{});
        return entity;
    }

    // The distance from `camera` to the farthest corner of `terrain`'s ground.
    float FarthestGroundCorner(ECS::EntityHandle terrain, const Mathematics::Vector3& camera)
    {
        Editor::SubtreeWorldBounds bounds;
        EXPECT_TRUE(Editor::ComputeSubtreeWorldBounds(m_World, terrain, bounds));
        float farthest = 0.0f;
        for (const Mathematics::Vector3& corner : bounds.Box.Corners())
            farthest = std::max(farthest, (corner - camera).Length());
        return farthest;
    }

    ECS::World m_World;
    const std::array<PageStreaming::PageFieldKind, 2> m_Planes{PageStreaming::PageFieldKind::Splat,
                                                               PageStreaming::PageFieldKind::Normal};
    const TerrainECS::TerrainSurfacePageSource m_Surface = TerrainECS::Test::EmptySurfaceSource(m_Planes);
    uint64 m_Frame = 0;
    uint32 m_RenderTerrain = 0;
};

// Issue 2970: the one terrain of the scene, drawn from its pages past the configured far clip, gets a far plane
// `farClip` past its farthest corner at `farthest` meters, and that corner's depth stays inside the reverse-Z range.
void ExpectFarClipPastAndInFront(float farClip, float farthest)
{
    EXPECT_GT(farClip, farthest);
    const auto projection =
        Mathematics::MakePerspectiveLH_ZO_ReverseZ(kFieldOfViewDeg * Mathematics::Pi / 180.0f, kAspect, kNearClip, farClip);
    const auto clip = projection.Transform(Mathematics::Vector4(0.0f, 0.0f, farthest, 1.0f));
    EXPECT_GT(clip.z / clip.w, 0.0f) << "the farthest corner is past the far plane";
}

// A 16 km by 1 km strip seen from 3 km past its end.
TEST_F(TerrainInViewFarPlane, ALongNarrowTerrainWidensTheFarPlanePastItsFarthestCorner)
{
    const ECS::EntityHandle terrain = AddPlanarTerrain(16000.0f, 1000.0f, 1.0f, true);
    const Mathematics::Vector3 camera{-3000.0f, 1000.0f, 500.0f};
    const float farthest = FarthestGroundCorner(terrain, camera);
    ASSERT_GT(farthest, 19000.0f) << "the ground is not the 16 km strip";
    ExpectFarClipPastAndInFront(Editor::ExpandFarClipForPlanarTerrain(m_World, Mathematics::WorldPosition::FromVector3(camera), kFarClip), farthest);
}

// A 57 km by 14 km terrain seen from 10 km out.
TEST_F(TerrainInViewFarPlane, AKilometerScaleTerrainWidensTheFarPlanePastItsFarthestCorner)
{
    const ECS::EntityHandle terrain = AddPlanarTerrain(57000.0f, 14000.0f, 0.25f, true);
    const Mathematics::Vector3 camera{-10000.0f, 2000.0f, 7000.0f};
    const float farthest = FarthestGroundCorner(terrain, camera);
    ASSERT_GT(farthest, 67000.0f) << "the ground is not the 57 km terrain";
    ExpectFarClipPastAndInFront(Editor::ExpandFarClipForPlanarTerrain(m_World, Mathematics::WorldPosition::FromVector3(camera), kFarClip), farthest);
}

// The views share one far plane. With a second terrain that is drawn from its textures, a far plane at the first
// terrain's far corner would stream the second terrain's CPU tiles out to it: both keep the configured far clip.
TEST_F(TerrainInViewFarPlane, ATerrainDrawnFromItsTexturesBesideAPagedOneKeepsTheConfiguredFarClip)
{
    const ECS::EntityHandle paged = AddPlanarTerrain(16000.0f, 1000.0f, 1.0f, true);
    AddPlanarTerrain(4096.0f, 4096.0f, 1.0f, false);
    const Mathematics::Vector3 camera{-3000.0f, 1000.0f, 500.0f};
    ASSERT_GT(FarthestGroundCorner(paged, camera), 19000.0f) << "the ground is not the 16 km strip";
    EXPECT_FLOAT_EQ(Editor::ExpandFarClipForPlanarTerrain(m_World, Mathematics::WorldPosition::FromVector3(camera), kFarClip), kFarClip);
}

// A planet and a disabled planar terrain stream no planar CPU tiles to the shared far plane: beside them, a terrain
// drawn from its pages still widens the far plane past its farthest corner.
TEST_F(TerrainInViewFarPlane, APlanetAndADisabledTerrainLeaveThePagedTerrainsFarPlane)
{
    const ECS::EntityHandle paged = AddPlanarTerrain(16000.0f, 1000.0f, 1.0f, true);
    m_World.AddComponentImmediate(AddPlanarTerrain(4096.0f, 4096.0f, 1.0f, false), ECS::Disabled{});
    const ECS::EntityHandle planet = m_World.CreateEntity();
    m_World.AddComponentImmediate(planet, CBTTerrainECS::MakeTerrainPreset(CBTTerrainECS::TerrainPreset::Planet5km));
    m_World.AddComponentImmediate(planet, Components::WorldTransform{});
    const Mathematics::Vector3 camera{-3000.0f, 1000.0f, 500.0f};
    const float farthest = FarthestGroundCorner(paged, camera);
    ASSERT_GT(farthest, 19000.0f) << "the ground is not the 16 km strip";
    ExpectFarClipPastAndInFront(Editor::ExpandFarClipForPlanarTerrain(m_World, Mathematics::WorldPosition::FromVector3(camera), kFarClip), farthest);
}

// A terrain inside the configured far clip keeps it: the far plane never shrinks below the user's value.
TEST_F(TerrainInViewFarPlane, ATerrainInsideTheFarClipKeepsTheConfiguredFarClip)
{
    AddPlanarTerrain(512.0f, 512.0f, 1.0f, true);
    EXPECT_FLOAT_EQ(Editor::ExpandFarClipForPlanarTerrain(m_World, {256.0f, 100.0f, -100.0f}, kFarClip), kFarClip);
}

// A terrain drawn from its textures keeps the configured far clip past 3 km: its CPU tiles stream out to the
// far clip, so a far plane at its far corner would stream its whole area.
TEST_F(TerrainInViewFarPlane, ATerrainDrawnFromItsTexturesKeepsTheConfiguredFarClip)
{
    const ECS::EntityHandle terrain = AddPlanarTerrain(16000.0f, 1000.0f, 1.0f, false);
    const Mathematics::Vector3 camera{-3000.0f, 1000.0f, 500.0f};
    ASSERT_GT(FarthestGroundCorner(terrain, camera), kFarClip);
    EXPECT_FLOAT_EQ(Editor::ExpandFarClipForPlanarTerrain(m_World, Mathematics::WorldPosition::FromVector3(camera), kFarClip), kFarClip);
}

} // namespace
