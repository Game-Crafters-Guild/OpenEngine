// The sky pass as the shipped graph declares it: the SkyBackdrop texture the fog reads, the LUT
// bakes, the stars and the image-based lighting's bake. Part of RenderPipelineDeclareTests.
#include "Core/Time.h"
#include "Engine/Rendering/HeightFogParamsUBO.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/IrradianceReadbackFeature.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/Nodes/HeightFogParamsUploadNode.h"
#include "Engine/Rendering/Pipeline/Nodes/SkyRenderNode.h"
#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyEnvironmentSource.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Matrix4x4.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGBarrier.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SkySystem.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "Rendering/Sky/SkyViewLutDigestState.h"
#include "SharedHeadlessDevice.h"
#include "TestCameraEye.h"

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;

namespace GameEngine::Rendering
{
struct SkyRendererTestAccess
{
    // The atmosphere digest of the last finished table dispatch.
    static uint64_t TableDigest(const SkyRenderer& renderer) { return renderer.m_SkyIrradianceTableDigest; }
    // The table dispatches recorded since the renderer was created.
    static uint32_t TableDispatchCount(const SkyRenderer& renderer) { return renderer.m_SkyIrradianceTableDispatchCount; }
    static bool HasTableReadback(const SkyRenderer& renderer) { return renderer.m_SkyIrradianceTableRing.IsInitialized(); }
    // The horizon ring mean dispatches recorded since the renderer was created.
    static uint32_t HorizonMeanDispatchCount(const SkyRenderer& renderer)
    {
        return renderer.m_SkyHorizonMeanDispatchCount;
    }
    // The pipeline both sky-view LUT passes dispatch with.
    static ComputePipelineId& SkyViewLutPipeline(SkyRenderer& renderer) { return renderer.m_SkyViewLutId; }
    // The pipeline the horizon ring mean pass dispatches with.
    static ComputePipelineId& HorizonMeanPipeline(SkyRenderer& renderer) { return renderer.m_SkyHorizonMeanId; }
};
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{
struct SkyEnvironmentSourceTestAccess
{
    static Rendering::AtmosphereParametersGPU CaptureFaceAtmosphere(const SkyEnvironmentSource& source,
                                                                    Rendering::RenderGraph::RGFrame& frame,
                                                                    Rendering::IDevice* device,
                                                                    const Mathematics::Vector3& eyeUp)
    {
        const SkyEnvironmentSource::CaptureFaceUploads uploads = source.AllocCaptureFaceUploads(frame, 0u, eyeUp);
        EXPECT_TRUE(uploads.Valid());
        Rendering::AtmosphereParametersGPU out{};
        if (uploads.Valid())
        {
            const auto* mapped = static_cast<const uint8_t*>(device->MapBuffer(uploads.AtmoBuffer));
            EXPECT_NE(mapped, nullptr);
            if (mapped)
            {
                std::memcpy(&out, mapped + uploads.AtmoOffset, sizeof(out));
                device->UnmapBuffer(uploads.AtmoBuffer);
            }
        }
        return out;
    }
};
} // namespace GameEngine::Engine::Renderer

namespace
{

constexpr const char* kTextureResource =
    R"({"kind":"texture","scope":"perView","format":"r16g16b16a16_float","extent":{"scale":[1,1]},"usage":["renderTarget","shaderResource"]})";

TextureDesc ViewTargetDesc(TextureFormat format, uint32_t usage)
{
    TextureDesc d{};
    d.width = 64;
    d.height = 64;
    d.depth = 1;
    d.mipLevels = 1;
    d.arrayLayers = 1;
    d.sampleCount = 1;
    d.format = static_cast<uint32_t>(format);
    d.usage = usage;
    return d;
}

nlohmann::json ShippedPipeline()
{
    const std::filesystem::path path =
        std::filesystem::path(GE_RENDERER_REPO_ROOT) / "Engine/Assets/RenderPipelines/ForwardPlus.rendergraph";
    std::ifstream in(path);
    EXPECT_TRUE(in.is_open()) << path;
    std::stringstream text;
    text << in.rdbuf();
    return nlohmann::json::parse(text.str());
}

// The shipped pipeline's own pass declarations, so the test reads the gate and the input as they ship.
nlohmann::json ShippedPass(const nlohmann::json& pipeline, const char* id)
{
    for (const nlohmann::json& pass : pipeline["passes"])
        if (pass.value("id", std::string()) == id)
            return pass;
    ADD_FAILURE() << "ForwardPlus.rendergraph has no pass '" << id << "'";
    return {};
}

RenderPipelineBlueprint::Pass Step(const nlohmann::json& pass)
{
    RenderPipelineBlueprint::Pass p;
    p.id = pass.value("id", std::string());
    p.type = pass.value("type", std::string());
    p.enabled = true;
    p.perView = true;
    p.passJson = pass.dump();
    return p;
}

struct SkyBackdropFixture
{
    // The shared device, or the fixture's own when a test asks for the validation layer.
    IDevice* Device = nullptr;
    std::unique_ptr<IDevice> m_OwnedDevice;
    std::unique_ptr<RenderServices> Rs;
    RenderPipelineNodeRegistry Registry;
    CameraId Camera{};
    Rendering::ViewId View{};

    // night: the stars are up (the night sky blend at 1). validation: the device runs the Vulkan
    // validation layer, so the frame's pipelines and barriers are checked as the editor checks them.
    bool Up(Components::HeightFogColorMode mode, bool night = false, bool validation = false)
    {
        if (validation)
        {
            DeviceDesc desc{};
            desc.preferredAPI = GraphicsAPI::Vulkan;
            desc.enableDebugLayer = true;
            desc.enableDynamicRendering = true;
            desc.descriptorBuffers = DescriptorBufferMode::Disabled;
            m_OwnedDevice = DeviceFactory::CreateDevice(desc);
            if (m_OwnedDevice && !m_OwnedDevice->Initialize(desc))
                m_OwnedDevice.reset();
            Device = m_OwnedDevice.get();
        }
        else
            Device = SharedHeadlessDevice();
        if (!Device)
            return false;
        Rs = std::make_unique<RenderServices>();
        EXPECT_TRUE(Rs->Initialize(Device));

        Camera = Rs->Views().AllocateCamera("SkyBackdropCam");
        PlaceEye(3.0f);
        View = Rs->Views().AllocateView("SkyBackdropView", Camera);
        Rs->Views().SetViewRenderLayerMask(View, GameEngine::Rendering::RenderLayerMask::Default());
        Rendering::ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearDepth = true;
        Rs->Views().SetViewTargets(View, 0, 0, 0, clear);

        PostProcessSettings pp{};
        pp.HeightFogIntensity = 1.0f;
        pp.HeightFogDensity = 0.5f;
        pp.HeightFogColorMode = static_cast<int32>(mode);
        Rs->Views().SetViewPostProcessOverride(View, pp);

        // The physical sky, active: what a scene with a Sky Environment hands the renderer.
        auto& sky = Rs->EnsureFeature<SkyRenderFeature>();
        EXPECT_TRUE(sky.Initialize(Device));
        Rendering::SkySettings settings{};
        settings.nightSkyBlend = night ? 1.0f : 0.0f;
        sky.SetSettings(settings, Rendering::SkySunState{});

        Nodes::RegisterEngineNodeTypes(Registry);
        return true;
    }

    // The camera `height` meters above the world origin, looking along +Z.
    void PlaceEye(float height) { PlaceEyeAt(Mathematics::Vector3(0.0f, height, 0.0f)); }

    // The camera at `position` in world meters, looking along +Z.
    void PlaceEyeAt(const Mathematics::Vector3& position)
    {
        const Mathematics::Matrix4x4 view = Mathematics::Matrix4x4::LookAt(
            position, position + Mathematics::Vector3(0.0f, 0.0f, 1.0f), Mathematics::Vector3(0.0f, 1.0f, 0.0f));
        const Mathematics::Matrix4x4 projection =
            Mathematics::Matrix4x4::PerspectiveReverseZ(1.0471976f, 1.0f, 0.5f, 600.0f);
        CameraData camera{};
        camera.view = view;
        camera.proj = projection;
        camera.viewProj = projection * view;
        camera.cameraPos.x = position.x;
        camera.cameraPos.y = position.y;
        camera.cameraPos.z = position.z;
        Rs->Views().SetCameraData(Camera, ::GameEngine::Tests::TestCameraWithEye(camera), {0.5f, 600.0f});
    }

    RenderPipelineBlueprint Blueprint() const
    {
        const nlohmann::json pipeline = ShippedPipeline();
        RenderPipelineBlueprint bp;
        bp.pipelineName = "SkyBackdrop";
        bp.worldColorResolveTargetRef = "VolumetricClouds";
        bp.resources.push_back({"VolumetricClouds", kTextureResource});
        for (const char* id : {"ViewParamsUpload", "HeightFogParamsUpload", "Sky"})
            bp.passes.push_back(Step(ShippedPass(pipeline, id)));
        bp.outputs.push_back({"FinalColor", "View.Resolve"});
        return bp;
    }

    void Down()
    {
        Device->WaitForIdle();
        Rs->Shutdown();
        if (m_OwnedDevice)
            m_OwnedDevice->Shutdown();
    }
};

// How the graph takes one texture of the sky renderer in a frame.
struct ImportedLut
{
    std::optional<RenderGraph::RGImageLayout> Layout; // at the start of the frame; unset without an import
    bool Baked = false;                               // a live pass writes it
    bool Sampled = false;                             // a live pass reads it
};

ImportedLut FindImportedLut(const RenderGraph::RGFrame& frame, TextureHandle texture)
{
    ImportedLut out;
    const RenderGraph::RGGraph& g = frame.Graph();
    const auto isTexture = [&](RenderGraph::RGResourceId r)
    {
        return g.ResourceDesc(r).Kind == RenderGraph::RGResourceKind::Texture &&
               frame.PhysicalTexture(RenderGraph::RGTexture{r}) == texture;
    };
    for (RenderGraph::RGResourceId r = 0; r < g.ResourceCount(); ++r)
        if (isTexture(r))
            out.Layout = g.ImportLayout(r);
    for (const RenderGraph::RGAccessRecord& a : g.Accesses())
        if (!g.IsCulled(a.Pass) && isTexture(a.Resource))
            (RenderGraph::IsWrite(a.Access) ? out.Baked : out.Sampled) = true;
    return out;
}

struct DeclaredFrame
{
    bool SkyViewLutImported = false;
    uint32_t SkyViewLutFormat = 0; // the format the graph holds for the imported sky-view LUT
    bool SkyViewLutBaked = false;  // a live pass bakes the sky-view LUT this frame
    // Every texture the sky's draw pass samples, with the stage mask the graph's barrier for that read covers.
    std::vector<std::pair<std::string, uint32_t>> SkySampleStages;
    bool StarsReadCompensation = false; // the stars pass reads the view's exposure compensation state
    // The layout that the graph takes the sky's backdrop texture to be in when the frame starts. Unset while the
    // frame imports no such texture.
    std::optional<RenderGraph::RGImageLayout> BackdropLayout;
    ImportedLut Transmittance;
    ImportedLut Multiscatter;
};

DeclaredFrame DeclareFrame(SkyBackdropFixture& f)
{
    RenderPipelineInstance instance(*f.Rs, f.Registry);
    instance.SetBlueprint(f.Blueprint());

    RenderGraph::RGResourcePool persistent(f.Device);
    RenderGraph::RGTransientPool transient(f.Device);
    RenderGraph::RGUploadRing ring(f.Device, 2, 262144);
    RenderGraph::RGFrame frame(f.Device, &persistent, &transient, &ring);
    frame.BeginFrame(0);
    const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
        "SB.Color", ViewTargetDesc(TextureFormat::RGBA8_UNORM,
                                   static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource)));
    const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
        "SB.Depth", ViewTargetDesc(TextureFormat::D32_FLOAT,
                                   static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource)));
    f.Rs->BeginWorldDrawFrame();
    f.Rs->BuildWorldBatchKeys();
    const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{f.View, color, depth, {}}};
    const std::vector<Rendering::ViewDesc> views(f.Rs->Views().GetViews().begin(), f.Rs->Views().GetViews().end());
    instance.Declare(frame, targets, views);

    // The backdrop texture is identified by what the sky's own draw samples: the per-view import
    // dedups by handle onto the frame-scope LUT import, so its name is not the published one.
    DeclaredFrame out;
    const RenderGraph::RGGraph& g = frame.Graph();
    for (RenderGraph::RGPassId pass = 0; pass < g.PassCount(); ++pass)
    {
        const std::string name = g.PassName(pass) ? g.PassName(pass) : "";
        const std::string suffix = "SkyViewLUT";
        if (!g.IsCulled(pass) && name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0)
            out.SkyViewLutBaked = true;
    }
    const SkyRenderFeature& sky = *f.Rs->GetFeature<SkyRenderFeature>();
    const TextureHandle backdrop = sky.GetSettings().environmentTexture.IsValid()
                                       ? sky.GetSettings().environmentTexture
                                       : sky.GetRenderer().GetSkyViewLutTexture();
    for (RenderGraph::RGResourceId r = 0; r < g.ResourceCount(); ++r)
    {
        const char* rn = g.ResourceName(r);
        if (rn && std::string(rn) == "Sky_View_LUT")
        {
            out.SkyViewLutImported = true;
            out.SkyViewLutFormat = g.ResourceDesc(r).Format;
        }
        if (g.ResourceDesc(r).Kind == RenderGraph::RGResourceKind::Texture &&
            frame.PhysicalTexture(RenderGraph::RGTexture{r}) == backdrop)
            out.BackdropLayout = g.ImportLayout(r);
    }
    out.Transmittance = FindImportedLut(frame, sky.GetRenderer().GetTransmittanceLutTexture());
    out.Multiscatter = FindImportedLut(frame, sky.GetRenderer().GetMultiscatterLutTexture());
    const auto isSampled = [](const RenderGraph::RGAccessRecord& a)
    {
        return a.Access == RenderGraph::RGAccess::Sampled || a.Access == RenderGraph::RGAccess::SampledVertex ||
               a.Access == RenderGraph::RGAccess::SampledCompute;
    };
    std::vector<std::string> skySamples;
    for (const RenderGraph::RGAccessRecord& a : g.Accesses())
    {
        const char* pn = g.PassName(a.Pass);
        const char* rn = g.ResourceName(a.Resource);
        if (pn && rn && isSampled(a) && std::string(pn).find(".Sky.") != std::string::npos)
        {
            skySamples.emplace_back(rn);
            // The sky's draw (Sky.View<N>), not the compute passes that bake its LUTs.
            if (std::string(pn).find(".Sky.View") != std::string::npos)
                out.SkySampleStages.emplace_back(rn, RenderGraph::MapAccess(a.Access, g.PassQueue(a.Pass)).Stage);
        }
    }
    for (const RenderGraph::RGAccessRecord& a : g.Accesses())
    {
        const char* pn = g.PassName(a.Pass);
        const char* rn = g.ResourceName(a.Resource);
        const std::string suffix = ".Stars";
        const std::string passName = pn ? pn : "";
        if (rn && std::string(rn).rfind("Pipeline.AutoExposure.Compensation.View", 0) == 0 &&
            passName.size() >= suffix.size() &&
            passName.compare(passName.size() - suffix.size(), suffix.size(), suffix) == 0 && !g.IsCulled(a.Pass) &&
            !RenderGraph::IsWrite(a.Access))
            out.StarsReadCompensation = true;
    }
    if (skySamples.empty())
        ADD_FAILURE() << "the sky's draw sampled nothing: no backdrop to compare against";
    frame.MarkOutput(color);
    frame.Execute();
    f.Device->WaitForIdle();
    return out;
}

} // namespace

