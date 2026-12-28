// The height fog and the box reflection probe 100 km and 6,371 km from the origin and across sector edges, through
// the production upload nodes, the ocean's planar mirror, the IBL feature's Env block, forward_fog.glsl
// (Shaders/height_fog_probe.comp) and ibl.glsl (Shaders/ibl_box_parallax_probe.comp); and the share of a planet's
// sky light that a view and its mirror publish. Part of RenderPipelineDeclareTests.
#include "Engine/Rendering/HeightFogParamsUBO.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/PipelineFrameResources.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneReflectionProbeEnvironmentSource.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanClipSim.h"
#include "Ocean/OceanPlanarReflection.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGGraph.h"
#include "Rendering/Core/ViewParamsLayout.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "ScopedPipelineFrame.h"
#include "SharedHeadlessDevice.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;
using Mathematics::Vector3;
using Mathematics::Vector4;
using Mathematics::WorldPosition;

namespace
{

constexpr float kNear = 0.1f;
constexpr float kRange = 1000.0f;
constexpr uint32_t kRingFrames = 2;
constexpr uint64_t kRingBytesPerFrame = 256 * 1024;
constexpr const char* kHeightFogProbe = "height_fog_probe.comp.spv";
constexpr const char* kParallaxProbe = "ibl_box_parallax_probe.comp.spv";
// Half a millimeter: two eyes this far on either side of a sector edge stand in two sectors and see one scene.
constexpr double kEdgeStep = 0.0005;
// The sector edge between sectors 98 and 99 on x (98.5 sectors), 100 km from the origin.
constexpr double kFarEdgeX = 100864.0;
// The sector edge between sectors 6221 and 6222 on x, on a planet's surface 6,371 km from its center.
constexpr double kEarthEdgeX = 6370816.0;
// The sector edge between sectors 0 and 1 on y.
constexpr double kVerticalEdgeY = 512.0;
const WorldPosition kNearBase{200.0, 0.0, 200.0};
const WorldPosition kFarBase{100000.0, 0.0, 100000.0};

// One sample of a probe shader: a sector-local position in its instance sector, and a direction.
struct ProbeSample
{
    Vector4 SectorLocal{};
    int32_t Sector[4]{};
    Vector4 Direction{};
};
static_assert(sizeof(ProbeSample) == 48, "ProbeSample mirrors the probes' std430 struct");

// A camera at `eye` that looks along `forward`, built as an editor builds it: the double eye through SetCameraEye.
CameraData CameraAt(const WorldPosition& eye, const Vector3& forward)
{
    const Vector3 eyeF = eye - WorldPosition{};
    CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(eyeF, eyeF + forward, Vector3{0.0f, 1.0f, 0.0f});
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0472f, 1.0f, kNear, kRange);
    camera.viewProj = camera.proj * camera.view;
    SetCameraEye(camera, eye);
    return camera;
}

ProbeSample SampleAt(const WorldPosition& point, const Vector3& direction = Vector3{})
{
    Mathematics::Vector3Int sector;
    Vector3 local;
    point.ToSector(sector, local);
    ProbeSample sample{};
    sample.SectorLocal = Vector4{local, 0.0f};
    sample.Sector[0] = sector.x;
    sample.Sector[1] = sector.y;
    sample.Sector[2] = sector.z;
    sample.Direction = Vector4{direction, 0.0f};
    return sample;
}

// Points ahead of `base` along +Z: a 7 x 7 grid 3 to 40 m away, 0 to 6 m high, 10 m wide.
std::vector<WorldPosition> PointsAhead(const WorldPosition& base)
{
    std::vector<WorldPosition> points;
    for (int row = 0; row < 7; ++row)
        for (int column = 0; column < 7; ++column)
            points.push_back(WorldPosition{base.X - 5.0 + column * (10.0 / 6.0), base.Y + row,
                                           base.Z + 3.0 + column * 2.0 + row * 4.0});
    return points;
}

// Declares the production ocean mirror of the view, as the ocean node does after the upload nodes.
class OceanMirrorNode final : public IRenderPipelineNode
{
  public:
    OceanMirrorNode(Ocean::OceanPlanarReflection& mirror, float seaLevel) : m_Mirror(mirror), m_SeaLevel(seaLevel) {}

    const char* GetTypeName() const override { return "OceanMirror"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override
    {
        Ocean::OceanParamsGPU params{};
        params.SeaLevel = m_SeaLevel;
        m_Mirror.DeclareForView(d, params, Ocean::OceanClipSim{}, {}, 1.0f);
    }

  private:
    Ocean::OceanPlanarReflection& m_Mirror;
    float m_SeaLevel = 0.0f;
};

// Publishes a sky backdrop for the view, as the sky node does, and keeps it for the test to find.
class SkyBackdropNode final : public IRenderPipelineNode
{
  public:
    explicit SkyBackdropNode(RenderGraph::RGTexture& published) : m_Published(published) {}

    const char* GetTypeName() const override { return "TestSkyBackdrop"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override
    {
        m_Published = d.Frame.ImportExternalTexture("RelativeFrameProbe.SkyBackdrop",
                                                    d.Services.Textures().GetDefaultBlackTexture(),
                                                    ResourceState::ShaderResource);
        d.PublishTexture(Names::Res::SkyBackdrop, m_Published);
    }

  private:
    RenderGraph::RGTexture& m_Published;
};

// The views of one frame through the production upload nodes, and the device objects of the probe runs.
class RelativeFrameScene
{
  public:
    explicit RelativeFrameScene(IDevice& device) : m_Device(device)
    {
        m_Ready = m_Services.Initialize(&device);
    }

    ~RelativeFrameScene()
    {
        if (m_Frame)
            m_Frame->Execute();
        if (m_DeviceFrameBegun)
            PresentEmptyFrame();
        m_Device.WaitForIdle();
        for (const DescriptorSetHandle set : m_Sets)
            m_Device.DestroyDescriptorSet(set);
        for (const TextureHandle texture : m_Textures)
            m_Device.DestroyTexture(texture);
        for (const BufferHandle buffer : m_Buffers)
            m_Device.DestroyBuffer(buffer);
        for (const SamplerHandle sampler : m_Samplers)
            m_Device.DestroySampler(sampler);
        m_Mirror.reset();
        m_SpineFrame.reset();
        m_Frame.reset();
        m_Ring.reset();
        m_Transient.reset();
        m_Persistent.reset();
        m_Instance.reset();
        m_Environment.reset();
        m_Services.Shutdown();
    }

    RelativeFrameScene(const RelativeFrameScene&) = delete;
    RelativeFrameScene& operator=(const RelativeFrameScene&) = delete;

