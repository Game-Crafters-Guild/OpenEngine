// The sun glare's report (the get_sun_glare debug method): for a view, the gate at which SunGlareRenderNode returned,
// the push constants of its pass, and the values that its shipped vertex stage derives, read back from the GPU.
// The node runs as it ships, after the shipped ViewParamsUpload and Sky passes; a test can read back the sky and the
// sun disc that the Sky pass draws under the glare. Part of RenderPipelineDeclareTests.
#include "../Source/Engine/Rendering/SunGlareReportPass.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Engine/Rendering/SunGlareRenderFeature.h"
#include "Engine/Rendering/SunGlareReport.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGBarrier.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "Rendering/Sky/SkySettings.h"
#include "SharedHeadlessDevice.h"

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;

namespace
{
constexpr uint32_t kSize = 64;
constexpr float kEyeHeight = 3.0f;

// Toward the sun, 15 degrees over the horizon straight ahead of the camera (+Z): on screen in a 60-degree view.
Mathematics::Vector3 SunAhead()
{
    return Mathematics::Vector3(0.0f, 0.25881904f, 0.96592583f);
}

Rendering::SkySettings DaySky()
{
    Rendering::SkySettings sky{};
    sky.scatteringSunDir = SunAhead();
    return sky;
}

TextureDesc TargetDesc(TextureFormat format, uint32_t usage, uint32_t samples)
{
    TextureDesc d{};
    d.width = kSize;
    d.height = kSize;
    d.depth = 1;
    d.mipLevels = 1;
    d.arrayLayers = 1;
    d.sampleCount = samples;
    d.format = static_cast<uint32_t>(format);
    d.usage = usage;
    return d;
}

nlohmann::json ShippedPass(const char* id)
{
    const std::filesystem::path path = std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                       "Engine/Assets/RenderPipelines/ForwardPlus.rendergraph";
    std::ifstream in(path);
    EXPECT_TRUE(in.is_open()) << path;
    std::stringstream text;
    text << in.rdbuf();
    const nlohmann::json pipeline = nlohmann::json::parse(text.str());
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

// Clears the view's depth to a set value before the glare reads it: kClearFar is the sky, 1 is the near plane.
class DepthFillNode final : public IRenderPipelineNode
{
  public:
    explicit DepthFillNode(const float& depth) : m_Depth(depth) {}
    const char* GetTypeName() const override { return "SunGlareReportDepthFill"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override
    {
        RenderGraph::RGAttachmentOps ops{};
        ops.Load = RenderGraph::RGLoadOp::Clear;
        ops.Clear.Depth = m_Depth;
        const RenderGraph::RGTexture depth = d.ViewDepth;
        d.Frame.AddPass(
            "SunGlareReport.DepthFill", PassPhase::kWorldRender, [&](RenderGraph::RGPassBuilder& p)
            { p.AttachDepth(depth, ops); },
            [](RenderGraph::RGContext&) {});
    }

  private:
    const float& m_Depth;
};

// One sampled texture of a pass, with the shader stages (RGStage) that the graph's barrier for the read covers.
struct SampledStages
{
    std::string Pass;
    std::string Texture;
    uint32_t Stages = 0;
};

// The textures that the passes of the SunGlare node sample.
std::vector<SampledStages> GlareSamples(const RenderGraph::RGGraph& graph)
{
    std::vector<SampledStages> samples;
    for (const RenderGraph::RGAccessRecord& access : graph.Accesses())
    {
        const std::string pass = graph.PassName(access.Pass) ? graph.PassName(access.Pass) : "";
        const bool sampled = access.Access == RenderGraph::RGAccess::Sampled ||
                             access.Access == RenderGraph::RGAccess::SampledVertex ||
                             access.Access == RenderGraph::RGAccess::SampledCompute;
        if (sampled && pass.find(".SunGlare.") != std::string::npos)
            samples.push_back({pass, graph.ResourceName(access.Resource),
                               RenderGraph::MapAccess(access.Access, graph.PassQueue(access.Pass)).Stage});
    }
    return samples;
}

// One frame of the view with a report open: the view's entry, and the vertex stage's values when it drew.
struct GlareFrame
{
    std::shared_ptr<SunGlareReport> Report;
    bool Resolved = false;
    std::optional<SunGlareViewReport> View;
    std::optional<SunGlareVertexTerms> Terms;
    // The view's color after the frame (the sky and the sun disc), when the fixture reads it back.
    std::vector<uint8_t> Sky;
    // Each texture that the glare pass and its report pass sample, with the stages that the graph's barrier covers.
    std::vector<SampledStages> SampledTextures;
};

// Sets an environment variable of this process; an empty value removes it.
void SetEnvironmentVariable(const char* name, const std::string& value)
{
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    if (value.empty())
        unsetenv(name);
    else
        setenv(name, value.c_str(), 1);
#endif
}

struct SunGlareReportFixture
{
    // The shared device, or the fixture's own when a test asks for the validation layer.
    IDevice* Device = nullptr;
    std::unique_ptr<IDevice> OwnedDevice;
    std::unique_ptr<RenderServices> Rs;
    RenderPipelineNodeRegistry Registry;
    CameraId Camera{};
    Rendering::ViewId View{};
    float FillDepth = ReverseZ::kClearFar;
    // The sample count of the view's color and depth; above 1 the glare takes its multisampled variant.
    uint32_t Samples = 1;
    uint64_t FrameIndex = 0;
    // The camera's exact eye, set before Up; empty for the eye kEyeHeight meters over the world origin.
    std::optional<Mathematics::WorldPosition> Eye;
    // True: Run reads back the view's color into GlareFrame::Sky.
    bool ReadSky = false;
    // GE_VK_VALIDATION_ASSERT before Up set it to 0; the destructor puts it back.
    std::optional<std::string> PreviousValidationAssert;

    // `sky` is the active sky; null leaves the sky feature without settings. validation: the device runs the Vulkan
    // validation layer, which checks that each image matches the sampler type its pipeline declares.
    bool Up(const Rendering::SkySettings* sky, bool orthographic = false, bool validation = false)
    {
        if (validation)
        {
            // Count the validation errors instead of aborting the process at the first one, so the test's own
            // checks fail. The device reads the setting once per process.
            const char* prior = std::getenv("GE_VK_VALIDATION_ASSERT");
            PreviousValidationAssert = prior ? prior : "";
            SetEnvironmentVariable("GE_VK_VALIDATION_ASSERT", "0");
            DeviceDesc desc{};
            desc.preferredAPI = GraphicsAPI::Vulkan;
            desc.enableDebugLayer = true;
            desc.enableDynamicRendering = true;
            desc.descriptorBuffers = DescriptorBufferMode::Disabled;
            OwnedDevice = DeviceFactory::CreateDevice(desc);
            if (OwnedDevice && !OwnedDevice->Initialize(desc))
                OwnedDevice.reset();
            Device = OwnedDevice.get();
        }
        else
            Device = SharedHeadlessDevice();
        if (!Device)
            return false;
        Rs = std::make_unique<RenderServices>();
        EXPECT_TRUE(Rs->Initialize(Device));
        Camera = Rs->Views().AllocateCamera("SunGlareReportCam");
        PlaceCamera(orthographic);
        View = Rs->Views().AllocateView("SunGlareReportView", Camera);
        Rs->Views().SetViewRenderLayerMask(View, GameEngine::Rendering::RenderLayerMask::Default());
        Rendering::ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearDepth = true;
        Rs->Views().SetViewTargets(View, 0, 0, 0, clear);

        auto& skyFeature = Rs->EnsureFeature<SkyRenderFeature>();
        EXPECT_TRUE(skyFeature.Initialize(Device));
        if (sky)
            skyFeature.SetSettings(*sky, Rendering::SkySunState{});

        Nodes::RegisterEngineNodeTypes(Registry);
        EXPECT_TRUE(Registry.Register(
            "SunGlareReportDepthFill", [this] { return std::make_unique<DepthFillNode>(FillDepth); }, true));
        return true;
    }

    // The eye Eye, else kEyeHeight meters over the planet's surface at the world origin, looking along +Z.
    void PlaceCamera(bool orthographic)
    {
        const Mathematics::WorldPosition exactEye = Eye.value_or(Mathematics::WorldPosition{0.0, kEyeHeight, 0.0});
        const Mathematics::Vector3 eye = exactEye - Mathematics::WorldPosition{};
        const Mathematics::Matrix4x4 view =
            Mathematics::Matrix4x4::LookAt(eye, eye + Mathematics::Vector3(0.0f, 0.0f, 1.0f),
                                           Mathematics::Vector3(0.0f, 1.0f, 0.0f));
        const Mathematics::Matrix4x4 projection =
            orthographic ? Mathematics::MakeOrthographicLH_ZO_ReverseZ(-10.0f, 10.0f, -10.0f, 10.0f, 0.5f, 600.0f)
                         : Mathematics::Matrix4x4::PerspectiveReverseZ(1.0471976f, 1.0f, 0.5f, 600.0f);
        CameraData camera{};
        camera.view = view;
        camera.proj = projection;
        camera.viewProj = projection * view;
        SetCameraEye(camera, exactEye);
        Rs->Views().SetCameraData(Camera, camera, {0.5f, 600.0f});
    }

    RenderPipelineBlueprint Blueprint() const
    {
        RenderPipelineBlueprint bp;
        bp.pipelineName = "SunGlareReport";
        bp.passes.push_back(Step(ShippedPass("ViewParamsUpload")));
        bp.passes.push_back(Step(ShippedPass("Sky")));
        bp.passes.push_back(Step(nlohmann::json{{"id", "DepthFill"}, {"type", "SunGlareReportDepthFill"}}));
        // The shipped glare, drawn into the view's single-sample resolve target.
        nlohmann::json glare = ShippedPass("SunGlare");
        glare["output"] = "View.Resolve";
        bp.passes.push_back(Step(glare));
        return bp;
    }

    // One frame with a report open, as get_sun_glare opens it.
    GlareFrame Run()
    {
        const std::shared_ptr<SunGlareReport> report = Rs->EnsureFeature<SunGlareRenderFeature>().OpenReport();
        // The sky writes its frame-slotted atmosphere buffer: that write belongs inside a device frame.
        const bool deviceFrame = Device->BeginFrame();
        EXPECT_TRUE(deviceFrame) << "the device began no frame";
        RenderPipelineInstance instance(*Rs, Registry);
        instance.SetBlueprint(Blueprint());

        RenderGraph::RGResourcePool persistent(Device);
        RenderGraph::RGTransientPool transient(Device);
        RenderGraph::RGUploadRing ring(Device, 2, 262144);
        RenderGraph::RGFrame frame(Device, &persistent, &transient, &ring);
        frame.BeginFrame(FrameIndex++);
        const uint32_t colorUsage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
        const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
            "SGR.Color", TargetDesc(TextureFormat::R16G16B16A16_FLOAT, colorUsage, Samples));
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "SGR.Depth", TargetDesc(TextureFormat::D32_FLOAT,
                                    static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource),
                                    Samples));
        const RenderGraph::RGTexture resolve =
            frame.ImportPersistentTexture("SGR.Resolve", TargetDesc(TextureFormat::R16G16B16A16_FLOAT, colorUsage, 1));
        Rs->BeginWorldDrawFrame();
        Rs->BuildWorldBatchKeys();
        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{View, color, depth, resolve}};
        const std::vector<Rendering::ViewDesc> views(Rs->Views().GetViews().begin(), Rs->Views().GetViews().end());
        instance.Declare(frame, targets, views);
        std::vector<SampledStages> samples = GlareSamples(frame.Graph());
        const std::shared_ptr<RGReadbackTicket> skyTicket =
            ReadSky ? RequestTextureReadbackRG(Device, frame, color, "SGR.SkyReadback") : nullptr;
        frame.MarkOutput(color);
        frame.MarkOutput(resolve);
        frame.Execute();
        OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
        Device->WaitForIdle();

