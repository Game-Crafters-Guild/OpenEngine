#include <gtest/gtest.h>

#include "AssetCore/AssetEvents.h"
#include "AssetCore/AssetTypes.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/DrawStreamLookupKey.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Ocean/OceanDepthCacheAsset.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanRenderNode.h"
#include "Ocean/Systems/OceanExtractionSystem.h"
#include "OceanForwardContributorTestAccess.h"
#include "OceanPlanarReflectionTestAccess.h"
#include "OceanSprayGPUTestAccess.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;
using namespace GameEngine::Ocean;

namespace
{
constexpr uint32_t kTargetExtent = 64u;
// The camera looks along +Z from 50 m above sea level, so a water body 150 m
// ahead is on screen and one 150 m behind is not.
constexpr float kCameraHeight = 50.0f;
constexpr float kWaterDistance = 150.0f;
constexpr float kWaterHalfExtent = 40.0f;

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(IDevice* device) : Persistent(device), Transient(device), Ring(device, 2, 262144) {}
};

TextureDesc TargetDesc(TextureFormat format, uint32_t usage, uint32_t extent)
{
    TextureDesc desc{};
    desc.width = extent;
    desc.height = extent;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = usage;
    return desc;
}

RenderPipelineBlueprint::Pass MakeOceanPass(const char* id, const char* json)
{
    RenderPipelineBlueprint::Pass pass;
    pass.id = id;
    pass.type = "OceanRender";
    pass.enabled = true;
    pass.perView = true;
    pass.passJson = json;
    return pass;
}

// The near and culling range of ForwardCamera().
constexpr CameraRanges kForwardCameraRanges{0.5f, 600.0f};

// Looks along +Z from cameraX on the x axis, kCameraHeight above sea level.
CameraData ForwardCamera(double cameraX)
{
    const float eyeX = static_cast<float>(cameraX);
    const Mathematics::Matrix4x4 view = Mathematics::Matrix4x4::LookAt(
        Mathematics::Vector3(eyeX, kCameraHeight, 0.0f), Mathematics::Vector3(eyeX, kCameraHeight, 1.0f),
        Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    const Mathematics::Matrix4x4 projection =
        Mathematics::Matrix4x4::PerspectiveReverseZ(1.0471976f, 16.0f / 9.0f, 0.5f, 600.0f);
    const Mathematics::Matrix4x4 viewProj = projection * view;
    CameraData camera{};
    camera.view = view;
    camera.proj = projection;
    camera.viewProj = viewProj;
    SetCameraEye(camera, Mathematics::WorldPosition{cameraX, kCameraHeight, 0.0});
    return camera;
}

// A view of the default layers with a ForwardCamera at cameraX.
ViewId AddForwardView(RenderServices& rs, const char* name, double cameraX)
{
    const CameraId cameraId = rs.Views().AllocateCamera(name);
    rs.Views().SetCameraData(cameraId, ForwardCamera(cameraX), kForwardCameraRanges);
    const ViewId viewId = rs.Views().AllocateView(name, cameraId);
    rs.Views().SetViewRenderLayerMask(viewId, GameEngine::Rendering::RenderLayerMask::Default());
    ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearDepth = true;
    rs.Views().SetViewTargets(viewId, 0, 0, 0, clear);
    return viewId;
}

// One frame as the engine orders it: the extraction publishes the ocean's depth
// claim at oceanTime, then every view in `views` declares.
void DeclareOceanViewsAtTime(RenderServices& rs, RenderPipelineInstance& instance, IDevice* device,
                             uint32 frameIndex, std::span<const ViewId> views, float oceanTime)
{
    auto& feature = rs.EnsureFeature<OceanRenderFeature>();
    OceanParamsGPU params = feature.GetParams();
    params.Time = oceanTime;
    feature.SetParams(params);
    feature.PublishDepthClaim();
    FramePools pools(device);
    RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(frameIndex);
    const uint32_t colorUsage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
    const uint32_t depthUsage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
    std::vector<ViewTargetsRG> targets;
    for (const ViewId view : views)
    {
        const std::string name = "OceanViewDepth." + std::to_string(view);
        targets.push_back(ViewTargetsRG{
            view,
            frame.ImportPersistentTexture((name + ".Color").c_str(),
                                          TargetDesc(TextureFormat::RGBA8_UNORM, colorUsage, kTargetExtent)),
            frame.ImportPersistentTexture((name + ".Depth").c_str(),
                                          TargetDesc(TextureFormat::D32_FLOAT, depthUsage, kTargetExtent)),
            {}});
    }
    rs.BeginWorldDrawFrame();
    rs.BuildWorldBatchKeys();
    const std::vector<ViewDesc> declared(rs.Views().GetViews().begin(), rs.Views().GetViews().end());
    instance.Declare(frame, targets, declared);
}

// The far plane of a scene camera and of the New Scene template, in meters.
constexpr float kSceneCameraFarZ = 3000.0f;

// Pitches of a flight camera, in radians below the horizon: 20 degrees down, and 40 degrees up.
constexpr float kFlightPitchDown = 0.34906585f;
constexpr float kSkyPitchDown = -0.6981317f;

// The view of a camera at `height` meters over the sea that looks along +Z, pitched `pitchDown` radians down.
Mathematics::Matrix4x4 FlightView(float height, float pitchDown)
{
    const Mathematics::Vector3 eye(0.0f, height, 0.0f);
    const Mathematics::Vector3 ahead(0.0f, -std::sin(pitchDown), std::cos(pitchDown));
    return Mathematics::Matrix4x4::LookAt(eye, eye + ahead, Mathematics::Vector3(0.0f, 1.0f, 0.0f));
}

// A FlightView camera with `projection`.
CameraData FlightCameraWithProjection(float height, float pitchDown, const Mathematics::Matrix4x4& projection)
{
    CameraData camera{};
    camera.view = FlightView(height, pitchDown);
    camera.proj = projection;
    camera.viewProj = projection * camera.view;
    SetCameraEye(camera, Mathematics::WorldPosition{0.0, height, 0.0});
    return camera;
}

// A FlightView camera with the scene camera's perspective and far plane.
CameraData FlightCamera(float height, float pitchDown)
{
    return FlightCameraWithProjection(
        height, pitchDown, Mathematics::Matrix4x4::PerspectiveReverseZ(1.0471976f, 16.0f / 9.0f, 0.5f, kSceneCameraFarZ));
}

// Declares one frame of the ocean's pre-world and post-world nodes for a single view of `camera` and returns
// the names of the passes they declared. With no water bodies the sea is open on every side.
std::vector<std::string> DeclareOceanFrame(IDevice* device, const CameraData& camera, CameraRanges ranges,
                                           const std::vector<OceanRenderFeature::WaterBodyBox>& waterBodies,
                                           bool gameplayQueriesSurface)
{
    std::vector<std::string> names;
    RenderServices rs;
    EXPECT_TRUE(rs.Initialize(device));
    const CameraId cameraId = rs.Views().AllocateCamera("OceanInViewCamera");
    rs.Views().SetCameraData(cameraId, camera, ranges);
    const ViewId viewId = rs.Views().AllocateView("OceanInViewView", cameraId);
    rs.Views().SetViewRenderLayerMask(viewId, GameEngine::Rendering::RenderLayerMask::Default());
    ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearDepth = true;
    rs.Views().SetViewTargets(viewId, 0, 0, 0, clear);

    auto& feature = rs.EnsureFeature<OceanRenderFeature>();
    EXPECT_TRUE(feature.Initialize(device));
    feature.SetHasOcean(true);
    feature.SetWaterBodies(waterBodies, !waterBodies.empty());
    if (feature.IsFoamReady())
        feature.GetFoamSim().SetFrameInputs(feature.GetDisplacementTexture(), feature.GetDisplacementSampler(),
                                            1u, 0.8f, 0.55f, 1.0f, 1.0f / 60.0f, 1.0f, 15.0f, 10.0f, 1.0f,
                                            10.0f, 0.0f, 0.0f);
    if (gameplayQueriesSurface && !waterBodies.empty())
        (void)feature.SampleSurface({0.0, 0.0, waterBodies.front().CenterXZ.y});

    RenderPipelineNodeRegistry registry;
    EXPECT_TRUE(registry.Register(
        "OceanRender", [] { return std::make_unique<OceanRenderNode>(); }, true));
    RenderPipelineBlueprint blueprint;
    blueprint.pipelineName = "OceanInViewTest";
    blueprint.passes.push_back(MakeOceanPass("Ocean", R"({"id":"Ocean","type":"OceanRender"})"));
    blueprint.passes.push_back(MakeOceanPass(
        "OceanUnderwater", R"({"id":"OceanUnderwater","type":"OceanRender","mode":"underwater"})"));
    RenderPipelineInstance instance(rs, registry);
    instance.SetBlueprint(blueprint);

    FramePools pools(device);
    RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);
    const auto color = frame.ImportPersistentTexture(
        "OceanInView.Color",
        TargetDesc(TextureFormat::RGBA8_UNORM,
                   static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource), kTargetExtent));
    const auto depth = frame.ImportPersistentTexture(
        "OceanInView.Depth",
        TargetDesc(TextureFormat::D32_FLOAT,
                   static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource), kTargetExtent));
    rs.BeginWorldDrawFrame();
    rs.BuildWorldBatchKeys();
    const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
    const std::vector<ViewDesc> views(rs.Views().GetViews().begin(), rs.Views().GetViews().end());
    instance.Declare(frame, targets, views);

    for (size_t pass = 0; pass < frame.Graph().PassCount(); ++pass)
        names.emplace_back(frame.Graph().PassName(static_cast<RenderGraph::RGPassId>(pass)));
    device->WaitForIdle();
    rs.Shutdown();
    return names;
}

bool Declared(const std::vector<std::string>& names, const std::string& prefix)
{
    for (const std::string& name : names)
        if (name.rfind(prefix, 0) == 0)
            return true;
    return false;
}

std::string Join(const std::vector<std::string>& names)
{
    return GameEngine::Join(names, " ");
}

// DeclareOceanFrame for the forward camera and one water body centered waterCenterZ along +Z.
std::vector<std::string> DeclareWaterBodyFrame(IDevice* device, float waterCenterZ, bool gameplayQueriesSurface)
{
    OceanRenderFeature::WaterBodyBox water{};
    water.CenterXZ.y = waterCenterZ;
    water.HalfExtentXZ.x = kWaterHalfExtent;
    water.HalfExtentXZ.y = kWaterHalfExtent;
    return DeclareOceanFrame(device, ForwardCamera(0.0f), kForwardCameraRanges, {water}, gameplayQueriesSurface);
}
// Two main views; the second renders at a smaller extent than kTargetExtent.
struct TwoViews
{
    ViewId First = 0;
    ViewId Second = 0;
    uint32_t SecondExtent = 0;
};