// The sky-view LUT that production creates is RGBA32F on a device that loads the SPIR-V kernels, so a
// moonless night's radiance (about 8e-7 scene-linear) survives it; the SkyAtmosphereLutReference
// tests make their own texture through the same accessor and cannot see the renderer's.
TEST(RenderPipelineDeclareTests, TheSkyViewLutTheRendererCreatesIsRgba32fForSpirVKernels)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_EQ(f.Device->PreferredShaderSource(), ShaderSourceKind::SpirV);
    const SkyRenderFeature* sky = f.Rs->GetFeature<SkyRenderFeature>();
    ASSERT_NE(sky, nullptr);
    EXPECT_EQ(f.Device->GetTextureFormat(sky->GetRenderer().GetSkyViewLutTexture()),
              TextureFormat::R32G32B32A32_FLOAT);
    f.Down();
}

// The render graph holds the sky-view LUT's import at the texture's own format, so the graph's
// readback (capture_resource) can read the LUT in a live editor; an import without a format reads
// as unknown and the readback refuses it.
TEST(RenderPipelineDeclareTests, TheSkyViewLutImportCarriesItsFormat)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    const DeclaredFrame r = DeclareFrame(f);
    ASSERT_TRUE(r.SkyViewLutImported) << "the sky pass must import the sky-view LUT";
    EXPECT_EQ(r.SkyViewLutFormat, static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT));
    f.Down();
}

// The star billboard reads both LUTs in its vertex shader (the sky behind each star and the extinction
// along it), and the sky-view LUT is baked by compute earlier in the frame. So every texture the sky's
// passes sample is read under a barrier that reaches the vertex stage; a fragment-only read would leave
// the compute write invisible to the vertex shader.
TEST(RenderPipelineDeclareTests, TheSkyPassSamplesItsLutsFromTheVertexStage)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon, /*night=*/true))
        GTEST_SKIP() << "No Vulkan device available";
    const DeclaredFrame r = DeclareFrame(f);
    ASSERT_GE(r.SkySampleStages.size(), 2u) << "the sky pass samples the sky-view and transmittance LUTs";
    for (const auto& [name, stage] : r.SkySampleStages)
    {
        EXPECT_TRUE(stage & RenderGraph::RGStage::VertexShader)
            << "the sky pass samples " << name << " under a barrier scoped to stage mask " << stage
            << ", which omits VertexShader: the star billboard's vertex shader reads it";
        EXPECT_TRUE(stage & RenderGraph::RGStage::FragmentShader) << name;
    }
    f.Down();
}

// A gradient sky binds the sky-view LUT and bakes nothing into it. While no atmosphere sky has baked the LUT, the
// graph takes the texture as undefined and moves it to the layout that the sky's descriptor names.
TEST(RenderPipelineDeclareTests, AGradientSkyBindsTheUnbakedSkyViewLutInTheLayoutItsDescriptorNames)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon, /*night=*/false, /*validation=*/true))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    Rendering::SkySettings settings = sky.GetSettings();
    settings.skyMode = static_cast<uint32_t>(Components::SkyMode::Gradient);
    sky.SetSettings(settings, Rendering::SkySunState{});
    f.Device->ResetValidationStats();
    const DeclaredFrame r = DeclareFrame(f);
    ASSERT_FALSE(sky.GetRenderer().SkyViewLutState(Rendering::SkyViewLut::Camera).IsComputed())
        << "a pass baked the LUT; the check is void";
    ASSERT_TRUE(r.BackdropLayout.has_value()) << "the frame does not import the LUT that the sky binds";
    EXPECT_EQ(*r.BackdropLayout, RenderGraph::RGImageLayout::Undefined)
        << "the graph takes the LUT to be in a layout that no pass gave it";
    const ValidationStats stats = f.Device->GetValidationStats();
    f.Down();
    if (!stats.Enabled)
        GTEST_SKIP() << "the Vulkan validation layer is not installed: the LUT's layout at the draw went unchecked";
    EXPECT_EQ(stats.ErrorCount, 0u);
    for (const ValidationVuidStat& v : stats.Vuids)
        EXPECT_FALSE(v.IsError) << v.Vuid << " x" << v.Count << ": " << v.FirstMessage;
}

// A sun that moved leaves the sky-view LUT stale, not empty. The graph keeps the old sky, so a bake that returns before
// its dispatch leaves that sky to the frame's readers.
TEST(RenderPipelineDeclareTests, AStaleSkyViewLutKeepsItsContentUntilItsBakeWritesIt)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    const DeclaredFrame first = DeclareFrame(f);
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    Rendering::SkySettings settings = sky.GetSettings();
    settings.scatteringSunDir = Mathematics::Vector3(0.6f, 0.8f, 0.0f);
    sky.SetSettings(settings, Rendering::SkySunState{});
    const DeclaredFrame moved = DeclareFrame(f);
    f.Down();
    ASSERT_TRUE(first.SkyViewLutBaked && moved.SkyViewLutBaked) << "the LUT was not stale; the check is void";
    ASSERT_TRUE(moved.BackdropLayout.has_value()) << "the frame does not import the LUT that the sky binds";
    EXPECT_EQ(*moved.BackdropLayout, RenderGraph::RGImageLayout::ShaderReadOnly) << "the graph may discard the old sky";
}

// New aerosol makes the transmittance and the multiscatter LUT stale, not empty. The first frame takes both as undefined,
// because no pass has written them.
TEST(RenderPipelineDeclareTests, StaleAtmosphereLutsKeepTheirContentUntilTheirBakesWriteThem)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    const DeclaredFrame first = DeclareFrame(f);
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    Rendering::SkySettings settings = sky.GetSettings();
    settings.aerosol.OpticalDepth550 = Rendering::SkyAerosol::kHazyOpticalDepth;
    sky.SetSettings(settings, Rendering::SkySunState{});
    const DeclaredFrame hazy = DeclareFrame(f);
    f.Down();
    for (const auto& [name, lut] : {std::pair{"transmittance", &DeclaredFrame::Transmittance},
                                    std::pair{"multiscatter", &DeclaredFrame::Multiscatter}})
    {
        SCOPED_TRACE(name);
        ASSERT_TRUE((first.*lut).Baked && (hazy.*lut).Baked) << "the LUT was not stale; the check is void";
        EXPECT_EQ((first.*lut).Layout, RenderGraph::RGImageLayout::Undefined) << "no pass has written the LUT";
        EXPECT_EQ((hazy.*lut).Layout, RenderGraph::RGImageLayout::ShaderReadOnly) << "the graph may discard the old LUT";
    }
}

// The image-based lighting reads the transmittance LUT. In a pipeline without the sky's node no pass writes it, so the
// graph must not claim a layout for it.
TEST(RenderPipelineDeclareTests, TheLightingBakeTakesAnUnbakedTransmittanceLutAsUndefined)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    RenderPipelineBlueprint blueprint;
    blueprint.pipelineName = "LightingWithoutSkyNode";
    blueprint.passes.push_back(Step(ShippedPass(ShippedPipeline(), "IBLGen")));
    blueprint.passes.back().perView = false;
    RenderPipelineInstance instance(*f.Rs, f.Registry);
    instance.SetBlueprint(std::move(blueprint));
    RenderGraph::RGResourcePool persistent(f.Device);
    RenderGraph::RGTransientPool transient(f.Device);
    RenderGraph::RGUploadRing ring(f.Device, 2, 262144);
    RenderGraph::RGFrame frame(f.Device, &persistent, &transient, &ring);
    frame.BeginFrame(0);
    instance.Declare(frame, {}, {});
    const auto& renderer = f.Rs->GetFeature<SkyRenderFeature>()->GetRenderer();
    const ImportedLut transmittance = FindImportedLut(frame, renderer.GetTransmittanceLutTexture());
    frame.Execute();
    f.Down();
    ASSERT_TRUE(transmittance.Layout.has_value()) << "the bake does not import the LUT; the check is void";
    ASSERT_FALSE(transmittance.Baked) << "a pass bakes the LUT; the check is void";
    EXPECT_EQ(*transmittance.Layout, RenderGraph::RGImageLayout::Undefined)
        << "the graph takes the LUT to be in a layout that no pass gave it";
}

// An HDRI sky's texture holds its image, so the graph keeps the content. With a fixed fog color no horizon mean reads
// the texture first, and the sky's own draw imports it.
TEST(RenderPipelineDeclareTests, AnHdriSkyKeepsTheContentOfItsTexture)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::FixedColor))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    Rendering::SkySettings settings = sky.GetSettings();
    settings.environmentTexture = f.Rs->Textures().GetDefaultBlackTexture();
    sky.SetSettings(settings, Rendering::SkySunState{});
    const DeclaredFrame r = DeclareFrame(f);
    f.Down();
    ASSERT_TRUE(r.BackdropLayout.has_value()) << "the frame does not import the HDRI";
    EXPECT_EQ(*r.BackdropLayout, RenderGraph::RGImageLayout::ShaderReadOnly) << "the graph may discard the HDRI";
}

// The split-sum BRDF LUT gets its seed from an upload on the graphics queue that nothing waits for. The bake that
// overwrites the seed runs on the same queue, also next to a compute pass that asks for the compute queue.
TEST(RenderPipelineDeclareTests, TheBrdfLutBakesOnTheQueueThatUploadsItsSeed)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    // Without a sky the IBL node declares the bake alone, so the neighbor is scheduled next to it.
    f.Rs->EnsureFeature<SkyRenderFeature>().ClearActiveSettings();
    RenderPipelineBlueprint blueprint;
    blueprint.pipelineName = "BrdfLutBake";
    blueprint.passes.push_back(Step(ShippedPass(ShippedPipeline(), "IBLGen")));
    blueprint.passes.back().perView = false;
    RenderPipelineInstance instance(*f.Rs, f.Registry);
    instance.SetBlueprint(std::move(blueprint));

    RenderGraph::RGResourcePool persistent(f.Device);
    RenderGraph::RGTransientPool transient(f.Device);
    RenderGraph::RGUploadRing ring(f.Device, 2, 262144);
    RenderGraph::RGFrame frame(f.Device, &persistent, &transient, &ring);
    frame.SetPhysicalQueueMap(RenderGraph::RGFrame::kIdentityQueueMap);
    frame.BeginFrame(0);
    instance.Declare(frame, {}, {});
    const auto writeScratch = [&frame](RenderGraph::RGPassBuilder& p, const char* name)
    {
        BufferDesc desc{};
        desc.size = 64;
        desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        p.Write(frame.CreateBuffer(name, desc), RenderGraph::RGBufferWrite::Storage);
        p.PreventCulling();
    };
    const auto recordNothing = [](RenderGraph::RGContext&) {};
    const RenderGraph::RGPass neighbor = frame.AddComputePass(
        "Test.AsyncNeighbor", PassPhase::kEarlySetup,
        [&](RenderGraph::RGPassBuilder& p)
        {
            writeScratch(p, "Test.AsyncNeighbor");
            p.RequestAsyncCompute();
        },
        recordNothing);
    // Graphics work beside the compute run: without it the graph keeps no run on the compute queue.
    frame.AddPass("Test.GraphicsWork", PassPhase::kEarlySetup, [&](RenderGraph::RGPassBuilder& p)
                  { writeScratch(p, "Test.GraphicsWork"); }, recordNothing);
    frame.Execute();
    f.Device->WaitForIdle();

    const RenderGraph::RGGraph& g = frame.Graph();
    const std::vector<RenderGraph::RGPassId>& order = g.ScheduledOrder();
    const auto bake = std::find_if(order.begin(), order.end(), [&g](RenderGraph::RGPassId pass)
                                   { return std::string_view(g.PassName(pass)) == "IBLGen.BrdfLut"; });
    ASSERT_NE(bake, order.end()) << "the first frame declared no bake; the check is void";
    ASSERT_TRUE(bake + 1 != order.end() && *(bake + 1) == neighbor.Id) << "the neighbor is not next to the bake";
    ASSERT_EQ(g.PassExecutionQueue(neighbor.Id), RenderGraph::RGQueue::Compute) << "nothing runs on the compute queue";
    EXPECT_EQ(g.PassQueue(*bake), RenderGraph::RGQueue::Graphics) << "a neighbor can move the bake";
    EXPECT_EQ(g.PassExecutionQueue(*bake), RenderGraph::RGQueue::Graphics)
        << "no semaphore orders a compute bake after the graphics upload";
    f.Down();
}

