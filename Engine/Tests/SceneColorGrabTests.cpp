#include <gtest/gtest.h>

#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/Pipeline/Nodes/TransmissivePassNode.h"
#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneColorGrab.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h" // Mesh + Vertex for the registry submesh
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGFullscreen.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include "RGPassQuery.h"
#include "SharedHeadlessDevice.h"
#include "TestCameraEye.h"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;
using GameEngine::Testing::RGQuery::Subtree;

namespace Nodes = GameEngine::Engine::Renderer::Pipeline::Nodes;

// The transmissive pass grabs each view's lit opaque scene before it draws the glass of that view.
namespace
{

constexpr std::string_view kGrabName = "Transmission_SceneGrab";

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(IDevice* d) : Persistent(d), Transient(d), Ring(d, 2, 65536) {}
};

TextureDesc TargetDesc(uint32_t width, uint32_t height, uint32_t samples, TextureFormat format)
{
    TextureDesc d{};
    d.width = width;
    d.height = height;
    d.depth = 1;
    d.mipLevels = 1;
    d.arrayLayers = 1;
    d.sampleCount = samples;
    d.format = static_cast<uint32_t>(format);
    d.usage = format == TextureFormat::D32_FLOAT
                  ? static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource)
                  : static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
    return d;
}

// The extent and sample count of one view's targets; a multisampled view also has a single-sample resolve.
struct ViewSpec
{
    uint32_t Width = 64;
    uint32_t Height = 64;
    uint32_t Samples = 1;
    TextureFormat ColorFormat = TextureFormat::R16G16B16A16_FLOAT;
    TextureFormat ResolveFormat = TextureFormat::R16G16B16A16_FLOAT;
};

// What one view's glass pass read as its grab in one frame.
struct GlassGrab
{
    RenderGraph::RGResourceId Resource = RenderGraph::kInvalidId;
    TextureHandle Physical{};
    uint32_t Width = 0;
    uint32_t Height = 0;
    // The pass that wrote the grab: the copy or the resolve.
    std::string WriterName;
};

/// RenderServices with WorldRender + TransmissiveRender over views that each hold a glass batch.
class GlassViews
{
public:
    GlassViews(IDevice* device, const std::vector<ViewSpec>& specs) : m_Device(device), m_Specs(specs)
    {
        m_Ready = m_Services.Initialize(device) && Build();
    }
    ~GlassViews()
    {
        m_Instance.reset();
        m_Frame.reset();
        m_Pools.reset();
        m_Services.Shutdown();
    }

    bool Ready() const { return m_Ready; }
    RenderServices& Services() { return m_Services; }
    RenderGraph::RGFrame& Frame() { return *m_Frame; }
    ViewId View(size_t index) const { return m_Views[index]; }
    // The colour format of the view's targets from the next Declare on.
    void SetColorFormat(size_t index, TextureFormat format) { m_Specs[index].ColorFormat = format; }

