#include <gtest/gtest.h>

#include "Components/Rendering/Ocean.h"
#include "Components/Transform.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Mathematics/Matrix4x4.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/Systems/OceanExtractionSystem.h"
#include "Rendering/Camera/CameraTypes.h"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Ocean;

namespace
{

constexpr Rendering::CameraRanges kRanges{0.5f, 3000.0f};

// The poses near the origin (design 7.7): P1, P1b, P1-600 and P1-3000. The last two are sectors (0,1,0) and (0,3,0).
const std::vector<Mathematics::WorldPosition> kNearOriginEyes{
    {12.0, 6.0, -20.0}, {12.37, 6.21, -19.83}, {12.0, 600.0, -20.0}, {12.0, 3000.0, -20.0}};

uint32_t Bits(float value)
{
    return std::bit_cast<uint32_t>(value);
}

// A camera at `eye` that looks along +Z, 10 degrees down, with its eye set by SetCameraEye.
Rendering::CameraData CameraAt(const Mathematics::WorldPosition& eye)
{
    const Mathematics::Vector3 eye32(static_cast<float>(eye.X), static_cast<float>(eye.Y), static_cast<float>(eye.Z));
    Rendering::CameraData camera{};
    camera.view = Mathematics::Matrix4x4::LookAt(eye32, eye32 + Mathematics::Vector3(0.0f, -0.17365f, 0.98481f),
                                                 Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    camera.proj = Mathematics::Matrix4x4::PerspectiveReverseZ(1.0471976f, 16.0f / 9.0f, 0.5f, 3000.0f);
    camera.viewProj = camera.proj * camera.view;
    Engine::Renderer::SetCameraEye(camera, eye);
    return camera;
}

Rendering::CameraId AddPane(Engine::Renderer::ViewRegistry& views, const char* name, const Mathematics::WorldPosition& eye,
                            Rendering::ViewPurpose purpose = Rendering::ViewPurpose::Game)
{
    const Rendering::CameraId camera = views.AllocateCamera(name);
    views.SetCameraData(camera, CameraAt(eye), kRanges);
    views.AllocateView(name, camera, purpose);
    return camera;
}

// One extraction of an ocean at `seaLevel` and a height input at `inputPosition`, seen by one pane at `eye`.
OceanInputDrawPacket ExtractHeightInput(const Mathematics::WorldPosition& eye, float seaLevel,
                                        const Mathematics::WorldPosition& inputPosition, OceanAnchor& outAnchor,
                                        float& outSeaLevel)
{
    ECS::World world;
    Components::OceanSurface surface{};
    surface.SeaLevel = seaLevel;
    world.AddComponentImmediate(world.CreateEntity(), surface);
    const ECS::EntityHandle input = world.CreateEntity();
    world.AddComponentImmediate(input, Components::OceanHeightInput{});
    Components::WorldTransform transform{};
    transform.Position = inputPosition;
    world.AddComponentImmediate(input, transform);

    Engine::Renderer::RenderServices rs;
    AddPane(rs.Views(), "OceanAnchorPane", eye);
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    EXPECT_NE(feature, nullptr);
    if (!feature)
        return {};
    outAnchor = feature->GetAnchor();
    outSeaLevel = feature->GetParams().SeaLevel;
    const std::shared_ptr<const std::vector<OceanInputDrawPacket>> packets = feature->GetTypedInputPackets();
    EXPECT_EQ(packets->size(), 1u);
    return packets->empty() ? OceanInputDrawPacket{} : packets->front();
}

} // namespace

// Near the origin every camera is in a sector with X and Z 0, so the anchor is (0,0) in one pane and in two,
// and every pane's eye in the anchor frame is its cameraPos.x and cameraPos.z, bit for bit.
TEST(OceanAnchor, NearTheOriginEveryPaneEyeIsItsCameraPosBitForBit)
{
    for (const Mathematics::WorldPosition& eye : kNearOriginEyes)
    {
        SCOPED_TRACE(::testing::Message() << "eye " << eye.X << ", " << eye.Y << ", " << eye.Z);
        Engine::Renderer::ViewRegistry views;
        AddPane(views, "Pane", eye);
        const Rendering::CameraId second = AddPane(views, "SecondPane", {-30.5, 2.25, 41.75}, Rendering::ViewPurpose::EditorScene);
        views.SetViewpointCamera(second);
        const OceanAnchor anchor = ResolveOceanAnchor(views);
        EXPECT_EQ(anchor, OceanAnchor{});
        for (const Rendering::CameraInfo& info : views.GetCameras())
        {
            const Rendering::CameraData& camera = info.data;
            const OceanSnapEye snap = OceanEyeInAnchor(camera, anchor);
            EXPECT_EQ(Bits(snap.X), Bits(camera.cameraPos.x));
            EXPECT_EQ(Bits(snap.Z), Bits(camera.cameraPos.z));
        }
    }
}

// The footprint cull tests anchor-frame records: near the origin its matrix is viewProj, bit for bit.
TEST(OceanAnchor, NearTheOriginTheAnchorViewProjectionIsViewProjBitForBit)
{
    for (const Mathematics::WorldPosition& eye : kNearOriginEyes)
    {
        SCOPED_TRACE(::testing::Message() << "eye y " << eye.Y);
        const Rendering::CameraData camera = CameraAt(eye);
        const Mathematics::Matrix4x4 matrix = OceanAnchorViewProjection(camera, OceanAnchor{});
        EXPECT_EQ(std::memcmp(&matrix, &camera.viewProj, sizeof(matrix)), 0);
    }
}

// The anchor reads no current view: the viewpoint camera, else the first pipeline Scene View with render
// layers, else the first pipeline view, else sector (0,0).
TEST(OceanAnchor, TheAnchorIsTheViewpointElseTheSceneViewElseTheFirstPipelineView)
{
    Engine::Renderer::ViewRegistry views;
    EXPECT_EQ(ResolveOceanAnchor(views), OceanAnchor{});
    AddPane(views, "Game", {300012.0, 6.0, 299980.0});
    EXPECT_EQ(ResolveOceanAnchor(views), (OceanAnchor{293, 293}));
    const Rendering::CameraId scene = AddPane(views, "Scene", {-4000.0, 6.0, 1000.0}, Rendering::ViewPurpose::EditorScene);
    EXPECT_EQ(ResolveOceanAnchor(views), (OceanAnchor{-4, 1}));
    const Rendering::CameraId far = AddPane(views, "Far", {1024.0 * 7.0, 6.0, -1024.0 * 9.0});
    views.SetViewpointCamera(far);
    EXPECT_EQ(ResolveOceanAnchor(views), (OceanAnchor{7, -9}));
    views.SetViewpointCamera(scene);
    EXPECT_EQ(ResolveOceanAnchor(views), (OceanAnchor{-4, 1}));
}

// 300 km out, two panes in different sectors share the anchor of the viewpoint pane. The viewpoint pane's eye
// is exact; the other pane, 9,980.3 m from the anchor origin, rounds by at most half a float step of that
// distance, 2^-11 m (OceanAnchor.h states the bound).
TEST(OceanAnchor, FarOutASecondPaneRoundsByHalfAFloatStepOfItsDistanceFromTheAnchor)
{
    Engine::Renderer::ViewRegistry views;
    const Rendering::CameraId viewpoint = AddPane(views, "Viewpoint", {300012.0, 6.0, 299980.0});
    const Rendering::CameraId other = AddPane(views, "Other", {310012.3, 6.0, 299980.0});
    views.SetViewpointCamera(viewpoint);
    const OceanAnchor anchor = ResolveOceanAnchor(views);
    ASSERT_EQ(anchor, (OceanAnchor{293, 293}));
    const double origin = 293.0 * Mathematics::kWorldSectorSize;

    const OceanSnapEye near = OceanEyeInAnchor(*views.FindCameraData(viewpoint), anchor);
    EXPECT_EQ(near.X, -20.0f);
    EXPECT_EQ(near.Z, -52.0f);
    const OceanSnapEye far = OceanEyeInAnchor(*views.FindCameraData(other), anchor);
    EXPECT_LE(std::abs(static_cast<double>(far.X) - (310012.3 - origin)), std::ldexp(1.0, -11));
    EXPECT_GT(std::abs(static_cast<double>(static_cast<float>(310012.3)) - 310012.3), std::ldexp(1.0, -11))
        << "the 32-bit world eye misses by more than the bound";
}

// 300 km out, the cull matrix of a pane in the anchor's sector is its camera-relative viewProjRel; viewProj
// would take a point near the anchor origin to the far side of the world.
TEST(OceanAnchor, FarOutTheAnchorViewProjectionIsTheCameraRelativeOneInTheAnchorSector)
{
    const Rendering::CameraData camera = CameraAt({300012.0, 6.0, 299980.0});
    const Mathematics::Matrix4x4 matrix = OceanAnchorViewProjection(camera, OceanAnchor{293, 293});
    EXPECT_EQ(std::memcmp(&matrix, &camera.viewProjRel, sizeof(matrix)), 0);

    const Rendering::CameraData above = CameraAt({300012.0, 3000.0, 299980.0});
    const Mathematics::Matrix4x4 moved = OceanAnchorViewProjection(above, OceanAnchor{293, 293});
    const Mathematics::Matrix4x4 expected = Engine::Renderer::PostmultiplyTranslationBySectorDelta(
        above.viewProjRel, Mathematics::Vector3Int{293, 3, 293}, Mathematics::Vector3Int{293, 0, 293});
    EXPECT_EQ(std::memcmp(&moved, &expected, sizeof(moved)), 0);
}

// A point keeps its bits in its own frame, -0 included, and moves by the exact sector step into another.
TEST(OceanAnchor, APointMovesBetweenAnchorsByTheExactSectorStep)
{
    const Mathematics::Vector3 point(-0.0f, 37.3f, 12.37f);
    const Mathematics::Vector3 same = OceanPointInAnchor(point, OceanAnchor{293, 293}, OceanAnchor{293, 293});
    EXPECT_EQ(Bits(same.x), Bits(point.x));
    EXPECT_EQ(Bits(same.y), Bits(point.y));
    EXPECT_EQ(Bits(same.z), Bits(point.z));
    const Mathematics::Vector3 moved = OceanPointInAnchor(point, OceanAnchor{293, 293}, OceanAnchor{294, 292});
    EXPECT_EQ(moved.x, -1024.0f);
    EXPECT_EQ(Bits(moved.y), Bits(point.y));
    EXPECT_EQ(moved.z, static_cast<float>(12.37f + 1024.0));

    const Mathematics::WorldPosition atOrigin = OceanAnchorPointToWorld(OceanAnchor{}, point);
    EXPECT_TRUE(std::signbit(atOrigin.X));
    EXPECT_EQ(atOrigin.Z, static_cast<double>(point.z));
    const Mathematics::WorldPosition farOut = OceanAnchorPointToWorld(OceanAnchor{293, 293}, point);
    EXPECT_EQ(farOut.X, 300032.0);
    EXPECT_EQ(farOut.Z, 300032.0 + static_cast<double>(point.z));
}

// The extraction's records hold X and Z relative to the anchor origin and a world Y. Near the origin, in sectors
// (0,0,0) and (0,k,0), a record keeps the bits of the 32-bit world value; 300 km out it is the exact offset from
// the anchor origin, rounded once. The sea level is the same world float at either distance.
TEST(OceanAnchor, TheExtractionRecordsAreRelativeToTheAnchorAndTheSeaLevelIsWorld)
{
    for (const float seaLevel : {0.0f, 37.3f})
    {
        SCOPED_TRACE(::testing::Message() << "sea level " << seaLevel);
        for (const Mathematics::WorldPosition& eye : kNearOriginEyes)
        {
            const Mathematics::WorldPosition input{12.37, 0.0, -19.83};
            OceanAnchor anchor{-1, -1};
            float sea = 0.0f;
            const OceanInputDrawPacket packet = ExtractHeightInput(eye, seaLevel, input, anchor, sea);
            EXPECT_EQ(anchor, OceanAnchor{});
            EXPECT_EQ(Bits(packet.CenterX), Bits(static_cast<float>(input.X)));
            EXPECT_EQ(Bits(packet.CenterZ), Bits(static_cast<float>(input.Z)));
            EXPECT_EQ(Bits(sea), Bits(seaLevel));
        }

        const Mathematics::WorldPosition input{300012.37, 0.0, 299980.21};
        OceanAnchor anchor{};
        float sea = 0.0f;
        const OceanInputDrawPacket packet = ExtractHeightInput({300012.0, 6.0, 299980.0}, seaLevel, input, anchor, sea);
        ASSERT_EQ(anchor, (OceanAnchor{293, 293}));
        EXPECT_EQ(packet.CenterX, static_cast<float>(input.X - 300032.0));
        EXPECT_EQ(packet.CenterZ, static_cast<float>(input.Z - 300032.0));
        EXPECT_EQ(Bits(sea), Bits(seaLevel));
    }
}

// A wake reads its body's speed from the position delta to the previous frame. When the anchor moves to the
// next sector between the two frames, the previous position moves with it, so a body that moved 0.25 m keeps
// its wake; read in two frames it would be a 1,024 m jump, past the teleport distance.
TEST(OceanAnchor, AWakeKeepsItsSpeedWhenTheAnchorMovesToTheNextSector)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle body = world.CreateEntity();
    world.AddComponentImmediate(body, Components::OceanWaterInteraction{});
    Components::WorldTransform transform{};
    transform.Position = {300543.5, 0.0, 299980.0};
    world.AddComponentImmediate(body, transform);

    Engine::Renderer::RenderServices rs;
    const Rendering::CameraId camera = AddPane(rs.Views(), "Pane", {300543.0, 6.0, 299980.0});
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_EQ(feature->GetAnchor(), (OceanAnchor{293, 293}));

    rs.Views().SetCameraData(camera, CameraAt({300545.0, 6.0, 299980.0}), kRanges);
    world.GetComponentForWrite<Components::WorldTransform>(body)->Position.X = 300543.75;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_EQ(feature->GetAnchor(), (OceanAnchor{294, 293}));
    EXPECT_GT(feature->GetInputStats().DynamicWaveImpulses, 0u);
}