    bool IsReady() const { return m_Ready; }
    RenderServices& Services() { return m_Services; }

    // A view of `camera` whose post-processing is `post`. Call before Declare.
    ViewId AddView(const CameraData& camera, const PostProcessSettings& post)
    {
        const CameraId cameraId = m_Services.Views().AllocateCamera("RelativeFrameCam");
        m_Services.Views().SetCameraData(cameraId, camera, {kNear, kRange});
        const ViewId viewId = m_Services.Views().AllocateView("RelativeFrameView", cameraId);
        m_Services.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
        m_Services.Views().SetViewTargets(viewId, 0, 0, 0, ViewClearConfig{});
        m_Services.Views().SetViewPostProcessOverride(viewId, post);
        m_Views.push_back(viewId);
        return viewId;
    }

    // Gives every view an ocean mirror across y = seaLevel, declared after the upload nodes. Call before Declare.
    void AddMirror(float seaLevel)
    {
        m_Mirror = std::make_unique<Ocean::OceanPlanarReflection>();
        Ocean::OceanPlanarReflection& mirror = *m_Mirror;
        m_Registry.Register(
            "OceanMirror", [&mirror, seaLevel] { return std::make_unique<OceanMirrorNode>(mirror, seaLevel); }, true);
    }

    // Gives every view a sky backdrop, declared before the mirror. Call before Declare.
    void AddSkyBackdrop()
    {
        RenderGraph::RGTexture& published = m_SkyBackdrop;
        m_Registry.Register(
            "TestSkyBackdrop", [&published] { return std::make_unique<SkyBackdropNode>(published); }, true);
        m_HasSkyBackdrop = true;
    }

    // The sky backdrop the last declared view published.
    RenderGraph::RGTexture SkyBackdrop() const { return m_SkyBackdrop; }

    // The live pass that writes the mirror target of `viewId`, kInvalidId without one.
    RenderGraph::RGPassId MirrorPass(ViewId viewId) const
    {
        const Ocean::OceanPlanarReflection::Mirror* mirror = m_Mirror ? m_Mirror->Find(viewId) : nullptr;
        if (mirror == nullptr || !m_Frame)
            return RenderGraph::kInvalidId;
        const RenderGraph::RGGraph& graph = m_Frame->Graph();
        for (RenderGraph::RGResourceId resource = 0; resource < graph.ResourceCount(); ++resource)
        {
            if (mirror->Name != graph.ResourceName(resource))
                continue;
            for (RenderGraph::RGPassId pass = 0; pass < graph.PassCount(); ++pass)
                if (graph.HasWriteAccess(pass, resource))
                    return pass;
        }
        return RenderGraph::kInvalidId;
    }

    const RenderGraph::RGGraph& Graph() const { return m_Frame->Graph(); }

    // The mirror view of `viewId`, 0 without one.
    ViewId MirrorView(ViewId viewId) const
    {
        const Ocean::OceanPlanarReflection::Mirror* mirror = m_Mirror ? m_Mirror->Find(viewId) : nullptr;
        return mirror ? mirror->ViewId : 0;
    }

    // Declares one frame: the ViewParams and HeightFogParams upload nodes of every view, then its mirror.
    void Declare()
    {
        Nodes::RegisterEngineNodeTypes(m_Registry);
        RenderPipelineBlueprint bp;
        bp.pipelineName = "RelativeFrameProbe";
        std::vector<const char*> types = {"ViewParamsUpload", "HeightFogParamsUpload"};
        if (m_HasSkyBackdrop)
            types.push_back("TestSkyBackdrop");
        if (m_Mirror)
        {
            // The mirror writes its view's frame-slotted light buffer: that write belongs inside a device frame.
            m_DeviceFrameBegun = m_Device.BeginFrame();
            EXPECT_TRUE(m_DeviceFrameBegun) << "the device began no frame for the mirror";
            types.push_back("OceanMirror");
            m_Services.BeginWorldDrawFrame();
            m_Services.BuildWorldBatchKeys();
        }
        for (const char* type : types)
        {
            RenderPipelineBlueprint::Pass pass;
            pass.id = type;
            pass.type = type;
            pass.enabled = true;
            pass.perView = true;
            pass.passJson = std::string(R"({"id":")") + type + R"(","type":")" + type + R"("})";
            bp.passes.push_back(pass);
        }
        m_Instance.emplace(m_Services, m_Registry);
        m_Instance->SetBlueprint(bp);
        m_Persistent.emplace(&m_Device);
        m_Transient.emplace(&m_Device);
        m_Ring.emplace(&m_Device, kRingFrames, kRingBytesPerFrame);
        m_Frame.emplace(&m_Device, &*m_Persistent, &*m_Transient, &*m_Ring);
        m_Frame->BeginFrame(0);
        if (m_Mirror)
            DeclareSpine();
        const std::vector<ViewDesc> views(m_Services.Views().GetViews().begin(), m_Services.Views().GetViews().end());
        std::vector<ViewTargetsRG> targets;
        for (const ViewId viewId : m_Views)
            targets.push_back(ViewTargetsRG{viewId, {}, {}, {}});
        m_Instance->Declare(*m_Frame, targets, views);
    }

    // A buffer the upload nodes published for `viewId`, or null.
    const PipelineBufferBindingRG* ViewBuffer(ViewId viewId, const char* name) const
    {
        const PipelineFrameResources* resources = m_Instance ? m_Instance->FrameResourcesFor(&*m_Frame) : nullptr;
        if (resources == nullptr)
            return nullptr;
        const auto found = resources->Buffers.find({viewId, name});
        return found != resources->Buffers.end() ? &found->second : nullptr;
    }

    // The Env block of an IBL feature whose source is a box reflection probe.
    BufferHandle EnvData(const SceneReflectionProbeEnvironmentDesc& probe)
    {
        m_Environment = std::make_unique<ImageBasedLightingFeature>();
        if (!m_Environment->Initialize(&m_Device))
            return {};
        auto source = std::make_unique<SceneReflectionProbeEnvironmentSource>(m_Services);
        source->SetProbe(probe);
        m_Environment->SetEnvironmentSource(std::move(source));
        return m_Environment->UploadEnvData(&m_Device);
    }

    // Dispatches the probe `shader` once per sample with `uniforms` bound by binding; the height fog probe also
    // gets a 1 x 1 sky backdrop. Nullopt when a piece is missing.
    std::optional<std::vector<Vector4>> RunProbe(const char* shader,
                                                 const std::vector<std::pair<uint32_t, PipelineBufferBindingRG>>& uniforms,
                                                 const std::vector<ProbeSample>& samples)
    {
        const std::string spvPath = std::string(ENGINE_TEST_BUILD_DIR) + "/Shaders/" + shader;
        std::ifstream file(spvPath, std::ios::binary);
        std::vector<uint8_t> spv{std::istreambuf_iterator<char>(file), {}};
        if (spv.empty())
        {
            ADD_FAILURE() << "missing probe shader " << spvPath;
            return std::nullopt;
        }
        const bool backdrop = std::string(shader) == kHeightFogProbe;
        DescriptorSetLayoutDesc layout{};
        for (const auto& [binding, buffer] : uniforms)
            layout.bindings.push_back({binding, DescriptorType::UniformBuffer, 1, kShaderStageCompute});
        if (backdrop)
            layout.bindings.push_back({53u, DescriptorType::CombinedImageSampler, 1, kShaderStageCompute});
        layout.bindings.push_back({10u, DescriptorType::StorageBuffer, 1, kShaderStageCompute});
        layout.bindings.push_back({11u, DescriptorType::StorageBuffer, 1, kShaderStageCompute});
        ComputePipelineDesc pipelineDesc{};
        pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(spv));
        pipelineDesc.DescriptorSetLayouts.push_back(m_Device.InternDescriptorSetLayout(layout));
        const auto pipeline = m_Device.GetOrCreateComputePipeline(m_Device.InternComputePipeline(pipelineDesc));
        DescriptorSetDesc setDesc{};
        setDesc.layout = layout;
        const DescriptorSetHandle set = m_Device.CreateDescriptorSet(setDesc);
        if (!pipeline.IsValid() || !set.IsValid())
            return std::nullopt;
        m_Sets.push_back(set);

        const std::vector<Vector4> zeros(samples.size());
        const size_t sampleBytes = samples.size() * sizeof(ProbeSample);
        const size_t resultBytes = zeros.size() * sizeof(Vector4);
        const BufferHandle sampleBuffer = HostBuffer(samples.data(), sampleBytes);
        const BufferHandle resultBuffer = HostBuffer(zeros.data(), resultBytes);
        for (const auto& [binding, buffer] : uniforms)
            m_Device.UpdateBufferBinding(set, binding, buffer.Buffer, buffer.Offset, buffer.Size);
        if (backdrop)
            m_Device.UpdateCombinedImageSamplerBinding(set, 53, BlackTexture(), LinearSampler());
        m_Device.UpdateStorageBufferBinding(set, 10, sampleBuffer, 0, sampleBytes);
        m_Device.UpdateStorageBufferBinding(set, 11, resultBuffer, 0, resultBytes);

        auto commands = m_Device.CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->SetPipeline(pipeline);
        commands->BindDescriptorSet(0, set, pipeline);
        commands->Dispatch(static_cast<uint32_t>(samples.size()), 1, 1);
        commands->End();
        m_Device.ExecuteCommandLists({commands.get()});
        m_Device.WaitForIdle();

        std::vector<Vector4> results(samples.size());
        const auto* mapped = static_cast<const Vector4*>(m_Device.MapBuffer(resultBuffer));
        std::copy(mapped, mapped + samples.size(), results.begin());
        m_Device.UnmapBuffer(resultBuffer);
        return results;
    }

