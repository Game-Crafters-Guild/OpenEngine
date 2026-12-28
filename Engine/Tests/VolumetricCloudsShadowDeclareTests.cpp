// The shadow that the volumetric clouds cast on the world, as the shipped graph declares it: the pass that marches the
// map, the map as the GPU draws it, and the words that ShadowData takes to the passes that shade. Part of
// RenderPipelineDeclareTests.
#include "Engine/Rendering/CloudShadowMap.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/Nodes/VolumetricCloudsShadowNode.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/ViewReadbackUtils.h"

#include "Components/Rendering/Light.h"
#include "Mathematics/Angle.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/Matrix4x4.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "SharedHeadlessDevice.h"
#include "TestCameraEye.h"

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;

namespace
{
// A scattered sky: the map holds both clear and shaded places.
PostProcessSettings ScatteredClouds()
{
    PostProcessSettings pp{};
    pp.CloudsRadius = 32000.0f;
    pp.CloudsAltitude = 1400.0f;
    pp.CloudsThickness = 1300.0f;
    pp.CloudsScale = 0.3f;
    pp.CloudsDensityMultiplier = 1.0f;
    pp.CloudsDensityOffset = -5.0f;
    pp.CloudsTimeScale = 0.0f;
    pp.CloudsShadowStrength = 0.75f;
    pp.CloudsShadowDistance = 4000.0f;
    return pp;
}

struct SunInput
{
    float Elevation = 50.0f; // degrees
    bool CastsShadows = true;
};

struct CloudShadowFrame
{
    bool Marched = false; // the frame has a live pass of the node
    bool Published = false;
    CloudShadowProjection Projection;
    ShadowDataGPU ShadowData{};
    std::vector<float> Map; // the map as the GPU drew it, when the frame published one
};

class CloudShadowRig
{
  public:
    // `shadowMapFirst`: the ShadowMap node, which builds ShadowData, stands before the clouds' node.
    bool Up(bool shadowMapFirst = false)
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            return false;
        m_Services = std::make_unique<RenderServices>();
        EXPECT_TRUE(m_Services->Initialize(m_Device));
        m_Services->EnsureFeature<ShadowMapRenderFeature>().Initialize(m_Device, CascadedShadowConfig{});
        m_Camera = m_Services->Views().AllocateCamera("CloudShadowCam");
        PlaceEye({0.0f, 20.0f, 0.0f});
        m_View = m_Services->Views().AllocateView("CloudShadowView", m_Camera);
        m_Services->Views().SetViewRenderLayerMask(m_View, RenderLayerMask::Default());
        m_Services->Views().SetViewTargets(m_View, 0, 0, 0, ViewClearConfig{});
        SetClouds(ScatteredClouds());
        Nodes::RegisterEngineNodeTypes(m_Registry);
        m_Persistent = std::make_unique<RenderGraph::RGResourcePool>(m_Device);
        m_Transient = std::make_unique<RenderGraph::RGTransientPool>(m_Device);
        m_Ring = std::make_unique<RenderGraph::RGUploadRing>(m_Device, 2, 262144);
        m_Instance = std::make_unique<RenderPipelineInstance>(*m_Services, m_Registry);
        m_Instance->SetBlueprint(Blueprint(shadowMapFirst));
        return true;
    }

    void Down()
    {
        m_Device->WaitForIdle();
        m_Frame.reset();
        m_Instance.reset();
        m_Services->Shutdown();
        m_Ring.reset();
        m_Transient.reset();
        m_Persistent.reset();
    }

    void SetClouds(const PostProcessSettings& pp) { m_Services->Views().SetViewPostProcessOverride(m_View, pp); }