// At night the stars draw in their own pass, into scene colour. The pass reads the view's exposure
// compensation state, which it undoes. The frame records and runs under the validation layer with no
// error.
TEST(RenderPipelineDeclareTests, AtNightTheStarsPassDrawsWithoutAValidationError)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon, /*night=*/true, /*validation=*/true))
        GTEST_SKIP() << "No Vulkan device available";
    f.Device->ResetValidationStats();
    const DeclaredFrame r = DeclareFrame(f);
    EXPECT_TRUE(r.StarsReadCompensation)
        << "the stars pass must read Pipeline.AutoExposure.Compensation.View<N> to undo the compensation curve";
    const ValidationStats stats = f.Device->GetValidationStats();
    f.Down();
    if (!stats.Enabled)
        GTEST_SKIP() << "the Vulkan validation layer is not installed: the stars pass's pipeline went unchecked";
    EXPECT_EQ(stats.ErrorCount, 0u);
    for (const ValidationVuidStat& v : stats.Vuids)
        EXPECT_FALSE(v.IsError) << v.Vuid << " x" << v.Count << ": " << v.FirstMessage;
}

namespace
{
// The default sky with a moon of a full moon's source (about 0.25 lx lifted to the top of the air)
// toward (x, y, z), shown or hidden.
Rendering::SkySettings SkyWithMoonAt(float x, float y, float z, bool shown)
{
    Rendering::SkySettings s{};
    s.moonDirWS[0] = x;
    s.moonDirWS[1] = y;
    s.moonDirWS[2] = z;
    s.moonIntensity = 1.5e-3f;
    s.showMoonDisk = shown;
    return s;
}
} // namespace

// The sky-view LUT bakes only when what it holds changes. The moon is its second source, so moving the
// moon re-bakes it; a hidden moon is not in the bake, so moving a hidden moon does not.
TEST(RenderPipelineDeclareTests, MovingTheMoonRebakesTheSkyViewLutAndAHiddenMoonDoesNot)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    struct Step
    {
        Rendering::SkySettings Settings;
        bool Rebakes;
        const char* What;
    };
    const Step steps[] = {
        {SkyWithMoonAt(0.0f, 0.6f, 0.8f, true), true, "the first frame bakes"},
        {SkyWithMoonAt(0.0f, 0.6f, 0.8f, true), false, "a steady sky does not re-bake"},
        {SkyWithMoonAt(0.6f, 0.8f, 0.0f, true), true, "a moved moon re-bakes"},
        {SkyWithMoonAt(0.6f, 0.8f, 0.0f, false), true, "hiding the moon re-bakes (its light leaves the sky)"},
        {SkyWithMoonAt(0.0f, 0.6f, 0.8f, false), false, "a hidden moon that moves does not re-bake"},
    };
    for (const Step& step : steps)
    {
        sky.SetSettings(step.Settings, Rendering::SkySunState{});
        EXPECT_EQ(DeclareFrame(f).SkyViewLutBaked, step.Rebakes) << step.What;
    }
    f.Down();
}

namespace
{
// The image-based lighting's irradiance on an up-facing surface, in lux, and the bake count, once the
// sky's LUTs and the IBL bake have settled for an eye `eyeHeight` meters over the flat planet. Each
// frame declares the sky pass and the IBL bake (IBLGen's order) and runs to completion.
struct SettledIbl
{
    float UpLux = -1.0f;
    uint64_t BakeCount = 0;
};

// One frame at a time: the sky pass and the IBL bake (IBLGen's order), each frame run to completion.
struct IblBakeFrames
{
    // The rebake throttle holds a changed sky for kIblRebakeIntervalFrames, and a bake declared on the
    // frame its LUT changes rebakes once the LUT has caught up.
    static constexpr uint32_t kMaxSettleFrames = 4u * ImageBasedLightingFeature::kIblRebakeIntervalFrames + 4u;

    SkyBackdropFixture& F;
    ImageBasedLightingFeature& Ibl;
    IrradianceReadbackFeature* Readback = nullptr;
    SkyEnvironmentSource& Source;
    RenderPipelineInstance Instance;
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    RenderGraph::RGFrame Frame;
    uint64_t FrameIndex = 0;
    // Meters: the height of the cubes' eye as the passes of the last frame found it, after that frame's publish.
    float CubesEyeAltitudeInFrame = 0.0f;

    explicit IblBakeFrames(SkyBackdropFixture& f)
        : F(f), Ibl(f.Rs->EnsureFeature<ImageBasedLightingFeature>()), Source(InstallSource(f, Ibl)),
          Instance(*f.Rs, f.Registry), Persistent(f.Device), Transient(f.Device), Ring(f.Device, 2, 262144),
          Frame(f.Device, &Persistent, &Transient, &Ring)
    {
        if (!Ibl.IsInitialized())
            EXPECT_TRUE(Ibl.Initialize(f.Device));
        Readback = &f.Rs->EnsureFeature<IrradianceReadbackFeature>();
        Instance.SetBlueprint(f.Blueprint());
    }

    // The feature owns the source, as IBLGenNode leaves it: BuildWorldBatchKeys publishes the bakes of that source.
    static SkyEnvironmentSource& InstallSource(SkyBackdropFixture& f, ImageBasedLightingFeature& ibl)
    {
        auto source = std::make_unique<SkyEnvironmentSource>(*f.Rs);
        SkyEnvironmentSource& installed = *source;
        ibl.SetEnvironmentSource(std::move(source));
        return installed;
    }

    // One frame, after the real clock moves by `seconds` (one frame at 60 a second by default). No world advances here.
    void Step(float seconds = 1.0f / 60.0f)
    {
        Time::Detail::SetFrameDeltaTime(seconds);
        Declare();
        Execute();
    }

    void Declare()
    {
        Frame.BeginFrame(FrameIndex++);
        const RenderGraph::RGTexture color = Frame.ImportPersistentTexture(
            "SB.Color", ViewTargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget |
                                                                                          TextureUsage::ShaderResource)));
        const RenderGraph::RGTexture depth = Frame.ImportPersistentTexture(
            "SB.Depth", ViewTargetDesc(TextureFormat::D32_FLOAT, static_cast<uint32_t>(TextureUsage::DepthStencil |
                                                                                        TextureUsage::ShaderResource)));
        F.Rs->BeginWorldDrawFrame();
        F.Rs->BuildWorldBatchKeys();
        CubesEyeAltitudeInFrame = Ibl.GetSkyBakeEyeAltitude();
        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{F.View, color, depth, {}}};
        const std::vector<Rendering::ViewDesc> views(F.Rs->Views().GetViews().begin(),
                                                     F.Rs->Views().GetViews().end());
        Instance.Declare(Frame, targets, views);
        EnvironmentBakeContext bake{};
        bake.Frame = &Frame;
        bake.Device = F.Device;
        bake.Feature = &Ibl;
        Source.ScheduleBake(bake);
        Frame.MarkOutput(color);
    }

    void Execute()
    {
        Frame.Execute();
        Readback->OnFrameSubmittedRG(Frame, Frame.SubmissionToken());
        F.Device->WaitForIdle();
    }

    bool Settled() const { return Ibl.GetBakeCount() > 0 && Source.InputDigest() == Ibl.GetLastBakedDigest(); }

    // Steps at least one frame, so the LUTs see the current eye. False when the bake did not settle in
    // kMaxSettleFrames.
    bool Settle()
    {
        for (uint32_t i = 0; i < kMaxSettleFrames; ++i)
        {
            Step();
            if (Settled())
                return true;
        }
        return false;
    }
};

SettledIbl SettleIblAtEyeHeight(SkyBackdropFixture& f, float eyeHeight)
{
    f.PlaceEye(eyeHeight);
    IblBakeFrames frames(f);
    EXPECT_TRUE(frames.Settle()) << "the IBL did not settle in " << IblBakeFrames::kMaxSettleFrames << " frames";
    SettledIbl out;
    out.BakeCount = frames.Ibl.GetBakeCount();
    uint64_t digest = 0;
    EXPECT_TRUE(frames.Readback->TryGetUpIrradianceLux(out.UpLux, &digest)) << "no irradiance reading landed";
    EXPECT_EQ(digest, frames.Ibl.GetLastBakedDigest()) << "the reading is from an older bake than the cube's";
    return out;
}
} // namespace

// The image-based lighting is baked from the sky over the ground under the camera. At 100 km over the
// flat planet the up-facing irradiance is the value at 3 m, the climb bakes no new lighting, and the
// validation layer reports no error.
TEST(RenderPipelineDeclareTests, ACameraAboveTheAtmosphereKeepsTheGroundSkyLightInTheImageBasedLighting)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon, /*night=*/false, /*validation=*/true))
        GTEST_SKIP() << "No Vulkan device available";
    f.Device->ResetValidationStats();
    const SettledIbl ground = SettleIblAtEyeHeight(f, 3.0f);
    ASSERT_GT(ground.UpLux, 0.0f) << "the ground bake gave no light; the check is void";
    const SettledIbl orbit = SettleIblAtEyeHeight(f, 100.0e3f);
    EXPECT_NEAR(orbit.UpLux, ground.UpLux, 0.01f * ground.UpLux)
        << "the up-facing sky light at 100 km is " << orbit.UpLux << " lx against " << ground.UpLux
        << " lx on the ground";
    EXPECT_EQ(orbit.BakeCount, ground.BakeCount) << "a climb over the flat planet re-baked the lighting";
    const ValidationStats stats = f.Device->GetValidationStats();
    f.Down();
    if (!stats.Enabled)
        GTEST_SKIP() << "the Vulkan validation layer is not installed: the surface sky-view LUT went unchecked";
    EXPECT_EQ(stats.ErrorCount, 0u);
    for (const ValidationVuidStat& v : stats.Vuids)
        EXPECT_FALSE(v.IsError) << v.Vuid << " x" << v.Count << ": " << v.FirstMessage;
}

namespace
{
// The renderer's choice of the sky-view LUT the image-based lighting bakes from.
Rendering::SkyViewLut LightingLut(SkyBackdropFixture& f)
{
    return f.Rs->EnsureFeature<SkyRenderFeature>().GetRenderer().LightingSkyViewLut();
}
} // namespace

namespace
{
// One editor window: its own pipeline instance and render-graph pools, as RGWindowFrame holds them.
struct SkyWindow
{
    RenderPipelineInstance Instance;
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    RenderGraph::RGFrame Frame;
    RenderGraph::RGTexture Color;

    explicit SkyWindow(SkyBackdropFixture& f)
        : Instance(*f.Rs, f.Registry), Persistent(f.Device), Transient(f.Device), Ring(f.Device, 2, 262144),
          Frame(f.Device, &Persistent, &Transient, &Ring)
    {
        Instance.SetBlueprint(f.Blueprint());
    }

    void Declare(SkyBackdropFixture& f, uint64_t frameIndex, bool drawsTheView = true)
    {
        Frame.BeginFrame(frameIndex);
        Color = Frame.ImportPersistentTexture(
            "SB.Color", ViewTargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget |
                                                                                          TextureUsage::ShaderResource)));
        const RenderGraph::RGTexture depth = Frame.ImportPersistentTexture(
            "SB.Depth", ViewTargetDesc(TextureFormat::D32_FLOAT, static_cast<uint32_t>(TextureUsage::DepthStencil |
                                                                                        TextureUsage::ShaderResource)));
        f.Rs->BeginWorldDrawFrame();
        f.Rs->BuildWorldBatchKeys();
        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{f.View, Color, depth, {}}};
        const std::vector<Rendering::ViewDesc> views(f.Rs->Views().GetViews().begin(),
                                                     f.Rs->Views().GetViews().end());
        if (drawsTheView)
            Instance.Declare(Frame, targets, views);
        else
            Instance.Declare(Frame, {}, {});
    }

    // The physical surface sky-view LUT this frame imports, or an invalid handle.
    TextureHandle SurfaceSkyViewLut() const
    {
        const RenderGraph::RGTexture lut = Frame.FindTexture("Sky_View_LUT_Surface");
        return lut.IsValid() ? Frame.PhysicalTexture(lut) : TextureHandle{};
    }

    void Execute(SkyBackdropFixture& f)
    {
        Frame.MarkOutput(Color);
        Frame.Execute();
        f.Rs->EnsureFeature<SkyRenderFeature>().OnFrameSubmittedRG(Frame, Frame.SubmissionToken());
        f.Device->WaitForIdle();
    }
};

Rendering::SkySettings SkyWithSunAt(float x, float y, float z, float groundAltitudeUnderCamera = 0.0f)
{
    Rendering::SkySettings s{};
    s.scatteringSunDir = Mathematics::Vector3(x, y, z).Normalize();
    s.groundAltitudeUnderCamera = groundAltitudeUnderCamera;
    return s;
}
} // namespace

// The renderer owns the surface LUT beside its one digest state. Two windows over the planet read one
// texture, so the second window after a sun change bakes from the LUT the first window wrote.
TEST(RenderPipelineDeclareTests, TwoWindowsAfterASunChangeShareTheOneSurfaceSkyViewLut)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f), Rendering::SkySunState{});
    f.PlaceEye(100.0e3f);
    SkyWindow a(f);
    SkyWindow b(f);
    uint64_t frameIndex = 0;
    a.Declare(f, frameIndex++);
    const TextureHandle first = a.SurfaceSkyViewLut();
    ASSERT_TRUE(first.IsValid()) << "the first frame at 100 km wrote no surface LUT";
    a.Execute(f);
    ASSERT_EQ(LightingLut(f), Rendering::SkyViewLut::Surface) << "the bake at 100 km does not use the surface LUT";

    sky.SetSettings(SkyWithSunAt(0.6f, 0.8f, 0.0f), Rendering::SkySunState{});
    b.Declare(f, frameIndex++);
    const TextureHandle second = b.SurfaceSkyViewLut();
    ASSERT_TRUE(second.IsValid()) << "the sun change wrote no surface LUT";
    EXPECT_EQ(second.id, first.id) << "the second window writes a surface LUT of its own, which the one state "
                                      "does not describe";
    b.Execute(f);
    a.Declare(f, frameIndex++);
    const TextureHandle third = a.SurfaceSkyViewLut();
    EXPECT_TRUE(!third.IsValid() || third.id == first.id) << "the first window reads a surface LUT the second "
                                                             "window did not write";
    a.Execute(f);

    sky.GetRenderer().ReprovisionAfterDeviceRebuild();
    EXPECT_EQ(LightingLut(f), Rendering::SkyViewLut::Camera) << "a device rebuild kept the dead surface LUT's state";
    f.Down();
}