    // Copies `bytes` of a published buffer to the host.
    void Read(const PipelineBufferBindingRG& buffer, void* out, size_t bytes)
    {
        const auto* mapped = static_cast<const uint8_t*>(m_Device.MapBuffer(buffer.Buffer));
        std::memcpy(out, mapped + buffer.Offset, bytes);
        m_Device.UnmapBuffer(buffer.Buffer);
    }

  private:
    // Runs the frame's GPU-driven spine over the views, as the editor does before the pipelines declare: the
    // mirror's draw stream needs this frame's culling, so its world pass declares.
    void DeclareSpine()
    {
        m_SpineFrame.emplace(m_Services.Spine(), *m_Frame);
        const RenderGraph::RGTexture color = m_Frame->ImportPersistentTexture(
            "RelativeFrameProbe.Color",
            TargetDesc(TextureFormat::R16G16B16A16_FLOAT, TextureUsage::RenderTarget | TextureUsage::ShaderResource));
        const RenderGraph::RGTexture depth = m_Frame->ImportPersistentTexture(
            "RelativeFrameProbe.Depth",
            TargetDesc(TextureFormat::D32_FLOAT, TextureUsage::DepthStencil | TextureUsage::ShaderResource));
        std::vector<ViewTargetsRG> targets;
        for (const ViewId viewId : m_Views)
            targets.push_back(ViewTargetsRG{viewId, color, depth, {}});
        RenderServices::FrameGraphBuildParamsRG params{};
        params.ViewTargets = std::span<const ViewTargetsRG>(targets);
        m_Services.Spine().BuildFrameGraph(*m_Frame, params);
    }

    static TextureDesc TargetDesc(TextureFormat format, TextureUsage usage)
    {
        TextureDesc desc{};
        desc.width = desc.height = 64;
        desc.depth = desc.mipLevels = desc.arrayLayers = desc.sampleCount = 1;
        desc.format = static_cast<uint32_t>(format);
        desc.usage = static_cast<uint32_t>(usage);
        return desc;
    }

    // Ends the device frame Declare began, so the next test's device frame waits on a submitted slot.
    void PresentEmptyFrame()
    {
        auto commands = m_Device.CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->End();
        m_Device.ExecuteCommandLists({commands.get()});
        m_Device.Present();
    }

    BufferHandle HostBuffer(const void* data, size_t bytes)
    {
        BufferDesc desc{};
        desc.size = bytes;
        desc.usage = static_cast<uint32_t>(BufferUsage::Uniform | BufferUsage::Storage);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        desc.debugName = "RelativeFrameProbe.Buffer";
        const BufferHandle buffer = m_Device.CreateBuffer(desc);
        if (buffer.IsValid())
        {
            m_Device.UpdateBuffer(buffer, 0, bytes, data);
            m_Buffers.push_back(buffer);
        }
        return buffer;
    }