    // Declares graph frame `frameIndex` for every view, and keeps it unexecuted until Execute.
    void Declare(uint64_t frameIndex)
    {
        m_Frame->BeginFrame(frameIndex);
        m_Targets.clear();
        for (size_t viewIndex = 0; viewIndex < m_Specs.size(); ++viewIndex)
        {
            const ViewSpec& s = m_Specs[viewIndex];
            const std::string stem = "SCG.View" + std::to_string(viewIndex);
            const std::string colorName = stem + ".Color" + std::to_string(static_cast<uint32_t>(s.ColorFormat));
            const auto color = m_Frame->ImportPersistentTexture(colorName.c_str(),
                                                                TargetDesc(s.Width, s.Height, s.Samples, s.ColorFormat));
            const auto depth = m_Frame->ImportPersistentTexture(
                (stem + ".Depth").c_str(), TargetDesc(s.Width, s.Height, s.Samples, TextureFormat::D32_FLOAT));
            RenderGraph::RGTexture resolve{};
            if (s.Samples > 1u)
                resolve = m_Frame->ImportPersistentTexture((stem + ".Resolve").c_str(),
                                                           TargetDesc(s.Width, s.Height, 1u, s.ResolveFormat));
            m_Targets.push_back(ViewTargetsRG{m_Views[viewIndex], color, depth, resolve});
        }
        m_Services.BeginWorldDrawFrame();
        std::vector<WorldSubmissionRecord> records;
        for (const ViewId view : m_Views)
        {
            WorldSubmissionRecord record{};
            record.viewId = view;
            record.meshHandle = m_Mesh;
            record.material = &m_Glass;
            record.renderLayerMask = RenderLayerMask::Default();
            records.push_back(record);
        }
        m_Services.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(records.data(), records.size()));
        m_Services.BuildWorldBatchKeys();
        const std::vector<ViewDesc> views(m_Services.Views().GetViews().begin(), m_Services.Views().GetViews().end());
        m_Instance->Declare(*m_Frame, m_Targets, views);
    }

    void Execute()
    {
        for (const ViewTargetsRG& t : m_Targets)
            m_Frame->MarkOutput(t.Resolve.IsValid() ? t.Resolve : t.Color);
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    // The grab each glass pass of this frame reads, in view order.
    std::vector<GlassGrab> GlassGrabs() const
    {
        const RenderGraph::RGGraph& graph = m_Frame->Graph();
        std::vector<GlassGrab> out;
        for (const RenderGraph::RGPassId pass :
             GameEngine::Testing::RGQuery::DeclaredIds(graph, Subtree{"TransmissiveRenderEntities"}))
        {
            GlassGrab grab{};
            for (const RenderGraph::RGAccessRecord& access : graph.Accesses())
            {
                const char* name = graph.ResourceName(access.Resource);
                if (access.Pass != pass || access.Access != RenderGraph::RGAccess::Sampled || !name ||
                    !std::string_view(name).starts_with(kGrabName))
                    continue;
                grab.Resource = access.Resource;
                grab.Physical = m_Frame->PhysicalTexture(RenderGraph::RGTexture{access.Resource});
                grab.Width = graph.ResourceDesc(access.Resource).Width;
                grab.Height = graph.ResourceDesc(access.Resource).Height;
            }
            for (const RenderGraph::RGAccessRecord& access : graph.Accesses())
                if (access.Resource == grab.Resource && graph.HasWriteAccess(access.Pass, access.Resource))
                    grab.WriterName = graph.PassName(access.Pass);
            out.push_back(grab);
        }
        return out;
    }

private:
    // A material with the Transmission keyword is what puts glass in a view.
    static Material MakeGlass()
    {
        Material glass = Material::TestFactory::Create(GUID::Generate(), "SceneColorGrabGlass", 32u);
        Material::TestFactory::SetGraphicsPipelineId(glass, GraphicsPipelineId{1u});
        Material::TestFactory::SetGpuSceneMaterialIndex(glass, 1u);
        ShaderVariantKey key{};
        key.materialKeywords |= MaterialKeyword::Transmission;
        Material::TestFactory::SetVariantKey(glass, key);
        return glass;
    }

    bool Build()
    {
        for (size_t viewIndex = 0; viewIndex < m_Specs.size(); ++viewIndex)
        {
            const std::string name = "SceneColorGrabView" + std::to_string(viewIndex);
            const CameraId camera = m_Services.Views().AllocateCamera((name + "Cam").c_str());
            CameraData cd{};
            cd.view = Mathematics::Matrix4x4::Identity();
            cd.proj = Mathematics::Matrix4x4::Identity();
            cd.viewProj = Mathematics::Matrix4x4::Identity();
            m_Services.Views().SetCameraData(camera, ::GameEngine::Tests::TestCameraWithEye(cd), {0.1f, 1000.0f});
            const ViewId view = m_Services.Views().AllocateView(name.c_str(), camera);
            m_Services.Views().SetViewRenderLayerMask(view, RenderLayerMask::Default());
            ViewClearConfig clear{};
            clear.clearColor = true;
            clear.clearDepth = true;
            m_Services.Views().SetViewTargets(view, 0, 0, 0, clear);
            m_Views.push_back(view);
        }
        if (!m_Registry.Register("WorldRender", [] { return std::make_unique<Nodes::WorldRenderNode>(); }, true) ||
            !m_Registry.Register("TransmissiveRender", [] { return std::make_unique<Nodes::TransmissivePassNode>(); },
                                 true))
            return false;
        RenderPipelineBlueprint bp;
        bp.pipelineName = "SceneColorGrabTest";
        for (const auto& [id, json] : {std::pair{"World", R"({"id":"World","type":"WorldRender"})"},
                                       std::pair{"Transmissive",
                                                 R"({"id":"Transmissive","type":"TransmissiveRender","draws":["glass"]})"}})
        {
            RenderPipelineBlueprint::Pass p;
            p.id = id;
            p.type = std::string_view(id) == "World" ? "WorldRender" : "TransmissiveRender";
            p.enabled = true;
            p.perView = true;
            p.passJson = json;
            bp.passes.push_back(p);
        }
        bp.outputs.push_back({"FinalColor", "View.Resolve"});
        m_Instance = std::make_unique<RenderPipelineInstance>(m_Services, m_Registry);
        m_Instance->SetBlueprint(bp);

        Mesh mesh{};
        mesh.Name = "SceneColorGrabTriangle";
        Vertex v0{}, v1{}, v2{};
        v0.Position[1] = 1.0f;
        v1.Position[0] = -1.0f;
        v1.Position[1] = -1.0f;
        v2.Position[0] = 1.0f;
        v2.Position[1] = -1.0f;
        mesh.Vertices = {v0, v1, v2};
        mesh.Indices = {0, 1, 2};
        m_Mesh = m_Services.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);

        m_Pools = std::make_unique<FramePools>(m_Device);
        m_Frame = std::make_unique<RenderGraph::RGFrame>(m_Device, &m_Pools->Persistent, &m_Pools->Transient,
                                                         &m_Pools->Ring);
        return true;
    }

    IDevice* m_Device = nullptr;
    std::vector<ViewSpec> m_Specs;
    RenderServices m_Services;
    RenderPipelineNodeRegistry m_Registry;
    std::unique_ptr<RenderPipelineInstance> m_Instance;
    Material m_Glass = MakeGlass();
    MeshGPUHandle m_Mesh{};
    std::unique_ptr<FramePools> m_Pools;
    std::unique_ptr<RenderGraph::RGFrame> m_Frame;
    std::vector<ViewId> m_Views;
    std::vector<ViewTargetsRG> m_Targets;
    bool m_Ready = false;
};