// The surface LUT pass writes the LUT as a storage image, and often no pass samples it in the same frame.
// Every later import says the LUT is in ShaderResource, so each frame that writes it must end with the
// LUT in ShaderReadOnly: on the first climb out of band 0, on a sun change and on a bake height change.
TEST(RenderPipelineDeclareTests, EveryFrameThatWritesTheSurfaceSkyViewLutLeavesItReadOnly)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    f.PlaceEye(100.0e3f);
    SkyWindow window(f);
    uint64_t frameIndex = 0;
    const std::pair<const char*, Rendering::SkySettings> writes[] = {
        {"the first climb out of band 0", SkyWithSunAt(0.0f, 1.0f, 0.2f)},
        {"a sun change", SkyWithSunAt(0.6f, 0.8f, 0.0f)},
        {"a bake height change", SkyWithSunAt(0.6f, 0.8f, 0.0f, 1838.0f)},
    };
    for (const auto& [write, settings] : writes)
    {
        sky.SetSettings(settings, Rendering::SkySunState{});
        window.Declare(f, frameIndex++);
        const RenderGraph::RGTexture lut = window.Frame.FindTexture("Sky_View_LUT_Surface");
        ASSERT_TRUE(lut.IsValid()) << write << " wrote no surface LUT";
        window.Execute(f);
        EXPECT_EQ(window.Frame.Graph().FinalLayout(lut.Id), RenderGraph::RGImageLayout::ShaderReadOnly)
            << write << " leaves the surface LUT in the layout its pass wrote in, and the next frame's import "
                        "claims ShaderResource";
    }
    f.Down();
}

// Every later import takes a computed atmosphere LUT to be in ShaderReadOnly. A frame that writes one and samples it in
// no later pass has to leave it there too: here one LUT is stale, all that is made from it is current, and no view draws.
TEST(RenderPipelineDeclareTests, AFrameThatOnlyWritesAnAtmosphereLutLeavesItReadOnly)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    Rendering::SkyRenderer& renderer = sky.GetRenderer();
    const Rendering::SkySettings settings = sky.GetSettings();
    SkyWindow window(f);
    uint64_t frameIndex = 0;
    window.Declare(f, frameIndex++);
    window.Execute(f);
    const auto lutsAreCurrent = [&]
    {
        return renderer.IsTransmittanceCurrentFor(settings.planet, settings.aerosol) &&
               renderer.IsMultiscatterCurrentFor(sky.GetScatteringDigest());
    };
    const auto expectWrittenAndReadOnly = [&](const char* lut, TextureHandle texture)
    {
        SCOPED_TRACE(lut);
        ASSERT_FALSE(lutsAreCurrent()) << "no LUT is stale; the check is void";
        window.Declare(f, frameIndex++, /*drawsTheView=*/false);
        const ImportedLut imported = FindImportedLut(window.Frame, texture);
        ASSERT_TRUE(imported.Baked) << "the frame does not write the stale LUT";
        ASSERT_FALSE(imported.Sampled) << "a pass samples the LUT, which leaves it read-only; the check is void";
        window.Execute(f);
        EXPECT_EQ(window.Frame.Graph().FinalLayout(window.Frame.FindTexture(lut).Id),
                  RenderGraph::RGImageLayout::ShaderReadOnly)
            << "the LUT stays in the layout that its pass wrote in, and the next import claims ShaderReadOnly";
        ASSERT_TRUE(lutsAreCurrent()) << "the bake did not run";
    };
    ASSERT_TRUE(lutsAreCurrent()) << "the first frame did not bake the LUTs";

    Rendering::SkyAerosol otherAerosol = settings.aerosol;
    otherAerosol.OpticalDepth550 += 0.1f;
    renderer.MarkTransmittanceComputed(settings.planet, otherAerosol);
    expectWrittenAndReadOnly("Sky_Transmittance_LUT", renderer.GetTransmittanceLutTexture());
    renderer.MarkMultiscatterComputed(sky.GetScatteringDigest() + 1u);
    expectWrittenAndReadOnly("Sky_Multiscatter_LUT", renderer.GetMultiscatterLutTexture());
    f.Down();
}

// The lighting bakes at the bake height of the ground under the camera, and that height walks to the ground on the
// clock: a ground four steps (64 m) away moves the surface LUT in moves of at most kSkyLightingBakeMaxStepMeters,
// each after the cubes baked the last one, to the ground's step. A ground that moves inside the reach of its height
// (half a step plus the margin) rebakes nothing.
TEST(RenderPipelineDeclareTests, ABakeHeightChangeWalksTheSurfaceSkyViewLutAfterTheCubes)
{
    constexpr float kStep = Rendering::kSkyLightingBakeStepMeters;
    constexpr float kHeight = 29.0f * kStep;
    constexpr float kNext = kHeight + 4.0f * kStep;
    constexpr uint32_t kMaxFrames = 4u * IblBakeFrames::kMaxSettleFrames;
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f, kHeight), Rendering::SkySunState{});
    f.PlaceEye(100.0e3f);
    IblBakeFrames frames(f);
    ASSERT_TRUE(frames.Settle()) << "the first bake did not settle";
    ASSERT_FLOAT_EQ(frames.Ibl.GetSkyBakeEyeAltitude(), kHeight) << "the first bake did not take its height at once";

    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f, kNext), Rendering::SkySunState{});
    std::vector<float> lutHeights{kHeight};
    for (uint32_t frame = 0; frame < kMaxFrames; ++frame)
    {
        // At 60 frames a second, the wait between two moves and a bake of the cubes both take 8 frames, so a walk that
        // does not wait for the cubes would pass.
        frames.Step(1.0f / 30.0f);
        const float lut = sky.GetRenderer().LightingBakeEyeAltitude();
        if (lut == lutHeights.back())
            continue;
        EXPECT_LE(std::fabs(lut - lutHeights.back()), Rendering::kSkyLightingBakeMaxStepMeters)
            << "the surface LUT moved by more than a step";
        EXPECT_FLOAT_EQ(frames.CubesEyeAltitudeInFrame, lutHeights.back())
            << "the surface LUT moved before the cubes baked its last height";
        lutHeights.push_back(lut);
    }
    EXPECT_GE(lutHeights.size(), 4u) << "64 m took fewer than three moves";
    EXPECT_FLOAT_EQ(lutHeights.back(), kNext) << "the walk did not end at the ground's step";

    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f, kNext + 0.4f * kStep), Rendering::SkySunState{});
    for (uint32_t frame = 0; frame < IblBakeFrames::kMaxSettleFrames; ++frame)
        frames.Step();
    EXPECT_FLOAT_EQ(sky.GetRenderer().LightingBakeEyeAltitude(), lutHeights.back())
        << "a ground inside the reach moved the bake height";
    f.Down();
}

// The height a lit point's sky light is measured from is the height of the cubes it reads. A bake height
// change moves the surface LUT one step at once, while the cubes' rebake waits out the throttle: until the
// cubes bake, the published bake height stays theirs.
TEST(RenderPipelineDeclareTests, WhileTheCubesRebakeIsThrottledThePublishedBakeHeightIsTheCubes)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f), Rendering::SkySunState{});
    f.PlaceEye(100.0e3f);
    IblBakeFrames frames(f);
    ASSERT_TRUE(frames.Settle()) << "the sea-level bake did not settle";
    ASSERT_FLOAT_EQ(frames.Ibl.GetSkyBakeEyeAltitude(), 0.0f) << "the sea-level bake publishes a height";

    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f, 1838.0f), Rendering::SkySunState{});
    // The bake height moves once the clock gives it a step's time.
    frames.Step(static_cast<float>(Rendering::kSkyLightingBakeStepSeconds));
    const float lutAltitude = sky.GetRenderer().LightingBakeEyeAltitude();
    ASSERT_GT(lutAltitude, 0.0f) << "the bake height change did not rebake the surface LUT; the check is void";
    EXPECT_LE(lutAltitude, Rendering::kSkyLightingBakeMaxStepMeters)
        << "the surface LUT moved by more than one step toward the ground at once";
    ASSERT_LT(frames.Ibl.GetFramesSinceBake(), ImageBasedLightingFeature::kIblRebakeIntervalFrames)
        << "the cubes' rebake is not throttled on this frame; the check is void";
    EXPECT_FLOAT_EQ(frames.Ibl.GetSkyBakeEyeAltitude(), 0.0f)
        << "the published bake height moved before the cubes rebaked";

    // The height walks on in the frame that publishes the cubes, so the lighting does not settle during the walk.
    const uint64_t bakesBefore = frames.Ibl.GetBakeCount();
    for (uint32_t i = 0; i < IblBakeFrames::kMaxSettleFrames && frames.Ibl.GetBakeCount() == bakesBefore; ++i)
        frames.Step();
    ASSERT_EQ(frames.Ibl.GetBakeCount(), bakesBefore + 1u) << "the rebake at the new bake height did not land";
    EXPECT_FLOAT_EQ(frames.Ibl.GetSkyBakeEyeAltitude(), lutAltitude)
        << "the cubes baked at the new bake height publish another height";
    f.Down();
}

namespace
{
// The camera 3 m over sea level at `degrees` from the planet's pole toward +X, over a ground `ground`
// meters high.
void StandOnSphere(SkyBackdropFixture& f, Rendering::SkySettings settings, float degrees, float ground)
{
    settings.groundAltitudeUnderCamera = ground;
    f.Rs->EnsureFeature<SkyRenderFeature>().SetSettings(settings, Rendering::SkySunState{});
    const float angle = Mathematics::ToRadians(degrees);
    const Mathematics::Vector3 up(std::sin(angle), std::cos(angle), 0.0f);
    f.PlaceEyeAt((settings.planet.Center - Mathematics::WorldPosition{}) + up * (settings.planet.Radius + 3.0f));
}
} // namespace

// The lighting moves to a surface LUT last baked at another place, in a cut (the camera moves 1 km, so the bake
// height takes the ground's step at once). In that frame the cubes bake from the LUT as the frame writes it, so
// the cubes bake once and hold the up the surface LUT holds. The frame's environment block, written after the
// declare, already carries that up and that height.
TEST(RenderPipelineDeclareTests, TheFrameTheLightingMovesToAnOldSurfaceSkyViewLutBakesTheCubesForItsNewEye)
{
    constexpr float kGround = 100.0f;
    constexpr float kDegrees = 3.0f;
    // Degrees of arc: about 1.1 km on the test planet, a cut (Rendering::kSkyLightViewCutMeters).
    constexpr float kCutDegrees = 0.01f;
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    Rendering::SkySettings settings = SkyWithSunAt(0.3f, 0.4f, 0.2f);
    settings.planet.Spherical = true;
    const Rendering::SkyViewLutDigestState& surface = sky.GetRenderer().SkyViewLutState(Rendering::SkyViewLut::Surface);
    IblBakeFrames frames(f);
    StandOnSphere(f, settings, 0.0f, kGround);
    ASSERT_TRUE(frames.Settle()) << "the bake over raised ground at the pole did not settle";
    ASSERT_EQ(LightingLut(f), Rendering::SkyViewLut::Surface) << "the raised ground does not light from the surface LUT";
    const Mathematics::Vector3 poleUp = surface.HeldEyeUp();
    StandOnSphere(f, settings, 0.0f, 0.0f);
    ASSERT_TRUE(frames.Settle()) << "the bake over sea-level ground did not settle";
    StandOnSphere(f, settings, kDegrees, 0.0f);
    ASSERT_TRUE(frames.Settle()) << "the bake after the move did not settle";
    ASSERT_EQ(LightingLut(f), Rendering::SkyViewLut::Camera) << "sea-level ground does not light from the camera's LUT";
    for (uint32_t i = 0; i < ImageBasedLightingFeature::kIblRebakeIntervalFrames; ++i)
        frames.Step();

    StandOnSphere(f, settings, kDegrees + kCutDegrees, kGround);
    const uint64_t bakesBefore = frames.Ibl.GetBakeCount();
    for (uint32_t i = 0; i < 3u * ImageBasedLightingFeature::kIblRebakeIntervalFrames; ++i)
    {
        const uint64_t bakes = frames.Ibl.GetBakeCount();
        frames.Declare();
        const Mathematics::Vector3 declaredUp = frames.Ibl.GetSkyBakeEyeUp();
        const float declaredAltitude = frames.Ibl.GetSkyBakeEyeAltitude();
        frames.Execute();
        if (frames.Ibl.GetBakeCount() == bakes)
            continue;
        const Rendering::SkyViewLutDigestState& baked = sky.GetRenderer().SkyViewLutState(LightingLut(f));
        const Mathematics::Vector3& published = frames.Ibl.GetSkyBakeEyeUp();
        const Mathematics::Vector3& held = baked.HeldEyeUp();
        EXPECT_TRUE(published.x == held.x && published.y == held.y && published.z == held.z)
            << "frame " << i << ": the cubes publish another up than the LUT they baked from";
        EXPECT_FLOAT_EQ(frames.Ibl.GetSkyBakeEyeAltitude(), baked.HeldEyeAltitude()) << "frame " << i;
        EXPECT_TRUE(declaredUp.x == held.x && declaredUp.y == held.y && declaredUp.z == held.z)
            << "frame " << i << ": the environment block of the bake's frame carries the previous bake's up";
        EXPECT_FLOAT_EQ(declaredAltitude, baked.HeldEyeAltitude())
            << "frame " << i << ": the environment block of the bake's frame carries the previous bake's height";
    }
    ASSERT_EQ(LightingLut(f), Rendering::SkyViewLut::Surface) << "the raised ground does not light from the surface LUT";
    ASSERT_LT(Mathematics::Vector3::Dot(surface.HeldEyeUp(), poleUp), std::cos(Mathematics::ToRadians(1.0f)))
        << "the surface LUT's eye did not move; the check is void";
    EXPECT_EQ(frames.Ibl.GetBakeCount() - bakesBefore, 1u)
        << "the cubes baked for the surface LUT's old eye and baked again";
    EXPECT_TRUE(frames.Settled()) << "the cubes do not hold the surface LUT's sky";
    f.Down();
}