void DeclareTwoViewFrame(RenderServices& rs, RenderPipelineInstance& instance, RenderGraph::RGFrame& frame,
                         uint64_t frameIndex, const TwoViews& views)
{
    const uint32_t colorUsage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
    const uint32_t depthUsage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
    frame.BeginFrame(frameIndex);
    const std::vector<ViewTargetsRG> targets = {
        ViewTargetsRG{views.First,
                      frame.ImportPersistentTexture(
                          "OceanMirror.A.Color", TargetDesc(TextureFormat::RGBA8_UNORM, colorUsage, kTargetExtent)),
                      frame.ImportPersistentTexture(
                          "OceanMirror.A.Depth", TargetDesc(TextureFormat::D32_FLOAT, depthUsage, kTargetExtent)),
                      {}},
        ViewTargetsRG{views.Second,
                      frame.ImportPersistentTexture("OceanMirror.B.Color",
                                                    TargetDesc(TextureFormat::RGBA8_UNORM, colorUsage, views.SecondExtent)),
                      frame.ImportPersistentTexture("OceanMirror.B.Depth",
                                                    TargetDesc(TextureFormat::D32_FLOAT, depthUsage, views.SecondExtent)),
                      {}}};
    rs.BeginWorldDrawFrame();
    rs.BuildWorldBatchKeys();
    const std::vector<ViewDesc> allViews(rs.Views().GetViews().begin(), rs.Views().GetViews().end());
    instance.Declare(frame, targets, allViews);
}

// The camera a mirror renders from; a default camera when it has none.
CameraData MirrorCamera(RenderServices& rs, const OceanPlanarReflection::Mirror& mirror)
{
    const CameraData* camera = rs.Views().FindCameraData(mirror.CameraId);
    return camera ? *camera : CameraData{};
}

// The view registry's live entry for viewId, as RenderPipelineInstance::Declare hands it to the
// nodes; null, with a test failure, when the view is not registered.
const ViewDesc* FindLiveView(RenderServices& rs, ViewId viewId)
{
    for (const ViewDesc& view : rs.Views().GetViews())
        if (view.id == viewId)
            return &view;
    ADD_FAILURE() << "view " << viewId << " is not registered";
    return nullptr;
}

// Declares one view's mirror in a frame whose GPU-driven spine is stamped, so the mirror's world
// pass declares, and returns the keywords that pass recorded. Nullopt when the mirror declined.
std::optional<MaterialKeyword> DeclareMirrorWorldPass(RenderServices& rs, OceanRenderFeature& feature,
                                                      RenderGraph::RGFrame& frame, uint64_t frameIndex, ViewId viewId,
                                                      std::span<const WorldSubmissionRecord> submissions = {})
{
    const ViewDesc* liveView = FindLiveView(rs, viewId);
    if (!liveView)
        return std::nullopt;
    frame.BeginFrame(frameIndex);
    rs.BeginWorldDrawFrame();
    if (!submissions.empty())
    {
        rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        rs.SubmitWorldSubmissions(submissions);
    }
    rs.BuildWorldBatchKeys();
    if (!submissions.empty())
    {
        rs.Materials().FinalizeFrameBuffers();
        if (rs.GetGPUScene()->IsDirty())
            rs.GetGPUScene()->FlushGPUBuffers();
    }
    rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
    if (!submissions.empty())
        rs.ScheduleWorldBucketerDispatches(frame);
    ViewDeclare declare(frame, *liveView, rs, "Ocean");
    declare.RenderWidth = kTargetExtent;
    declare.RenderHeight = kTargetExtent;
    OceanPlanarReflection& planar = feature.GetPlanarReflection();
    if (!planar.DeclareForView(declare, feature.GetParams(), feature.GetClip(), feature.GetAnchor(),
                               feature.GetPlanarReflectionScale()))
        return std::nullopt;
    const OceanPlanarReflection::Mirror* mirror = planar.Find(viewId);
    return mirror ? rs.Views().GetViewDeclaredWorldPassKeywords(mirror->ViewId) : std::nullopt;
}
} // namespace

// With no water in view the ocean declares no simulation or scene-grab pass; a
// gameplay surface query keeps the wave simulation and its height-field bake.
// The surface draw needs content this harness does not build, so the grab, which
// shares its gate, stands for the per-view passes.
TEST(OceanWaterInViewTest, OceanWorkFollowsTheWaterInViewAndGameplayQueries)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        const std::vector<std::string> ahead = DeclareWaterBodyFrame(device.get(), kWaterDistance, false);
        for (const char* pass : {"OceanFFTGenerate", "OceanHeightFieldBake", "OceanFoamSim", "OceanSceneGrab"})
            EXPECT_TRUE(Declared(ahead, pass)) << pass << " with water in view; declared: " << Join(ahead);

        const std::vector<std::string> behind = DeclareWaterBodyFrame(device.get(), -kWaterDistance, false);
        EXPECT_FALSE(Declared(behind, "Ocean")) << "no water in view; declared: " << Join(behind);

        const std::vector<std::string> queried = DeclareWaterBodyFrame(device.get(), -kWaterDistance, true);
        for (const char* pass : {"OceanFFTGenerate", "OceanHeightFieldBake"})
            EXPECT_TRUE(Declared(queried, pass)) << pass << " for a gameplay query; declared: " << Join(queried);
        for (const char* pass : {"OceanFoamSim", "OceanSceneGrab"})
            EXPECT_FALSE(Declared(queried, pass)) << pass << " with no water in view; declared: " << Join(queried);
    }
    device->Shutdown();
}

// From flight height the open sea reaches the horizon, far past the camera's 3000 m far plane: the frustum
// up to that plane stays above the water, yet the ocean declares its per-view passes.
TEST(OceanWaterInViewTest, FromFlightHeightTheOpenSeaIsInViewPastTheFarPlane)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        for (const float height : {3000.0f, 10000.0f})
        {
            const std::vector<std::string> names = DeclareOceanFrame(
                device.get(), FlightCamera(height, kFlightPitchDown), CameraRanges{0.5f, kSceneCameraFarZ}, {}, false);
            for (const char* pass : {"OceanFoamSim", "OceanSceneGrab"})
                EXPECT_TRUE(Declared(names, pass)) << pass << " at " << height << " m; declared: " << Join(names);
        }
    }
    device->Shutdown();
}

// A camera that looks above the horizon sees no open sea at any height: with no far plane, its frustum is
// unbounded above only. The ocean declares no pass for it, as for a camera that sees no water.
TEST(OceanWaterInViewTest, ACameraThatLooksAboveTheHorizonDeclaresNoOpenSea)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        for (const float height : {9.0f, 3000.0f, 10000.0f})
        {
            const std::vector<std::string> names = DeclareOceanFrame(
                device.get(), FlightCamera(height, kSkyPitchDown), CameraRanges{0.5f, kSceneCameraFarZ}, {}, false);
            EXPECT_FALSE(Declared(names, "Ocean")) << "at " << height << " m; declared: " << Join(names);
        }
    }
    device->Shutdown();
}

// An orthographic camera keeps its far plane: from 10 km up the sea lies past it and is out of view. From
// 500 m up the far plane reaches below the sea, and the sea is in view.
TEST(OceanWaterInViewTest, AnOrthographicCameraSeesTheSeaOnlyUpToItsFarPlane)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        const Mathematics::Matrix4x4 orthographic =
            Mathematics::MakeOrthographicLH_ZO_ReverseZ(-500.0f, 500.0f, -280.0f, 280.0f, 0.5f, kSceneCameraFarZ);
        const CameraRanges ranges{0.5f, kSceneCameraFarZ};
        const std::vector<std::string> high = DeclareOceanFrame(
            device.get(), FlightCameraWithProjection(10000.0f, kFlightPitchDown, orthographic), ranges, {}, false);
        EXPECT_FALSE(Declared(high, "Ocean")) << "declared: " << Join(high);
        const std::vector<std::string> low = DeclareOceanFrame(
            device.get(), FlightCameraWithProjection(500.0f, kFlightPitchDown, orthographic), ranges, {}, false);
        for (const char* pass : {"OceanFoamSim", "OceanSceneGrab"})
            EXPECT_TRUE(Declared(low, pass)) << pass << "; declared: " << Join(low);
    }
    device->Shutdown();
}

void AddOceanSurface(ECS::World& world)
{
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
}

// A water body kWaterDistance ahead of the forward camera, centered at centerX.
void AddWaterBody(ECS::World& world, double centerX, bool drawn)
{
    Components::OceanWaterBody body{};
    body.ExtentX = kWaterHalfExtent;
    body.ExtentZ = kWaterHalfExtent;
    body.Drawn = drawn;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, body);
    world.AddComponentImmediate(entity, Components::WorldTransform{});
    auto* transform = world.GetComponentForWrite<Components::WorldTransform>(entity);
    transform->Position.X = centerX;
    transform->Position.Z = kWaterDistance;
}

// Extracts `world`'s ocean, declares one frame of the ocean's pre-world and post-world nodes for
// a single forward view, and returns the names of every pass declared.
std::vector<std::string> DeclareExtractedOceanFrame(IDevice* device, ECS::World& world, bool gameplayQueriesSurface)
{
    std::vector<std::string> names;
    RenderServices rs;
    EXPECT_TRUE(rs.Initialize(device));
    const ViewId viewId = AddForwardView(rs, "OceanExtractedView", 0.0);
    auto& feature = rs.EnsureFeature<OceanRenderFeature>();
    OceanExtractionSystem extraction(&rs);
    extraction.Update(world, 1.0f / 60.0f);
    if (gameplayQueriesSurface)
        (void)feature.SampleSurface(Mathematics::WorldPosition{0.0, 0.0, kWaterDistance});

    RenderPipelineNodeRegistry registry;
    EXPECT_TRUE(registry.Register(
        "OceanRender", [] { return std::make_unique<OceanRenderNode>(); }, true));
    RenderPipelineBlueprint blueprint;
    blueprint.pipelineName = "OceanExtractedTest";
    blueprint.passes.push_back(MakeOceanPass("Ocean", R"({"id":"Ocean","type":"OceanRender"})"));
    blueprint.passes.push_back(MakeOceanPass(
        "OceanUnderwater", R"({"id":"OceanUnderwater","type":"OceanRender","mode":"underwater"})"));
    RenderPipelineInstance instance(rs, registry);
    instance.SetBlueprint(blueprint);

    FramePools pools(device);
    RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);
    const auto color = frame.ImportPersistentTexture(
        "OceanExtracted.Color",
        TargetDesc(TextureFormat::RGBA8_UNORM,
                   static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource), kTargetExtent));
    const auto depth = frame.ImportPersistentTexture(
        "OceanExtracted.Depth",
        TargetDesc(TextureFormat::D32_FLOAT,
                   static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource), kTargetExtent));
    rs.BeginWorldDrawFrame();
    rs.BuildWorldBatchKeys();
    const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
    const std::vector<ViewDesc> views(rs.Views().GetViews().begin(), rs.Views().GetViews().end());
    instance.Declare(frame, targets, views);

    for (size_t pass = 0; pass < frame.Graph().PassCount(); ++pass)
        names.emplace_back(frame.Graph().PassName(static_cast<RenderGraph::RGPassId>(pass)));
    device->WaitForIdle();
    rs.Shutdown();
    return names;
}