    void PlaceEye(const Mathematics::Vector3& eye)
    {
        const Mathematics::Matrix4x4 view = Mathematics::Matrix4x4::LookAt(
            eye, eye + Mathematics::Vector3(0.0f, 0.0f, 1.0f), Mathematics::Vector3(0.0f, 1.0f, 0.0f));
        CameraData camera{};
        camera.view = view;
        camera.proj = Mathematics::Matrix4x4::PerspectiveReverseZ(1.0471976f, 1.0f, 0.5f, 600.0f);
        camera.viewProj = camera.proj * view;
        camera.cameraPos.x = eye.x;
        camera.cameraPos.y = eye.y;
        camera.cameraPos.z = eye.z;
        m_Services->Views().SetCameraData(m_Camera, ::GameEngine::Tests::TestCameraWithEye(camera), {0.5f, 600.0f});
    }

    void DeclareFrame(const SunInput& sunInput = {})
    {
        m_Frame = std::make_unique<RenderGraph::RGFrame>(m_Device, m_Persistent.get(), m_Transient.get(), m_Ring.get());
        Redeclare(sunInput);
    }

    // Declares the next frame into the RGFrame of the last one.
    void Redeclare(const SunInput& sunInput = {})
    {
        m_Frame->BeginFrame(++m_FrameIndex);
        TextureDesc target{};
        target.width = target.height = 64;
        target.depth = target.mipLevels = target.arrayLayers = target.sampleCount = 1;
        target.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
        target.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
        m_Color = m_Frame->ImportPersistentTexture("CS.Color", target);
        target.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
        target.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
        const RenderGraph::RGTexture depth = m_Frame->ImportPersistentTexture("CS.Depth", target);
        m_Services->BeginWorldDrawFrame();
        m_Services->BuildWorldBatchKeys();
        ExtractedLight sun{};
        sun.type = Components::LightType::Directional;
        sun.castsShadows = sunInput.CastsShadows ? 1 : 0;
        sun.castsLight = 1;
        sun.intensity = 1.0f;
        sun.color[0] = sun.color[1] = sun.color[2] = 1.0f;
        const float e = Mathematics::ToRadians(sunInput.Elevation);
        sun.directionWS[0] = -std::cos(e);
        sun.directionWS[1] = -std::sin(e);
        sun.directionWS[2] = 0.0f;
        m_Services->SubmitLight(0u, sun);
        m_Targets.assign(1, ViewTargetsRG{m_View, m_Color, depth, {}});
        const auto views = m_Services->Views().GetViews();
        m_Views.assign(views.begin(), views.end());
        m_Instance->Declare(*m_Frame, m_Targets, m_Views);
        m_Frame->MarkOutput(m_Color);
    }

    // The most operator new calls of any thread in one frame.
    struct Requests
    {
        uint64_t Declare = 0;
        uint64_t Whole = 0; // the declare and the execute
    };

    // The highest counts of `frames` frames after `warmFrames` of them. The frames keep one RGFrame, as an application
    // does.
    Requests HighestFrameRequests(uint32_t warmFrames, uint32_t frames)
    {
        Requests highest;
        for (uint32_t i = 0; i < warmFrames + frames; ++i)
        {
            EXPECT_TRUE(m_Device->BeginFrame());
            if (!m_Frame)
                m_Frame = std::make_unique<RenderGraph::RGFrame>(m_Device, m_Persistent.get(), m_Transient.get(), m_Ring.get());
            {
                const Memory::AllocationCountScope scope(Memory::CountWindow::Process);
                Redeclare();
                const uint64_t declared = scope.Count();
                if (const CloudShadowMap* map = m_Services->GetFeature<ShadowMapRenderFeature>()->FindCloudShadowMap(
                        m_View, m_Frame->FrameIndex()))
                    m_Frame->MarkOutput(map->Map);
                m_Frame->Execute();
                if (i >= warmFrames)
                    highest = {std::max(highest.Declare, declared), std::max(highest.Whole, scope.Count())};
            }
            m_Device->Present();
            m_Device->WaitForIdle();
        }
        // The next user of the shared device writes frame-slotted buffers as the device's first frame does.
        EXPECT_TRUE(m_Device->BeginFrame());
        return highest;
    }

