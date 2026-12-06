// Clustered-light limit reporting in LightUploadNode and local shadow selection: dropped count
// statistics, strongest-first upload, one warning per overflow episode, and cap agreement.
#include "Engine/Rendering/DrawCommandProducer.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/PipelineFrameResources.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "RenderServicesDetail.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace
{
using GameEngine::Components::LightType;
using GameEngine::Engine::Renderer::AreaShadowFrameInfo;
using GameEngine::Engine::Renderer::BuildAreaShadowFrameInfo;
using GameEngine::Engine::Renderer::BuildSpotShadowFrameInfo;
using GameEngine::Engine::Renderer::DepthEmitContext;
using GameEngine::Engine::Renderer::DepthPassType;
using GameEngine::Engine::Renderer::DrawCommand;
using GameEngine::Engine::Renderer::ExtractedLight;
using GameEngine::Engine::Renderer::kMaxClusteredLights;
using GameEngine::Engine::Renderer::RenderServices;
using GameEngine::Engine::Renderer::SetCameraEye;
using GameEngine::Engine::Renderer::SpotShadowFrameInfo;
using GameEngine::Engine::Renderer::Pipeline::PipelineBufferBindingRG;
using GameEngine::Engine::Renderer::Pipeline::PipelineFrameResources;
using GameEngine::Engine::Renderer::Pipeline::RenderPipelineBlueprint;
using GameEngine::Engine::Renderer::Pipeline::RenderPipelineInstance;
using GameEngine::Engine::Renderer::Pipeline::RenderPipelineNodeRegistry;
using GameEngine::Engine::Renderer::Pipeline::ViewTargetsRG;
using GameEngine::Mathematics::MakeLookAtLH;
using GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::Rendering::CameraData;
using GameEngine::Rendering::CameraId;
using GameEngine::Rendering::CameraRanges;
using GameEngine::Rendering::IDevice;
using GameEngine::Rendering::ViewDesc;
using GameEngine::Rendering::ViewId;
using GameEngine::TestLog::ScopedEngineLogCapture;
namespace RenderGraph = GameEngine::Rendering::RenderGraph;

constexpr uint32_t kRingFrames = 2u;
constexpr uint64_t kRingBytesPerFrame = 512u * 1024u;
constexpr size_t kLightHeaderBytes = sizeof(uint32_t) * 4u;
constexpr size_t kPackedLightStrideBytes = 144u;
constexpr size_t kPackedLightIntensityOffsetBytes = 44u;

struct LightUploadHarness
{
    IDevice* Device = nullptr;
    RenderServices Services;
    RenderPipelineNodeRegistry Registry;
    RenderPipelineInstance Instance;
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    uint64_t FrameIndex = 0u;

    explicit LightUploadHarness(IDevice* device)
        : Device(device), Instance(Services, Registry), Persistent(device), Transient(device),
          Ring(device, kRingFrames, kRingBytesPerFrame)
    {
    }

    bool Initialize()
    {
        if (!Services.Initialize(Device))
            return false;
        GameEngine::Engine::Renderer::Pipeline::Nodes::RegisterEngineNodeTypes(Registry);
        RenderPipelineBlueprint blueprint;
        blueprint.pipelineName = "LightUploadOverflowTest";
        RenderPipelineBlueprint::Pass uploadPass;
        uploadPass.id = "LightUpload";
        uploadPass.type = "LightUpload";
        uploadPass.enabled = true;
        uploadPass.perView = true;
        uploadPass.passJson = R"({"id":"LightUpload","type":"LightUpload","buffer":"LightBuffer"})";
        blueprint.passes.push_back(std::move(uploadPass));
        Instance.SetBlueprint(blueprint);
        return true;
    }

    ViewId AddView(const char* name, uint64_t worldId)
    {
        const CameraId cameraId = Services.Views().AllocateCamera(name);
        const ViewId viewId = Services.Views().AllocateView(name, cameraId);
        Services.Views().SetViewWorldId(viewId, worldId);
        return viewId;
    }

    ViewId AddForwardView(const char* name, uint64_t worldId, const CameraData& cameraData,
                          const CameraRanges& cameraRanges)
    {
        const CameraId cameraId = Services.Views().AllocateCamera(name);
        Services.Views().SetCameraData(cameraId, cameraData, cameraRanges);
        const ViewId viewId = Services.Views().AllocateView(name, cameraId);
        Services.Views().SetViewWorldId(viewId, worldId);
        return viewId;
    }

    struct UploadResult
    {
        bool Published = false;
        uint32_t HeaderCount = 0u;
        size_t BufferSize = 0u;
        float FirstIntensity = 0.0f;
        float LastIntensity = 0.0f;
    };

    UploadResult DeclareFrame(const std::vector<ViewId>& viewIds, ViewId inspectView)
    {
        RenderGraph::RGFrame frame(Device, &Persistent, &Transient, &Ring);
        frame.BeginFrame(FrameIndex++);

        std::vector<ViewTargetsRG> targets;
        targets.reserve(viewIds.size());
        for (const ViewId viewId : viewIds)
            targets.push_back(ViewTargetsRG{viewId, {}, {}, {}});
        const std::vector<ViewDesc> views(Services.Views().GetViews().begin(), Services.Views().GetViews().end());
        Instance.Declare(frame, targets, views);

        UploadResult result{};
        const PipelineFrameResources* resources = Instance.FrameResourcesFor(&frame);
        if (resources == nullptr)
            return result;
        const auto bufferIt = resources->Buffers.find({inspectView, "LightBuffer"});
        if (bufferIt == resources->Buffers.end())
            return result;

        const PipelineBufferBindingRG& binding = bufferIt->second;
        result.Published = true;
        result.BufferSize = binding.Size;
        if (void* mapped = Device->MapBuffer(binding.Buffer))
        {
            const auto* base = static_cast<const uint8_t*>(mapped) + binding.Offset;
            std::memcpy(&result.HeaderCount, base, sizeof(uint32_t));
            if (result.HeaderCount > 0u)
            {
                const uint8_t* firstRecord = base + kLightHeaderBytes;
                const uint8_t* lastRecord =
                    base + kLightHeaderBytes + static_cast<size_t>(result.HeaderCount - 1u) * kPackedLightStrideBytes;
                std::memcpy(&result.FirstIntensity, firstRecord + kPackedLightIntensityOffsetBytes, sizeof(float));
                std::memcpy(&result.LastIntensity, lastRecord + kPackedLightIntensityOffsetBytes, sizeof(float));
            }
            Device->UnmapBuffer(binding.Buffer);
        }
        return result;
    }

    void Shutdown()
    {
        Device->WaitForIdle();
        Services.Shutdown();
    }
};

CameraData MakeForwardCamera(float nearPlane, float farPlane)
{
    constexpr float kVerticalFovRadians = 1.0472f;
    CameraData camera{};
    camera.view = MakeLookAtLH(Vector3{0.0f, 0.0f, 0.0f}, Vector3{0.0f, 0.0f, 1.0f}, Vector3{0.0f, 1.0f, 0.0f});
    camera.proj = MakePerspectiveLH_ZO_ReverseZ(kVerticalFovRadians, 1.0f, nearPlane, farPlane);
    camera.viewProj = camera.proj * camera.view;
    SetCameraEye(camera, WorldPosition{0.0, 0.0, 0.0});
    return camera;
}

ExtractedLight MakeClusteredLight(LightType type, uint32_t sortId, float intensity, uint32_t castsShadows = 0u,
                                  float range = 10.0f)
{
    ExtractedLight light{};
    light.type = type;
    light.SortId = sortId;
    light.intensity = intensity;
    light.range = range;
    light.positionWS = WorldPosition{0.0, 0.0, 8.0};
    light.color[0] = 1.0f;
    light.color[1] = 1.0f;
    light.color[2] = 1.0f;
    light.castsLight = 1u;
    light.castsShadows = castsShadows;
    return light;
}

ExtractedLight MakeGlobalLight(LightType type, uint32_t sortId, float intensity)
{
    ExtractedLight light{};
    light.type = type;
    light.SortId = sortId;
    light.intensity = intensity;
    light.range = 10.0f;
    light.color[0] = 1.0f;
    light.color[1] = 1.0f;
    light.color[2] = 1.0f;
    light.castsLight = 1u;
    return light;
}

void SubmitPointLights(RenderServices& services, uint64_t worldId, uint32_t count, bool shuffle = false)
{
    std::vector<ExtractedLight> lights;
    lights.reserve(count);
    for (uint32_t lightIndex = 0u; lightIndex < count; ++lightIndex)
        lights.push_back(MakeClusteredLight(LightType::Point, lightIndex + 1u, static_cast<float>(lightIndex + 1u)));
    if (shuffle)
    {
        std::mt19937 generator(42u);
        std::shuffle(lights.begin(), lights.end(), generator);
    }
    for (const ExtractedLight& light : lights)
        services.SubmitLight(worldId, light);
    services.FinalizeWorldLights(worldId);
}

std::vector<std::string> FilterOverflowWarnings(const std::vector<std::string>& lines)
{
    std::vector<std::string> matches;
    for (const std::string& line : lines)
    {
        if (line.find("Clustered lighting:") != std::string::npos)
            matches.push_back(line);
    }
    return matches;
}
} // namespace