// The extraction system hears the asset system's file notices only with the engine initialized.
class OceanDepthCacheFileNoticeTest : public testing::Test
{
protected:
    static inline std::filesystem::path s_Workspace;
    static inline std::filesystem::path s_PreviousDirectory;

    // The engine makes the workspace the working directory; the tests after this suite need the old one.
    static void SetUpTestSuite()
    {
        s_PreviousDirectory = std::filesystem::current_path();
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        s_Workspace = std::filesystem::temp_directory_path() / ("ocean-depth-notice-" + GUID::Generate().ToString());
        std::filesystem::create_directories(s_Workspace);
        ApplicationConfig config;
        config.WorkspaceDirectory = s_Workspace.string();
        ASSERT_TRUE(engine.Initialize(config));
    }

    static void TearDownTestSuite()
    {
        EngineCore::GetInstance().Shutdown();
        std::filesystem::current_path(s_PreviousDirectory);
        std::error_code ec;
        std::filesystem::remove_all(s_Workspace, ec);
    }
};

namespace
{
// Writes a 2 x 2 saved depth cache with one depth in every texel.
bool SaveUniformDepthCache(const std::filesystem::path& path, float depth)
{
    OceanDepthCacheAssetDesc desc{};
    desc.Width = 2;
    desc.Height = 2;
    desc.SizeX = 2.0f;
    desc.SizeZ = 2.0f;
    OceanDepthCacheAsset cache;
    return cache.Reset(desc, {depth, depth, depth, depth}) && cache.SaveBinary(path);
}

// Registers `folder` as an asset source and gives the id of `file` in it.
GUID RegisterOceanAsset(const std::filesystem::path& folder, const std::filesystem::path& file, const char* alias)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    AssetSourceDesc source;
    source.Alias = alias;
    source.Root = folder;
    source.DerivedIdentity = true;
    source.RequiresScan = true;
    EXPECT_TRUE(assets.RegisterSource(source));
    assets.WaitForStartupScan(alias);
    return assets.ResolveAssetGuid(file, alias);
}
} // namespace

// The depth cache reaches the seabed through the asset manager's load; the update that asks does not wait. A steady
// update asks for nothing. A save, announced and reported as the Editor's bake does, is reloaded by the asset manager
// and reaches the seabed on the next update, with no request.
TEST_F(OceanDepthCacheFileNoticeTest, ASavedDepthCacheReachesTheSeabedThroughTheReload)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    const std::filesystem::path folder = s_Workspace / "OceanDepth";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Harbor.oceandepth";
    ASSERT_TRUE(SaveUniformDepthCache(path, 3.0f));
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID guid = RegisterOceanAsset(folder, path, "oceandepth");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    Components::OceanDepthCacheSource source{};
    source.CacheAsset.Set(guid);
    world.AddComponentImmediate(world.CreateEntity(), source);
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    auto& feature = rs.EnsureFeature<OceanRenderFeature>();
    ASSERT_TRUE(feature.Initialize(device.get()));
    ASSERT_TRUE(feature.IsSeabedDepthReady());
    OceanExtractionSystem extraction(&rs);
    extraction.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature.GetInputStats().AssetRequests, 1u);
    ASSERT_NE(assets.LoadAssetAsync(guid).get(), nullptr);
    float depth = 0.0f;
    extraction.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(feature.GetSeabedDepth().SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 3.0f, 1e-5f);
    for (int update = 0; update < 8; ++update)
    {
        extraction.Update(world, 1.0f / 60.0f);
        EXPECT_EQ(feature.GetInputStats().AssetRequests, 0u);
        EXPECT_EQ(feature.GetInputStats().AssetLoadsInFlight, 0u);
    }

    assets.SetHotReloadEnabled(true);
    {
        ExpectedAssetWrite write = assets.ExpectWrite(path);
        ASSERT_TRUE(SaveUniformDepthCache(path, 7.0f));
        write.Report(path);
    }
    assets.Update();
    assets.SetHotReloadEnabled(false);
    extraction.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature.GetInputStats().AssetRequests, 0u);
    EXPECT_TRUE(feature.GetSeabedDepth().SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 7.0f, 1e-5f);
    device->WaitForIdle();
    rs.Shutdown();
}

// The seabed holds the saved depth cache while there is water. The update in which the water goes clears the seabed's
// saved depth, so the asset cache's hold alone keeps the cache's data after that.
TEST_F(OceanDepthCacheFileNoticeTest, TheSeabedLetsGoOfTheSavedDepthCacheWhenTheWaterGoes)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    const std::filesystem::path folder = s_Workspace / "OceanDepthWaterGoes";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Harbor.oceandepth";
    ASSERT_TRUE(SaveUniformDepthCache(path, 3.0f));
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID guid = RegisterOceanAsset(folder, path, "oceandepthwatergoes");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    const ECS::EntityHandle water = world.CreateEntity();
    world.AddComponentImmediate(water, Components::OceanSurface{});
    Components::OceanDepthCacheSource source{};
    source.CacheAsset.Set(guid);
    world.AddComponentImmediate(world.CreateEntity(), source);
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    auto& feature = rs.EnsureFeature<OceanRenderFeature>();
    ASSERT_TRUE(feature.Initialize(device.get()));
    ASSERT_TRUE(feature.IsSeabedDepthReady());
    OceanExtractionSystem extraction(&rs);
    extraction.Update(world, 1.0f / 60.0f);
    {
        // A transient load waits for the ocean's load and does not pin the asset.
        AssetLoadRequest request;
        request.AssetGuid = guid;
        request.Residency = AssetResidency::Transient;
        const AssetLoadHandle load = assets.LoadAsset(request);
        ASSERT_TRUE(load.Future.has_value());
        ASSERT_NE(load.Future->get(), nullptr);
    }
    extraction.Update(world, 1.0f / 60.0f);
    float depth = 0.0f;
    ASSERT_TRUE(feature.GetSeabedDepth().SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 3.0f, 1e-5f);

    world.DestroyEntityImmediate(water);
    extraction.Update(world, 1.0f / 60.0f);
    EXPECT_FALSE(feature.GetSeabedDepth().SampleDepth(0.5f, 0.5f, depth));
    device->WaitForIdle();
    rs.Shutdown();
}

// With every water body hidden, a frame declares the passes of a world with no water. A gameplay
// query still runs the wave simulation it reads, and nothing else.
TEST(OceanWaterInViewTest, AllHiddenWaterBodiesDeclareThePassesOfAWorldWithNoWater)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        ECS::World noWater;
        AddWaterBody(noWater, -45.0, true);
        AddWaterBody(noWater, 45.0, true);
        const std::vector<std::string> none = DeclareExtractedOceanFrame(device.get(), noWater, false);

        ECS::World drawn;
        AddOceanSurface(drawn);
        AddWaterBody(drawn, -45.0, true);
        AddWaterBody(drawn, 45.0, true);
        const std::vector<std::string> drawnNames = DeclareExtractedOceanFrame(device.get(), drawn, false);
        EXPECT_TRUE(Declared(drawnNames, "OceanSceneGrab")) << Join(drawnNames);

        ECS::World hidden;
        AddOceanSurface(hidden);
        AddWaterBody(hidden, -45.0, false);
        AddWaterBody(hidden, 45.0, false);
        EXPECT_EQ(Join(DeclareExtractedOceanFrame(device.get(), hidden, false)), Join(none));

        const std::vector<std::string> queried = DeclareExtractedOceanFrame(device.get(), hidden, true);
        for (const char* pass : {"OceanFFTGenerate", "OceanHeightFieldBake"})
            EXPECT_TRUE(Declared(queried, pass)) << pass << " for a gameplay query; declared: " << Join(queried);
        for (const char* pass : {"OceanSceneGrab", "OceanFoamSim"})
            EXPECT_FALSE(Declared(queried, pass)) << pass << " with every body hidden; declared: " << Join(queried);
    }
    device->Shutdown();
}

// The surface's depth is a function of the surface and FFT spectrum blocks it is
// drawn from, so the ocean claims dynamic depth only while those change and a
// view sees the water: still water under a fixed ocean time lets the
// depth-derived passes settle, and so does a running ocean nobody sees.
TEST(OceanWaterInViewTest, FixedOceanTimeOrNoWaterInViewClaimsNoDynamicDepth)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        EXPECT_TRUE(rs.Initialize(device.get()));
        const CameraId cameraId = rs.Views().AllocateCamera("OceanClaimCamera");
            rs.Views().SetCameraData(cameraId, ForwardCamera(0.0f), kForwardCameraRanges);
        const ViewId viewId = rs.Views().AllocateView("OceanClaimView", cameraId);
        rs.Views().SetViewRenderLayerMask(viewId, GameEngine::Rendering::RenderLayerMask::Default());
        ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearDepth = true;
        rs.Views().SetViewTargets(viewId, 0, 0, 0, clear);

        auto& feature = rs.EnsureFeature<OceanRenderFeature>();
        EXPECT_TRUE(feature.Initialize(device.get()));
        feature.SetHasOcean(true);
        OceanRenderFeature::WaterBodyBox water{};
        water.CenterXZ.y = kWaterDistance;
        water.HalfExtentXZ.x = kWaterHalfExtent;
        water.HalfExtentXZ.y = kWaterHalfExtent;
        feature.SetWaterBodies({water}, true);

        RenderPipelineNodeRegistry registry;
        EXPECT_TRUE(registry.Register(
            "OceanRender", [] { return std::make_unique<OceanRenderNode>(); }, true));
        RenderPipelineBlueprint blueprint;
        blueprint.pipelineName = "OceanClaimTest";
        blueprint.passes.push_back(MakeOceanPass(
            "OceanUnderwater", R"({"id":"OceanUnderwater","type":"OceanRender","mode":"underwater"})"));
        RenderPipelineInstance instance(rs, registry);
        instance.SetBlueprint(blueprint);

        // One frame as the engine orders it: the extraction publishes the claim
        // for the views declared since its previous update, then the views declare.
        uint32 frameIndex = 0;
        const auto frameAtOceanTime = [&](float oceanTime)
        {
            OceanParamsGPU params = feature.GetParams();
            params.Time = oceanTime;
            feature.SetParams(params);
            feature.PublishDepthClaim();
            const bool claimed = feature.WritesDynamicDepth();
            FramePools pools(device.get());
            RenderGraph::RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
            frame.BeginFrame(frameIndex++);
            const auto color = frame.ImportPersistentTexture(
                "OceanClaim.Color",
                TargetDesc(TextureFormat::RGBA8_UNORM,
                           static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource), kTargetExtent));
            const auto depth = frame.ImportPersistentTexture(
                "OceanClaim.Depth",
                TargetDesc(TextureFormat::D32_FLOAT,
                           static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource), kTargetExtent));
            rs.BeginWorldDrawFrame();
            rs.BuildWorldBatchKeys();
            const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
            const std::vector<ViewDesc> views(rs.Views().GetViews().begin(), rs.Views().GetViews().end());
            instance.Declare(frame, targets, views);
            return claimed;
        };

        (void)frameAtOceanTime(1.0f);
        EXPECT_TRUE(frameAtOceanTime(1.5f)) << "running ocean time with water in view";
        EXPECT_FALSE(frameAtOceanTime(1.5f)) << "fixed ocean time: the surface depth is unchanged";
        EXPECT_FALSE(frameAtOceanTime(1.5f)) << "fixed ocean time, a further frame";
        OceanFFTParamsGPU spectrum{};
        spectrum.WindSpeed = 12.0f;
        feature.SetFFTParams(spectrum, true);
        EXPECT_TRUE(frameAtOceanTime(1.5f)) << "a spectrum edit under fixed ocean time";
        EXPECT_FALSE(frameAtOceanTime(1.5f)) << "the edited spectrum, unchanged since";
        EXPECT_TRUE(frameAtOceanTime(2.0f)) << "ocean time running again";

        water.CenterXZ.y = -kWaterDistance;
        feature.SetWaterBodies({water}, true);
        (void)frameAtOceanTime(2.5f);
        EXPECT_FALSE(frameAtOceanTime(3.0f)) << "running ocean time with no water in view";

        device->WaitForIdle();
        rs.Shutdown();
    }
    device->Shutdown();
}