        // As get_sun_glare's poll does: the frame's entries are in, so the next Run opens a report of its own.
        report->Closed = true;
        GlareFrame out;
        ViewReadbackResult sky;
        if (skyTicket && skyTicket->TryGet(sky))
            out.Sky = std::move(sky.pixels);
        out.Report = report;
        out.SampledTextures = std::move(samples);
        out.Resolved = ResolveSunGlareVertexTerms(*report);
        for (const SunGlareViewReport& entry : report->Views)
            if (entry.ViewId == View)
                out.View = entry;
        if (out.View)
            out.Terms = out.View->VertexTerms;
        if (deviceFrame)
            PresentEmptyFrame();
        return out;
    }

    // Ends the device frame Run began, so the next device frame waits on a submitted slot.
    void PresentEmptyFrame()
    {
        auto commands = Device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->End();
        Device->ExecuteCommandLists({commands.get()});
        Device->Present();
    }

    // Frames until the sky has computed its transmittance table: the first frame's declare precedes it.
    GlareFrame RunPastTheFirstFrame()
    {
        Run();
        return Run();
    }

    void Down()
    {
        Device->WaitForIdle();
        Rs->Shutdown();
        if (OwnedDevice)
            OwnedDevice->Shutdown();
    }

    // Puts GE_VK_VALIDATION_ASSERT back on every path, a failed ASSERT that skips Down included.
    ~SunGlareReportFixture()
    {
        if (PreviousValidationAssert)
            SetEnvironmentVariable("GE_VK_VALIDATION_ASSERT", *PreviousValidationAssert);
    }
};