TEST(LightUploadOverflow, OverflowKeepsStrongestAndReportsDroppedAndWarnsOnce)
{
    IDevice* device = SharedHeadlessDevice();
    if (device == nullptr)
        GTEST_SKIP() << "No Vulkan device available";

    LightUploadHarness harness(device);
    ASSERT_TRUE(harness.Initialize());
    constexpr uint64_t kWorldId = 7u;
    const ViewId viewId = harness.AddView("OverflowView", kWorldId);

    constexpr uint32_t kSubmittedLights = 1500u;
    constexpr uint32_t kExpectedDropped = kSubmittedLights - kMaxClusteredLights;

    std::vector<std::string> warnings;
    {
        ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        harness.Services.BeginWorldDrawFrame();
        SubmitPointLights(harness.Services, kWorldId, kSubmittedLights, /*shuffle=*/true);
        const auto upload = harness.DeclareFrame({viewId}, viewId);
        Logger::Log::Flush();

        ASSERT_TRUE(upload.Published);
        EXPECT_EQ(upload.HeaderCount, kMaxClusteredLights);
        EXPECT_EQ(upload.BufferSize, kLightHeaderBytes + static_cast<size_t>(kMaxClusteredLights) * kPackedLightStrideBytes);
        EXPECT_FLOAT_EQ(upload.FirstIntensity, static_cast<float>(kSubmittedLights));
        EXPECT_FLOAT_EQ(upload.LastIntensity, static_cast<float>(kExpectedDropped + 1u));
    }

    EXPECT_EQ(harness.Services.Views().GetViewDroppedClusteredLights(viewId), kExpectedDropped);

    const std::vector<std::string> overflowWarnings = FilterOverflowWarnings(warnings);
    ASSERT_EQ(overflowWarnings.size(), 1u);
    EXPECT_NE(overflowWarnings[0].find("Clustered lighting:"), std::string::npos);
    EXPECT_EQ(overflowWarnings[0].find("LightUploadNode:"), std::string::npos);
    EXPECT_NE(overflowWarnings[0].find("OverflowView"), std::string::npos);
    EXPECT_NE(overflowWarnings[0].find("476 clustered lights"), std::string::npos);
    EXPECT_NE(overflowWarnings[0].find("1,500"), std::string::npos);
    EXPECT_NE(overflowWarnings[0].find("1,024 per view"), std::string::npos);
    EXPECT_NE(overflowWarnings[0].find("Reduce active"), std::string::npos);
    EXPECT_NE(overflowWarnings[0].find("droppedClusteredLights"), std::string::npos);

    harness.Shutdown();
}