    TextureHandle BlackTexture()
    {
        TextureDesc desc{};
        desc.width = desc.height = desc.depth = 1;
        desc.mipLevels = desc.arrayLayers = 1;
        desc.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        desc.debugName = "RelativeFrameProbe.Backdrop";
        const TextureHandle texture = m_Device.CreateTexture(desc);
        if (!texture.IsValid())
            return texture;
        m_Textures.push_back(texture);
        const std::array<float, 4> black{};
        const BufferHandle upload = m_Device.CreateUploadBuffer(sizeof(black), "RelativeFrameProbe.BackdropUpload");
        m_Device.UpdateBuffer(upload, 0, sizeof(black), black.data());
        auto commands = m_Device.CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::Undefined, ResourceState::CopyDest));
        commands->CopyBufferToTextureSubresource(upload, texture, 0, 0, 1, 1, 0, sizeof(black));
        commands->Barrier(
            ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopyDest, ResourceState::ShaderResource));
        commands->End();
        m_Device.ExecuteCommandLists({commands.get()});
        m_Device.WaitForIdle();
        m_Device.DestroyBuffer(upload);
        return texture;
    }

    SamplerHandle LinearSampler()
    {
        const SamplerHandle sampler = m_Device.CreateSampler(SamplerDesc::MaterialLinearClamp("RelativeFrameProbe.Linear"));
        if (sampler.IsValid())
            m_Samplers.push_back(sampler);
        return sampler;
    }

    IDevice& m_Device;
    bool m_Ready = false;
    RenderServices m_Services;
    RenderPipelineNodeRegistry m_Registry;
    std::optional<RenderPipelineInstance> m_Instance;
    std::optional<RenderGraph::RGResourcePool> m_Persistent;
    std::optional<RenderGraph::RGTransientPool> m_Transient;
    std::optional<RenderGraph::RGUploadRing> m_Ring;
    std::optional<RenderGraph::RGFrame> m_Frame;
    std::optional<Testing::ScopedPipelineFrame> m_SpineFrame;
    std::unique_ptr<ImageBasedLightingFeature> m_Environment;
    std::unique_ptr<Ocean::OceanPlanarReflection> m_Mirror;
    bool m_DeviceFrameBegun = false;
    bool m_HasSkyBackdrop = false;
    RenderGraph::RGTexture m_SkyBackdrop{};
    std::vector<ViewId> m_Views;
    std::vector<DescriptorSetHandle> m_Sets;
    std::vector<TextureHandle> m_Textures;
    std::vector<BufferHandle> m_Buffers;
    std::vector<SamplerHandle> m_Samplers;
};

// A dense height fog with its height falloff and a fine density noise: 8 m cells, so a sample moves through many.
PostProcessSettings NoisyHeightFog()
{
    PostProcessSettings post{};
    post.HeightFogIntensity = 1.0f;
    post.HeightFogDensity = 0.6f;
    post.HeightFogMaxDistance = 200.0f;
    post.HeightFogMaxOpacity = 1.0f;
    post.HeightFogBaseHeight = 1.0f;
    post.HeightFogTransitionLength = 20.0f;
    post.HeightFogTrackDirectionalLight = 0;
    post.HeightFogSkyEnabled = 0;
    post.HeightFogNoiseEnabled = 1;
    post.HeightFogNoiseScale = 8.0f;
    post.HeightFogNoiseStrength = 1.0f;
    return post;
}

// The height fog in front of `points` seen by a view of `camera`. Nullopt when a piece is missing.
std::optional<std::vector<Vector4>> HeightFogAt(IDevice& device, const CameraData& camera, const PostProcessSettings& post,
                                                const std::vector<WorldPosition>& points)
{
    RelativeFrameScene scene(device);
    if (!scene.IsReady())
        return std::nullopt;
    const ViewId viewId = scene.AddView(camera, post);
    scene.Declare();
    const PipelineBufferBindingRG* viewParams = scene.ViewBuffer(viewId, "ViewParams");
    const PipelineBufferBindingRG* fogParams = scene.ViewBuffer(viewId, "HeightFogParams");
    if (viewParams == nullptr || fogParams == nullptr)
    {
        ADD_FAILURE() << "the upload nodes published no ViewParams or HeightFogParams";
        return std::nullopt;
    }
    std::vector<ProbeSample> samples;
    for (const WorldPosition& point : points)
        samples.push_back(SampleAt(point));
    return scene.RunProbe(kHeightFogProbe, {{7u, *viewParams}, {52u, *fogParams}}, samples);
}

// The largest difference of in-scatter and of transmittance between two runs, over the largest in-scatter.
struct FogDifference
{
    double Scattering = 0.0;
    double Transmittance = 0.0;
};

FogDifference LargestDifference(const std::vector<Vector4>& a, const std::vector<Vector4>& b)
{
    float brightest = 1e-6f;
    for (const Vector4& fog : a)
        brightest = std::max({brightest, fog[0], fog[1], fog[2]});
    FogDifference largest{};
    for (size_t i = 0; i < a.size(); ++i)
    {
        for (int channel = 0; channel < 3; ++channel)
            largest.Scattering = std::max(largest.Scattering, std::abs(static_cast<double>(a[i][channel] - b[i][channel])) / brightest);
        largest.Transmittance = std::max(largest.Transmittance, std::abs(static_cast<double>(a[i][3] - b[i][3])));
    }
    return largest;
}

// The spread of the transmittance over a run: the fog must vary over the points, or a comparison proves nothing.
float TransmittanceSpread(const std::vector<Vector4>& fog)
{
    float lowest = 1.0f;
    float highest = 0.0f;
    for (const Vector4& sample : fog)
    {
        lowest = std::min(lowest, sample[3]);
        highest = std::max(highest, sample[3]);
    }
    return highest - lowest;
}

// A height fog that thickens toward the water, its height and distance layers added, at a fixed colour.
PostProcessSettings HazeOverWater(float baseHeight)
{
    PostProcessSettings post = NoisyHeightFog();
    post.HeightFogNoiseEnabled = 0;
    post.HeightFogDensity = 0.5f;
    post.HeightFogMaxDistance = 3000.0f;
    post.HeightFogBaseHeight = baseHeight;
    post.HeightFogTransitionLength = 150.0f;
    post.HeightFogLayerMode = 1;
    return post;
}

// Points of a far shore that the water reflects: 300 m to 1.5 km ahead of `eye` along +Z, 2 to 220 m above the
// water at `seaLevel`, 400 m wide.
std::vector<WorldPosition> ReflectedShore(const WorldPosition& eye, double seaLevel)
{
    std::vector<WorldPosition> points;
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
            points.push_back(WorldPosition{eye.X - 200.0 + column * 133.0, seaLevel + 2.0 + row * 72.0,
                                           eye.Z + 300.0 + column * 150.0 + row * 160.0});
    return points;
}

// Where the ray from the mirror eye (the eye reflected across y = seaLevel) to `point` rises through the water.
WorldPosition WaterCrossing(const WorldPosition& eye, const WorldPosition& point, double seaLevel)
{
    const double mirrorEyeY = 2.0 * seaLevel - eye.Y;
    const double t = (seaLevel - mirrorEyeY) / (point.Y - mirrorEyeY);
    return WorldPosition{eye.X + (point.X - eye.X) * t, seaLevel, eye.Z + (point.Z - eye.Z) * t};
}