// A flat world's eye at the origin and the same eye far from it, at the same height over the ground.
struct FlatEyePair
{
    Mathematics::WorldPosition Origin;
    Mathematics::WorldPosition Far;
};

// 125 km on one axis and on two, 300 km, and the pose of the first report of the fault (300,000.5, 7, 299,985.5).
const FlatEyePair kFlatEyePairs[] = {
    {{0.0, kEyeHeight, 0.0}, {125.0e3, kEyeHeight, 0.0}},
    {{0.0, kEyeHeight, 0.0}, {125.0e3, kEyeHeight, 125.0e3}},
    {{0.0, kEyeHeight, 0.0}, {0.0, kEyeHeight, -300.0e3}},
    {{0.0, 7.0, 0.0}, {300000.5, 7.0, 299985.5}},
};

// The frame after the sky's first frame of a flat world with the sky `sky` and the camera's eye at `eye`, looking
// along +Z, with the view's color read back; empty without a device.
std::optional<GlareFrame> FlatWorldFrameAt(const Mathematics::WorldPosition& eye, const Rendering::SkySettings& sky)
{
    SunGlareReportFixture f;
    f.Eye = eye;
    f.ReadSky = true;
    if (!f.Up(&sky))
        return std::nullopt;
    GlareFrame frame = f.RunPastTheFirstFrame();
    f.Down();
    return frame;
}

// The count of RGBA16F texels that differ in any bit between two readbacks of one size.
size_t CountDifferentTexels(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    constexpr size_t kTexelBytes = 8;
    size_t count = 0;
    for (size_t offset = 0; offset + kTexelBytes <= a.size() && offset + kTexelBytes <= b.size(); offset += kTexelBytes)
        count += std::memcmp(a.data() + offset, b.data() + offset, kTexelBytes) != 0 ? 1u : 0u;
    return count;
}