TEST(LightUploadOverflow, ConsecutiveOverflowFramesDoNotRepeatWarningWhileUpdatingDroppedCount)
{
    IDevice* device = SharedHeadlessDevice();
    if (device == nullptr)
        GTEST_SKIP() << "No Vulkan device available";

    LightUploadHarness harness(device);
    ASSERT_TRUE(harness.Initialize());
    constexpr uint64_t kWorldId = 8u;
    const ViewId viewId = harness.AddView("SteadyOverflow", kWorldId);

    std::vector<std::string> warnings;
    {
        ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);

        harness.Services.BeginWorldDrawFrame();
        SubmitPointLights(harness.Services, kWorldId, 1500u);
        harness.DeclareFrame({viewId}, viewId);
        EXPECT_EQ(harness.Services.Views().GetViewDroppedClusteredLights(viewId), 1500u - kMaxClusteredLights);

        harness.Services.BeginWorldDrawFrame();
        SubmitPointLights(harness.Services, kWorldId, 1300u);
        harness.DeclareFrame({viewId}, viewId);
        EXPECT_EQ(harness.Services.Views().GetViewDroppedClusteredLights(viewId), 1300u - kMaxClusteredLights);

        harness.Services.BeginWorldDrawFrame();
        SubmitPointLights(harness.Services, kWorldId, 1600u);
        harness.DeclareFrame({viewId}, viewId);
        EXPECT_EQ(harness.Services.Views().GetViewDroppedClusteredLights(viewId), 1600u - kMaxClusteredLights);

        Logger::Log::Flush();
    }

    EXPECT_EQ(FilterOverflowWarnings(warnings).size(), 1u);
    harness.Shutdown();
}