// The height fog in front of each of `points` as the mirror of a view of `camera` over the water at `seaLevel`
// draws it, through the mirror's own published ViewParams and HeightFogParams. Nullopt when a piece is missing.
std::optional<std::vector<Vector4>> MirrorFogAt(IDevice& device, const CameraData& camera, const PostProcessSettings& post,
                                                float seaLevel, const std::vector<WorldPosition>& points)
{
    RelativeFrameScene scene(device);
    if (!scene.IsReady())
        return std::nullopt;
    const ViewId viewId = scene.AddView(camera, post);
    scene.AddMirror(seaLevel);
    scene.Declare();
    const ViewId mirrorView = scene.MirrorView(viewId);
    const PipelineBufferBindingRG* viewParams = mirrorView != 0 ? scene.ViewBuffer(mirrorView, "ViewParams") : nullptr;
    const PipelineBufferBindingRG* fogParams =
        mirrorView != 0 ? scene.ViewBuffer(mirrorView, "HeightFogParams") : nullptr;
    if (viewParams == nullptr || fogParams == nullptr)
    {
        ADD_FAILURE() << "the mirror published no ViewParams or HeightFogParams of its own";
        return std::nullopt;
    }
    std::vector<ProbeSample> samples;
    for (const WorldPosition& point : points)
        samples.push_back(SampleAt(point));
    return scene.RunProbe(kHeightFogProbe, {{7u, *viewParams}, {52u, *fogParams}}, samples);
}

// A 4 m box reflection probe at `center` whose capture position is `captureOffset` from it.
SceneReflectionProbeEnvironmentDesc BoxProbeAt(const WorldPosition& center, const Vector3& captureOffset)
{
    SceneReflectionProbeEnvironmentDesc desc{};
    desc.SourceKey = 1;
    desc.BoxProjection = true;
    desc.Position = center + captureOffset;
    desc.BoxCenter = center;
    desc.BoxHalfExtents = Vector3{4.0f, 3.0f, 5.0f};
    desc.BoxAxisX = Vector3{1.0f, 0.0f, 0.0f};
    desc.BoxAxisY = Vector3{0.0f, 1.0f, 0.0f};
    desc.BoxAxisZ = Vector3{0.0f, 0.0f, 1.0f};
    return desc;
}

// Receivers inside the box around `center`, each with a reflection direction that leaves the box.
std::vector<ProbeSample> ReflectionSamples(const WorldPosition& center)
{
    std::vector<ProbeSample> samples;
    for (int i = 0; i < 27; ++i)
    {
        const Vector3 offset{-3.0f + 3.0f * static_cast<float>(i % 3), -2.0f + 2.0f * static_cast<float>((i / 3) % 3),
                             -4.0f + 4.0f * static_cast<float>(i / 9)};
        const Vector3 direction = Vector3{0.3f - 0.1f * static_cast<float>(i % 5), 0.4f, 1.0f}.Normalize();
        samples.push_back(SampleAt(center + offset, direction));
    }
    return samples;
}

// The parallax-corrected reflection directions of `samples`, seen by the views of `cameras` that share one Env
// block of the box probe `probe`. Nullopt when a piece is missing.
std::optional<std::vector<std::vector<Vector4>>> ReflectionsAt(IDevice& device, const std::vector<CameraData>& cameras,
                                                               const SceneReflectionProbeEnvironmentDesc& probe,
                                                               const std::vector<ProbeSample>& samples)
{
    RelativeFrameScene scene(device);
    if (!scene.IsReady())
        return std::nullopt;
    std::vector<ViewId> views;
    for (const CameraData& camera : cameras)
        views.push_back(scene.AddView(camera, PostProcessSettings{}));
    scene.Declare();
    const BufferHandle env = scene.EnvData(probe);
    if (!env.IsValid())
    {
        ADD_FAILURE() << "the IBL feature uploaded no Env block";
        return std::nullopt;
    }
    const PipelineBufferBindingRG envBinding{env, 0, ImageBasedLightingFeature::kEnvDataBytes, {}};
    std::vector<std::vector<Vector4>> directions;
    for (const ViewId viewId : views)
    {
        const PipelineBufferBindingRG* viewParams = scene.ViewBuffer(viewId, "ViewParams");
        if (viewParams == nullptr)
        {
            ADD_FAILURE() << "the upload node published no ViewParams";
            return std::nullopt;
        }
        auto run = scene.RunProbe(kParallaxProbe, {{7u, *viewParams}, {21u, envBinding}}, samples);
        if (!run)
            return std::nullopt;
        directions.push_back(std::move(*run));
    }
    return directions;
}

// The reflection directions of `samples` before the parallax.
std::vector<Vector4> Directions(const std::vector<ProbeSample>& samples)
{
    std::vector<Vector4> directions;
    for (const ProbeSample& sample : samples)
        directions.push_back(sample.Direction);
    return directions;
}

double LargestDirectionDifference(const std::vector<Vector4>& a, const std::vector<Vector4>& b)
{
    double largest = 0.0;
    for (size_t i = 0; i < a.size(); ++i)
        for (int axis = 0; axis < 3; ++axis)
            largest = std::max(largest, std::abs(static_cast<double>(a[i][axis] - b[i][axis])));
    return largest;
}

} // namespace

// A box reflection probe 141 km from the origin bends the reflections of its receivers as the same probe near the
// origin does. The Env block holds the probe relative to its sector, and the shader moves it to the view's origin.
TEST(FogAndReflectionRelativeFrame, ABoxProbeAtAFarSectorReflectsAsNearTheOrigin)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    const Vector3 boxOffset{0.3f, 2.0f, 6.0f};
    const Vector3 captureOffset{0.7f, -0.4f, 1.3f};
    const Vector3 eyeOffset{0.0f, 1.7f, 0.0f};
    const auto nearRun = ReflectionsAt(*device, {CameraAt(kNearBase + eyeOffset, Vector3{0.0f, 0.0f, 1.0f})},
                                       BoxProbeAt(kNearBase + boxOffset, captureOffset),
                                       ReflectionSamples(kNearBase + boxOffset));
    const auto farRun = ReflectionsAt(*device, {CameraAt(kFarBase + eyeOffset, Vector3{0.0f, 0.0f, 1.0f})},
                                      BoxProbeAt(kFarBase + boxOffset, captureOffset),
                                      ReflectionSamples(kFarBase + boxOffset));
    ASSERT_TRUE(nearRun.has_value() && farRun.has_value());
    const double bend =
        LargestDirectionDifference((*nearRun)[0], Directions(ReflectionSamples(kNearBase + boxOffset)));
    ASSERT_GT(bend, 0.05) << "the parallax does not bend the near reflections: the instrument is void";
    const double difference = LargestDirectionDifference((*nearRun)[0], (*farRun)[0]);
    RecordProperty("largestDirectionDifference", std::to_string(difference));
    EXPECT_LT(difference, 1e-4) << "the far box bends its reflections differently";
}