// Every far eye of kFlatEyePairs draws the frame of its eye at the origin with the sky `sky`, to the bit.
void ExpectFarFlatFramesAsAtTheOrigin(const Rendering::SkySettings& sky)
{
    for (const FlatEyePair& pair : kFlatEyePairs)
    {
        const std::optional<GlareFrame> origin = FlatWorldFrameAt(pair.Origin, sky);
        if (!origin)
            GTEST_SKIP() << "No Vulkan device available";
        const std::optional<GlareFrame> far = FlatWorldFrameAt(pair.Far, sky);
        ASSERT_TRUE(far.has_value());
        ASSERT_EQ(origin->Sky.size(), static_cast<size_t>(kSize) * kSize * 8u) << "the origin's sky was not read back";
        ASSERT_EQ(far->Sky.size(), origin->Sky.size()) << "the far sky was not read back";
        EXPECT_EQ(CountDifferentTexels(far->Sky, origin->Sky), 0u)
            << "texels of " << kSize * kSize << " differ at x " << pair.Far.X << ", z " << pair.Far.Z;
    }
}

void ExpectGate(const GlareFrame& frame, const char* gateName)
{
    ASSERT_TRUE(frame.View.has_value()) << "the node added no entry for the view";
    EXPECT_STREQ(SunGlareGateName(frame.View->Gate), gateName);
    EXPECT_FALSE(frame.View->PushConstants.has_value()) << "the node returned before it filled the push constants";
    EXPECT_EQ(frame.View->VertexTermsReadback, nullptr) << "no report pass without the glare's draw";
}

} // namespace

// The glare's vertex stage reads the transmittance table and the scene depth, and the report runs the same stage. So
// both passes sample both textures under a barrier that covers the vertex stage.
TEST(SunGlareReportDeclare, TheGlareAndItsReportSampleTheirTexturesFromTheVertexStage)
{
    SunGlareReportFixture f;
    const Rendering::SkySettings sky = DaySky();
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    const GlareFrame frame = f.RunPastTheFirstFrame();
    f.Down();
    ASSERT_EQ(frame.SampledTextures.size(), 4u) << "the glare and its report each sample two textures";
    for (const SampledStages& sample : frame.SampledTextures)
    {
        EXPECT_TRUE(sample.Stages & RenderGraph::RGStage::VertexShader)
            << sample.Pass << " samples " << sample.Texture << " under a barrier for stages " << sample.Stages
            << ", without the vertex stage that reads it";
        EXPECT_TRUE(sample.Stages & RenderGraph::RGStage::FragmentShader) << sample.Pass << " " << sample.Texture;
    }
}

// The report's packages hold the glare's vertex stages byte for byte: the report reads the shipped code.
TEST(SunGlareReportDeclare, TheReportRunsTheShippedGlareVertexStages)
{
    const std::pair<const char*, const char*> pairs[] = {
        {"Shaders/sun_glare.shaderpkg", "Shaders/sun_glare_report.shaderpkg"},
        {"Shaders/sun_glare_ms.shaderpkg", "Shaders/sun_glare_report_ms.shaderpkg"}};
    for (const auto& [glarePath, reportPath] : pairs)
    {
        ShaderPackage glare{};
        ShaderPackage report{};
        std::string error;
        ASSERT_TRUE(LoadShaderPkg(glarePath, ShaderSourceKind::SpirV, glare, &error)) << glarePath << ": " << error;
        ASSERT_TRUE(LoadShaderPkg(reportPath, ShaderSourceKind::SpirV, report, &error)) << reportPath << ": " << error;
        ASSERT_TRUE(glare.stageBytes.contains("vs"));
        ASSERT_TRUE(report.stageBytes.contains("vs"));
        EXPECT_FALSE(report.stageBytes.at("vs").empty());
        EXPECT_EQ(glare.stageBytes.at("vs"), report.stageBytes.at("vs")) << reportPath;
    }
}