// A sky-view LUT pass that is declared and does not record (its pipeline is missing, as after a shader
// compile error) leaves the cubes baked from a LUT the frame did not write. Once the LUT records, the next
// bake the throttle allows runs, and then a still sky bakes no more.
TEST(RenderPipelineDeclareTests, CubesBakedFromASkyViewLutThatDidNotRecordBakeAgainOnceItRecords)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    Rendering::SkyRenderer& renderer = sky.GetRenderer();
    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f), Rendering::SkySunState{});
    f.PlaceEye(3.0f);
    IblBakeFrames frames(f);
    ASSERT_TRUE(frames.Settle()) << "the first bake did not settle";
    for (uint32_t i = 0; i < ImageBasedLightingFeature::kIblRebakeIntervalFrames; ++i)
        frames.Step();
    ASSERT_EQ(LightingLut(f), Rendering::SkyViewLut::Camera) << "the eye at 3 m does not light from the camera's LUT";
    const Rendering::SkyViewLutDigestState& camera = renderer.SkyViewLutState(Rendering::SkyViewLut::Camera);
    const uint64_t stillLut = camera.ComputedDigest();

    // An id no pipeline holds: the LUT pass finds no pipeline and returns before its dispatch.
    ComputePipelineId& pipeline = SkyRendererTestAccess::SkyViewLutPipeline(renderer);
    const ComputePipelineId shipped = pipeline;
    ASSERT_TRUE(shipped.IsValid()) << "the LUT has no pipeline yet; the check is void";
    sky.SetSettings(SkyWithSunAt(0.6f, 0.8f, 0.0f), Rendering::SkySunState{});
    const uint64_t bakesBefore = frames.Ibl.GetBakeCount();
    pipeline = ComputePipelineId{std::numeric_limits<uint32_t>::max()};
    frames.Step();
    pipeline = shipped;
    ASSERT_EQ(camera.ComputedDigest(), stillLut) << "the LUT recorded without its pipeline; the check is void";
    // The spread bake captured its faces in that frame. It publishes in the frame after its last step.
    for (uint32_t i = 1; i <= SkyEnvironmentSource::kSpreadBakeFrames; ++i)
        frames.Step();
    ASSERT_EQ(frames.Ibl.GetBakeCount(), bakesBefore + 1u)
        << "the bake that began in the frame the LUT did not record did not land; the check is void";

    bool rebaked = false;
    for (uint32_t i = 0; i < IblBakeFrames::kMaxSettleFrames && !(rebaked && frames.Settled()); ++i)
    {
        frames.Step();
        rebaked = frames.Ibl.GetBakeCount() > bakesBefore + 1u;
    }
    ASSERT_NE(camera.ComputedDigest(), stillLut) << "the LUT did not record once its pipeline came back";
    ASSERT_TRUE(rebaked) << "the cubes keep the sky of a LUT the frame did not write";
    EXPECT_TRUE(frames.Settled()) << "the cubes do not hold the sky of the LUT that recorded";

    const uint64_t settledBakes = frames.Ibl.GetBakeCount();
    for (uint32_t i = 0; i < 2u * ImageBasedLightingFeature::kIblRebakeIntervalFrames; ++i)
        frames.Step();
    EXPECT_EQ(frames.Ibl.GetBakeCount(), settledBakes) << "a still sky over a LUT that records bakes again";
    f.Down();
}

// A ground that climbs 600 m in steps of 5 m, one step per frame at 60 frames a second (300 m/s), walks the surface
// LUT after the cubes: the LUT bakes no more often than the cubes (and once more at the end), no move is larger than
// kSkyLightingBakeMaxStepMeters, and the bake height trails a ground faster than kSkyLightingBakeMetersPerSecond.
// Records the two counts and the gap at the top.
TEST(RenderPipelineDeclareTests, AGroundClimbOf600MetersWalksTheLightingAfterTheCubes)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    const Rendering::SkyViewLutDigestState& surface = sky.GetRenderer().SkyViewLutState(Rendering::SkyViewLut::Surface);
    constexpr float kStartMeters = 1600.0f;
    constexpr float kClimbStepMeters = 5.0f;
    constexpr int kClimbFrames = 120;
    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f, kStartMeters), Rendering::SkySunState{});
    f.PlaceEye(100.0e3f);
    IblBakeFrames frames(f);
    ASSERT_TRUE(frames.Settle()) << "the bake at the start of the climb did not settle";
    uint64_t lastDigest = surface.ComputedDigest();
    float lastHeight = sky.GetRenderer().LightingBakeEyeAltitude();
    const uint64_t startCubeBakes = frames.Ibl.GetBakeCount();
    uint32_t surfaceBakes = 0;
    for (int stepIndex = 1; stepIndex <= kClimbFrames; ++stepIndex)
    {
        const float ground = kStartMeters + kClimbStepMeters * static_cast<float>(stepIndex);
        sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f, ground), Rendering::SkySunState{});
        frames.Step();
        if (surface.ComputedDigest() == lastDigest)
            continue;
        ++surfaceBakes;
        lastDigest = surface.ComputedDigest();
        const float height = sky.GetRenderer().LightingBakeEyeAltitude();
        EXPECT_LE(height - lastHeight, Rendering::kSkyLightingBakeMaxStepMeters)
            << "frame " << stepIndex << ": the surface LUT moved by more than one step";
        lastHeight = height;
    }
    const uint64_t cubeBakes = frames.Ibl.GetBakeCount() - startCubeBakes;
    const float topGround = kStartMeters + kClimbStepMeters * static_cast<float>(kClimbFrames);
    RecordProperty("ClimbSurfaceLutBakes", std::to_string(surfaceBakes));
    RecordProperty("ClimbCubeBakes", std::to_string(cubeBakes));
    RecordProperty("ClimbBakeHeightGapAtTopMeters", std::to_string(topGround - lastHeight));
    EXPECT_GE(cubeBakes, 1u) << "the climb never rebaked the cubes";
    EXPECT_LE(static_cast<uint64_t>(surfaceBakes), cubeBakes + 1u)
        << "the surface LUT moved again before the cubes baked its last height";
    f.Down();
}

// A table write whose dispatch never ran (its pass returned before the dispatch) is never read as the
// table: the landed table stays the one the finished dispatch wrote.
TEST(RenderPipelineDeclareTests, ATableWriteWhoseDispatchNeverRanIsNotReadAsTheTable)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    Rendering::SkySettings settings{};
    settings.planet.Spherical = true;
    sky.SetSettings(settings, Rendering::SkySunState{});
    f.PlaceEye(3.0f);
    Rendering::SkyRenderer& renderer = sky.GetRenderer();
    SkyWindow window(f);
    uint64_t frameIndex = 0;
    for (; frameIndex < 8u && renderer.LandedSkyIrradianceTable() == nullptr; ++frameIndex)
    {
        window.Declare(f, frameIndex);
        window.Execute(f);
    }
    ASSERT_NE(renderer.LandedSkyIrradianceTable(), nullptr) << "the table did not land in 8 frames";
    const Rendering::SkyIrradianceTable landed = *renderer.LandedSkyIrradianceTable();
    ASSERT_GT(landed[Rendering::kSkyIrradianceTableEntries - 1u].g, 0.0f) << "the landed table is dark; the check is void";

    window.Declare(f, frameIndex++);
    ASSERT_TRUE(renderer.BeginSkyIrradianceTableWrite(window.Frame, SkyRendererTestAccess::TableDigest(renderer))
                    .IsValid());
    window.Execute(f);
    for (uint32_t i = 0; i < 4u; ++i)
    {
        window.Declare(f, frameIndex++);
        window.Execute(f);
    }
    ASSERT_NE(renderer.LandedSkyIrradianceTable(), nullptr) << "the landed table was dropped";
    for (uint32_t i = 0; i < Rendering::kSkyIrradianceTableCells; ++i)
        EXPECT_EQ(renderer.LandedSkyIrradianceTable()->at(i).g, landed[i].g)
            << "cell " << i << " was read from a slot no dispatch wrote";
    f.Down();
}

// A sky that leaves the atmosphere for a gradient or an HDRI backdrop after a climb bakes from the
// camera's LUT again: no stale surface choice outlives the frames that wrote the surface LUT.
TEST(RenderPipelineDeclareTests, AGradientBackdropAfterAClimbLightsFromTheCameraSkyViewLut)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    SettleIblAtEyeHeight(f, 100.0e3f);
    ASSERT_EQ(LightingLut(f), Rendering::SkyViewLut::Surface) << "the bake at 100 km does not use the surface LUT";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    Rendering::SkySettings settings = sky.GetSettings();
    settings.skyMode = static_cast<uint32_t>(Components::SkyMode::Gradient);
    sky.SetSettings(settings, Rendering::SkySunState{});
    DeclareFrame(f);
    EXPECT_EQ(LightingLut(f), Rendering::SkyViewLut::Camera) << "the gradient sky kept the surface LUT's choice";
    f.Down();
}

namespace
{
// Declares the sky pass for `frames` frames with the eye climbing 1 m per frame, and records how many
// times the sky irradiance table was dispatched and on which frame the sky-light scale first came on.
struct SkyLightTableRun
{
    uint32_t Dispatches = 0;
    int32_t FirstScaledFrame = -1;
    bool ScaleWentOff = false;
    EnvironmentSkyLightScale LastScale{};
    // The view's world pass keywords on the first frame and the last (ReadWorldPassViewState, composed).
    MaterialKeyword FirstWorldKeywords = MaterialKeyword::None;
    MaterialKeyword LastWorldKeywords = MaterialKeyword::None;
};

SkyLightTableRun RunSkyLightTable(SkyBackdropFixture& f, bool spherical, bool heightCorrection, uint32_t frames)
{
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    Rendering::SkySettings settings{};
    settings.planet.Spherical = spherical;
    settings.iblHeightCorrection = heightCorrection;
    sky.SetSettings(settings, Rendering::SkySunState{});
    auto& ibl = f.Rs->EnsureFeature<ImageBasedLightingFeature>();
    ibl.SetEnvironmentSource(std::make_unique<SkyEnvironmentSource>(*f.Rs));
    const IEnvironmentSource& source = *ibl.GetEnvironmentSource();
    constexpr MaterialKeyword kWorldPass =
        MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows | MaterialKeyword::IBL;

    RenderPipelineInstance instance(*f.Rs, f.Registry);
    instance.SetBlueprint(f.Blueprint());
    RenderGraph::RGResourcePool persistent(f.Device);
    RenderGraph::RGTransientPool transient(f.Device);
    RenderGraph::RGUploadRing ring(f.Device, 2, 262144);
    RenderGraph::RGFrame frame(f.Device, &persistent, &transient, &ring);
    SkyLightTableRun run;
    for (uint32_t i = 0; i < frames; ++i)
    {
        f.PlaceEye(3.0f + static_cast<float>(i));
        frame.BeginFrame(i);
        const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
            "SB.Color", ViewTargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget |
                                                                                          TextureUsage::ShaderResource)));
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "SB.Depth", ViewTargetDesc(TextureFormat::D32_FLOAT, static_cast<uint32_t>(TextureUsage::DepthStencil |
                                                                                        TextureUsage::ShaderResource)));
        f.Rs->BeginWorldDrawFrame();
        f.Rs->BuildWorldBatchKeys();
        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{f.View, color, depth, {}}};
        const std::vector<Rendering::ViewDesc> views(f.Rs->Views().GetViews().begin(),
                                                     f.Rs->Views().GetViews().end());
        instance.Declare(frame, targets, views);
        run.LastScale = source.SkyLightScale();
        run.LastWorldKeywords = Rendering::ComposeWorldPassViewKeywords(
            kWorldPass, Nodes::ReadWorldPassViewState(*f.Rs, views.front(), kWorldPass,
                                                      {.HeightFogParams = false, .Gtao = false}));
        if (i == 0)
            run.FirstWorldKeywords = run.LastWorldKeywords;
        const bool scaled = run.LastScale.PlanetRadius > 0.0f;
        if (scaled && run.FirstScaledFrame < 0)
            run.FirstScaledFrame = static_cast<int32_t>(i);
        if (!scaled && run.FirstScaledFrame >= 0)
            run.ScaleWentOff = true;
        frame.MarkOutput(color);
        frame.Execute();
        sky.OnFrameSubmittedRG(frame, frame.SubmissionToken());
        f.Device->WaitForIdle();
    }
    run.Dispatches = SkyRendererTestAccess::TableDispatchCount(sky.GetRenderer());
    return run;
}
} // namespace

// The sky irradiance table depends on the atmosphere alone: on a sphere and on a flat planet by height, 100 frames
// dispatch it once and the scale waits for its reading. Then a flat world pass draws with SkyLightFlatHeight and a
// sphere's never does; a sphere's view takes its variant by the view rule (SkyLightViewRuleTests).
TEST(RenderPipelineDeclareTests, SpheresAndHeightCorrectedFlatPlanetsComputeTheSkyIrradianceTableOnce)
{
    constexpr uint32_t kFrames = 100u;
    for (const bool spherical : {true, false})
    {
        SkyBackdropFixture f;
        if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
            GTEST_SKIP() << "No Vulkan device available";
        const SkyLightTableRun run = RunSkyLightTable(f, spherical, !spherical, kFrames);
        const char* planet = spherical ? "spherical" : "flat";
        EXPECT_EQ(run.Dispatches, 1u) << planet;
        const auto& renderer = f.Rs->EnsureFeature<SkyRenderFeature>().GetRenderer();
        EXPECT_TRUE(SkyRendererTestAccess::HasTableReadback(renderer)) << planet;
        EXPECT_GT(run.FirstScaledFrame, 0) << planet << ": the scale must wait for the table's reading";
        EXPECT_FALSE(run.ScaleWentOff) << planet;
        EXPECT_EQ(run.LastScale.Flat, !spherical) << planet;
        EXPECT_FALSE(HasKeyword(run.FirstWorldKeywords, MaterialKeyword::SkyLightSphere)) << planet;
        EXPECT_FALSE(HasKeyword(run.FirstWorldKeywords, MaterialKeyword::SkyLightFlatHeight)) << planet;
        if (!spherical)
            EXPECT_FALSE(HasKeyword(run.LastWorldKeywords, MaterialKeyword::SkyLightSphere)) << planet;
        EXPECT_EQ(HasKeyword(run.LastWorldKeywords, MaterialKeyword::SkyLightFlatHeight), !spherical) << planet;
        if (!spherical)
            EXPECT_EQ(run.LastScale.SeaLevelY, 0.0f) << "the flat planet's sea level";
        f.Down();
    }
}