TEST(LightUploadOverflow, RecoveryWithinLimitClearsStatsAndReArmsWarningForNextEpisode)
{
    IDevice* device = SharedHeadlessDevice();
    if (device == nullptr)
        GTEST_SKIP() << "No Vulkan device available";

    LightUploadHarness harness(device);
    ASSERT_TRUE(harness.Initialize());
    constexpr uint64_t kWorldId = 9u;
    const ViewId viewId = harness.AddView("RecoveryView", kWorldId);

    std::vector<std::string> warnings;
    {
        ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);

        // Episode 1: over the limit.
        harness.Services.BeginWorldDrawFrame();
        SubmitPointLights(harness.Services, kWorldId, 1500u);
        harness.DeclareFrame({viewId}, viewId);
        EXPECT_EQ(harness.Services.Views().GetViewDroppedClusteredLights(viewId), 476u);

        // Recovery frame: exactly at the limit plus non-clustered directional and ambient lights.
        harness.Services.BeginWorldDrawFrame();
        harness.Services.SubmitLight(kWorldId, MakeGlobalLight(LightType::Directional, 90001u, 10000.0f));
        harness.Services.SubmitLight(kWorldId, MakeGlobalLight(LightType::Ambient, 90002u, 5000.0f));
        SubmitPointLights(harness.Services, kWorldId, kMaxClusteredLights);
        const auto recoveredUpload = harness.DeclareFrame({viewId}, viewId);
        EXPECT_EQ(recoveredUpload.HeaderCount, kMaxClusteredLights);
        EXPECT_EQ(harness.Services.Views().GetViewDroppedClusteredLights(viewId), 0u);

        // Episode 2: one light over the limit logs again with singular phrasing.
        harness.Services.BeginWorldDrawFrame();
        SubmitPointLights(harness.Services, kWorldId, kMaxClusteredLights + 1u);
        harness.DeclareFrame({viewId}, viewId);
        EXPECT_EQ(harness.Services.Views().GetViewDroppedClusteredLights(viewId), 1u);

        Logger::Log::Flush();
    }

    const std::vector<std::string> overflowWarnings = FilterOverflowWarnings(warnings);
    ASSERT_EQ(overflowWarnings.size(), 2u);
    EXPECT_NE(overflowWarnings[1].find("1 clustered light of 1,025"), std::string::npos);
    EXPECT_NE(overflowWarnings[1].find("1,024"), std::string::npos);

    harness.Shutdown();
}

TEST(LightUploadOverflow, ExactLimitWithDirectionalAndAmbientDropsNoneAndWarnsNone)
{
    IDevice* device = SharedHeadlessDevice();
    if (device == nullptr)
        GTEST_SKIP() << "No Vulkan device available";

    LightUploadHarness harness(device);
    ASSERT_TRUE(harness.Initialize());
    constexpr uint64_t kWorldId = 10u;
    const ViewId viewId = harness.AddView("ExactLimitView", kWorldId);

    std::vector<std::string> warnings;
    {
        ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        harness.Services.BeginWorldDrawFrame();
        harness.Services.SubmitLight(kWorldId, MakeGlobalLight(LightType::Directional, 80001u, 5000.0f));
        harness.Services.SubmitLight(kWorldId, MakeGlobalLight(LightType::Directional, 80002u, 2000.0f));
        harness.Services.SubmitLight(kWorldId, MakeGlobalLight(LightType::Ambient, 80003u, 100.0f));
        SubmitPointLights(harness.Services, kWorldId, kMaxClusteredLights);
        const auto upload = harness.DeclareFrame({viewId}, viewId);
        Logger::Log::Flush();

        ASSERT_TRUE(upload.Published);
        EXPECT_EQ(upload.HeaderCount, kMaxClusteredLights);
    }

    EXPECT_EQ(harness.Services.Views().GetViewDroppedClusteredLights(viewId), 0u);
    EXPECT_TRUE(FilterOverflowWarnings(warnings).empty());

    harness.Shutdown();
}