// One Env block serves every view of a frame. Two views on either side of the sector edge at x = 100,864 m, so in
// two sectors, bend the reflections of the same receivers alike.
TEST(FogAndReflectionRelativeFrame, TwoViewsInAdjacentSectorsReadOneEnvBlockAlike)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    const WorldPosition edge{kFarEdgeX, 1.7, kFarBase.Z};
    const CameraData west = CameraAt(WorldPosition{edge.X - kEdgeStep, edge.Y, edge.Z}, Vector3{0.0f, 0.0f, 1.0f});
    const CameraData east = CameraAt(WorldPosition{edge.X + kEdgeStep, edge.Y, edge.Z}, Vector3{0.0f, 0.0f, 1.0f});
    ASSERT_EQ(CameraRenderOriginSector(west).x + 1, CameraRenderOriginSector(east).x) << "the views share a sector";
    const WorldPosition boxCenter = edge + Vector3{0.6f, 0.3f, 6.0f};
    const auto run = ReflectionsAt(*device, {west, east}, BoxProbeAt(boxCenter, Vector3{-0.5f, 0.2f, 0.9f}),
                                   ReflectionSamples(boxCenter));
    ASSERT_TRUE(run.has_value());
    for (size_t view = 0; view < run->size(); ++view)
        ASSERT_GT(LargestDirectionDifference((*run)[view], Directions(ReflectionSamples(boxCenter))), 0.05)
            << "the parallax does not bend the reflections of view " << view << ": the instrument is void";
    const double difference = LargestDirectionDifference((*run)[0], (*run)[1]);
    RecordProperty("largestDirectionDifference", std::to_string(difference));
    EXPECT_LT(difference, 1e-4) << "the two views read the probe's box at different places";
}

// Near the origin the Env block holds the probe position and the box center rounded to fp32, bit for bit, in
// sector (0,0,0).
TEST(FogAndReflectionRelativeFrame, InSectorZeroTheEnvBlockHoldsTheFp32Positions)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RelativeFrameScene scene(*device);
    ASSERT_TRUE(scene.IsReady());
    const SceneReflectionProbeEnvironmentDesc probe = BoxProbeAt(WorldPosition{198.13, 2.71, -40.07}, Vector3{0.37f, -0.21f, 0.13f});
    const BufferHandle env = scene.EnvData(probe);
    ASSERT_TRUE(env.IsValid());
    std::array<float, ImageBasedLightingFeature::kEnvDataBytes / sizeof(float)> block{};
    scene.Read(PipelineBufferBindingRG{env, 0, ImageBasedLightingFeature::kEnvDataBytes, {}}, block.data(),
               sizeof(block));
    // The std140 offsets of EnvDataUBO (env_data_ubo.glsl), in floats.
    constexpr size_t kProbePosition = 4;
    constexpr size_t kBoxCenter = 8;
    constexpr size_t kSector = 56;
    const Vector3 probeRounded = probe.Position - WorldPosition{};
    const Vector3 centerRounded = probe.BoxCenter - WorldPosition{};
    EXPECT_EQ(std::memcmp(&block[kProbePosition], &probeRounded.x, 3 * sizeof(float)), 0);
    EXPECT_EQ(std::memcmp(&block[kBoxCenter], &centerRounded.x, 3 * sizeof(float)), 0);
    EXPECT_EQ(block[kSector + 0], 0.0f);
    EXPECT_EQ(block[kSector + 1], 0.0f);
    EXPECT_EQ(block[kSector + 2], 0.0f);
}

// Two eyes half a millimeter on either side of a sector edge, 100 km (at +x and at -x) and 6,371 km from the origin,
// see the height fog and its density noise in front of the same points alike. Each view reads the noise in its own
// sector's frame.
TEST(FogAndReflectionRelativeFrame, AcrossASectorEdgeTheHeightFogNoiseIsContinuous)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    for (const double edgeX : {kFarEdgeX, kEarthEdgeX, -kFarEdgeX})
    {
        const WorldPosition edge{edgeX, 2.0, kFarBase.Z};
        const CameraData west = CameraAt(WorldPosition{edge.X - kEdgeStep, edge.Y, edge.Z}, Vector3{0.0f, 0.0f, 1.0f});
        const CameraData east = CameraAt(WorldPosition{edge.X + kEdgeStep, edge.Y, edge.Z}, Vector3{0.0f, 0.0f, 1.0f});
        ASSERT_EQ(CameraRenderOriginSector(west).x + 1, CameraRenderOriginSector(east).x) << "x = " << edgeX;
        const std::vector<WorldPosition> points = PointsAhead(edge);
        const auto westFog = HeightFogAt(*device, west, NoisyHeightFog(), points);
        const auto eastFog = HeightFogAt(*device, east, NoisyHeightFog(), points);
        ASSERT_TRUE(westFog.has_value() && eastFog.has_value());
        ASSERT_GT(TransmittanceSpread(*westFog), 0.05f) << "the fog does not vary over the points: the instrument is void";
        const FogDifference difference = LargestDifference(*westFog, *eastFog);
        const std::string where = edgeX == kFarEdgeX ? "far" : (edgeX == kEarthEdgeX ? "earthRadius" : "negativeFar");
        RecordProperty(where + "LargestScatteringDifference", std::to_string(difference.Scattering));
        RecordProperty(where + "LargestTransmittanceDifference", std::to_string(difference.Transmittance));
        EXPECT_LT(difference.Transmittance, 1e-3) << "the fog's transmittance steps at the sector edge, x = " << edgeX;
        EXPECT_LT(difference.Scattering, 1e-3) << "the fog's in-scatter steps at the sector edge, x = " << edgeX;
    }
}