// The ocean changes the depth of the views that see the water, not of the others. The ocean time
// moves the surface only through its displacement: with both FFT displacement bounds at 0 the
// surface keeps its depth while the time runs.
TEST(OceanWaterInViewTest, OnlyAViewThatSeesDisplacingWaterReportsADepthChange)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        EXPECT_TRUE(rs.Initialize(device.get()));
        const ViewId seeing = AddForwardView(rs, "OceanDepthSeeing", 0.0f);
        const ViewId away = AddForwardView(rs, "OceanDepthAway", 1000.0f);

        auto& feature = rs.EnsureFeature<OceanRenderFeature>();
        EXPECT_TRUE(feature.Initialize(device.get()));
        feature.SetHasOcean(true);
        OceanRenderFeature::WaterBodyBox water{};
        water.CenterXZ.y = kWaterDistance;
        water.HalfExtentXZ.x = kWaterHalfExtent;
        water.HalfExtentXZ.y = kWaterHalfExtent;
        feature.SetWaterBodies({water}, true);
        OceanParamsGPU displacing = feature.GetParams();
        displacing.FFTCascadeCount = 1u;
        displacing.MaxVerticalDisplacement = 1.0f;
        displacing.MaxHorizontalDisplacement = 1.0f;
        feature.SetParams(displacing);

        RenderPipelineNodeRegistry registry;
        EXPECT_TRUE(registry.Register(
            "OceanRender", [] { return std::make_unique<OceanRenderNode>(); }, true));
        RenderPipelineBlueprint blueprint;
        blueprint.pipelineName = "OceanViewDepthTest";
        blueprint.passes.push_back(MakeOceanPass("Ocean", R"({"id":"Ocean","type":"OceanRender"})"));
        RenderPipelineInstance instance(rs, registry);
        instance.SetBlueprint(blueprint);

        uint32 frameIndex = 0;
        const ViewId views[] = {seeing, away};
        DeclareOceanViewsAtTime(rs, instance, device.get(), frameIndex++, views, 1.0f);
        DeclareOceanViewsAtTime(rs, instance, device.get(), frameIndex++, views, 1.5f);
        EXPECT_TRUE(rs.HasUnversionedMotion(seeing)) << "running ocean time with the water in this view";
        EXPECT_FALSE(rs.HasUnversionedMotion(away)) << "running ocean time with the water out of this view";

        OceanParamsGPU flat = feature.GetParams();
        flat.MaxVerticalDisplacement = 0.0f;
        flat.MaxHorizontalDisplacement = 0.0f;
        feature.SetParams(flat);
        DeclareOceanViewsAtTime(rs, instance, device.get(), frameIndex++, views, 2.0f);
        DeclareOceanViewsAtTime(rs, instance, device.get(), frameIndex++, views, 2.5f);
        DeclareOceanViewsAtTime(rs, instance, device.get(), frameIndex++, views, 3.0f);
        EXPECT_FALSE(rs.HasUnversionedMotion(seeing)) << "zero displacement bounds: the time does not move the surface";

        device->WaitForIdle();
        rs.Shutdown();
    }
    device->Shutdown();
}

// A world with no ocean declares the ocean's nodes with the feature uninitialized: no FFT, no
// simulation cascades and no caustics texture exist until an ocean does.
TEST(OceanWaterInViewTest, AWorldWithNoOceanLeavesTheFeatureUninitialized)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        EXPECT_TRUE(rs.Initialize(device.get()));
        const ViewId views[] = {AddForwardView(rs, "OceanAbsentView", 0.0f)};
        RenderPipelineNodeRegistry registry;
        EXPECT_TRUE(registry.Register(
            "OceanRender", [] { return std::make_unique<OceanRenderNode>(); }, true));
        RenderPipelineBlueprint blueprint;
        blueprint.pipelineName = "OceanAbsentTest";
        blueprint.passes.push_back(MakeOceanPass("Ocean", R"({"id":"Ocean","type":"OceanRender"})"));
        blueprint.passes.push_back(MakeOceanPass(
            "OceanUnderwater", R"({"id":"OceanUnderwater","type":"OceanRender","mode":"underwater"})"));
        RenderPipelineInstance instance(rs, registry);
        instance.SetBlueprint(blueprint);

        DeclareOceanViewsAtTime(rs, instance, device.get(), 0u, views, 1.0f);
        DeclareOceanViewsAtTime(rs, instance, device.get(), 1u, views, 1.5f);

        const auto* feature = rs.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        EXPECT_FALSE(feature->IsInitialized());
        EXPECT_FALSE(feature->IsFFTReady());
        EXPECT_FALSE(feature->IsFoamReady());
        EXPECT_FALSE(feature->IsDynWavesReady());
        EXPECT_FALSE(feature->IsCausticsReady());
        EXPECT_FALSE(feature->GetCausticsTexture().IsValid());

        device->WaitForIdle();
        rs.Shutdown();
    }
    device->Shutdown();
}

// An ocean that appears after the first frame initializes the feature on the next declare.
TEST(OceanWaterInViewTest, AnOceanAddedAfterTheFirstFrameInitializesTheFeature)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        EXPECT_TRUE(rs.Initialize(device.get()));
        const ViewId views[] = {AddForwardView(rs, "OceanAddedView", 0.0f)};
        RenderPipelineNodeRegistry registry;
        EXPECT_TRUE(registry.Register(
            "OceanRender", [] { return std::make_unique<OceanRenderNode>(); }, true));
        RenderPipelineBlueprint blueprint;
        blueprint.pipelineName = "OceanAddedTest";
        blueprint.passes.push_back(MakeOceanPass("Ocean", R"({"id":"Ocean","type":"OceanRender"})"));
        RenderPipelineInstance instance(rs, registry);
        instance.SetBlueprint(blueprint);

        DeclareOceanViewsAtTime(rs, instance, device.get(), 0u, views, 1.0f);

        auto& feature = rs.EnsureFeature<OceanRenderFeature>();
        feature.SetHasOcean(true);
        OceanRenderFeature::WaterBodyBox water{};
        water.CenterXZ.y = kWaterDistance;
        water.HalfExtentXZ.x = kWaterHalfExtent;
        water.HalfExtentXZ.y = kWaterHalfExtent;
        feature.SetWaterBodies({water}, true);
        DeclareOceanViewsAtTime(rs, instance, device.get(), 1u, views, 1.5f);

        EXPECT_TRUE(feature.IsInitialized());
        EXPECT_TRUE(feature.IsFFTReady());
        EXPECT_TRUE(feature.IsCausticsReady());
        EXPECT_TRUE(feature.GetCausticsTexture().IsValid());

        device->WaitForIdle();
        rs.Shutdown();
    }
    device->Shutdown();
}