    CloudShadowFrame Run(const SunInput& sun = {})
    {
        DeclareFrame(sun);
        CloudShadowFrame out;
        const CloudShadowMap* map = m_Services->GetFeature<ShadowMapRenderFeature>()->FindCloudShadowMap(
            m_View, m_Frame->FrameIndex());
        std::shared_ptr<RGReadbackTicket> ticket;
        if (map)
        {
            out.Published = true;
            out.Projection = map->Projection;
            ticket = RequestTextureReadbackRG(m_Device, *m_Frame, map->Map, "CloudShadowTest.Map");
        }
        m_Frame->Execute();
        if (ticket)
            OnFrameSubmittedReadbacksRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
        const RenderGraph::RGGraph& graph = m_Frame->Graph();
        for (RenderGraph::RGPassId pass = 0; pass < graph.PassCount(); ++pass)
            if (const char* name = graph.PassName(pass);
                name && std::string_view(name).find(".VolumetricCloudsShadow") != std::string_view::npos)
                out.Marched = true;
        ViewReadbackResult read{};
        if (ticket && ticket->TryGet(read) && read.pixels.size() >= size_t{kCloudShadowMapSide} * kCloudShadowMapSide * 2)
        {
            out.Map.resize(size_t{kCloudShadowMapSide} * kCloudShadowMapSide);
            for (size_t i = 0; i < out.Map.size(); ++i)
            {
                uint16_t bits = 0;
                std::memcpy(&bits, read.pixels.data() + 2 * i, sizeof(bits));
                out.Map[i] = Mathematics::HalfToFloat(bits);
            }
        }
        if (const auto* resources = m_Instance->FrameResourcesFor(m_Frame.get()))
            if (const auto binding = resources->Buffers.find({m_View, "ShadowData"}); binding != resources->Buffers.end())
                if (const auto* mapped = static_cast<const uint8_t*>(m_Device->MapBuffer(binding->second.Buffer)))
                {
                    std::memcpy(&out.ShadowData, mapped + binding->second.Offset, sizeof(out.ShadowData));
                    m_Device->UnmapBuffer(binding->second.Buffer);
                }
        return out;
    }

  private:
    // The shipped graph's own nodes: the noise bakes, the clouds' shadow and the ShadowMap node.
    static RenderPipelineBlueprint Blueprint(bool shadowMapFirst)
    {
        std::ifstream in(std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                         "Engine/Assets/RenderPipelines/ForwardPlus.rendergraph");
        EXPECT_TRUE(in.is_open());
        const nlohmann::json graph = nlohmann::json::parse(in);
        RenderPipelineBlueprint bp;
        bp.pipelineName = "CloudShadow";
        for (const char* name :
             {"CloudShapeNoise", "CloudDetailNoise", "CloudShapeNoiseMinMax", "CloudDetailNoiseMinMax"})
            bp.resources.push_back({name, graph["resources"][name].dump()});
        std::vector<std::string> ids{"ViewParamsUpload"};
        if (shadowMapFirst)
            ids.push_back("CascadedShadowMap");
        for (const char* id : {"CloudShapeNoiseBake", "CloudShapeNoiseNormalize", "CloudDetailNoiseBake",
                               "CloudDetailNoiseNormalize", "VolumetricCloudsShadow"})
            ids.push_back(id);
        if (!shadowMapFirst)
            ids.push_back("CascadedShadowMap");
        for (const std::string& id : ids)
            for (const nlohmann::json& pass : graph["passes"])
                if (pass.value("id", std::string()) == id)
                {
                    RenderPipelineBlueprint::Pass p;
                    p.id = id;
                    p.type = pass["type"].get<std::string>();
                    p.enabled = true;
                    p.perView = true;
                    p.passJson = pass.dump();
                    bp.passes.push_back(p);
                }
        EXPECT_EQ(bp.passes.size(), ids.size()) << "the shipped graph lacks a pass of the clouds' shadow";
        bp.outputs.push_back({"FinalColor", "View.Color"});
        return bp;
    }