// A drawn glare reports the push constants that its pass takes, each from its input: the sky's sun, the camera's
// height over the planet and the atmosphere's shell, the probe's sample count for a sun on screen, no skyline and
// no cascades.
TEST(SunGlareReportDeclare, ADrawnGlareReportsThePushConstantsOfItsPass)
{
    const Rendering::SkySettings sky = DaySky();
    SunGlareReportFixture f;
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    const GlareFrame r = f.RunPastTheFirstFrame();
    ASSERT_TRUE(r.View.has_value());
    EXPECT_STREQ(SunGlareGateName(r.View->Gate), "drawn");
    ASSERT_TRUE(r.View->PushConstants.has_value());
    const SunGlarePushConstants& pc = *r.View->PushConstants;

    const Rendering::SkySettings& held = f.Rs->GetFeature<SkyRenderFeature>()->GetSettings();
    Rendering::AtmosphereParametersGPU atmo{};
    Rendering::SkyRenderer::FillAtmosphere(atmo, held.planet, held.aerosol);
    const Mathematics::Vector3 sun = SunAhead();
    EXPECT_EQ(pc.SunDirRadius.x, sun.x);
    EXPECT_EQ(pc.SunDirRadius.y, sun.y);
    EXPECT_EQ(pc.SunDirRadius.z, sun.z);
    EXPECT_EQ(pc.SunDirRadius.w, Rendering::kSunAngularRadiusRad);
    EXPECT_EQ(pc.SunColorIrradiance.x, held.primarySunColor.r);
    EXPECT_EQ(pc.SunColorIrradiance.y, held.primarySunColor.g);
    EXPECT_EQ(pc.SunColorIrradiance.z, held.primarySunColor.b);
    EXPECT_EQ(pc.SunColorIrradiance.w, held.primarySunIntensity);
    EXPECT_FLOAT_EQ(pc.Params.x, 1.0f) << "exposure trim 0 EV, no night fade";
    EXPECT_NEAR(pc.Params.y, sun.y, 1e-6f) << "the eye stands over the planet's pole: its up is +Y";
    EXPECT_NEAR(pc.Params.z, kEyeHeight / (atmo.atmosphereRadius - atmo.planetRadius), 1e-7f);
    EXPECT_EQ(pc.Params.w, 1.0f) << "the sun is on screen over a single-sample depth";
    EXPECT_NEAR(pc.Probe.x, 0.5f, 1e-4f) << "the sun is straight ahead";
    EXPECT_LT(pc.Probe.y, 0.5f) << "the sun is over the centre: UV y grows down";
    EXPECT_GT(pc.Probe.z, 0.0f);
    EXPECT_GT(pc.Probe.w, 0.0f);
    EXPECT_EQ(pc.Horizon.x, 1.0f) << "no terrain publishes a skyline";
    EXPECT_EQ(pc.Horizon.y, atmo.planetRadius);
    EXPECT_EQ(pc.Horizon.z, atmo.atmosphereRadius);
    EXPECT_EQ(pc.Horizon.w, 0.0f) << "the view has no shadow cascades";
    f.Down();
}

// An eye 1.7 m over a planet of Earth radius, on its +Y axis, where the 32-bit eye lies 0.2 m lower: the glare's
// height over the planet is the exact height within 1 mm.
TEST(SunGlareReportDeclare, AnEyeOnAnEarthSizedPlanetGivesTheGlareItsExactHeight)
{
    constexpr double kEarthRadius = 6371000.0;
    constexpr double kHeightOverEarth = 1.7;
    Rendering::SkySettings sky = DaySky();
    sky.planet.Center = Mathematics::WorldPosition{};
    sky.planet.Radius = static_cast<float>(kEarthRadius);
    sky.planet.Spherical = true;
    SunGlareReportFixture f;
    f.Eye = Mathematics::WorldPosition{0.0, kEarthRadius + kHeightOverEarth, 0.0};
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    const GlareFrame r = f.RunPastTheFirstFrame();
    ASSERT_TRUE(r.View.has_value());
    ASSERT_TRUE(r.View->PushConstants.has_value()) << SunGlareGateName(r.View->Gate);

    Rendering::AtmosphereParametersGPU atmo{};
    const auto& heldSettings = f.Rs->GetFeature<SkyRenderFeature>()->GetSettings();
    Rendering::SkyRenderer::FillAtmosphere(atmo, heldSettings.planet, heldSettings.aerosol);
    const double shell = static_cast<double>(atmo.atmosphereRadius) - atmo.planetRadius;
    EXPECT_NEAR(r.View->PushConstants->Params.z, kHeightOverEarth / shell, 1.0e-3 / shell);
    f.Down();
}

// On a flat world the glare far from the origin takes the inputs of the same eye at the origin, to the bit: the sun's
// zenith cosine and the eye's height over the ground, and the sun's place on screen for the probe.
TEST(SunGlareReportDeclare, AFlatWorldFarFromTheOriginGivesTheGlareTheInputsOfTheOrigin)
{
    for (const FlatEyePair& pair : kFlatEyePairs)
    {
        const std::optional<GlareFrame> origin = FlatWorldFrameAt(pair.Origin, DaySky());
        if (!origin)
            GTEST_SKIP() << "No Vulkan device available";
        const std::optional<GlareFrame> far = FlatWorldFrameAt(pair.Far, DaySky());
        ASSERT_TRUE(far.has_value());
        ASSERT_TRUE(origin->View.has_value() && origin->View->PushConstants.has_value());
        ASSERT_TRUE(far->View.has_value() && far->View->PushConstants.has_value());
        const SunGlarePushConstants& atOrigin = *origin->View->PushConstants;
        const SunGlarePushConstants& farAway = *far->View->PushConstants;
        EXPECT_EQ(farAway.Params.y, atOrigin.Params.y) << "the sun's zenith cosine at x " << pair.Far.X << ", z "
                                                       << pair.Far.Z;
        EXPECT_EQ(farAway.Params.z, atOrigin.Params.z) << "the eye's height at x " << pair.Far.X << ", z " << pair.Far.Z;
        EXPECT_EQ(farAway.Probe.x, atOrigin.Probe.x) << "the sun on screen at x " << pair.Far.X << ", z " << pair.Far.Z;
        EXPECT_EQ(farAway.Probe.y, atOrigin.Probe.y) << "the sun on screen at x " << pair.Far.X << ", z " << pair.Far.Z;
    }
}