// Two views of different extents, and of the same extent: each glass pass reads its own view's grab, at its
// view's extent, in the same texture from frame to frame.
void ExpectEachViewKeepsItsOwnGrab(IDevice* device, const std::vector<ViewSpec>& specs)
{
    GlassViews views(device, specs);
    ASSERT_TRUE(views.Ready());
    std::vector<TextureHandle> first;
    for (uint64_t frame = 0; frame < 3u; ++frame)
    {
        SCOPED_TRACE("graph frame " + std::to_string(frame));
        views.Declare(frame);
        const std::vector<GlassGrab> grabs = views.GlassGrabs();
        ASSERT_EQ(grabs.size(), specs.size()) << "positive control: each view declares one glass pass";
        for (size_t viewIndex = 0; viewIndex < grabs.size(); ++viewIndex)
        {
            ASSERT_TRUE(grabs[viewIndex].Physical.IsValid()) << "view " << viewIndex << " glass reads no grab";
            EXPECT_EQ(grabs[viewIndex].Width, specs[viewIndex].Width) << "view " << viewIndex;
            EXPECT_EQ(grabs[viewIndex].Height, specs[viewIndex].Height) << "view " << viewIndex;
            if (frame == 0u)
                first.push_back(grabs[viewIndex].Physical);
            else
                EXPECT_EQ(grabs[viewIndex].Physical.id, first[viewIndex].id)
                    << "view " << viewIndex << " grabs into a new texture each frame: the last frame's may still be in use";
        }
        EXPECT_NE(grabs[0].Resource, grabs[1].Resource) << "the two views read one grab";
        EXPECT_NE(grabs[0].Physical.id, grabs[1].Physical.id) << "the two views share one texture";
        views.Execute();
    }
}

} // namespace