    IDevice* m_Device = nullptr;
    std::unique_ptr<RenderServices> m_Services;
    RenderPipelineNodeRegistry m_Registry;
    std::unique_ptr<RenderPipelineInstance> m_Instance;
    std::unique_ptr<RenderGraph::RGResourcePool> m_Persistent;
    std::unique_ptr<RenderGraph::RGTransientPool> m_Transient;
    std::unique_ptr<RenderGraph::RGUploadRing> m_Ring;
    std::unique_ptr<RenderGraph::RGFrame> m_Frame;
    std::vector<ViewTargetsRG> m_Targets;
    std::vector<ViewDesc> m_Views;
    RenderGraph::RGTexture m_Color{};
    CameraId m_Camera{};
    ViewId m_View{};
    uint64_t m_FrameIndex = 0;
};

float Smallest(const std::vector<float>& values) { return *std::ranges::min_element(values); }
float Largest(const std::vector<float>& values) { return *std::ranges::max_element(values); }

// A file of the repository with every run of white space as one space.
std::string SourceOf(const char* path)
{
    std::ifstream in(std::filesystem::path(GE_RENDERER_REPO_ROOT) / path);
    EXPECT_TRUE(in.is_open()) << path;
    std::string text;
    bool space = false;
    for (char c; in.get(c);)
    {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
        {
            space = true;
            continue;
        }
        if (space && !text.empty())
            text += ' ';
        space = false;
        text += c;
    }
    return text;
}
// The mean difference between the map of `slanted` and the map of `overhead` read `along` meters toward the sun.
double MapsApart(const CloudShadowFrame& slanted, const CloudShadowFrame& overhead, double along)
{
    const int side = static_cast<int>(kCloudShadowMapSide);
    const double texel = slanted.Projection.Span / side;
    const int dx =
        static_cast<int>(std::lround((slanted.Projection.Center.X - overhead.Projection.Center.X + along) / texel));
    const int dz = static_cast<int>(std::lround((slanted.Projection.Center.Z - overhead.Projection.Center.Z) / texel));
    double sum = 0.0;
    size_t count = 0;
    for (int z = 96; z < side - 96; ++z)
        for (int x = 96; x < side - 96; ++x)
        {
            if (x + dx < 0 || x + dx >= side || z + dz < 0 || z + dz >= side)
                continue;
            sum += std::abs(slanted.Map[z * side + x] - overhead.Map[(z + dz) * side + x + dx]);
            ++count;
        }
    return count ? sum / static_cast<double>(count) : 1.0;
}

} // namespace

TEST(RenderPipelineDeclareTests, VolumetricCloudsThatCastShadowsShadeTheSun)
{
    CloudShadowRig rig;
    if (!rig.Up())
        GTEST_SKIP() << "No Vulkan device available";
    const CloudShadowFrame frame = rig.Run();
    rig.Down();
    ASSERT_TRUE(frame.Marched);
    ASSERT_TRUE(frame.Published);
    EXPECT_FLOAT_EQ(frame.ShadowData.cloudShadowMap.w, 0.75f);
    EXPECT_FLOAT_EQ(frame.ShadowData.cloudShadowMap.z, 1.0f / 8000.0f);
    EXPECT_FLOAT_EQ(frame.ShadowData.cloudShadowMap.x, static_cast<float>(frame.Projection.Center.X));
    EXPECT_FLOAT_EQ(frame.ShadowData.cloudShadowPlane.z, 1400.0f);
    EXPECT_FLOAT_EQ(frame.ShadowData.cloudShadowPlane.w, 1.0f / 1300.0f);
    EXPECT_NE(frame.ShadowData.cloudShadowSource[0], 0u);
    EXPECT_EQ(frame.ShadowData.cloudShadowSource[1], kCloudShadowMapSide);
    ASSERT_FALSE(frame.Map.empty());
    EXPECT_LT(Smallest(frame.Map), 0.3f) << "a cloud holds the sun back";
    EXPECT_GT(Largest(frame.Map), 0.99f) << "the sun shines through a gap";
    EXPECT_GE(Smallest(frame.Map), 0.0f);
    EXPECT_LE(Largest(frame.Map), 1.0f);
}