// Each view that sees water renders its own planar reflection: its own hidden
// mirror view and camera, and a target sized to that view. Moving one view's
// camera moves only that view's mirror.
TEST(OceanWaterInViewTest, EachViewThatSeesWaterHasItsOwnPlanarReflection)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        EXPECT_TRUE(rs.Initialize(device.get()));
        constexpr uint32_t kSmallExtent = kTargetExtent / 2u;
        const CameraId cameraA = rs.Views().AllocateCamera("OceanMirrorCameraA");
        const CameraId cameraB = rs.Views().AllocateCamera("OceanMirrorCameraB");
        rs.Views().SetCameraData(cameraA, ForwardCamera(0.0f), kForwardCameraRanges);
        rs.Views().SetCameraData(cameraB, ForwardCamera(10.0f), kForwardCameraRanges);
        const ViewId viewA = rs.Views().AllocateView("OceanMirrorViewA", cameraA);
        const ViewId viewB = rs.Views().AllocateView("OceanMirrorViewB", cameraB);
        ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearDepth = true;
        for (const ViewId view : {viewA, viewB})
        {
            rs.Views().SetViewRenderLayerMask(view, GameEngine::Rendering::RenderLayerMask::Default());
            rs.Views().SetViewTargets(view, 0, 0, 0, clear);
        }

        auto& feature = rs.EnsureFeature<OceanRenderFeature>();
        EXPECT_TRUE(feature.Initialize(device.get()));
        feature.SetHasOcean(true);
        OceanRenderFeature::WaterBodyBox water{};
        water.CenterXZ.y = kWaterDistance;
        water.HalfExtentXZ.x = kWaterHalfExtent;
        water.HalfExtentXZ.y = kWaterHalfExtent;
        feature.SetWaterBodies({water}, true);
        OceanParamsGPU params = feature.GetParams();
        params.PlanarReflections = 1u;
        feature.SetParams(params);

        RenderPipelineNodeRegistry registry;
        EXPECT_TRUE(registry.Register(
            "OceanRender", [] { return std::make_unique<OceanRenderNode>(); }, true));
        RenderPipelineBlueprint blueprint;
        blueprint.pipelineName = "OceanMirrorTest";
        blueprint.passes.push_back(MakeOceanPass("Ocean", R"({"id":"Ocean","type":"OceanRender"})"));
        RenderPipelineInstance instance(rs, registry);
        instance.SetBlueprint(blueprint);

        FramePools pools(device.get());
        RenderGraph::RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        uint64_t frameIndex = 0;
        const TwoViews views{viewA, viewB, kSmallExtent};
        DeclareTwoViewFrame(rs, instance, frame, frameIndex++, views);
        const OceanPlanarReflection& reflection = feature.GetPlanarReflection();
        const OceanPlanarReflection::Mirror* mirrorA = reflection.Find(viewA);
        const OceanPlanarReflection::Mirror* mirrorB = reflection.Find(viewB);
        ASSERT_NE(mirrorA, nullptr) << "view A sees water and has no planar reflection";
        ASSERT_NE(mirrorB, nullptr) << "view B sees water and has no planar reflection";
        EXPECT_NE(mirrorA->ViewId, mirrorB->ViewId);
        EXPECT_NE(mirrorA->CameraId, mirrorB->CameraId);
        EXPECT_TRUE(reflection.IsReflectionView(mirrorA->ViewId));
        EXPECT_FALSE(reflection.IsReflectionView(viewA));
        ASSERT_TRUE(mirrorA->ColorTexture.IsValid());
        ASSERT_TRUE(mirrorB->ColorTexture.IsValid());
        EXPECT_NE(mirrorA->ColorTexture, mirrorB->ColorTexture);
        // The default resolution scale is one half of each view's own size.
        EXPECT_EQ(mirrorA->Width, kTargetExtent / 2u);
        EXPECT_EQ(mirrorB->Width, kSmallExtent / 2u);
        // Each mirror camera is its own view's camera reflected below the sea.
        EXPECT_FLOAT_EQ(MirrorCamera(rs, *mirrorA).cameraPos.x, 0.0f);
        EXPECT_FLOAT_EQ(MirrorCamera(rs, *mirrorB).cameraPos.x, 10.0f);
        EXPECT_FLOAT_EQ(MirrorCamera(rs, *mirrorA).cameraPos.y, -kCameraHeight);

        const CameraData mirrorBBefore = MirrorCamera(rs, *mirrorB);
        rs.Views().SetCameraData(cameraA, ForwardCamera(-20.0f), kForwardCameraRanges);
        DeclareTwoViewFrame(rs, instance, frame, frameIndex++, views);
        EXPECT_FLOAT_EQ(MirrorCamera(rs, *mirrorA).cameraPos.x, -20.0f);
        const CameraData mirrorBAfter = MirrorCamera(rs, *mirrorB);
        EXPECT_EQ(std::memcmp(mirrorBBefore.viewProj.Data(), mirrorBAfter.viewProj.Data(), sizeof(mirrorBAfter.viewProj)), 0)
            << "moving view A's camera changed view B's reflection camera";
        device->WaitForIdle();
        rs.Shutdown();
    }
    device->Shutdown();
}

// At 125 km the fp32 step is 7.8 mm. The mirror camera draws from the main camera's double eye
// reflected below the sea, not from an fp32 eye.
TEST(OceanWaterInViewTest, TheMirrorCameraDrawsFromTheMainCamerasDoubleEye)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        constexpr double kFarX = 125000.0037;
        RenderServices rs;
        EXPECT_TRUE(rs.Initialize(device.get()));
        const ViewId viewA = AddForwardView(rs, "OceanFarMirrorViewA", kFarX);
        const ViewId viewB = AddForwardView(rs, "OceanFarMirrorViewB", kFarX + 10.0);

        auto& feature = rs.EnsureFeature<OceanRenderFeature>();
        EXPECT_TRUE(feature.Initialize(device.get()));
        feature.SetHasOcean(true);
        OceanRenderFeature::WaterBodyBox water{};
        water.CenterXZ.x = static_cast<float>(kFarX);
        water.CenterXZ.y = kWaterDistance;
        water.HalfExtentXZ.x = kWaterHalfExtent;
        water.HalfExtentXZ.y = kWaterHalfExtent;
        feature.SetWaterBodies({water}, true);
        OceanParamsGPU params = feature.GetParams();
        params.PlanarReflections = 1u;
        feature.SetParams(params);

        RenderPipelineNodeRegistry registry;
        EXPECT_TRUE(registry.Register(
            "OceanRender", [] { return std::make_unique<OceanRenderNode>(); }, true));
        RenderPipelineBlueprint blueprint;
        blueprint.pipelineName = "OceanFarMirrorTest";
        blueprint.passes.push_back(MakeOceanPass("Ocean", R"({"id":"Ocean","type":"OceanRender"})"));
        RenderPipelineInstance instance(rs, registry);
        instance.SetBlueprint(blueprint);

        FramePools pools(device.get());
        RenderGraph::RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        DeclareTwoViewFrame(rs, instance, frame, 0, TwoViews{viewA, viewB, kTargetExtent});
        const OceanPlanarReflection::Mirror* mirror = feature.GetPlanarReflection().Find(viewA);
        ASSERT_NE(mirror, nullptr) << "the view sees water and has no planar reflection";

        const CameraData mirrorCamera = MirrorCamera(rs, *mirror);
        ASSERT_NE(mirrorCamera.renderOriginSector[3], 0) << "the mirror camera has no eye";
        CameraData expected = mirrorCamera;
        SetCameraEye(expected, Mathematics::WorldPosition{kFarX, -kCameraHeight, 0.0});
        for (int32_t axis = 0; axis < 3; ++axis)
            EXPECT_EQ(mirrorCamera.renderOriginSector[axis], expected.renderOriginSector[axis]);
        // A 3.7 mm eye error moves the translation terms by about 3e-3; the recovered eye is
        // within 1e-4 m.
        for (int32_t i = 0; i < 16; ++i)
            EXPECT_NEAR(mirrorCamera.viewProjRel.Data()[i], expected.viewProjRel.Data()[i], 2.0e-4) << "element " << i;
        device->WaitForIdle();
        rs.Shutdown();
    }
    device->Shutdown();
}