TEST(LightUploadOverflow, ViewsTrackDroppedCountsAndEpisodesIndependently)
{
    IDevice* device = SharedHeadlessDevice();
    if (device == nullptr)
        GTEST_SKIP() << "No Vulkan device available";

    LightUploadHarness harness(device);
    ASSERT_TRUE(harness.Initialize());
    constexpr uint64_t kCrowdedWorldId = 11u;
    constexpr uint64_t kQuietWorldId = 12u;
    const ViewId crowdedView = harness.AddView("CrowdedView", kCrowdedWorldId);
    const ViewId quietView = harness.AddView("QuietView", kQuietWorldId);

    std::vector<std::string> warnings;
    {
        ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        harness.Services.BeginWorldDrawFrame();
        SubmitPointLights(harness.Services, kCrowdedWorldId, 1200u);
        SubmitPointLights(harness.Services, kQuietWorldId, 50u);
        harness.DeclareFrame({crowdedView, quietView}, crowdedView);
        Logger::Log::Flush();
    }

    EXPECT_EQ(harness.Services.Views().GetViewDroppedClusteredLights(crowdedView), 1200u - kMaxClusteredLights);
    EXPECT_EQ(harness.Services.Views().GetViewDroppedClusteredLights(quietView), 0u);

    const std::vector<std::string> overflowWarnings = FilterOverflowWarnings(warnings);
    ASSERT_EQ(overflowWarnings.size(), 1u);
    EXPECT_NE(overflowWarnings[0].find("CrowdedView"), std::string::npos);

    EXPECT_TRUE(harness.Services.Views().ReleaseView(crowdedView));
    EXPECT_EQ(harness.Services.Views().GetViewDroppedClusteredLights(crowdedView), 0u);

    harness.Shutdown();
}