// An eye that moves leaves the shadows where they are: the same place of the world reads the same value.
TEST(RenderPipelineDeclareTests, TheShadowsOfVolumetricCloudsStayInPlaceAsTheEyeMoves)
{
    CloudShadowRig rig;
    if (!rig.Up())
        GTEST_SKIP() << "No Vulkan device available";
    const CloudShadowFrame before = rig.Run();
    rig.PlaceEye({333.0f, 47.0f, -120.0f});
    const CloudShadowFrame after = rig.Run();
    rig.Down();
    ASSERT_FALSE(before.Map.empty());
    ASSERT_FALSE(after.Map.empty());
    const double texel = before.Projection.Span / kCloudShadowMapSide;
    const int dx = static_cast<int>(std::lround((after.Projection.Center.X - before.Projection.Center.X) / texel));
    const int dz = static_cast<int>(std::lround((after.Projection.Center.Z - before.Projection.Center.Z) / texel));
    ASSERT_GT(dx, 5);
    ASSERT_LT(dz, -5);
    const int side = static_cast<int>(kCloudShadowMapSide);
    float worst = 0.0f;
    for (int z = 64; z < side - 64; ++z)
        for (int x = 64; x < side - 64; ++x)
            worst = std::max(worst, std::abs(after.Map[z * side + x] - before.Map[(z + dz) * side + x + dx]));
    EXPECT_LT(worst, 0.02f);
}

// A texel holds the light along the ray that rises from its place toward the sun. So the map of a slanted sun is the
// overhead sun's map read where that ray passes the middle of the layer: on the sun's side, not away from it.
TEST(RenderPipelineDeclareTests, ATexelOfTheCloudShadowMapLooksTowardTheSun)
{
    CloudShadowRig rig;
    if (!rig.Up())
        GTEST_SKIP() << "No Vulkan device available";
    const CloudShadowFrame overhead = rig.Run({.Elevation = 90.0f});
    const CloudShadowFrame slanted = rig.Run({.Elevation = 55.0f});
    rig.Down();
    ASSERT_FALSE(overhead.Map.empty());
    ASSERT_FALSE(slanted.Map.empty());
    const int side = static_cast<int>(kCloudShadowMapSide);
    const double texel = slanted.Projection.Span / side;
    const double reach = slanted.Projection.ShearX * 0.5 * ScatteredClouds().CloudsThickness;
    ASSERT_GT(reach / texel, 8.0) << "positive control: the ray leans over several texels";
    // The two maps differ in the length of their rays too, so they never agree closely: read toward the sun they
    // differ by 0.6 of what they differ by when read away from it, and with the lean reversed by 1.8.
    const double toward = MapsApart(slanted, overhead, reach);
    EXPECT_LT(toward, 0.8 * MapsApart(slanted, overhead, -reach)) << "the map looks away from the sun";
    EXPECT_LT(toward, 0.8 * MapsApart(slanted, overhead, 0.0)) << "the map does not lean with the sun";
}

// A setting of the wrong type is an error that the pipeline's loader reports, not an exception through it.
TEST(RenderPipelineDeclareTests, TheCloudShadowNodeRefusesANoiseNameThatIsNoString)
{
    std::string error;
    Nodes::VolumetricCloudsShadowNode named;
    EXPECT_TRUE(named.Initialize("Shadow", R"({"shapeNoise":"Shape","detailNoise":"Detail"})", &error)) << error;
    Nodes::VolumetricCloudsShadowNode unnamed;
    bool refused = false;
    EXPECT_NO_THROW(refused = !unnamed.Initialize("Shadow", R"({"shapeNoise":5})", &error));
    EXPECT_TRUE(refused);
    EXPECT_NE(error.find("Shadow"), std::string::npos) << error;
}