// A flat planet without height correction reads the cubes directly and needs no table readback.
TEST(RenderPipelineDeclareTests, AFlatPlanetWithoutTheHeightCorrectionReadsTheCubesAsTheyBaked)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    const SkyLightTableRun run = RunSkyLightTable(f, false, false, 100u);
    EXPECT_EQ(run.Dispatches, 0u);
    const auto& renderer = f.Rs->EnsureFeature<SkyRenderFeature>().GetRenderer();
    EXPECT_FALSE(SkyRendererTestAccess::HasTableReadback(renderer));
    EXPECT_EQ(renderer.LandedSkyIrradianceTable(), nullptr);
    EXPECT_EQ(run.FirstScaledFrame, -1) << "a frame gave the flat planet's block a table";
    EXPECT_EQ(run.LastScale.PlanetRadius, 0.0f);
    EXPECT_FALSE(HasKeyword(run.LastWorldKeywords, MaterialKeyword::SkyLightSphere));
    EXPECT_FALSE(HasKeyword(run.LastWorldKeywords, MaterialKeyword::SkyLightFlatHeight));
    f.Down();
}

namespace
{
template <typename T>
T ReadGpuBuffer(IDevice* device, BufferHandle src, size_t srcOffset = 0)
{
    T out{};
    const BufferHandle readback = device->CreateReadbackBuffer(sizeof(T), "SkyBackdropDeclare.Readback");
    EXPECT_TRUE(readback.IsValid());
    if (!readback.IsValid())
        return out;
    auto cmd = device->CreateCommandList(IDevice::QueueType::Graphics);
    cmd->Begin();
    cmd->CopyBuffer(src, readback, sizeof(T), srcOffset, 0);
    cmd->End();
    device->ExecuteCommandLists({cmd.get()});
    device->WaitForIdle();
    if (void* mapped = device->MapBuffer(readback))
    {
        std::memcpy(&out, mapped, sizeof(T));
        device->UnmapBuffer(readback);
    }
    device->DestroyBuffer(readback);
    return out;
}

// The physical Sky_Horizon_Mean that the declared frame imports from its window's pool.
BufferHandle SkyHorizonMeanOf(const RenderGraph::RGFrame& frame)
{
    const RenderGraph::RGBuffer mean = frame.FindBuffer("Sky_Horizon_Mean");
    return mean.IsValid() ? frame.PhysicalBuffer(mean) : BufferHandle{};
}
} // namespace

// The sky horizon ring mean computes once when the backdrop changes (physical sky or HDRI),
// skips on steady frames and when no view uses Sky Horizon fog, holds the computed mean in the
// first frame's fog block, and patches HeightFogParams bytes 244..255 while preserving bytes
// 0..243 and 256..383 with a UniformRead edge on consumers.
TEST(RenderPipelineDeclareTests, SkyHorizonMeanComputesOncePerSkyChangeAndPatchesHeightFogParams)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();

    // Non-zero render origin sector populates noiseOriginCell/Fraction in bytes 256..351 so the
    // readback check proves both disjoint uploaded slices survive the per-view copy intact.
    f.PlaceEyeAt(Mathematics::Vector3(5000.0f, 3.0f, 3000.0f));
    SkyWindow window(f);
    uint64_t frameIndex = 0;

    // Frame 1: physical sky bakes LUT and computes horizon mean once, patching HeightFogParams.
    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f), Rendering::SkySunState{});
    HeightFogParamsUBO expectedUploaded{};
    Nodes::HeightFogParamsUploadNode::Build(*f.Rs, f.View, f.Rs->GetEffectivePostProcessSettings(f.View, 0),
                                            f.Rs->Views().FindCameraData(f.Camera), expectedUploaded);
    ASSERT_GT(expectedUploaded.intensity, 0.0f);
    ASSERT_FLOAT_EQ(expectedUploaded.skyHorizonMeanR, 0.0f);
    ASSERT_FLOAT_EQ(expectedUploaded.skyHorizonMeanG, 0.0f);
    ASSERT_FLOAT_EQ(expectedUploaded.skyHorizonMeanB, 0.0f);
    ASSERT_TRUE(expectedUploaded.noiseOriginCell[0][0] != 0.0f || expectedUploaded.noiseOriginFraction[0][0] != 0.0f)
        << "tail bytes 256..383 must carry non-zero render-origin state for the copy check";

    window.Declare(f, frameIndex++);
    bool skyReadsPatchedFogUniform = false;
    {
        const RenderGraph::RGGraph& graph = window.Frame.Graph();
        for (const RenderGraph::RGAccessRecord& access : graph.Accesses())
        {
            const char* passName = graph.PassName(access.Pass);
            const char* resourceName = graph.ResourceName(access.Resource);
            if (passName && resourceName && std::string_view(passName).find(".Sky.View") != std::string_view::npos &&
                std::string_view(resourceName).starts_with("HeightFogParams.SkyMean.View") &&
                access.Access == RenderGraph::RGAccess::UniformRead && !graph.IsCulled(access.Pass))
                skyReadsPatchedFogUniform = true;
        }
    }
    const PipelineFrameResources* frameResources = window.Instance.FrameResourcesFor(&window.Frame);
    ASSERT_NE(frameResources, nullptr);
    const auto publishedIt =
        frameResources->Buffers.find(PipelineFrameResources::Key{f.View, Names::Res::HeightFogParams});
    ASSERT_NE(publishedIt, frameResources->Buffers.end());
    const PipelineBufferBindingRG publishedFog = publishedIt->second;
    ASSERT_TRUE(publishedFog.IsValid());
    ASSERT_EQ(publishedFog.Size, sizeof(HeightFogParamsUBO));
    const BufferHandle meanPhysical = SkyHorizonMeanOf(window.Frame);
    ASSERT_TRUE(meanPhysical.IsValid());

    window.Execute(f);
    EXPECT_TRUE(skyReadsPatchedFogUniform) << "Sky pass must read patched HeightFogParams with UniformRead";
    EXPECT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 1u);

    // Read back both Sky_Horizon_Mean and the view's published HeightFogParams buffer.
    const Mathematics::Vector4 gpuMean = ReadGpuBuffer<Mathematics::Vector4>(f.Device, meanPhysical);
    ASSERT_GT(gpuMean.x, 0.0f) << "computed physical sky horizon mean R must be positive";
    ASSERT_GT(gpuMean.y, 0.0f) << "computed physical sky horizon mean G must be positive";
    ASSERT_GT(gpuMean.z, 0.0f) << "computed physical sky horizon mean B must be positive";

    const auto patchedBytes = ReadGpuBuffer<std::array<uint8_t, sizeof(HeightFogParamsUBO)>>(
        f.Device, publishedFog.Buffer, publishedFog.Offset);
    std::array<uint8_t, sizeof(HeightFogParamsUBO)> expectedBytes{};
    std::memcpy(expectedBytes.data(), &expectedUploaded, sizeof(HeightFogParamsUBO));

    constexpr size_t kMeanOffset = offsetof(HeightFogParamsUBO, skyHorizonMeanR);
    constexpr size_t kMeanBytes = 3u * sizeof(float);
    constexpr size_t kTailOffset = kMeanOffset + kMeanBytes;
    constexpr size_t kTailBytes = sizeof(HeightFogParamsUBO) - kTailOffset;
    static_assert(kMeanOffset == 244u && kTailOffset == 256u && kTailBytes == 128u);

    HeightFogParamsUBO patchedUbo{};
    std::memcpy(&patchedUbo, patchedBytes.data(), sizeof(HeightFogParamsUBO));
    EXPECT_EQ(std::memcmp(patchedBytes.data(), expectedBytes.data(), kMeanOffset), 0)
        << "bytes 0..243 of published HeightFogParams must equal the uploaded UBO";
    EXPECT_FLOAT_EQ(patchedUbo.skyHorizonMeanR, gpuMean.x);
    EXPECT_FLOAT_EQ(patchedUbo.skyHorizonMeanG, gpuMean.y);
    EXPECT_FLOAT_EQ(patchedUbo.skyHorizonMeanB, gpuMean.z);
    EXPECT_EQ(std::memcmp(patchedBytes.data() + kMeanOffset, &gpuMean, kMeanBytes), 0)
        << "bytes 244..255 of published HeightFogParams must equal Sky_Horizon_Mean";
    EXPECT_EQ(std::memcmp(patchedBytes.data() + kTailOffset, expectedBytes.data() + kTailOffset, kTailBytes), 0)
        << "bytes 256..383 of published HeightFogParams must equal the uploaded UBO";

    // Frame 2: steady sky skips horizon mean compute.
    window.Declare(f, frameIndex++);
    window.Execute(f);
    EXPECT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 1u);

    // Frame 3: moving the sun updates the LUT and dispatches horizon mean once more.
    sky.SetSettings(SkyWithSunAt(0.6f, 0.8f, 0.0f), Rendering::SkySunState{});
    window.Declare(f, frameIndex++);
    window.Execute(f);
    EXPECT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 2u);

    // Frame 4 & 5: HDRI skybox computes horizon mean once and caches across steady frames.
    TextureDesc hdriDesc{};
    hdriDesc.width = 64;
    hdriDesc.height = 32;
    hdriDesc.depth = 1;
    hdriDesc.mipLevels = 1;
    hdriDesc.arrayLayers = 1;
    hdriDesc.sampleCount = 1;
    hdriDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    hdriDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    hdriDesc.debugName = "SkyBackdropDeclare.Hdri";
    const TextureHandle hdriTex = f.Device->CreateTexture(hdriDesc);
    ASSERT_TRUE(hdriTex.IsValid());
    {
        auto cl = f.Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(hdriTex, ResourceState::Undefined,
                                                          ResourceState::ShaderResource));
        cl->End();
        f.Device->ExecuteCommandLists({cl.get()});
        f.Device->WaitForIdle();
    }
    Rendering::SkySettings hdriSettings{};
    hdriSettings.environmentTexture = hdriTex;
    hdriSettings.hdriIntensity = 1.0f;
    sky.SetSettings(hdriSettings, Rendering::SkySunState{});
    window.Declare(f, frameIndex++);
    window.Execute(f);
    EXPECT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 3u);

    window.Declare(f, frameIndex++);
    window.Execute(f);
    EXPECT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 3u);

    // Frame 6: FixedColor fog skips horizon mean compute even when the sky changes.
    PostProcessSettings fixedPost{};
    fixedPost.HeightFogIntensity = 1.0f;
    fixedPost.HeightFogDensity = 0.5f;
    fixedPost.HeightFogColorMode = static_cast<int32>(Components::HeightFogColorMode::FixedColor);
    f.Rs->Views().SetViewPostProcessOverride(f.View, fixedPost);
    sky.SetSettings(SkyWithSunAt(0.0f, 0.5f, 0.866f), Rendering::SkySunState{});
    window.Declare(f, frameIndex++);
    window.Execute(f);
    EXPECT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 3u);

    // Frame 7: returning to SkyHorizon fog computes the pending sky change once.
    PostProcessSettings skyHorizonPost = fixedPost;
    skyHorizonPost.HeightFogColorMode = static_cast<int32>(Components::HeightFogColorMode::SkyHorizon);
    f.Rs->Views().SetViewPostProcessOverride(f.View, skyHorizonPost);
    window.Declare(f, frameIndex++);
    window.Execute(f);
    EXPECT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 4u);

    f.Device->DestroyTexture(hdriTex);
    f.Down();
}

namespace
{
// True when the declared frame holds the sky node's horizon ring mean writer.
bool DeclaresHorizonMeanWriter(const RenderGraph::RGFrame& frame)
{
    const RenderGraph::RGGraph& graph = frame.Graph();
    for (RenderGraph::RGPassId pass = 0; pass < graph.PassCount(); ++pass)
        if (std::string_view(graph.PassName(pass)).ends_with(".Sky.HorizonMean"))
            return true;
    return false;
}

// The index of the first declared pass whose name ends with `suffix`, or the pass count.
RenderGraph::RGPassId PassEndingWith(const RenderGraph::RGFrame& frame, std::string_view suffix)
{
    const RenderGraph::RGGraph& graph = frame.Graph();
    for (RenderGraph::RGPassId pass = 0; pass < graph.PassCount(); ++pass)
        if (std::string_view(graph.PassName(pass)).ends_with(suffix))
            return pass;
    return static_cast<RenderGraph::RGPassId>(graph.PassCount());
}

// The fog block that the declared frame publishes for `view`.
PipelineBufferBindingRG PublishedFogOf(SkyWindow& window, Rendering::ViewId view)
{
    const PipelineFrameResources* resources = window.Instance.FrameResourcesFor(&window.Frame);
    if (!resources)
        return {};
    const auto it = resources->Buffers.find(PipelineFrameResources::Key{view, Names::Res::HeightFogParams});
    return it != resources->Buffers.end() ? it->second : PipelineBufferBindingRG{};
}

// Bytes 244..255 of an executed fog block: the sky horizon mean that the per-view copy wrote.
Mathematics::Vector3 MeanInFogBlock(IDevice* device, const PipelineBufferBindingRG& fog)
{
    const auto bytes = ReadGpuBuffer<std::array<uint8_t, sizeof(HeightFogParamsUBO)>>(device, fog.Buffer, fog.Offset);
    HeightFogParamsUBO block{};
    std::memcpy(&block, bytes.data(), sizeof(block));
    return Mathematics::Vector3(block.skyHorizonMeanR, block.skyHorizonMeanG, block.skyHorizonMeanB);
}

// A per-view node that reads the mean for a second view as the ocean's planar mirror does.
struct MirrorMeanReaderNode final : IRenderPipelineNode
{
    static Rendering::ViewId s_Mirror;