// On a flat world the sky and the sun disc far from the origin are the ones of the same eye at the origin, to the bit:
// the sky's altitude, its up and its look-up table do not depend on how far east or north the camera stands.
TEST(SunGlareReportDeclare, AFlatWorldFarFromTheOriginDrawsTheSkyAndTheSunDiscOfTheOrigin)
{
    ExpectFarFlatFramesAsAtTheOrigin(DaySky());
}

// With the planet's ground drawn under the horizon, the lower half of the frame meets the planet from the draw's eye:
// far from the origin a flat world draws the ground of the same eye at the origin, to the bit.
TEST(SunGlareReportDeclare, AFlatWorldFarFromTheOriginDrawsThePlanetGroundOfTheOrigin)
{
    Rendering::SkySettings sky = DaySky();
    sky.belowHorizonMode = static_cast<uint32_t>(Rendering::SkyBelowHorizonMode::PlanetGround);
    ExpectFarFlatFramesAsAtTheOrigin(sky);
}

// An atmosphere height that the 32-bit outer radius cannot hold (100,000.3 m over 6,371 km reads 100,000.5 m as
// the difference of the radii): the glare's height term divides by the atmosphere height itself.
TEST(SunGlareReportDeclare, TheGlaresHeightTermDividesByTheAtmosphereHeight)
{
    constexpr double kEarthRadius = 6371000.0;
    constexpr double kHeightOverEarth = 50000.0;
    Rendering::SkySettings sky = DaySky();
    sky.planet.Center = Mathematics::WorldPosition{};
    sky.planet.Radius = static_cast<float>(kEarthRadius);
    sky.planet.AtmosphereHeight = 100000.3f;
    sky.planet.Spherical = true;
    SunGlareReportFixture f;
    f.Eye = Mathematics::WorldPosition{0.0, kEarthRadius + kHeightOverEarth, 0.0};
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    const GlareFrame r = f.RunPastTheFirstFrame();
    ASSERT_TRUE(r.View.has_value());
    ASSERT_TRUE(r.View->PushConstants.has_value()) << SunGlareGateName(r.View->Gate);

    const Rendering::SkyPlanet& planet = f.Rs->GetFeature<SkyRenderFeature>()->GetSettings().planet;
    EXPECT_FLOAT_EQ(r.View->PushConstants->Params.z, static_cast<float>(kHeightOverEarth) / planet.AtmosphereHeight);
    f.Down();
}

// Over a sky depth the vertex stage reads the sun as visible: the probe and the casters are 1, the scale is the
// sky's scale, and the sun 15 degrees up keeps most of its light, its blue least.
TEST(SunGlareReportDeclare, OverTheSkyTheVertexStageSeesTheWholeSun)
{
    const Rendering::SkySettings sky = DaySky();
    SunGlareReportFixture f;
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    const GlareFrame r = f.RunPastTheFirstFrame();
    ASSERT_TRUE(r.Terms.has_value()) << "the report pass did not run or did not resolve";
    EXPECT_EQ(r.Terms->ScreenProbe, 1.0f);
    EXPECT_EQ(r.Terms->Casters, 1.0f);
    EXPECT_FLOAT_EQ(r.Terms->Scale, 1.0f);
    EXPECT_GT(r.Terms->SunTransmittance.z, 0.0f);
    EXPECT_LE(r.Terms->SunTransmittance.x, 1.0f);
    EXPECT_GT(r.Terms->SunTransmittance.x, r.Terms->SunTransmittance.z) << "the air takes more blue than red";
    f.Down();
}

// Geometry over the whole screen at the near plane hides the sun from the screen probe: the probe reads 0 and so
// does the scale, while the casters term, which sees no cascades, stays 1.
TEST(SunGlareReportDeclare, AnOccluderOverTheSunReadsZeroInTheScreenProbe)
{
    const Rendering::SkySettings sky = DaySky();
    SunGlareReportFixture f;
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    f.FillDepth = 1.0f;
    const GlareFrame r = f.RunPastTheFirstFrame();
    ASSERT_TRUE(r.Terms.has_value()) << "the report pass did not run or did not resolve";
    EXPECT_EQ(r.Terms->ScreenProbe, 0.0f);
    EXPECT_EQ(r.Terms->Casters, 1.0f);
    EXPECT_EQ(r.Terms->Scale, 0.0f);
    f.Down();
}