// The passes that light a point by the sun take the clouds' share where they take the sun's shadow, and each reads
// the map with the four taps of its filter in their order. A pass that loses the term keeps every other test green.
TEST(RenderPipelineDeclareTests, EveryPassThatTakesTheSunTakesTheCloudShadow)
{
    const std::string sampling = SourceOf("Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl");
    EXPECT_NE(sampling.find("ge_lastCloudShadow = receives ? GE_CloudShadow(posWS) : 1.0;"), std::string::npos);
    EXPECT_NE(sampling.find("return ge_lastSceneShadowResult * ge_lastCloudShadow;"), std::string::npos);
    for (const char* tap : {"0", "1", "2", "3"})
        EXPECT_NE(sampling.find(std::string("textureLod(GE_BTEX(ge_cloudShadowSource.x, GE_TS_CLAMP), "
                                            "GE_CloudShadowTap(taps, ") + tap + "), 0.0).r"),
                  std::string::npos)
            << "tap " << tap;
    EXPECT_NE(sampling.find("GE_CloudShadowFactor(GE_CloudShadowBlend(read, last), posRel.y, weight, "
                            "ge_cloudShadowPlane)"),
              std::string::npos);

    // Light through a thin object takes the shadow where it enters, not the front's, and takes the clouds too.
    const std::string clustered = SourceOf("Engine/Modules/Rendering/Shaders/Includes/clustered_lighting.glsl");
    EXPECT_NE(clustered.find("dirCloud = ge_lastCloudShadow;"), std::string::npos);
    EXPECT_NE(clustered.find("+ dirThrough * dirCol * dirI * dirCloud;"), std::string::npos);
    const std::string forward = SourceOf("Engine/Modules/Rendering/Shaders/Adapters/adapter_forward.glsl");
    EXPECT_NE(forward.find("cloudShadow = ge_lastCloudShadow;"), std::string::npos);
    EXPECT_NE(forward.find("* sunColor * Light.uLightDirWorld.w * cloudShadow;"), std::string::npos);
    // The water keeps the scene's shadow in a field of its own and takes the clouds on top of it.
    const std::string water = SourceOf("Engine/Modules/Rendering/Shaders/Water/water_shading.glsl");
    EXPECT_NE(water.find("cloudShadow = ge_lastCloudShadow;"), std::string::npos);
    EXPECT_NE(water.find("WaterAccumulatedShadow(inputs.WorldXZ, sceneShadow) * cloudShadow;"), std::string::npos);
    // So a water's own field holds the scene's shadow alone: with the clouds in it too, the water would take them twice.
    const std::string ocean = SourceOf("Engine/Modules/Rendering/Shaders/Ocean/ocean_surface.glsl");
    EXPECT_NE(ocean.find("return OceanAccumulatedShadow(worldXZ, engineShadow).y;"), std::string::npos);
    const std::string sheet = SourceOf("Engine/Modules/Rendering/Shaders/Water/water_sheet_source.glsl");
    for (const std::string* source : {&ocean, &sheet})
    {
        EXPECT_EQ(source->find("ge_lastCloudShadow"), std::string::npos);
        EXPECT_EQ(source->find("GE_SampleShadow"), std::string::npos);
    }

    // The fog's light pass has the map at a binding of its own: the shader's number is the renderer's.
    const std::string fog = SourceOf("Engine/Modules/VolumetricFog/Shaders/volumetric_fog_light.comp");
    EXPECT_NE(fog.find("layout(set = 0, binding = 21) uniform sampler2D uCloudShadowMap;"), std::string::npos);
    EXPECT_NE(fog.find("GE_CloudShadowFactor(textureLod(uCloudShadowMap, uv, 0.0).r, positionRel.y,"), std::string::npos);
    const std::string renderer = SourceOf("Engine/Modules/VolumetricFog/Source/VolumetricFogRenderer.cpp");
    EXPECT_NE(renderer.find("{21, DescriptorType::CombinedImageSampler, 1, kComputeStage},"), std::string::npos)
        << "the light pass's layout lacks the binding that its shader declares and its pass writes";
    EXPECT_NE(renderer.find("p.Read(cloudShadowMap, RenderGraph::RGTextureRead::SampledCompute);"), std::string::npos);
    EXPECT_NE(renderer.find("w.CombinedImageSampler(21, cloudShadowMap.IsValid() ? ctx.GetTexture(cloudShadowMap) : "
                            "missingCloudShadowMap,"),
              std::string::npos);
}