// Two eyes half a millimeter below and above y = 512 m, the edge between sectors 0 and 1, see a height fog whose
// authored axis is tilted alike: the base height moves into each view's frame along the authored axis. The distance
// layer is off, so the height layer alone sets the fog and an eye height in the wrong frame changes it.
TEST(FogAndReflectionRelativeFrame, AcrossTheVerticalSectorEdgeATiltedHeightFogKeepsItsHeight)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    PostProcessSettings post = NoisyHeightFog();
    post.HeightFogNoiseEnabled = 0;
    post.HeightFogDistanceFogEnabled = 0;
    post.HeightFogBaseHeight = 552.0f;
    post.HeightFogMaxDistance = 60.0f;
    post.HeightFogAxisX = 0.2f;
    post.HeightFogAxisY = 1.0f;
    post.HeightFogAxisZ = 0.1f;
    const WorldPosition edge{kNearBase.X, kVerticalEdgeY, kNearBase.Z};
    const Vector3 down = Vector3{0.0f, -0.4f, 1.0f}.Normalize();
    const CameraData below = CameraAt(WorldPosition{edge.X, edge.Y - kEdgeStep, edge.Z}, down);
    const CameraData above = CameraAt(WorldPosition{edge.X, edge.Y + kEdgeStep, edge.Z}, down);
    ASSERT_EQ(CameraRenderOriginSector(below).y + 1, CameraRenderOriginSector(above).y) << "the eyes share a sector";
    std::vector<WorldPosition> points = PointsAhead(edge);
    for (WorldPosition& point : points)
        point.Y -= 12.0;
    const auto belowFog = HeightFogAt(*device, below, post, points);
    const auto aboveFog = HeightFogAt(*device, above, post, points);
    ASSERT_TRUE(belowFog.has_value() && aboveFog.has_value());
    ASSERT_GT(TransmittanceSpread(*belowFog), 0.05f) << "the fog does not vary over the points: the instrument is void";
    const FogDifference difference = LargestDifference(*belowFog, *aboveFog);
    RecordProperty("largestScatteringDifference", std::to_string(difference.Scattering));
    RecordProperty("largestTransmittanceDifference", std::to_string(difference.Transmittance));
    EXPECT_LT(difference.Transmittance, 1e-3) << "the fog's height steps at y = 512 m";
    EXPECT_LT(difference.Scattering, 1e-3) << "the fog's in-scatter steps at y = 512 m";
}

// In sector (0,0,0) the upload node writes the authored height fog: the base height bit for bit and no noise
// origin. Far from the origin the base height is the authored one minus the origin's height along the authored
// axis, and each octave's cell and fraction rebuild the origin's noise coordinate.
TEST(FogAndReflectionRelativeFrame, TheHeightFogUploadMovesTheFogIntoTheViewFrame)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    PostProcessSettings post = NoisyHeightFog();
    post.HeightFogBaseHeight = 3.3f;
    post.HeightFogAxisX = 0.2f;
    post.HeightFogAxisY = 1.0f;
    post.HeightFogAxisZ = 0.1f;
    RelativeFrameScene scene(*device);
    ASSERT_TRUE(scene.IsReady());
    const CameraData nearCamera = CameraAt(kNearBase + Vector3{0.0f, 2.0f, 0.0f}, Vector3{0.0f, 0.0f, 1.0f});
    const CameraData farCamera = CameraAt(kFarBase + Vector3{0.0f, 2.0f, 0.0f}, Vector3{0.0f, 0.0f, 1.0f});
    const ViewId nearView = scene.AddView(nearCamera, post);
    const ViewId farView = scene.AddView(farCamera, post);
    scene.Declare();
    const PipelineBufferBindingRG* nearParams = scene.ViewBuffer(nearView, "HeightFogParams");
    const PipelineBufferBindingRG* farParams = scene.ViewBuffer(farView, "HeightFogParams");
    ASSERT_TRUE(nearParams != nullptr && farParams != nullptr);
    HeightFogParamsUBO nearUbo{};
    HeightFogParamsUBO farUbo{};
    scene.Read(*nearParams, &nearUbo, sizeof(nearUbo));
    scene.Read(*farParams, &farUbo, sizeof(farUbo));

    EXPECT_EQ(std::memcmp(&nearUbo.baseHeight, &post.HeightFogBaseHeight, sizeof(float)), 0);
    HeightFogParamsUBO zeroOrigin{};
    EXPECT_EQ(std::memcmp(nearUbo.noiseOriginCell, zeroOrigin.noiseOriginCell, sizeof(zeroOrigin.noiseOriginCell)), 0);
    EXPECT_EQ(std::memcmp(nearUbo.noiseOriginFraction, zeroOrigin.noiseOriginFraction,
                          sizeof(zeroOrigin.noiseOriginFraction)),
              0);

    const WorldPosition origin = WorldPosition::FromSector(CameraRenderOriginSector(farCamera), Vector3{});
    const double axisLength = std::sqrt(0.2 * 0.2 + 1.0 + 0.1 * 0.1);
    const double expectedBase = static_cast<double>(post.HeightFogBaseHeight) -
                                (origin.X * 0.2 + origin.Y * 1.0 + origin.Z * 0.1) / axisLength;
    EXPECT_NEAR(farUbo.baseHeight, expectedBase, std::abs(expectedBase) * 1e-6);
    const double originAxes[3] = {origin.X, origin.Y, origin.Z};
    for (int axis = 0; axis < 3; ++axis)
    {
        const double coordinate = originAxes[axis] / static_cast<double>(post.HeightFogNoiseScale);
        EXPECT_EQ(farUbo.noiseOriginCell[0][axis], static_cast<float>(std::floor(coordinate))) << "axis " << axis;
        EXPECT_NEAR(farUbo.noiseOriginCell[0][axis] + farUbo.noiseOriginFraction[0][axis], coordinate, 1e-4)
            << "axis " << axis;
    }
}