namespace
{
// Clip z - w of a world point through the camera's relative matrix: 0 on the near plane (reverse Z: depth 1).
double NearPlaneSide(const CameraData& camera, const Mathematics::WorldPosition& point)
{
    const Mathematics::Vector3 relative = ViewRelativePoint(camera, point);
    const Mathematics::Vector4 clip = camera.viewProjRel.Transform({relative.x, relative.y, relative.z, 1.0f});
    return static_cast<double>(clip.z) - static_cast<double>(clip.w);
}

// The height at which the camera's near plane cuts the vertical line through `point`. NearPlaneSide is
// linear in the height, so two heights solve it.
double NearPlaneHeightAt(const CameraData& camera, const Mathematics::WorldPosition& point)
{
    const double low = NearPlaneSide(camera, point);
    const double high = NearPlaneSide(camera, Mathematics::WorldPosition{point.X, point.Y + 1.0, point.Z});
    return point.Y - low / (high - low);
}

// A camera at `eye` that looks ahead and down, with its eye set.
CameraData MainCameraAt(const Mathematics::WorldPosition& eye)
{
    const Mathematics::Vector3 eyeAt(static_cast<float>(eye.X), static_cast<float>(eye.Y), static_cast<float>(eye.Z));
    CameraData main{};
    main.view = Mathematics::Matrix4x4::LookAt(eyeAt, eyeAt + Mathematics::Vector3(0.5f, -0.17f, 0.85f),
                                               Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    main.proj = Mathematics::Matrix4x4::PerspectiveReverseZ(1.0471976f, 16.0f / 9.0f, 0.5f, 600.0f);
    main.viewProj = main.proj * main.view;
    SetCameraEye(main, eye);
    return main;
}
} // namespace

TEST(OceanWaterInViewTest, PillarboxedWaterKeepsTheFullMirror)
{
    // A 4:3 viewport inside a 21:9 target samples the mirror in full-target UVs.
    auto camera = ForwardCamera(0.0);
    camera.view = Mathematics::Matrix4x4::LookAt({0, 200, 0}, {0, 200, 1}, {0, 1, 0});
    camera.proj = Mathematics::Matrix4x4::PerspectiveReverseZ(1.0471976f, 4.0f / 3.0f, 0.5f, 600.0f);
    camera.viewProj = camera.proj * camera.view;
    SetCameraEye(camera, Mathematics::WorldPosition{0.0, 200.0, 0.0});
    OceanClipSim clip;
    clip.SetDefaultClippingState(1.0f);
    OceanClipSourceGPU source{};
    source.OriginExtent = Mathematics::Vector4(310.0f, 440.0f, 20.0f, 240.0f);
    clip.SetSources(&source, 1u);
    OceanParamsGPU params{};
    params.DefaultClippingState = 1.0f;
    params.FFTCascadeCount = 1u;
    const auto plane = OceanPlanarReflectionTestAccess::DrawPlane(camera, params, clip, {}, 1260u, 540u, true);
    EXPECT_EQ(plane.LengthSquared(), 0.0f);
}

TEST(OceanWaterInViewTest, OnlyBoundedWaterTrimsDrawsFromTheMirror)
{
    OceanClipSim clip;
    OceanClipSourceGPU source{};
    source.OriginExtent = Mathematics::Vector4(50.0f, 125.0f, 25.0f, 100.0f);
    clip.SetSources(&source, 1u);
    OceanParamsGPU params{};
    params.FFTCascadeCount = 1u;
    params.DefaultClippingState = 1.0f;
    const auto camera = ForwardCamera(0.0);
    const auto plane = [&]
    {
        return OceanPlanarReflectionTestAccess::DrawPlane(camera, params, clip, {}, 480u, 270u, false);
    };
    EXPECT_EQ(plane().LengthSquared(), 0.0f);
    clip.SetDefaultClippingState(1.0f);
    const auto normal = plane();
    EXPECT_NEAR(normal.LengthSquared(), 1.0f, 1e-5f);
    EXPECT_LT(Mathematics::Vector3::Dot(normal, {-80.0f, kCameraHeight, 125.0f}), -1.0f);
    EXPECT_GT(Mathematics::Vector3::Dot(normal, {25.0f, kCameraHeight, 125.0f}), 0.0f);

    // The mirror can sample beyond the source's edge. Exercise the extremes of the vertex
    // displacement, both sides of a ripple, and one more texel for the bilinear footprint.
    const float wave = params.MaxVerticalDisplacement + params.DynWavesDisplacementClamp;
    const float dx = (0.1f + 2.0f / 480.0f) / camera.proj[0][0];
    const float dy = (0.1f + 2.0f / 270.0f) / camera.proj[1][1];
    for (float x : {25.0f - params.MaxHorizontalDisplacement, 75.0f + params.MaxHorizontalDisplacement})
        for (float y : {kCameraHeight - wave, kCameraHeight + wave})
            for (float z : {25.0f - params.MaxHorizontalDisplacement, 225.0f + params.MaxHorizontalDisplacement})
                for (float u : {-dx, dx})
                    for (float v : {-dy, dy})
                        EXPECT_GE(Mathematics::Vector3::Dot(normal, {x + u * z, y + v * z, z}), 0.0f);

    const auto other = OceanPlanarReflectionTestAccess::DrawPlane(camera, params, clip, {1, 0}, 480u, 270u, false);
    EXPECT_EQ(other.LengthSquared(), 0.0f);
    // Adding the 10 m displacement at this fp32 sea level can round up to 16 m.
    params.SeaLevel = 134217744.0f;
    auto high = camera;
    SetCameraEye(high, Mathematics::WorldPosition{0.0, static_cast<double>(params.SeaLevel) + 15.0, 0.0});
    const auto highPlane = OceanPlanarReflectionTestAccess::DrawPlane(high, params, clip, {}, 480u, 270u, false);
    EXPECT_EQ(highPlane.LengthSquared(), 0.0f);
    params.SeaLevel = kCameraHeight - wave;
    EXPECT_EQ(plane().LengthSquared(), 0.0f);
    params.SeaLevel = 0.0f;
    params.DynWavesHorizontalDisplacement = 0.25f;
    EXPECT_EQ(plane().LengthSquared(), 0.0f);
    params.DynWavesHorizontalDisplacement = 0.0f;
    params.FFTCascadeCount = 0u;
    EXPECT_EQ(plane().LengthSquared(), 0.0f);
    params.FFTCascadeCount = 1u;
    clip.SetSplineActive(true, true);
    EXPECT_EQ(plane().LengthSquared(), 0.0f);
}

// A single-level mesh in each winding gives each shore its own indirect count. Both must
// draw in the full mirror before a lake on the right can exclude the one on the left.
TEST(OceanWaterInViewTest, OnlyTheSampledShoreReachesTheMirrorDraw)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(device.get()));
        rs.GetViewLodPolicy().SetCrossfadeDuration(0.0f);
        const ViewId source = AddForwardView(rs, "ShoreMirror", 0.0);
        auto& feature = rs.EnsureFeature<OceanRenderFeature>();
        ASSERT_TRUE(feature.Initialize(device.get()));
        feature.SetHasOcean(true);
        feature.SetPlanarReflectionScale(1.0f);
        OceanParamsGPU params{};
        params.PlanarReflections = 1u;
        params.FFTCascadeCount = 1u;
        params.SeaLevel = 0.0f;
        feature.SetParams(params);

        FramePools pools(device.get());
        RenderGraph::RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        ASSERT_TRUE(DeclareMirrorWorldPass(rs, feature, frame, 0, source).has_value());
        const auto* mirror = feature.GetPlanarReflection().Find(source);
        ASSERT_NE(mirror, nullptr);
        OceanClipSourceGPU lake{};
        lake.OriginExtent = Mathematics::Vector4(50.0f, 125.0f, 25.0f, 100.0f);
        feature.GetClip().SetSources(&lake, 1u);

        const auto shaders = TestPaths::StagedRenderingShadersDir();
        const auto cache = std::filesystem::temp_directory_path() / ("mirror-shore-" + GUID::Generate().ToString());
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaders;
        context.CacheRoot = cache;
        context.IncludeDirs = {shaders};
        rs.Materials().SetMaterialBuildContext(context);
        MaterialDocument doc{};
        doc.materialName = "Shore";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "Surfaces/standard_pbr.glsl";
        doc.alphaMode = MaterialAlphaMode::Opaque;
        const auto* material = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
        ASSERT_NE(material, nullptr);
        const auto handle =
            rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, PrimitiveGenerator::GenerateCube());
        const auto* mesh = rs.GetMeshGPURegistry().Find(handle);
        ASSERT_NE(mesh, nullptr);
        GPUInstance tree{};
        tree.meshIndex = mesh->gpuMeshIndex;
        tree.materialIndex = material->GetGpuSceneMaterialIndex();
        tree.renderLayerMask = 1u;
        tree.flags = kInstanceFlagRigidBounds |
                     DepthClassInstanceFlagBits(rs.Materials().GetMaterialDepthClass(tree.materialIndex));
        tree.boundingRadius = 1.0f;
        tree.boundingCenter = {25.0f, 5.0f, kWaterDistance};
        tree.transform = Mathematics::Matrix4x4::Translation(tree.boundingCenter);
        tree.prevTransform = tree.transform;
        const uint32_t right = rs.GetGPUScene()->AddInstance(tree);
        tree.flags |= kInstanceFlagMirrored;
        tree.boundingCenter.x = -80.0f;
        tree.transform = Mathematics::Matrix4x4::Translation(tree.boundingCenter);
        tree.transform[0][0] = -1.0f;
        tree.prevTransform = tree.transform;
        const uint32_t left = rs.GetGPUScene()->AddInstance(tree);
        const WorldSubmissionRecord shores[] = {
            {mirror->ViewId, handle, material, right, RenderLayerMask::Default()},
            {mirror->ViewId, handle, material, left, RenderLayerMask::Default()},
        };

        constexpr size_t word = sizeof(uint32_t);
        const auto readback = device->CreateReadbackBuffer(2 * word, "MirrorShoreCounts");
        ASSERT_TRUE(readback.IsValid());
        // Hold the same plane through the idle reuse window, then restore open water.
        constexpr uint32_t kReopen = 8;
        for (uint32_t index = 1; index <= kReopen; ++index)
        {
            const bool bounded = index > 1 && index < kReopen;
            params.DefaultClippingState = bounded ? 1.0f : 0.0f;
            feature.SetParams(params);
            feature.GetClip().SetDefaultClippingState(params.DefaultClippingState);
            ASSERT_TRUE(DeclareMirrorWorldPass(rs, feature, frame, index, source, shores).has_value());
            const auto keys = rs.GetEntityBatchKeys(mirror->ViewId);
            ASSERT_FALSE(keys.empty());
            using Streams = GPUDrawStreamBuilder;
            const auto lookup = ResolveDrawStreamLookupKey(keys.front(), Streams::kCascadeIndexNone,
                MaterialDepthClass::MaterialDependent, rs.MeshPoolGroupSpanForDraws());
            const auto range = rs.GetDrawStreamBuilder()->FindBatchDrawRange(mirror->ViewId, Streams::kCascadeIndexNone,
                lookup.classKey, lookup.meshKey, Streams::SlicePhase::A);
            ASSERT_TRUE(range.even.IsPresent());
            ASSERT_TRUE(range.mirrored.IsPresent());
            const auto ordering = rs.FrameRG().DrawStreamOrdering;
            frame.AddPass("MirrorShoreCounts", 0,
                [ordering](RenderGraph::RGPassBuilder& pass)
                {
                    pass.Read(ordering, RenderGraph::RGBufferRead::Indirect);
                    pass.PreventCulling();
                },
                [range, readback](RenderGraph::RGContext& ctx)
                {
                    ctx.Cmd->Barrier(ResourceBarrier::CreateMemoryBarrier(
                        static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                        static_cast<uint64_t>(PipelineStageMask::Transfer),
                        static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
                        static_cast<uint64_t>(ResourceAccessMask::TransferRead)));
                    ctx.Cmd->CopyBuffer(range.countBuffer, readback, word, range.even.countByteOffset, 0);
                    ctx.Cmd->CopyBuffer(range.countBuffer, readback, word, range.mirrored.countByteOffset, word);
                });
            frame.Execute();
            device->WaitForIdle();
            rs.GetDrawStreamBuilder()->OnFrameSubmitted(frame, frame.SubmissionToken());
            const auto* counts = static_cast<const uint32_t*>(device->MapBuffer(readback));
            ASSERT_NE(counts, nullptr);
            EXPECT_EQ(counts[0], 1u) << "right shore on frame " << index;
            EXPECT_EQ(counts[1], bounded ? 0u : 1u) << "left shore on frame " << index;
            device->UnmapBuffer(readback);
        }
        device->DestroyBuffer(readback);
        rs.Shutdown();
        std::filesystem::remove_all(cache);
    }
    device->Shutdown();
}

// At 300 km the fp32 step is 31.25 mm, at 10,000 km 1 m. The mirror keeps only what stands above the water:
// its oblique near plane lies on the sea level plus the 2 cm clip bias within 0.1 mm, far from the origin as
// near it. A sea at 2,000 m puts the mirrored eye in Y sector 2, so the plane's height is relative to that sector.
TEST(OceanWaterInViewTest, TheMirrorClipsAtTheWaterFarFromTheOrigin)
{
    struct MirrorCase
    {
        float SeaLevel;
        Mathematics::WorldPosition Eye;
    };
    constexpr double kClipBias = 0.02;
    for (const MirrorCase& mirrorCase :
         {MirrorCase{0.0f, {12.37, 6.21, -19.83}}, MirrorCase{0.0f, {300012.37, 6.21, 299980.83}},
          MirrorCase{0.0f, {10000012.37, 6.21, 9999980.83}}, MirrorCase{2000.0f, {12.37, 2006.21, -19.83}},
          MirrorCase{2000.0f, {300012.37, 2006.21, 299980.83}}})
    {
        const Mathematics::WorldPosition& eye = mirrorCase.Eye;
        const CameraData mirror =
            OceanPlanarReflectionTestAccess::MirroredCamera(MainCameraAt(eye), mirrorCase.SeaLevel);
        const double clipHeight = static_cast<double>(mirrorCase.SeaLevel) + kClipBias;

        for (const Mathematics::Vector3 ahead : {Mathematics::Vector3(5.0f, 0.0f, 30.0f),
                                                 Mathematics::Vector3(-8.0f, 0.0f, 60.0f),
                                                 Mathematics::Vector3(20.0f, 0.0f, 15.0f)})
        {
            const Mathematics::WorldPosition point{eye.X + ahead.x, clipHeight, eye.Z + ahead.z};
            EXPECT_NEAR(NearPlaneHeightAt(mirror, point), clipHeight, 1.0e-4)
                << "sea " << mirrorCase.SeaLevel << ", eye (" << eye.X << ", " << eye.Y << ", " << eye.Z
                << "), point (" << point.X << ", " << point.Z << ")";
        }
    }
}

// Near the origin the mirrored eye is in sector (0,0,0): the relative matrices are the full-world ones, bit for bit.
TEST(OceanWaterInViewTest, TheMirrorNearTheOriginKeepsItsFullWorldMatrices)
{
    const CameraData mirror =
        OceanPlanarReflectionTestAccess::MirroredCamera(MainCameraAt({12.37, 6.21, -19.83}), 0.0f);
    const Mathematics::Vector3Int sector = CameraRenderOriginSector(mirror);
    EXPECT_EQ(sector.x, 0);
    EXPECT_EQ(sector.y, 0);
    EXPECT_EQ(sector.z, 0);
    EXPECT_EQ(std::memcmp(mirror.viewRel.Data(), mirror.view.Data(), sizeof(mirror.view)), 0);
    EXPECT_EQ(std::memcmp(mirror.viewProjRel.Data(), mirror.viewProj.Data(), sizeof(mirror.viewProj)), 0);
}