TEST(RenderPipelineDeclareTests, AViewWithoutACloudShadowDeclaresNoPassForIt)
{
    CloudShadowRig rig;
    if (!rig.Up())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(rig.Run().Published);
    const auto expectNone = [](const CloudShadowFrame& frame, const char* why)
    {
        EXPECT_FALSE(frame.Marched) << why;
        EXPECT_FALSE(frame.Published) << why;
        EXPECT_EQ(frame.ShadowData.cloudShadowMap.w, 0.0f) << why;
        EXPECT_EQ(frame.ShadowData.cloudShadowSource[0], 0u) << why;
    };
    expectNone(rig.Run({.Elevation = 1.0f}), "the sun stands at the horizon");
    expectNone(rig.Run({.Elevation = -30.0f}), "the sun is under the horizon");
    expectNone(rig.Run({.CastsShadows = false}), "the sun casts no shadows");
    PostProcessSettings clouds = ScatteredClouds();
    clouds.CloudsShadowStrength = 0.0f;
    rig.SetClouds(clouds);
    expectNone(rig.Run(), "the clouds cast no shadow");
    clouds = ScatteredClouds();
    clouds.CloudsDensityMultiplier = 0.0f;
    rig.SetClouds(clouds);
    expectNone(rig.Run(), "there are no clouds");
    rig.SetClouds(ScatteredClouds());
    EXPECT_TRUE(rig.Run().Published) << "and it comes back";
    rig.Down();
}

// A pipeline may list the ShadowMap node first: the map still reaches the frame's ShadowData.
TEST(RenderPipelineDeclareTests, ACloudShadowReachesShadowDataThatWasBuiltBeforeIt)
{
    CloudShadowRig rig;
    if (!rig.Up(/*shadowMapFirst=*/true))
        GTEST_SKIP() << "No Vulkan device available";
    const CloudShadowFrame frame = rig.Run();
    rig.Down();
    ASSERT_TRUE(frame.Published);
    EXPECT_FLOAT_EQ(frame.ShadowData.cloudShadowMap.w, 0.75f);
    EXPECT_NE(frame.ShadowData.cloudShadowSource[0], 0u);
}

// The march of the clouds' shadow asks for no memory in a warm frame: a frame with it asks for no more than one without.
TEST(RenderPipelineDeclareTests, TheShadowOfVolumetricCloudsAddsNoRequestToAWarmFrame)
{
    CloudShadowRig rig;
    if (!rig.Up())
        GTEST_SKIP() << "No Vulkan device available";
    constexpr uint32_t kWarmFrames = 20; // past the pools' and the descriptor cache's idle evictions
    constexpr uint32_t kCountedFrames = 4;
    const CloudShadowRig::Requests withShadow = rig.HighestFrameRequests(kWarmFrames, kCountedFrames);
    PostProcessSettings clouds = ScatteredClouds();
    clouds.CloudsShadowStrength = 0.0f;
    rig.SetClouds(clouds);
    const CloudShadowRig::Requests withoutShadow = rig.HighestFrameRequests(kWarmFrames, kCountedFrames);
    rig.Down();
    RecordProperty("withShadow", std::to_string(withShadow.Whole));
    RecordProperty("withoutShadow", std::to_string(withoutShadow.Whole));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_LE(withShadow.Declare, withoutShadow.Declare);
#if !defined(__APPLE__)
    // On macOS the count also sees what the Metal driver asks for the dispatch, which no frame without it has.
    EXPECT_LE(withShadow.Whole, withoutShadow.Whole);
#endif
}