TEST(SceneColorGrab, ViewsOfDifferentSizeEachKeepTheirOwnGrab)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    ExpectEachViewKeepsItsOwnGrab(device, {ViewSpec{64u, 64u}, ViewSpec{32u, 48u}});
}

TEST(SceneColorGrab, ViewsOfTheSameSizeEachKeepTheirOwnGrab)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    ExpectEachViewKeepsItsOwnGrab(device, {ViewSpec{64u, 64u}, ViewSpec{64u, 64u}});
}

// A released view frees its grab at the release, and the other view keeps its own.
TEST(SceneColorGrab, AReleasedViewFreesItsGrab)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    GlassViews views(device, {ViewSpec{}, ViewSpec{}});
    ASSERT_TRUE(views.Ready());
    views.Declare(0u);
    const SceneColorGrab& grab = views.Services().GetOrCreateTransmissionSceneGrab();
    ASSERT_TRUE(grab.GetGrabTexture(views.View(0), views.Frame()).IsValid()) << "positive control";
    ASSERT_TRUE(grab.GetGrabTexture(views.View(1), views.Frame()).IsValid()) << "positive control";
    const TextureHandle released = grab.GetGrabTexture(views.View(0), views.Frame());
    const TextureHandle kept = grab.GetGrabTexture(views.View(1), views.Frame());
    views.Execute();
    ASSERT_TRUE(views.Services().Views().ReleaseView(views.View(0)));
    EXPECT_FALSE(grab.GetGrabTexture(views.View(0), views.Frame()).IsValid()) << "the released view keeps its grab";
    EXPECT_TRUE(grab.GetGrabTexture(views.View(1), views.Frame()).IsValid()) << "the other view lost its grab";
    EXPECT_FALSE(device->IsTextureAlive(released)) << "the released view's texture is not destroyed";
    EXPECT_TRUE(device->IsTextureAlive(kept)) << "the other view's texture is destroyed";
}

// A source of another format gets a new grab texture in that format.
TEST(SceneColorGrab, ASourceOfAnotherFormatGetsANewTexture)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    GlassViews views(device, {ViewSpec{}});
    ASSERT_TRUE(views.Ready());
    views.Declare(0u);
    ASSERT_EQ(views.GlassGrabs().size(), 1u) << "positive control: the view declares its glass pass";
    views.Execute();
    views.SetColorFormat(0, TextureFormat::RGBA8_UNORM);
    views.Declare(1u);
    const std::vector<GlassGrab> grabs = views.GlassGrabs();
    ASSERT_EQ(grabs.size(), 1u);
    ASSERT_TRUE(grabs[0].Physical.IsValid()) << "the view grabs no texture";
    EXPECT_EQ(device->GetTextureFormat(grabs[0].Physical), TextureFormat::RGBA8_UNORM)
        << "the grab keeps the texture of the old format";
    views.Execute();
}

// A view's grab is ready in the graph frame that recorded it: not in another frame object with the same index,
// and not in a later frame on the same device slot.
TEST(SceneColorGrab, AGrabIsReadyOnlyInTheFrameThatRecordedIt)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    GlassViews views(device, {ViewSpec{}});
    ASSERT_TRUE(views.Ready());
    const uint64_t recorded = 100u;
    views.Declare(recorded);
    const SceneColorGrab& grab = views.Services().GetOrCreateTransmissionSceneGrab();
    ASSERT_TRUE(grab.GetGrabTexture(views.View(0), views.Frame()).IsValid()) << "positive control";
    ASSERT_TRUE(grab.GetGrabTextureRG(views.View(0), views.Frame()).IsValid()) << "positive control";
    FramePools otherPools(device);
    RenderGraph::RGFrame otherFrame(device, &otherPools.Persistent, &otherPools.Transient, &otherPools.Ring);
    otherFrame.BeginFrame(recorded);
    EXPECT_FALSE(grab.GetGrabTexture(views.View(0), otherFrame).IsValid())
        << "another frame with the same index finds the grab ready";
    views.Execute();
    views.Frame().BeginFrame(recorded + device->GetFramesInFlight());
    EXPECT_FALSE(grab.GetGrabTexture(views.View(0), views.Frame()).IsValid())
        << "a frame that recorded no grab finds the old one ready";
    EXPECT_FALSE(grab.GetGrabTextureRG(views.View(0), views.Frame()).IsValid());
}