// A sun under the camera's horizon reads no transmittance: the vertex stage's lookup stops at the planet.
TEST(SunGlareReportDeclare, ASunUnderTheHorizonReadsNoTransmittance)
{
    Rendering::SkySettings sky = DaySky();
    sky.scatteringSunDir = Mathematics::Vector3(0.0f, -0.17364818f, 0.98480775f);
    SunGlareReportFixture f;
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    const GlareFrame r = f.RunPastTheFirstFrame();
    ASSERT_TRUE(r.View.has_value());
    EXPECT_STREQ(SunGlareGateName(r.View->Gate), "drawn");
    ASSERT_TRUE(r.Terms.has_value());
    EXPECT_LT(r.Terms->SunTransmittance.x, 1e-3f);
    EXPECT_LT(r.Terms->SunTransmittance.y, 1e-3f);
    EXPECT_LT(r.Terms->SunTransmittance.z, 1e-3f);
    f.Down();
}

TEST(SunGlareReportDeclare, ASkyWithoutSettingsReportsNoSky)
{
    SunGlareReportFixture f;
    if (!f.Up(nullptr))
        GTEST_SKIP() << "No Vulkan device available";
    ExpectGate(f.Run(), "noSky");
    f.Down();
}

TEST(SunGlareReportDeclare, AHiddenSunDiscReportsNoSunDisc)
{
    Rendering::SkySettings sky = DaySky();
    sky.showSunDisk = false;
    SunGlareReportFixture f;
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    ExpectGate(f.Run(), "noSunDisc");
    f.Down();
}

// The cutoff is 0.98 (SunGlareRenderNode.cpp, kNightFadeCutoff).
TEST(SunGlareReportDeclare, TheNightFadeAtItsCutoffReportsNightFade)
{
    Rendering::SkySettings sky = DaySky();
    sky.nightSkyBlend = 0.98f;
    SunGlareReportFixture f;
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    ExpectGate(f.Run(), "nightFade");
    f.Down();
}

// The sky computes its transmittance table when its first frame runs, after the glare declared.
TEST(SunGlareReportDeclare, TheFirstFrameReportsNoTransmittance)
{
    const Rendering::SkySettings sky = DaySky();
    SunGlareReportFixture f;
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    ExpectGate(f.Run(), "noTransmittance");
    f.Down();
}

TEST(SunGlareReportDeclare, AnOrthographicViewReportsOrthographic)
{
    const Rendering::SkySettings sky = DaySky();
    SunGlareReportFixture f;
    if (!f.Up(&sky, true))
        GTEST_SKIP() << "No Vulkan device available";
    ExpectGate(f.RunPastTheFirstFrame(), "orthographic");
    f.Down();
}

// No report open: the node adds nothing, and a closed report takes no entries.
TEST(SunGlareReportDeclare, OnlyAnOpenReportTakesEntries)
{
    SunGlareRenderFeature glare;
    EXPECT_EQ(glare.BeginViewReport(1u), nullptr) << "no report is open";
    std::shared_ptr<SunGlareReport> report = glare.OpenReport();
    ASSERT_NE(glare.BeginViewReport(1u), nullptr);
    EXPECT_EQ(glare.BeginViewReport(1u), nullptr) << "the view has its entry";
    report->Closed = true;
    EXPECT_EQ(glare.BeginViewReport(2u), nullptr) << "the report is closed";
    report = glare.OpenReport();
    EXPECT_EQ(glare.OpenReport(), report) << "a second caller joins the open report and reads the same frame";
    report.reset();
    EXPECT_EQ(glare.BeginViewReport(3u), nullptr) << "the reader released the report";
}

// Two requests that join one report read it in turn: the first resolves the readback, which a ticket gives once,
// and the second finds the values on the report.
TEST(SunGlareReportDeclare, EveryReaderOfAJoinedReportReadsTheVertexStage)
{
    const Rendering::SkySettings sky = DaySky();
    SunGlareReportFixture f;
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    const GlareFrame first = f.RunPastTheFirstFrame();
    ASSERT_TRUE(first.Resolved);
    ASSERT_TRUE(first.Terms.has_value()) << "the first reader resolved no values";
    ASSERT_TRUE(first.View.has_value() && first.View->VertexTermsReadback);
    EXPECT_TRUE(first.View->VertexTermsReadback->IsConsumed()) << "the first reader took the ticket's texels";
    EXPECT_TRUE(ResolveSunGlareVertexTerms(*first.Report)) << "the second reader has nothing pending";
    const SunGlareViewReport* second = nullptr;
    for (const SunGlareViewReport& entry : first.Report->Views)
        if (entry.ViewId == f.View)
            second = &entry;
    ASSERT_NE(second, nullptr);
    ASSERT_TRUE(second->VertexTerms.has_value()) << "the second reader lost the values";
    EXPECT_EQ(second->VertexTerms->ScreenProbe, first.Terms->ScreenProbe);
    EXPECT_EQ(second->VertexTerms->Scale, first.Terms->Scale);
    f.Down();
}