TEST(LightUploadOverflow, LocalShadowSelectionIgnoresLightsPastClusteredLimit)
{
    std::vector<ExtractedLight> lights;
    lights.reserve(kMaxClusteredLights + 3u);
    for (uint32_t lightIndex = 0u; lightIndex < kMaxClusteredLights; ++lightIndex)
        lights.push_back(MakeClusteredLight(LightType::Point, lightIndex + 1u, 500.0f, /*castsShadows=*/0u, 5.0f));
    // Lower radiant contribution (intensity * range^2) sorts past index 1,023 while carrying a larger
    // range sphere so any missed cap would also outrank uploaded point lights in screen coverage.
    lights.push_back(MakeClusteredLight(LightType::Point, kMaxClusteredLights + 1u, 0.05f, /*castsShadows=*/1u, 50.0f));
    lights.push_back(MakeClusteredLight(LightType::Spot, kMaxClusteredLights + 2u, 0.2f, /*castsShadows=*/1u));
    lights.push_back(MakeClusteredLight(LightType::Area, kMaxClusteredLights + 3u, 0.1f, /*castsShadows=*/1u));

    const SpotShadowFrameInfo spotInfo = BuildSpotShadowFrameInfo(lights);
    const AreaShadowFrameInfo areaInfo = BuildAreaShadowFrameInfo(lights);
    EXPECT_FALSE(spotInfo.valid);
    EXPECT_FALSE(areaInfo.valid);

    IDevice* device = SharedHeadlessDevice();
    if (device == nullptr)
        GTEST_SKIP() << "No Vulkan device available";

    LightUploadHarness harness(device);
    ASSERT_TRUE(harness.Initialize());

    constexpr float kNearPlane = 0.1f;
    constexpr float kFarPlane = 500.0f;
    const CameraRanges cameraRanges{kNearPlane, kFarPlane};
    const CameraData camera = MakeForwardCamera(kNearPlane, kFarPlane);

    constexpr uint64_t kOverflowOnlyWorldId = 13u;
    constexpr uint64_t kBudgetContestWorldId = 14u;
    const ViewId overflowOnlyView =
        harness.AddForwardView("OverflowPointShadowView", kOverflowOnlyWorldId, camera, cameraRanges);
    const ViewId budgetContestView =
        harness.AddForwardView("BudgetContestPointShadowView", kBudgetContestWorldId, camera, cameraRanges);

    {
        const auto casterSubscription = harness.Services.RegisterDepthEmit(
            [overflowOnlyView, budgetContestView](DepthEmitContext& context, DepthPassType passType)
            {
                if (passType == DepthPassType::PointShadow &&
                    (context.ViewId == overflowOnlyView || context.ViewId == budgetContestView))
                {
                    context.Services->EmitDepthCommand(context.ViewId, passType, DrawCommand{});
                }
            });

        harness.Services.SetPointShadowBudget(1u);
        harness.Services.BeginWorldDrawFrame();

        // World 13: no uploaded shadow caster; only overflowing shadow-casting point, spot, and area lights.
        for (const ExtractedLight& light : lights)
            harness.Services.SubmitLight(kOverflowOnlyWorldId, light);
        harness.Services.FinalizeWorldLights(kOverflowOnlyWorldId);
        const std::span<const ExtractedLight> overflowWorldLights =
            harness.Services.GetWorldLights(kOverflowOnlyWorldId);
        ASSERT_EQ(overflowWorldLights.size(), kMaxClusteredLights + 3u);
        ASSERT_EQ(overflowWorldLights[kMaxClusteredLights].type, LightType::Point);
        ASSERT_EQ(overflowWorldLights[kMaxClusteredLights].castsShadows, 1u);

        // World 14: one uploaded shadow-casting point light (index 0) under a 1-slot budget plus an
        // overflowing shadow-casting point light with larger screen coverage past index 1,023.
        harness.Services.SubmitLight(kBudgetContestWorldId,
                                     MakeClusteredLight(LightType::Point, 1u, 500.0f, /*castsShadows=*/1u, 5.0f));
        for (uint32_t lightIndex = 1u; lightIndex < kMaxClusteredLights; ++lightIndex)
        {
            harness.Services.SubmitLight(
                kBudgetContestWorldId,
                MakeClusteredLight(LightType::Point, lightIndex + 1u, 500.0f, /*castsShadows=*/0u, 5.0f));
        }
        harness.Services.SubmitLight(
            kBudgetContestWorldId,
            MakeClusteredLight(LightType::Point, kMaxClusteredLights + 1u, 0.05f, /*castsShadows=*/1u, 50.0f));
        harness.Services.FinalizeWorldLights(kBudgetContestWorldId);
        const std::span<const ExtractedLight> contestWorldLights =
            harness.Services.GetWorldLights(kBudgetContestWorldId);
        ASSERT_EQ(contestWorldLights.size(), kMaxClusteredLights + 1u);
        ASSERT_EQ(contestWorldLights[0].castsShadows, 1u);
        ASSERT_EQ(contestWorldLights[kMaxClusteredLights].castsShadows, 1u);

        harness.Services.BuildWorldBatchKeys();

        const std::span<const int32_t> overflowSlots =
            harness.Services.PointShadowSlotOfCluster(overflowOnlyView, kOverflowOnlyWorldId, camera);
        EXPECT_EQ(overflowSlots.size(), kMaxClusteredLights);
        EXPECT_TRUE(std::all_of(overflowSlots.begin(), overflowSlots.end(), [](int32_t slot) { return slot == -1; }));

        const std::span<const int32_t> contestSlots =
            harness.Services.PointShadowSlotOfCluster(budgetContestView, kBudgetContestWorldId, camera);
        EXPECT_EQ(contestSlots.size(), kMaxClusteredLights);
        ASSERT_FALSE(contestSlots.empty());
        EXPECT_EQ(contestSlots[0], 0);
        EXPECT_TRUE(
            std::all_of(contestSlots.begin() + 1, contestSlots.end(), [](int32_t slot) { return slot == -1; }));
    }

    harness.Shutdown();
}