// A multisampled source is resolved into the single-sample grab, with only the samples at the depth of sample zero
// when the view depth matches it. The world pass leaves the colour multisampled when its resolve target has
// another format.
TEST(SceneColorGrab, AMultisampledSourceIsResolved)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    GlassViews views(device, {ViewSpec{64u, 64u, 4u, TextureFormat::RGBA8_UNORM}});
    ASSERT_TRUE(views.Ready());
    views.Declare(0u);
    const std::vector<GlassGrab> grabs = views.GlassGrabs();
    ASSERT_EQ(grabs.size(), 1u) << "positive control: the view declares its glass pass";
    ASSERT_TRUE(grabs[0].Physical.IsValid()) << "the multisampled source declined the grab";
    EXPECT_EQ(device->GetTextureSampleCount(grabs[0].Physical), 1u);
    EXPECT_EQ(grabs[0].WriterName, std::string(kGrabName) + "Resolve");
    EXPECT_TRUE(views.Services().GetOrCreateTransmissionSceneGrab().IsDepthMatched(views.View(0), views.Frame()))
        << "the view depth has the sample count and extent of the colour";
    views.Execute();
}

// The resolve package reflects the colour, the depth and the options block, the three bindings the grab binds.
TEST(SceneColorGrab, TheResolvePackageReflectsItsThreeBindings)
{
    ShaderPackage package{};
    std::string error;
    ASSERT_TRUE(LoadShaderPkg("Shaders/scene_grab_resolve.shaderpkg", ShaderSourceKind::SpirV, package, &error))
        << error;
    const auto set = std::find_if(package.meta.Sets.begin(), package.meta.Sets.end(),
                                  [](const DescriptorSetMeta& candidate) { return candidate.Set == 0u; });
    ASSERT_NE(set, package.meta.Sets.end());
    std::vector<std::string> names(3);
    for (const DescriptorBindingMeta& binding : set->Bindings)
        if (binding.Binding < names.size())
            names[binding.Binding] = binding.Name;
    EXPECT_EQ(names[0], "uSrc");
    EXPECT_EQ(names[1], "uDepth");
    EXPECT_FALSE(names[2].empty()) << "the options block is not reflected";
}

// The resolve's loader refuses a package without the vertex and fragment stages and names them, so the grab's warning
// says why the multisampled source is not grabbed.
TEST(SceneColorGrab, TheResolveLoaderNamesAMissingStage)
{
    const DescriptorBinding source{0, DescriptorType::CombinedImageSampler, 1, kShaderStageFragment};
    DescriptorSetLayoutDesc layout{};
    PipelineDesc pipeline{};
    std::string error;
    ShaderPackage compute{};
    ASSERT_TRUE(LoadShaderPkg("Shaders/depth_resolve.shaderpkg", ShaderSourceKind::SpirV, compute, &error)) << error;
    error.clear();
    EXPECT_FALSE(RenderGraph::LoadFullscreenPipelineDesc("Shaders/depth_resolve.shaderpkg", ShaderSourceKind::SpirV,
                                                         "Test.Resolve", "Test.Resolve.Set0", {&source, 1}, layout,
                                                         pipeline, &error));
    EXPECT_NE(error.find("stage"), std::string::npos) << "reason: " << error;
    EXPECT_TRUE(layout.bindings.empty());
}