// The mirror takes the IBL keyword of the view that declares it, so a reflected surface that faces
// away from the sun gets the environment light and is not black. It takes no Shadows keyword: the
// mirror runs no cascade pass. The ocean declares before the world, so the keywords are last frame's.
TEST(OceanWaterInViewTest, TheMirrorTakesTheDeclaringViewsEnvironmentLightAndNoShadows)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        EXPECT_TRUE(rs.Initialize(device.get()));
        const ViewId viewId = AddForwardView(rs, "OceanMirrorLightView", 0.0);

        auto& feature = rs.EnsureFeature<OceanRenderFeature>();
        EXPECT_TRUE(feature.Initialize(device.get()));
        feature.SetHasOcean(true);
        OceanParamsGPU params = feature.GetParams();
        params.PlanarReflections = 1u;
        feature.SetParams(params);

        FramePools pools(device.get());
        RenderGraph::RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        rs.Views().PerView(viewId).DeclaredWorldPassKeywords =
            MaterialKeyword::Instanced | MaterialKeyword::Shadows | MaterialKeyword::IBL;
        const std::optional<MaterialKeyword> lit = DeclareMirrorWorldPass(rs, feature, frame, 0, viewId);
        ASSERT_TRUE(lit.has_value()) << "the mirror declared no world pass";
        EXPECT_TRUE(HasKeyword(*lit, MaterialKeyword::IBL)) << "the mirror has no environment light";
        EXPECT_FALSE(HasKeyword(*lit, MaterialKeyword::Shadows)) << "the mirror has no cascades of its own";

        rs.Views().PerView(viewId).DeclaredWorldPassKeywords = MaterialKeyword::Instanced | MaterialKeyword::Shadows;
        const std::optional<MaterialKeyword> unlit = DeclareMirrorWorldPass(rs, feature, frame, 1, viewId);
        ASSERT_TRUE(unlit.has_value()) << "the mirror declared no world pass";
        EXPECT_FALSE(HasKeyword(*unlit, MaterialKeyword::IBL)) << "a view with no environment light lights its mirror";
        device->WaitForIdle();
        rs.Shutdown();
    }
    device->Shutdown();
}

// The mirror takes the sky light keyword of the view that declares it: a view on a sphere's planet light reflects
// the planet light, a flat planet's view reflects the sky light by height, and a view on the plain light the cubes.
TEST(OceanWaterInViewTest, TheMirrorTakesTheDeclaringViewsSkyLight)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        EXPECT_TRUE(rs.Initialize(device.get()));
        const ViewId viewId = AddForwardView(rs, "OceanMirrorSkyLightView", 0.0);

        auto& feature = rs.EnsureFeature<OceanRenderFeature>();
        EXPECT_TRUE(feature.Initialize(device.get()));
        feature.SetHasOcean(true);
        OceanParamsGPU params = feature.GetParams();
        params.PlanarReflections = 1u;
        feature.SetParams(params);

        FramePools pools(device.get());
        RenderGraph::RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        constexpr MaterialKeyword kSkyLight = MaterialKeyword::SkyLightSphere | MaterialKeyword::SkyLightFlatHeight;
        uint64_t frameIndex = 0;
        for (const MaterialKeyword skyLight :
             {MaterialKeyword::SkyLightSphere, MaterialKeyword::SkyLightFlatHeight, MaterialKeyword::None})
        {
            rs.Views().PerView(viewId).DeclaredWorldPassKeywords = MaterialKeyword::Instanced | MaterialKeyword::IBL | skyLight;
            const std::optional<MaterialKeyword> mirror = DeclareMirrorWorldPass(rs, feature, frame, frameIndex++, viewId);
            ASSERT_TRUE(mirror.has_value()) << "the mirror declared no world pass";
            EXPECT_EQ(*mirror & kSkyLight, skyLight) << "the mirror draws another sky light than its view";
        }
        device->WaitForIdle();
        rs.Shutdown();
    }
    device->Shutdown();
}

namespace
{
// A graph frame index that no device slot takes: a stamp made from the slot can not match it.
constexpr uint64_t kGraphFrameAboveEverySlot = 100u;

// One view that sees water ahead, the ocean feature and a pipeline with the ocean's pre-world and
// post-world nodes, kept alive across frames.
class OceanViewStateTest : public testing::Test
{
protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Services = std::make_unique<RenderServices>();
        EXPECT_TRUE(m_Services->Initialize(m_Device.get()));
        m_View = AddForwardView(*m_Services, "OceanViewStateView", 0.0);
        m_Feature = &m_Services->EnsureFeature<OceanRenderFeature>();
        EXPECT_TRUE(m_Feature->Initialize(m_Device.get()));
        m_Feature->SetHasOcean(true);
        OceanRenderFeature::WaterBodyBox water{};
        water.CenterXZ.y = kWaterDistance;
        water.HalfExtentXZ.x = kWaterHalfExtent;
        water.HalfExtentXZ.y = kWaterHalfExtent;
        m_Feature->SetWaterBodies({water}, true);
        EXPECT_TRUE(m_Registry.Register(
            "OceanRender", [] { return std::make_unique<OceanRenderNode>(); }, true));
        RenderPipelineBlueprint blueprint;
        blueprint.pipelineName = "OceanViewStateTest";
        blueprint.passes.push_back(MakeOceanPass("Ocean", R"({"id":"Ocean","type":"OceanRender"})"));
        blueprint.passes.push_back(MakeOceanPass(
            "OceanUnderwater", R"({"id":"OceanUnderwater","type":"OceanRender","mode":"underwater"})"));
        m_Instance = std::make_unique<RenderPipelineInstance>(*m_Services, m_Registry);
        m_Instance->SetBlueprint(blueprint);
        m_Pools = std::make_unique<FramePools>(m_Device.get());
        m_Frame = std::make_unique<RenderGraph::RGFrame>(m_Device.get(), &m_Pools->Persistent, &m_Pools->Transient,
                                                         &m_Pools->Ring);
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        m_Services->Shutdown();
        m_Instance.reset();
        m_Frame.reset();
        m_Pools.reset();
        m_Services.reset();
        m_Device->Shutdown();
    }

    // Declares both ocean nodes for the view in graph frame `frameIndex`.
    void DeclareFrame(uint64_t frameIndex)
    {
        m_Frame->BeginFrame(frameIndex);
        const auto color = m_Frame->ImportPersistentTexture(
            "OceanViewState.Color",
            TargetDesc(TextureFormat::RGBA8_UNORM,
                       static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource), kTargetExtent));
        const auto depth = m_Frame->ImportPersistentTexture(
            "OceanViewState.Depth",
            TargetDesc(TextureFormat::D32_FLOAT,
                       static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource), kTargetExtent));
        m_Services->BeginWorldDrawFrame();
        m_Services->BuildWorldBatchKeys();
        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{m_View, color, depth, {}}};
        const std::vector<ViewDesc> views(m_Services->Views().GetViews().begin(), m_Services->Views().GetViews().end());
        m_Instance->Declare(*m_Frame, targets, views);
    }

    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<RenderServices> m_Services;
    OceanRenderFeature* m_Feature = nullptr;
    RenderPipelineNodeRegistry m_Registry;
    std::unique_ptr<RenderPipelineInstance> m_Instance;
    std::unique_ptr<FramePools> m_Pools;
    std::unique_ptr<RenderGraph::RGFrame> m_Frame;
    ViewId m_View = 0;
};
} // namespace

// The surface's scene grab is ready in the graph frame that grabbed it, not in a later frame on the same device slot.
TEST_F(OceanViewStateTest, TheSceneGrabIsReadyInTheGraphFrameThatGrabbedIt)
{
    DeclareFrame(kGraphFrameAboveEverySlot);
    const Engine::Renderer::SceneColorGrab& grab = m_Feature->GetSceneGrab();
    ASSERT_TRUE(grab.GetGrabTexture(m_View, *m_Frame).IsValid()) << "the view sees water and has no grab";
    EXPECT_TRUE(grab.GetGrabTextureRG(m_View, *m_Frame).IsValid());
    m_Frame->BeginFrame(kGraphFrameAboveEverySlot + m_Device->GetFramesInFlight());
    EXPECT_FALSE(grab.GetGrabTexture(m_View, *m_Frame).IsValid())
        << "a later frame on the same device slot finds the grab ready";
}

// A released view frees its scene grab at the release, with no later frame.
TEST_F(OceanViewStateTest, AReleasedViewFreesItsSceneGrab)
{
    DeclareFrame(0u);
    const Engine::Renderer::SceneColorGrab& grab = m_Feature->GetSceneGrab();
    const TextureHandle texture = grab.GetGrabTexture(m_View, *m_Frame);
    ASSERT_TRUE(texture.IsValid()) << "the view sees water and has no grab";
    ASSERT_TRUE(m_Services->Views().ReleaseView(m_View));
    EXPECT_FALSE(grab.GetGrabTexture(m_View, *m_Frame).IsValid()) << "the released view keeps its grab";
    EXPECT_FALSE(m_Device->IsTextureAlive(texture)) << "the released view's texture is not destroyed";
}

// The pipeline declares a view with no camera, and the ocean draws no surface into it. The view with a
// camera draws its surface.
TEST_F(OceanViewStateTest, AViewWithoutACameraGetsNoSurface)
{
    const ViewId cameraless = m_Services->Views().AllocateView("OceanCameralessView", 0);
    const OceanForwardContributor contributor(*m_Feature, *m_Services);
    EXPECT_TRUE(OceanForwardContributorTestAccess::DrawsSurfaceInto(contributor, m_View))
        << "the view with a camera draws no surface";
    EXPECT_FALSE(OceanForwardContributorTestAccess::DrawsSurfaceInto(contributor, cameraless))
        << "the view without a camera draws a surface";
}