// The gate names that get_sun_glare reports.
TEST(SunGlareReportDeclare, EachGateHasTheNameTheMethodReports)
{
    const std::pair<SunGlareGate, const char*> names[] = {
        {SunGlareGate::Drawn, "drawn"},
        {SunGlareGate::NoDevice, "noDevice"},
        {SunGlareGate::NoSky, "noSky"},
        {SunGlareGate::NoSunDisc, "noSunDisc"},
        {SunGlareGate::NightFade, "nightFade"},
        {SunGlareGate::NoTransmittance, "noTransmittance"},
        {SunGlareGate::NoCamera, "noCamera"},
        {SunGlareGate::Orthographic, "orthographic"},
        {SunGlareGate::NoTarget, "noTarget"},
        {SunGlareGate::NoViewParams, "noViewParams"},
        {SunGlareGate::NoFeature, "noFeature"},
        {SunGlareGate::NoPipeline, "noPipeline"},
        {SunGlareGate::NoExposure, "noExposure"}};
    for (const auto& [gate, name] : names)
        EXPECT_STREQ(SunGlareGateName(gate), name);
}

// Draw 0 takes the glare pass's push constants. Draw 1 keeps the screen probe alone (casters off), draw 2 the
// casters term alone (probe off); both set the sky's scale and the skyline to 1.
TEST(SunGlareReportDeclare, TheReportDrawsIsolateOneTermEach)
{
    SunGlarePushConstants glare{};
    glare.Params = Mathematics::Vector4(0.5f, -0.3f, 0.25f, 4.0f);
    glare.Horizon = Mathematics::Vector4(0.75f, 600000.0f, 700000.0f, 1.0f);
    const auto draws = SunGlareReportPass::MakeDraws(glare);
    EXPECT_EQ(std::memcmp(&draws[0], &glare, sizeof(glare)), 0) << "draw 0 is the glare pass's own";
    EXPECT_EQ(draws[1].Params.x, 1.0f);
    EXPECT_EQ(draws[1].Horizon.x, 1.0f);
    EXPECT_EQ(draws[1].Horizon.w, 0.0f) << "draw 1 turns the cascade term off";
    EXPECT_EQ(draws[1].Params.w, 4.0f) << "draw 1 keeps the probe";
    EXPECT_EQ(draws[2].Params.x, 1.0f);
    EXPECT_EQ(draws[2].Horizon.x, 1.0f);
    EXPECT_EQ(draws[2].Params.w, 0.0f) << "draw 2 turns the probe off";
    EXPECT_EQ(draws[2].Horizon.w, 1.0f) << "draw 2 keeps the cascade term";
}

// The sun overhead is off screen for a camera that looks along +Z: the probe is off (Params.w 0, and the method
// reports no probe), and the vertex stage takes the probe as 1.
TEST(SunGlareReportDeclare, ASunOffScreenTurnsTheProbeOff)
{
    Rendering::SkySettings sky = DaySky();
    sky.scatteringSunDir = Mathematics::Vector3(0.0f, 1.0f, 0.0f);
    SunGlareReportFixture f;
    if (!f.Up(&sky))
        GTEST_SKIP() << "No Vulkan device available";
    const GlareFrame r = f.RunPastTheFirstFrame();
    ASSERT_TRUE(r.View.has_value() && r.View->PushConstants.has_value());
    EXPECT_EQ(r.View->PushConstants->Params.w, 0.0f);
    ASSERT_TRUE(r.Terms.has_value());
    EXPECT_EQ(r.Terms->ScreenProbe, 1.0f);
    f.Down();
}

// Over a 4-sample depth the glare takes its multisampled variant, and so does the report: the probe reads every
// sample, 1 over the sky and 0 under an occluder. The validation layer checks that the report pipeline's depth
// sampler matches the image's sample count.
TEST(SunGlareReportDeclare, TheMultisampledVariantReadsTheProbe)
{
    const Rendering::SkySettings sky = DaySky();
    SunGlareReportFixture f;
    if (!f.Up(&sky, false, true))
        GTEST_SKIP() << "No Vulkan device available";
    f.Device->ResetValidationStats();
    f.Samples = 4;
    const GlareFrame overSky = f.RunPastTheFirstFrame();
    ASSERT_TRUE(overSky.View.has_value() && overSky.View->PushConstants.has_value());
    EXPECT_EQ(overSky.View->PushConstants->Params.w, 4.0f);
    ASSERT_TRUE(overSky.Terms.has_value()) << "the multisampled report pass did not run or did not resolve";
    // MoltenVK compiles the probe with fast math, and its per-texel average sky / samples then makes a full sky read
    // two floats under 1 (exactly 1 with fast math off). EXPECT_FLOAT_EQ allows four floats.
    EXPECT_FLOAT_EQ(overSky.Terms->ScreenProbe, 1.0f);
    f.FillDepth = 1.0f;
    const GlareFrame occluded = f.Run();
    ASSERT_TRUE(occluded.Terms.has_value());
    // Exact with any compile: no sample is sky, so every term of the probe's sum is 0.
    EXPECT_EQ(occluded.Terms->ScreenProbe, 0.0f);
    const ValidationStats stats = f.Device->GetValidationStats();
    f.Down();
    if (!stats.Enabled)
        GTEST_SKIP() << "the Vulkan validation layer is not installed: the report's depth sampler went unchecked";
    EXPECT_EQ(stats.ErrorCount, 0u);
    for (const ValidationVuidStat& v : stats.Vuids)
        EXPECT_FALSE(v.IsError) << v.Vuid << " x" << v.Count << ": " << v.FirstMessage;
}