    const char* GetTypeName() const override { return "MirrorMeanReader"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override
    {
        Nodes::SkyRenderNode::PatchHeightFogParamsWithSkyHorizonMean(d, s_Mirror,
                                                                     d.ResolveBuffer(Names::Res::HeightFogParams));
    }
};
Rendering::ViewId MirrorMeanReaderNode::s_Mirror = 0;
} // namespace

// A changed atmosphere must hide both an unread dispatch and a landed table when the next reader arrives.
TEST(RenderPipelineDeclareTests, TheFirstSkyLightReaderWaitsForTheCurrentAtmosphere)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    const auto& renderer = sky.GetRenderer();
    SkyEnvironmentSource source(*f.Rs);
    auto settings = SkyWithSunAt(0.0f, 1.0f, 0.2f);
    SkyWindow window(f);
    uint64_t frame = 0;
    sky.SetSettings(settings, Rendering::SkySunState{});
    window.Declare(f, frame++);
    window.Execute(f);
    EXPECT_EQ(SkyRendererTestAccess::TableDispatchCount(renderer), 0u);

    settings.iblHeightCorrection = true;
    sky.SetSettings(settings, Rendering::SkySunState{});
    window.Declare(f, frame++);
    EXPECT_EQ(source.SkyLightScale().PlanetRadius, 0.0f);
    EXPECT_LT(PassEndingWith(window.Frame, ".Sky.SkyIrradianceTable"), window.Frame.Graph().PassCount());
    EXPECT_EQ(PassEndingWith(window.Frame, ".Sky.MultiscatterLUT"), window.Frame.Graph().PassCount());
    window.Execute(f);
    EXPECT_EQ(SkyRendererTestAccess::TableDispatchCount(renderer), 1u);

    // The first switch leaves the dispatch waiting for its poll. The second leaves a landed table.
    for (const bool spherical : {false, true})
    {
        SCOPED_TRACE(spherical);
        const uint32_t dispatches = SkyRendererTestAccess::TableDispatchCount(renderer);
        settings.iblHeightCorrection = false;
        if (spherical)
            settings.planet.AtmosphereHeight *= 0.9f;
        else
            settings.groundAlbedo.g = 0.65f;
        sky.SetSettings(settings, Rendering::SkySunState{});
        window.Declare(f, frame++);
        const auto count = window.Frame.Graph().PassCount();
        EXPECT_LT(PassEndingWith(window.Frame, ".Sky.MultiscatterLUT"), count);
        EXPECT_EQ(PassEndingWith(window.Frame, ".Sky.SkyIrradianceTable"), count);
        window.Execute(f);
        EXPECT_EQ(SkyRendererTestAccess::TableDispatchCount(renderer), dispatches);

        settings.planet.Spherical = spherical;
        settings.iblHeightCorrection = !spherical;
        sky.SetSettings(settings, Rendering::SkySunState{});
        EXPECT_EQ(source.SkyLightScale().PlanetRadius, 0.0f);
        window.Declare(f, frame++);
        EXPECT_EQ(source.SkyLightScale().PlanetRadius, 0.0f);
        EXPECT_LT(PassEndingWith(window.Frame, ".Sky.SkyIrradianceTable"), window.Frame.Graph().PassCount());
        window.Execute(f);
        EXPECT_EQ(SkyRendererTestAccess::TableDispatchCount(renderer), dispatches + 1u);
        for (uint32_t i = 0; i < 8u && !renderer.LandedSkyIrradianceTable(); ++i)
        {
            window.Declare(f, frame++);
            window.Execute(f);
        }
        ASSERT_GT(source.SkyLightScale().PlanetRadius, 0.0f);
        EXPECT_EQ(source.SkyLightScale().Flat, !spherical);
        EXPECT_EQ(SkyRendererTestAccess::TableDispatchCount(renderer), dispatches + 1u);
    }

    // The spherical view queries its ground before declaration. An idle frame can receive the new reading.
    for (const bool pending : {false, true})
    {
        SCOPED_TRACE(pending);
        if (pending)
        {
            settings.groundAlbedo.r = 0.55f;
            sky.SetSettings(settings, Rendering::SkySunState{});
            EXPECT_EQ(source.SkyLightScale().PlanetRadius, 0.0f);
            window.Declare(f, frame++);
            window.Execute(f);
        }
        settings.planet.Spherical = false;
        sky.SetSettings(settings, Rendering::SkySunState{});
        window.Declare(f, frame++);
        window.Execute(f);
        settings.planet.Spherical = true;
        sky.SetSettings(settings, Rendering::SkySunState{});
        EXPECT_GT(source.SkyLightScale().PlanetRadius, 0.0f);
    }
    f.Down();
}

// The multiscatter and irradiance tables cover all sun angles. The sky view follows the actual lights.
TEST(RenderPipelineDeclareTests, MovingSkyLightsReuseBothAtmosphereTablesUntilTheGroundOrAirChanges)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    auto settings = SkyWithSunAt(0.0f, 1.0f, 0.2f);
    settings.iblHeightCorrection = true;
    SkyWindow window(f);
    uint64_t frame = 0;
    auto check = [&](bool tables, bool view) {
        SCOPED_TRACE(frame);
        sky.SetSettings(settings, Rendering::SkySunState{});
        window.Declare(f, frame++);
        const auto count = window.Frame.Graph().PassCount();
        EXPECT_EQ(PassEndingWith(window.Frame, ".Sky.MultiscatterLUT") < count, tables);
        EXPECT_EQ(PassEndingWith(window.Frame, ".Sky.SkyIrradianceTable") < count, tables);
        EXPECT_EQ(PassEndingWith(window.Frame, ".Sky.SkyViewLUT") < count, view);
        window.Execute(f);
    };
    check(true, true);
    check(false, false);
    settings.scatteringSunDir = Mathematics::Vector3(1.0f, 0.0f, 0.0f);
    settings.sunSourceIntensity *= 0.5f;
    check(false, true);
    settings.showMoonDisk = true;
    settings.moonDirWS = Mathematics::Vector3(0.0f, 1.0f, 0.0f);
    settings.moonIntensity = 0.1f;
    check(false, true);
    settings.groundBrightness += 0.1f;
    check(false, true);
    settings.groundAlbedo.r = 0.44f;
    check(true, true);
    settings.planet.AtmosphereHeight *= 0.9f;
    check(true, true);
    check(false, false);
    f.Down();
}

// A window's pool drops the mean after the pool's age limit without an import. When Sky Horizon fog
// returns under the same sky, the sky node writes the mean again, and the fog block holds it.
TEST(RenderPipelineDeclareTests, ASkyHorizonMeanThatThePoolMadeAgainIsComputedUnderTheSameSky)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f), Rendering::SkySunState{});
    const PostProcessSettings skyHorizonPost = f.Rs->GetEffectivePostProcessSettings(f.View, 0);
    SkyWindow window(f);
    uint64_t frameIndex = 0;
    window.Declare(f, frameIndex++);
    window.Execute(f);
    ASSERT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 1u);

    PostProcessSettings fixedPost = skyHorizonPost;
    fixedPost.HeightFogColorMode = static_cast<int32>(Components::HeightFogColorMode::FixedColor);
    f.Rs->Views().SetViewPostProcessOverride(f.View, fixedPost);
    for (uint64_t idle = 0; idle <= RenderGraph::RGFrame::kPersistentMaxIdleFrames + 1; ++idle)
    {
        window.Declare(f, frameIndex++);
        window.Execute(f);
    }
    ASSERT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 1u);

    f.Rs->Views().SetViewPostProcessOverride(f.View, skyHorizonPost);
    window.Declare(f, frameIndex++);
    EXPECT_TRUE(DeclaresHorizonMeanWriter(window.Frame)) << "the remade buffer holds no mean: the sky node writes it";
    const BufferHandle meanPhysical = SkyHorizonMeanOf(window.Frame);
    const PipelineBufferBindingRG fog = PublishedFogOf(window, f.View);
    ASSERT_TRUE(meanPhysical.IsValid());
    ASSERT_TRUE(fog.IsValid());
    window.Execute(f);
    EXPECT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 2u);

    const Mathematics::Vector4 mean = ReadGpuBuffer<Mathematics::Vector4>(f.Device, meanPhysical);
    EXPECT_GT(mean.x, 0.0f);
    const Mathematics::Vector3 inBlock = MeanInFogBlock(f.Device, fog);
    EXPECT_EQ(inBlock.x, mean.x);
    EXPECT_EQ(inBlock.y, mean.y);
    EXPECT_EQ(inBlock.z, mean.z);
    f.Down();
}

// A graph that lists a mean reader (the ocean's mirror) before the sky: the frame's first import of
// the fresh mean fills it with zeros ahead of the reader, the sky node still writes the mean after
// its LUT bake, and the reader's next frame holds the computed mean.
TEST(RenderPipelineDeclareTests, AMeanReaderListedBeforeTheSkyReadsZerosOnceThenTheMean)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(f.Registry.Register(
        "MirrorMeanReader", [] { return std::make_unique<MirrorMeanReaderNode>(); }, true));
    MirrorMeanReaderNode::s_Mirror = f.Rs->Views().AllocateView("SkyMeanMirror", f.Camera);
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f), Rendering::SkySunState{});

    SkyWindow window(f);
    RenderPipelineBlueprint blueprint = f.Blueprint();
    RenderPipelineBlueprint::Pass reader;
    reader.id = "MirrorReader";
    reader.type = "MirrorMeanReader";
    reader.enabled = true;
    reader.perView = true;
    reader.passJson = R"({"id":"MirrorReader","type":"MirrorMeanReader"})";
    const auto skyPass = std::ranges::find(blueprint.passes, std::string("Sky"), &RenderPipelineBlueprint::Pass::id);
    ASSERT_NE(skyPass, blueprint.passes.end());
    blueprint.passes.insert(skyPass, reader);
    window.Instance.SetBlueprint(blueprint);
    uint64_t frameIndex = 0;

    window.Declare(f, frameIndex++);
    const std::string mirrorCopy = ".HeightFogMean.View" + std::to_string(MirrorMeanReaderNode::s_Mirror);
    const RenderGraph::RGPassId fill = PassEndingWith(window.Frame, "ZeroInit.Sky_Horizon_Mean");
    const RenderGraph::RGPassId copy = PassEndingWith(window.Frame, mirrorCopy);
    const RenderGraph::RGPassId lutBake = PassEndingWith(window.Frame, ".Sky.SkyViewLUT");
    const RenderGraph::RGPassId writer = PassEndingWith(window.Frame, ".Sky.HorizonMean");
    const RenderGraph::RGPassId none = static_cast<RenderGraph::RGPassId>(window.Frame.Graph().PassCount());
    ASSERT_NE(fill, none) << "the fresh mean gets a zero fill";
    ASSERT_NE(copy, none);
    ASSERT_NE(lutBake, none);
    ASSERT_NE(writer, none) << "the sky node writes the mean in the fresh frame";
    EXPECT_LT(fill, copy) << "the zero fill comes before the reader listed first";
    EXPECT_LT(copy, lutBake);
    EXPECT_LT(lutBake, writer) << "the one writer follows this frame's LUT bake";
    const PipelineBufferBindingRG firstFog = PublishedFogOf(window, MirrorMeanReaderNode::s_Mirror);
    const BufferHandle meanPhysical = SkyHorizonMeanOf(window.Frame);
    ASSERT_TRUE(firstFog.IsValid());
    window.Execute(f);
    const Mathematics::Vector3 first = MeanInFogBlock(f.Device, firstFog);
    EXPECT_EQ(first.x, 0.0f);
    EXPECT_EQ(first.y, 0.0f);
    EXPECT_EQ(first.z, 0.0f);

    window.Declare(f, frameIndex++);
    EXPECT_FALSE(DeclaresHorizonMeanWriter(window.Frame)) << "the buffer holds this sky's mean";
    const PipelineBufferBindingRG nextFog = PublishedFogOf(window, MirrorMeanReaderNode::s_Mirror);
    ASSERT_TRUE(nextFog.IsValid());
    window.Execute(f);
    const Mathematics::Vector4 mean = ReadGpuBuffer<Mathematics::Vector4>(f.Device, meanPhysical);
    EXPECT_GT(mean.x, 0.0f);
    const Mathematics::Vector3 next = MeanInFogBlock(f.Device, nextFog);
    EXPECT_EQ(next.x, mean.x);
    EXPECT_EQ(next.y, mean.y);
    EXPECT_EQ(next.z, mean.z);
    f.Down();
}

// Two windows, each with its own pool, under one sky: after a sky change each window's next frame
// writes its own mean once, and each window's fog block holds the new mean.
TEST(RenderPipelineDeclareTests, EachWindowWritesItsOwnSkyHorizonMeanAfterASkyChange)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f), Rendering::SkySunState{});
    SkyWindow a(f);
    SkyWindow b(f);
    uint64_t frameIndex = 0;
    a.Declare(f, frameIndex++);
    a.Execute(f);
    b.Declare(f, frameIndex++);
    b.Execute(f);
    ASSERT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 2u)
        << "each window's pool holds its own mean";

    sky.SetSettings(SkyWithSunAt(0.6f, 0.8f, 0.0f), Rendering::SkySunState{});
    std::array<Mathematics::Vector4, 2> means{};
    std::array<Mathematics::Vector3, 2> inBlocks{};
    std::array<SkyWindow*, 2> windows{&a, &b};
    for (size_t index = 0; index < windows.size(); ++index)
    {
        SkyWindow& window = *windows[index];
        window.Declare(f, frameIndex++);
        EXPECT_TRUE(DeclaresHorizonMeanWriter(window.Frame)) << "window " << index << " writes the new sky's mean";
        const BufferHandle meanPhysical = SkyHorizonMeanOf(window.Frame);
        const PipelineBufferBindingRG fog = PublishedFogOf(window, f.View);
        ASSERT_TRUE(meanPhysical.IsValid());
        ASSERT_TRUE(fog.IsValid());
        window.Execute(f);
        means[index] = ReadGpuBuffer<Mathematics::Vector4>(f.Device, meanPhysical);
        inBlocks[index] = MeanInFogBlock(f.Device, fog);
    }
    EXPECT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(sky.GetRenderer()), 4u);
    for (size_t index = 0; index < windows.size(); ++index)
    {
        EXPECT_GT(means[index].x, 0.0f);
        EXPECT_EQ(inBlocks[index].x, means[index].x) << "window " << index;
        EXPECT_EQ(inBlocks[index].y, means[index].y) << "window " << index;
        EXPECT_EQ(inBlocks[index].z, means[index].z) << "window " << index;
    }
    EXPECT_EQ(means[0].x, means[1].x) << "one sky state gives one mean in each window";
    f.Down();
}