// The ocean mirror fogs a reflected point by the light's path from the water to the point: the fog its mirror
// view reads equals the fog a view at the water crossing sees in front of the point. The water surface adds the
// fog between the eye and the water. Cases: an eye under the fog's base near the origin, an eye 640 m above the
// fog (its mirror eye stands two sectors lower), and both 100 km from the origin.
TEST(FogAndReflectionRelativeFrame, TheOceanMirrorFogsAReflectedPointFromTheWaterToThePoint)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    struct Case
    {
        const char* Name;
        WorldPosition Eye;
        float SeaLevel;
        float FogBase;
    };
    const Case cases[] = {
        {"belowTheFogBase", WorldPosition{kNearBase.X, 12.0, kNearBase.Z}, 5.0f, 40.0f},
        {"highAboveTheFog", WorldPosition{kNearBase.X, 645.0, kNearBase.Z}, 5.0f, 40.0f},
        {"farBelowTheFogBase", WorldPosition{kFarBase.X, 12.0, kFarBase.Z}, 5.0f, 40.0f},
        {"farHighAboveTheFog", WorldPosition{kFarBase.X, 645.0, kFarBase.Z}, 5.0f, 40.0f},
    };
    const Vector3 forward = Vector3{0.0f, -0.05f, 1.0f}.Normalize();
    for (const Case& test : cases)
    {
        const PostProcessSettings post = HazeOverWater(test.FogBase);
        const std::vector<WorldPosition> points = ReflectedShore(test.Eye, test.SeaLevel);
        const auto mirrorFog = MirrorFogAt(*device, CameraAt(test.Eye, forward), post, test.SeaLevel, points);
        ASSERT_TRUE(mirrorFog.has_value()) << test.Name;

        std::vector<Vector4> pathFog;
        for (const WorldPosition& point : points)
        {
            const WorldPosition crossing = WaterCrossing(test.Eye, point, test.SeaLevel);
            const auto fog = HeightFogAt(*device, CameraAt(crossing, (point - crossing).Normalize()), post, {point});
            ASSERT_TRUE(fog.has_value()) << test.Name;
            pathFog.push_back(fog->front());
        }
        ASSERT_GT(TransmittanceSpread(pathFog), 0.05f) << test.Name << ": the fog does not vary over the points";
        const FogDifference difference = LargestDifference(pathFog, *mirrorFog);
        RecordProperty(std::string(test.Name) + "LargestScatteringDifference", std::to_string(difference.Scattering));
        RecordProperty(std::string(test.Name) + "LargestTransmittanceDifference",
                       std::to_string(difference.Transmittance));
        EXPECT_LT(difference.Transmittance, 2e-3) << test.Name << ": the reflection's fog is not the water-to-point fog";
        EXPECT_LT(difference.Scattering, 2e-3) << test.Name << ": the reflection's fog light is not the water-to-point light";
    }
}

// The ocean mirror's world pass draws with the height fog keyword and reads the view's sky backdrop, so the
// reflection takes the fog and its color from the sky as the view does.
TEST(FogAndReflectionRelativeFrame, TheOceanMirrorPassDrawsTheHeightFogWithTheSkyBackdrop)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    const float seaLevel = 5.0f;
    RelativeFrameScene scene(*device);
    ASSERT_TRUE(scene.IsReady());
    const ViewId viewId = scene.AddView(CameraAt(WorldPosition{kNearBase.X, 12.0, kNearBase.Z},
                                                 Vector3{0.0f, -0.05f, 1.0f}.Normalize()),
                                        HazeOverWater(40.0f));
    scene.AddSkyBackdrop();
    scene.AddMirror(seaLevel);
    scene.Declare();

    const ViewId mirrorView = scene.MirrorView(viewId);
    ASSERT_NE(mirrorView, 0u) << "the view has no mirror";
    const RenderGraph::RGPassId mirrorPass = scene.MirrorPass(viewId);
    ASSERT_NE(mirrorPass, RenderGraph::kInvalidId) << "the mirror declared no world pass";
    const std::optional<MaterialKeyword> keywords = scene.Services().GetWorldPassKeywords(mirrorView);
    ASSERT_TRUE(keywords.has_value()) << "the mirror's world pass recorded no keywords";
    EXPECT_TRUE(HasKeyword(*keywords, MaterialKeyword::HeightFog)) << "the mirror's world pass draws no height fog";
    ASSERT_TRUE(scene.SkyBackdrop().IsValid()) << "the view published no sky backdrop";
    EXPECT_TRUE(scene.Graph().HasReadAccess(mirrorPass, scene.SkyBackdrop().Id))
        << "the mirror's world pass does not read the view's sky backdrop";
}

namespace
{
// A sky source whose environment block holds the sky light of a sphere of radius `radius` whose top stands at the
// origin.
class SphereSkyLightSource final : public IEnvironmentSource
{
  public:
    explicit SphereSkyLightSource(float radius)
    {
        m_Scale.PlanetCenterWS = Vector3{0.0f, -radius, 0.0f};
        m_Scale.PlanetRadius = radius;
        m_Scale.AtmosphereThickness = 100000.0f;
    }
    const char* Name() const override { return "SphereSkyLightSource"; }
    EnvironmentSourceIdentity Identity() const override { return {EnvironmentSourceKind::Sky}; }
    uint64_t InputDigest() const override { return 1u; }
    bool HasActiveContent() const override { return true; }
    EnvironmentSkyLightScale SkyLightScale() const override { return m_Scale; }
    void ScheduleBake(const EnvironmentBakeContext&) override {}

  private:
    EnvironmentSkyLightScale m_Scale{};
};
} // namespace

// The shaders mix the plain light into a planet's light by the view's share, ge_skyLight.x of its ViewParams. A
// camera 190 m over the ground under it publishes the height rule's share there, and its ocean mirror, which draws
// with the view's sky light keyword, publishes the same share.
TEST(FogAndReflectionRelativeFrame, TheViewAndItsOceanMirrorPublishTheViewsShareOfThePlanetLight)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    constexpr float kHeight = 190.0f;
    constexpr float kPlanetRadius = 600000.0f;
    RelativeFrameScene scene(*device);
    ASSERT_TRUE(scene.IsReady());
    auto& ibl = scene.Services().EnsureFeature<ImageBasedLightingFeature>();
    ibl.SetEnvironmentSource(std::make_unique<SphereSkyLightSource>(kPlanetRadius));
    const ViewId viewId = scene.AddView(
        CameraAt(WorldPosition{0.0, kHeight, 0.0}, Vector3{0.0f, -0.05f, 1.0f}.Normalize()), PostProcessSettings{});
    ibl.SetSkyLightViewGround(viewId, 0.0f);
    scene.AddMirror(5.0f);
    scene.Declare();

    const float expected = SkyLightViewPlanetShare(SkyLightWorld::Sphere, kHeight);
    ASSERT_GT(expected, 0.0f);
    ASSERT_LT(expected, 1.0f);
    const PipelineBufferBindingRG* viewParams = scene.ViewBuffer(viewId, "ViewParams");
    ASSERT_NE(viewParams, nullptr) << "the upload node published no ViewParams";
    ViewParamsUBO view{};
    scene.Read(*viewParams, &view, sizeof(view));
    EXPECT_NEAR(view.ge_skyLight[0], expected, 1.0e-3f) << "the view's ViewParams lost its share";

    const ViewId mirrorView = scene.MirrorView(viewId);
    ASSERT_NE(mirrorView, 0u) << "the view has no mirror";
    const PipelineBufferBindingRG* mirrorParams = scene.ViewBuffer(mirrorView, "ViewParams");
    ASSERT_NE(mirrorParams, nullptr) << "the mirror published no ViewParams of its own";
    ViewParamsUBO mirror{};
    scene.Read(*mirrorParams, &mirror, sizeof(mirror));
    EXPECT_NEAR(mirror.ge_skyLight[0], expected, 1.0e-3f) << "the mirror's ViewParams lost the view's share";
}