// A released view releases its mirror: the hidden view, its camera and its target. Another view keeps its own.
TEST(OceanWaterInViewTest, AReleasedViewReleasesItsMirror)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        EXPECT_TRUE(rs.Initialize(device.get()));
        const ViewId viewA = AddForwardView(rs, "OceanReleaseViewA", 0.0);
        const ViewId viewB = AddForwardView(rs, "OceanReleaseViewB", 10.0);

        auto& feature = rs.EnsureFeature<OceanRenderFeature>();
        EXPECT_TRUE(feature.Initialize(device.get()));
        feature.SetHasOcean(true);
        OceanRenderFeature::WaterBodyBox water{};
        water.CenterXZ.y = kWaterDistance;
        water.HalfExtentXZ.x = kWaterHalfExtent;
        water.HalfExtentXZ.y = kWaterHalfExtent;
        feature.SetWaterBodies({water}, true);
        OceanParamsGPU params = feature.GetParams();
        params.PlanarReflections = 1u;
        feature.SetParams(params);

        RenderPipelineNodeRegistry registry;
        EXPECT_TRUE(registry.Register(
            "OceanRender", [] { return std::make_unique<OceanRenderNode>(); }, true));
        RenderPipelineBlueprint blueprint;
        blueprint.pipelineName = "OceanReleaseMirrorTest";
        blueprint.passes.push_back(MakeOceanPass("Ocean", R"({"id":"Ocean","type":"OceanRender"})"));
        RenderPipelineInstance instance(rs, registry);
        instance.SetBlueprint(blueprint);

        FramePools pools(device.get());
        RenderGraph::RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        DeclareTwoViewFrame(rs, instance, frame, 0, TwoViews{viewA, viewB, kTargetExtent});
        OceanPlanarReflection& reflection = feature.GetPlanarReflection();
        ASSERT_NE(reflection.Find(viewA), nullptr);
        ASSERT_NE(reflection.Find(viewB), nullptr);
        const ViewId mirrorAViewId = reflection.Find(viewA)->ViewId;
        const ViewId mirrorBViewId = reflection.Find(viewB)->ViewId;
        const CameraId mirrorBCameraId = reflection.Find(viewB)->CameraId;
        const size_t viewCountBefore = rs.Views().GetViews().size();

        ASSERT_TRUE(rs.Views().ReleaseView(viewB));

        EXPECT_EQ(reflection.Find(viewB), nullptr) << "the released view keeps its mirror";
        EXPECT_FALSE(reflection.IsReflectionView(mirrorBViewId));
        EXPECT_EQ(rs.Views().FindViewDesc(mirrorBViewId), nullptr) << "the mirror's hidden view is still registered";
        EXPECT_EQ(rs.Views().FindCameraData(mirrorBCameraId), nullptr) << "the mirror's camera is still registered";
        EXPECT_EQ(rs.Views().GetViews().size(), viewCountBefore - 2u) << "the view and its mirror view go together";
        ASSERT_NE(reflection.Find(viewA), nullptr) << "the other view lost its mirror";
        EXPECT_EQ(reflection.Find(viewA)->ViewId, mirrorAViewId);
        EXPECT_NE(rs.Views().FindViewDesc(mirrorAViewId), nullptr);
        device->WaitForIdle();
        rs.Shutdown();
    }
    device->Shutdown();
}

// Global mesh culling precedes the ocean's per-view declaration. Move the source by one
// sector and raise the sea before the next cull. Only the new shore above the new plane can draw.
TEST(OceanWaterInViewTest, MirrorCullsWithThisFramesCameraAndSeaLevel)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(device.get()));
        const ViewId source = AddForwardView(rs, "MovingMirror", 0.0);
        auto& feature = rs.EnsureFeature<OceanRenderFeature>();
        ASSERT_TRUE(feature.Initialize(device.get()));
        feature.SetHasOcean(true);
        OceanParamsGPU params = feature.GetParams();
        params.PlanarReflections = 1u;
        params.SeaLevel = 0.0f;
        feature.SetParams(params);

        FramePools pools(device.get());
        RenderGraph::RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        ASSERT_TRUE(DeclareMirrorWorldPass(rs, feature, frame, 0, source).has_value());
        const auto* mirror = feature.GetPlanarReflection().Find(source);
        ASSERT_NE(mirror, nullptr);
        const ViewDesc* view = FindLiveView(rs, source);
        ASSERT_NE(view, nullptr);
        rs.Views().SetCameraData(view->cameraId, ForwardCamera(Mathematics::kWorldSectorSize), kForwardCameraRanges);
        params.SeaLevel = 6.0f;
        feature.SetParams(params);

        frame.BeginFrame(1);
        rs.BeginWorldDrawFrame();
        GPUScene& scene = *rs.GetGPUScene();
        GPUInstance tree{};
        tree.boundingCenter = {0.0f, 10.0f, kWaterDistance};
        tree.boundingRadius = 1.0f;
        const uint32_t oldShore = scene.AddInstance(tree);
        PackSector(1, 0, 0, tree.sectorPacked[0], tree.sectorPacked[1]);
        const uint32_t newShore = scene.AddInstance(tree);
        tree.boundingCenter.y = 2.0f;
        const uint32_t submerged = scene.AddInstance(tree);
        scene.FlushGPUBuffers();
        rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);

        const auto& pipeline = *rs.GetGPUCullingPipeline();
        const auto& ranges = pipeline.GetViewVisibilityRanges();
        const auto slice = std::find_if(ranges.begin(), ranges.end(), [&](const ViewVisibilityRange& range)
        {
            return range.viewId == mirror->ViewId && range.cascadeIndex == kCullingCascadeIndexNone &&
                   range.slicePhase == 0;
        });
        ASSERT_NE(slice, ranges.end());
        ASSERT_LT(std::max({oldShore, newShore, submerged}), slice->visibilityCount);
        const auto visibility = pipeline.GetVisibilityRG();
        const size_t bytes = slice->visibilityCount * sizeof(uint32_t);
        const size_t offset = slice->visibilityOffset * sizeof(uint32_t);
        const auto readback = device->CreateReadbackBuffer(bytes, "MirrorVisibility");
        ASSERT_TRUE(readback.IsValid());
        frame.AddPass("MirrorVisibility", 0,
            [visibility](RenderGraph::RGPassBuilder& pass)
            {
                pass.Read(visibility, RenderGraph::RGBufferRead::CopySrc);
                pass.PreventCulling();
            },
            [visibility, readback, bytes, offset](RenderGraph::RGContext& ctx)
            { ctx.Cmd->CopyBuffer(ctx.GetBuffer(visibility), readback, bytes, offset, 0); });
        frame.Execute();
        device->WaitForIdle();
        const auto* visible = static_cast<const uint32_t*>(device->MapBuffer(readback));
        ASSERT_NE(visible, nullptr);
        EXPECT_EQ(visible[oldShore], 0u);
        EXPECT_EQ(visible[newShore], 1u);
        EXPECT_EQ(visible[submerged], 0u);
        device->UnmapBuffer(readback);
        device->DestroyBuffer(readback);
        rs.Shutdown();
    }
    device->Shutdown();
}

// The mirror is ready in the graph frame that drew it, not in a frame whose device slot is the same.
TEST(OceanWaterInViewTest, TheMirrorIsReadyInTheGraphFrameThatDrewIt)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        EXPECT_TRUE(rs.Initialize(device.get()));
        const ViewId viewId = AddForwardView(rs, "OceanMirrorReadyView", 0.0);
        auto& feature = rs.EnsureFeature<OceanRenderFeature>();
        EXPECT_TRUE(feature.Initialize(device.get()));
        feature.SetHasOcean(true);
        OceanParamsGPU params = feature.GetParams();
        params.PlanarReflections = 1u;
        feature.SetParams(params);

        FramePools pools(device.get());
        RenderGraph::RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        ASSERT_TRUE(DeclareMirrorWorldPass(rs, feature, frame, kGraphFrameAboveEverySlot, viewId).has_value())
            << "the mirror declared no world pass";
        const OceanPlanarReflection::Mirror* mirror = feature.GetPlanarReflection().Find(viewId);
        ASSERT_NE(mirror, nullptr);
        EXPECT_TRUE(mirror->IsReady(kGraphFrameAboveEverySlot));
        EXPECT_FALSE(mirror->IsReady(device->GetFrameIndex())) << "the device slot is no frame identity";
        EXPECT_FALSE(mirror->IsReady(kGraphFrameAboveEverySlot + device->GetFramesInFlight()))
            << "a later frame on the same device slot finds the mirror ready";
        device->WaitForIdle();
        rs.Shutdown();
    }
    device->Shutdown();
}

// A released view frees its spray history at the release.
TEST(OceanViewReleaseTest, AReleasedViewFreesItsSprayHistory)
{
    RenderServices rs;
    const ViewId view = AddForwardView(rs, "OceanSprayReleaseView", 0.0);
    const ViewId other = AddForwardView(rs, "OceanSprayKeepView", 10.0);
    OceanSprayGPU spray;
    OceanSprayGPUTestAccess::MakeHistory(spray, rs.Views(), view);
    OceanSprayGPUTestAccess::MakeHistory(spray, rs.Views(), other);

    ASSERT_TRUE(rs.Views().ReleaseView(view));
    EXPECT_FALSE(OceanSprayGPUTestAccess::HasHistory(spray, view)) << "the released view keeps its spray history";
    EXPECT_TRUE(OceanSprayGPUTestAccess::HasHistory(spray, other)) << "another view lost its spray history";
}

// A released view frees the surface draw scratch the ocean keeps for it at the release.
TEST(OceanViewReleaseTest, AReleasedViewFreesItsSurfaceDrawScratch)
{
    RenderServices rs;
    const ViewId view = AddForwardView(rs, "OceanScratchReleaseView", 0.0);
    const ViewId other = AddForwardView(rs, "OceanScratchKeepView", 10.0);
    OceanForwardContributor contributor(rs.EnsureFeature<OceanRenderFeature>(), rs);
    OceanForwardContributorTestAccess::MakeScratch(contributor, view);
    OceanForwardContributorTestAccess::MakeScratch(contributor, other);

    ASSERT_TRUE(rs.Views().ReleaseView(view));
    EXPECT_FALSE(OceanForwardContributorTestAccess::HasScratch(contributor, view))
        << "the released view keeps its draw scratch";
    EXPECT_TRUE(OceanForwardContributorTestAccess::HasScratch(contributor, other)) << "another view lost its scratch";
}

// The surface contributor destroys the 1x1 cascade stand-in it made when the contributor goes.
TEST(OceanWaterInViewTest, TheSurfaceContributorDestroysItsFallbackCascade)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        TextureHandle cascade{};
        {
            OceanForwardContributor contributor(rs.EnsureFeature<OceanRenderFeature>(), rs);
            cascade = OceanForwardContributorTestAccess::MakeFallbackCascade(contributor, *device);
            ASSERT_TRUE(cascade.IsValid());
            EXPECT_TRUE(device->IsTextureAlive(cascade));
        }
        EXPECT_FALSE(device->IsTextureAlive(cascade)) << "the fallback cascade outlives its contributor";
        device->WaitForIdle();
    }
    device->Shutdown();
}

// A retry after a failed sampler create keeps the cascade texture it made and makes only the sampler.
TEST(OceanWaterInViewTest, ARetryAfterAFailedSamplerKeepsTheFallbackCascadeTexture)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    {
        RenderServices rs;
        OceanForwardContributor contributor(rs.EnsureFeature<OceanRenderFeature>(), rs);
        const TextureHandle first = OceanForwardContributorTestAccess::MakeFallbackCascade(contributor, *device);
        ASSERT_TRUE(first.IsValid());
        OceanForwardContributorTestAccess::DropFallbackSampler(contributor, *device);

        const TextureHandle retried = OceanForwardContributorTestAccess::MakeFallbackCascade(contributor, *device);
        EXPECT_EQ(retried, first) << "the retry made a second cascade texture over the first";
        EXPECT_TRUE(device->IsTextureAlive(first));
        device->WaitForIdle();
    }
    device->Shutdown();
}