// A sky digest of 0 never takes the key of a buffer that no pass wrote.
TEST(RenderPipelineDeclareTests, ASkyDigestOfZeroIsNotTheKeyOfAnUnwrittenMean)
{
    EXPECT_NE(SkyRenderer::SkyHorizonMeanContentKey(0), 0u);
    EXPECT_EQ(SkyRenderer::SkyHorizonMeanContentKey(42), 42u);
}

// A mean pass whose pipeline is missing on its first use records no dispatch, so its frame takes no
// content key. The next frame, with the pipeline back, declares the writer again and the reader holds the mean.
TEST(RenderPipelineDeclareTests, AMeanPassThatRecordsNoDispatchIsDeclaredAgainInTheNextFrame)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f), Rendering::SkySunState{});
    SkyRenderer& renderer = sky.GetRenderer();
    SkyWindow window(f);
    uint64_t frameIndex = 0;

    // An id no pipeline holds: the mean pass finds no pipeline and returns before its dispatch.
    ComputePipelineId& pipeline = SkyRendererTestAccess::HorizonMeanPipeline(renderer);
    pipeline = ComputePipelineId{std::numeric_limits<uint32_t>::max()};
    window.Declare(f, frameIndex++);
    ASSERT_TRUE(DeclaresHorizonMeanWriter(window.Frame)) << "the fresh buffer gets a writer; the check is void";
    window.Execute(f);
    pipeline = ComputePipelineId{};
    ASSERT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(renderer), 0u)
        << "the mean recorded without its pipeline; the check is void";

    window.Declare(f, frameIndex++);
    EXPECT_TRUE(DeclaresHorizonMeanWriter(window.Frame)) << "a pass that recorded no dispatch left a key";
    const BufferHandle meanPhysical = SkyHorizonMeanOf(window.Frame);
    const PipelineBufferBindingRG fog = PublishedFogOf(window, f.View);
    ASSERT_TRUE(meanPhysical.IsValid());
    ASSERT_TRUE(fog.IsValid());
    window.Execute(f);
    EXPECT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(renderer), 1u);
    const Mathematics::Vector4 mean = ReadGpuBuffer<Mathematics::Vector4>(f.Device, meanPhysical);
    EXPECT_GT(mean.x, 0.0f) << "the reader holds no mean";
    const Mathematics::Vector3 inBlock = MeanInFogBlock(f.Device, fog);
    EXPECT_EQ(inBlock.x, mean.x);
    EXPECT_EQ(inBlock.y, mean.y);
    EXPECT_EQ(inBlock.z, mean.z);
    f.Down();
}

// A sky-view LUT pass that is declared and does not record (its pipeline is missing, as after a shader
// compile error) leaves the mean sampled from a LUT the frame did not write. Once the LUT records, the mean
// is computed again and equals the mean of the written LUT, and then a still sky computes it no more.
TEST(RenderPipelineDeclareTests, ASkyHorizonMeanFromASkyViewLutThatDidNotRecordIsComputedAgainOnceItRecords)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";
    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    SkyRenderer& renderer = sky.GetRenderer();
    sky.SetSettings(SkyWithSunAt(0.0f, 1.0f, 0.2f), Rendering::SkySunState{});
    SkyWindow window(f);
    uint64_t frameIndex = 0;
    window.Declare(f, frameIndex++);
    window.Execute(f);
    ASSERT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(renderer), 1u) << "the first mean did not dispatch";
    const Rendering::SkyViewLutDigestState& camera = renderer.SkyViewLutState(Rendering::SkyViewLut::Camera);
    const uint64_t stillLut = camera.ComputedDigest();

    // An id no pipeline holds: the LUT pass finds no pipeline and returns before its dispatch.
    ComputePipelineId& pipeline = SkyRendererTestAccess::SkyViewLutPipeline(renderer);
    const ComputePipelineId shipped = pipeline;
    ASSERT_TRUE(shipped.IsValid()) << "the LUT has no pipeline yet; the check is void";
    sky.SetSettings(SkyWithSunAt(0.6f, 0.8f, 0.0f), Rendering::SkySunState{});
    pipeline = ComputePipelineId{std::numeric_limits<uint32_t>::max()};
    window.Declare(f, frameIndex++);
    ASSERT_TRUE(DeclaresHorizonMeanWriter(window.Frame)) << "the sun change declared no mean; the check is void";
    window.Execute(f);
    pipeline = shipped;
    ASSERT_EQ(camera.ComputedDigest(), stillLut) << "the LUT recorded without its pipeline; the check is void";
    ASSERT_EQ(SkyRendererTestAccess::HorizonMeanDispatchCount(renderer), 2u)
        << "the mean did not dispatch in the frame the LUT did not record; the check is void";

    window.Declare(f, frameIndex++);
    EXPECT_TRUE(DeclaresHorizonMeanWriter(window.Frame)) << "the mean keeps the sky of a LUT the frame did not write";
    const BufferHandle meanPhysical = SkyHorizonMeanOf(window.Frame);
    ASSERT_TRUE(meanPhysical.IsValid());
    window.Execute(f);
    ASSERT_NE(camera.ComputedDigest(), stillLut) << "the LUT did not record once its pipeline came back";
    const Mathematics::Vector4 mean = ReadGpuBuffer<Mathematics::Vector4>(f.Device, meanPhysical);

    // A second window's pool holds no mean, so it computes the mean from the written LUT.
    SkyWindow reference(f);
    reference.Declare(f, frameIndex++);
    ASSERT_TRUE(DeclaresHorizonMeanWriter(reference.Frame)) << "the reference window wrote no mean; the check is void";
    const BufferHandle referencePhysical = SkyHorizonMeanOf(reference.Frame);
    ASSERT_TRUE(referencePhysical.IsValid());
    reference.Execute(f);
    const Mathematics::Vector4 expected = ReadGpuBuffer<Mathematics::Vector4>(f.Device, referencePhysical);
    ASSERT_GT(expected.x, 0.0f) << "the reference mean is dark; the check is void";
    EXPECT_EQ(mean.x, expected.x) << "the mean is not the mean of the written LUT";
    EXPECT_EQ(mean.y, expected.y);
    EXPECT_EQ(mean.z, expected.z);

    window.Declare(f, frameIndex++);
    EXPECT_FALSE(DeclaresHorizonMeanWriter(window.Frame))
        << "a still sky over a LUT that records computes the mean again";
    window.Execute(f);
    f.Down();
}

// Publishing a non-default aerosol (Hazy) must propagate through SkyRenderFeature, every SkyRenderNode
// pass upload (transmittance, multiscatter, sky-view LUT, sky draw), and SkyEnvironmentSource's IBL
// capture upload and digest so the sky dome and its lighting never disagree.
TEST(RenderPipelineDeclareTests, NonDefaultAerosolReachesSkyPassesAndEnvironmentBake)
{
    SkyBackdropFixture f;
    if (!f.Up(Components::HeightFogColorMode::SkyHorizon))
        GTEST_SKIP() << "No Vulkan device available";

    auto& sky = f.Rs->EnsureFeature<SkyRenderFeature>();
    const SkyRenderer& renderer = sky.GetRenderer();
    SkySettings settings = SkyWithSunAt(0.0f, 1.0f, 0.2f);
    settings.iblHeightCorrection = true;
    settings.aerosol = SkyAerosol::CrispDay();
    sky.SetSettings(settings, SkySunState{});

    IblBakeFrames frames(f);
    ASSERT_TRUE(frames.Settle()) << "CrispDay IBL bake did not settle";
    const uint64_t crispIblDigest = frames.Source.InputDigest();
    const uint64_t crispBakeCount = frames.Ibl.GetBakeCount();

    AtmosphereParametersGPU expectedCrisp{};
    SkyRenderer::FillAtmosphere(expectedCrisp, settings.planet, SkyAerosol::CrispDay());
    AtmosphereParametersGPU expectedHazy{};
    SkyRenderer::FillAtmosphere(expectedHazy, settings.planet, SkyAerosol::Hazy());
    ASSERT_NE(expectedHazy.betaMie[1], expectedCrisp.betaMie[1]);
    ASSERT_NE(expectedHazy.mieAbsorption[1], expectedCrisp.mieAbsorption[1]);

    // Switch the published sky to Hazy and run one frame so every SkyRenderNode pass re-uploads.
    settings.aerosol = SkyAerosol::Hazy();
    sky.SetSettings(settings, SkySunState{});
    EXPECT_NE(frames.Source.InputDigest(), crispIblDigest)
        << "SkyEnvironmentSource::InputDigest must change when aerosol changes";

    frames.Declare();
    const auto passCount = frames.Frame.Graph().PassCount();
    EXPECT_LT(PassEndingWith(frames.Frame, ".Sky.Transmittance"), passCount);
    EXPECT_LT(PassEndingWith(frames.Frame, ".Sky.MultiscatterLUT"), passCount);
    EXPECT_LT(PassEndingWith(frames.Frame, ".Sky.SkyIrradianceTable"), passCount);
    EXPECT_LT(PassEndingWith(frames.Frame, ".Sky.SkyViewLUT"), passCount);
    const uint32_t slot = renderer.GetFrameSlot(f.Device);
    frames.Execute();

    auto readUploadBlock = [&](BufferHandle buffer) -> AtmosphereParametersGPU {
        AtmosphereParametersGPU out{};
        const auto* mapped = static_cast<const uint8_t*>(f.Device->MapBuffer(buffer));
        EXPECT_NE(mapped, nullptr);
        if (mapped)
        {
            std::memcpy(&out, mapped, sizeof(out));
            f.Device->UnmapBuffer(buffer);
        }
        return out;
    };

    auto expectHazyMie = [&](const AtmosphereParametersGPU& actual, const char* caller) {
        for (int c = 0; c < 3; ++c)
        {
            EXPECT_FLOAT_EQ(actual.betaMie[c], expectedHazy.betaMie[c]) << caller << " betaMie[" << c << "]";
            EXPECT_FLOAT_EQ(actual.mieAbsorption[c], expectedHazy.mieAbsorption[c])
                << caller << " mieAbsorption[" << c << "]";
            EXPECT_NE(actual.betaMie[c], expectedCrisp.betaMie[c]) << caller << " betaMie[" << c << "]";
            EXPECT_NE(actual.mieAbsorption[c], expectedCrisp.mieAbsorption[c])
                << caller << " mieAbsorption[" << c << "]";
        }
    };

    const AtmosphereParametersGPU transAtmo = readUploadBlock(renderer.GetTransmittanceAtmoUBO(slot));
    const AtmosphereParametersGPU multiscatterAtmo = readUploadBlock(renderer.GetMultiscatterAtmoUBO(slot));
    const AtmosphereParametersGPU skyViewAtmo = readUploadBlock(renderer.GetSkyViewLutAtmoUBO(slot));
    const AtmosphereParametersGPU renderAtmo = readUploadBlock(renderer.GetRenderAtmoUBO(slot));

    expectHazyMie(sky.GetScatteringAtmosphere(), "SkyRenderFeature.ScatteringAtmosphere");
    expectHazyMie(transAtmo, "SkyRenderNode.Transmittance");
    expectHazyMie(multiscatterAtmo, "SkyRenderNode.Multiscatter");
    expectHazyMie(skyViewAtmo, "SkyRenderNode.SkyViewLut");
    expectHazyMie(renderAtmo, "SkyRenderNode.Render");
    EXPECT_EQ(std::memcmp(&transAtmo, &expectedHazy, sizeof(AtmosphereParametersGPU)), 0)
        << "Transmittance pass must upload FillAtmosphere(..., Hazy()) verbatim";

    // Settle the IBL bake under Hazy and confirm SkyEnvironmentSource uploads the same atmosphere block.
    ASSERT_TRUE(frames.Settle()) << "Hazy IBL bake did not settle";
    EXPECT_GT(frames.Ibl.GetBakeCount(), crispBakeCount)
        << "SkyEnvironmentSource must rebake when aerosol changes to Hazy";

    frames.Frame.BeginFrame(frames.FrameIndex++);
    const AtmosphereParametersGPU iblAtmo = SkyEnvironmentSourceTestAccess::CaptureFaceAtmosphere(
        frames.Source, frames.Frame, f.Device, Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    expectHazyMie(iblAtmo, "SkyEnvironmentSource.CaptureFace");
    for (int c = 0; c < 3; ++c)
    {
        EXPECT_FLOAT_EQ(iblAtmo.betaMie[c], renderAtmo.betaMie[c]);
        EXPECT_FLOAT_EQ(iblAtmo.mieAbsorption[c], renderAtmo.mieAbsorption[c]);
        EXPECT_FLOAT_EQ(iblAtmo.betaRayleigh[c], renderAtmo.betaRayleigh[c]);
        EXPECT_FLOAT_EQ(iblAtmo.ozoneAbsorption[c], renderAtmo.ozoneAbsorption[c]);
        EXPECT_FLOAT_EQ(iblAtmo.groundAlbedo[c], renderAtmo.groundAlbedo[c]);
    }
    EXPECT_FLOAT_EQ(iblAtmo.mieScaleHeight, renderAtmo.mieScaleHeight);
    EXPECT_FLOAT_EQ(iblAtmo.planetRadius, renderAtmo.planetRadius);
    EXPECT_FLOAT_EQ(iblAtmo.atmosphereRadius, renderAtmo.atmosphereRadius);

    f.Down();
}
