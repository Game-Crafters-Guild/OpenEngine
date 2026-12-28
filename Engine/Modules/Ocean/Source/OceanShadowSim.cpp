#include "Ocean/OceanShadowSim.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Logger/Logger.h"
#include "Ocean/OceanShader/OceanShaderProgram.h"
#include "Rendering/Materials/Shader/ShaderLayoutShape.h"
#include "OceanShader/OceanShaderDirectory.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace GameEngine::Ocean
{
using namespace Rendering;
namespace
{
struct alignas(16) ShadowInputGPU
{
    Mathematics::Vector4 Rect;
    Mathematics::Vector4 Values;
};
struct alignas(16) ShadowParamsGPU
{
    OceanCascadeLayoutGPU Current{}, Previous{};
    Mathematics::Vector4 Simulation; // sea level, previous weight, soft jitter diameter, hard jitter diameter
    Mathematics::Vector4 Frame;      // history valid, seed, input count, pad
    // The view depth of a point p of the field's frame: dot(xyz, p) + w (the camera's forward, +Z).
    Mathematics::Vector4 ViewDepth;
    ShadowInputGPU Inputs[64]{};
};
static_assert(sizeof(ShadowParamsGPU) == 2352);

// World extent (m) of the field's finest layer; each coarser layer doubles it.
constexpr float kFieldBaseScale = 64.0f;

uint32 FieldResolution(const OceanShadowSettings &settings)
{
    return std::clamp(settings.Resolution, 32u, 1024u);
}

uint32 FieldLayerCount(const OceanShadowSettings &settings)
{
    return std::clamp(settings.CascadeCount, 1u, kMaxOceanLodCascades);
}

// Half the side of the square around the eye that the field reads: its coarsest layer, the snap of that layer to its
// texels, and the jitter disc around each texel.
float FieldReadHalfExtent(const OceanShadowSettings &settings)
{
    const float coarsest = kFieldBaseScale * static_cast<float>(1u << (FieldLayerCount(settings) - 1u));
    const float texel = coarsest / static_cast<float>(FieldResolution(settings));
    const float jitter = std::max({settings.JitterDiameter, settings.HardJitterDiameter, 0.0f});
    return 0.5f * coarsest + texel + 0.5f * jitter;
}
} // namespace
struct OceanShadowSim::History
{
    OceanCascadeArray Fields[2];
    uint32 Index = 0;
    OceanFrameStamp Declared;
    float Time = 0;
    Mathematics::Vector3 Sun;
    bool Valid = false;
};
OceanShadowSim::OceanShadowSim() = default;
OceanShadowSim::~OceanShadowSim()
{
    if (m_Device && m_Sampler.IsValid())
        m_Device->DestroySampler(m_Sampler);
}
bool OceanShadowSim::Initialize(IDevice *device)
{
    if (m_Pipeline.IsValid())
        return true;
    // A program that failed to load stays failed: logged once, no retry per frame.
    if (m_LoadFailed || !device)
        return false;
    m_LoadFailed = true;
    m_Device = device;
    const auto dir = OceanShaderDirectory("ocean_shadow_sim.comp");
    ShaderProgramCompileRequest req{};
    req.debugName = "ocean_shadow_sim";
    req.baseDirectory = dir;
    req.cacheRoot = ".Cache/Shaders";
    req.includeDirs = {dir.parent_path()};
    req.stages = {{"cs", "ocean_shadow_sim.comp", "main", {}}};
    ShaderProgramCompileResult result{};
    std::string error;
    const auto stage = LoadOceanShaderProgram(req, device->PreferredShaderSource(), result, &error)
                           ? result.stageBytes.find("cs")
                           : result.stageBytes.end();
    if (stage == result.stageBytes.end() || stage->second.empty())
    {
        Logger::Log::Error("Ocean shadows: ocean_shadow_sim failed to load, so water shadows stay off until "
                           "restart: {}",
                           error);
        return false;
    }
    m_Layout.debugName = "Ocean.Shadows.Set0";
    m_Layout.bindings = {{0, DescriptorType::UniformBuffer, 1, kShaderStageCompute},
                         {1, DescriptorType::CombinedImageSampler, 1, kShaderStageCompute},
                         {2, DescriptorType::StorageImage, 1, kShaderStageCompute},
                         {8, DescriptorType::UniformBuffer, 1, kShaderStageCompute},
                         {9, DescriptorType::CombinedImageSampler, 1, kShaderStageCompute}};
    Rendering::ApplyMetaImageShapeToLayout(result.meta, m_Layout);
    ComputePipelineDesc desc{};
    desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(stage->second));
    desc.DescriptorSetLayouts.push_back(device->InternDescriptorSetLayout(m_Layout));
    desc.DebugName = "Ocean.Shadows";
    m_Pipeline = device->InternComputePipeline(desc);
    if (!m_Sampler.IsValid())
        m_Sampler = device->CreateSampler(SamplerDesc::MaterialLinearClamp("Ocean.Shadows.Sampler"));
    m_LoadFailed = !m_Pipeline.IsValid() || !m_Sampler.IsValid();
    return !m_LoadFailed;
}
bool OceanShadowSim::DeclareForView(Engine::Renderer::Pipeline::ViewDeclare &d, const OceanParamsGPU &params,
                                    const OceanAnchor &anchor)
{
    const uint64 frame = d.Frame.FrameIndex();
    if (!m_Settings.Enabled)
    {
        m_Histories.Clear();
        return false;
    }
    const auto data = d.ResolveBuffer(Engine::Renderer::Pipeline::Names::Res::ShadowData);
    const auto array = d.Services.GetShadowMapArrayRG(d.Frame, d.View.id);
    const auto *resources = d.Services.Views().GetViewShadowResources(d.View.id);
    const auto *camera = d.Services.Views().FindCameraData(d.View.cameraId);
    if (!data.IsValid() || !array.IsValid() || !resources || !resources->shadowSampler.IsValid() || !camera ||
        !Initialize(d.Services.GetDevice()))
        return false;
    const uint32 resolution = FieldResolution(m_Settings);
    const uint32 count = FieldLayerCount(m_Settings);
    if (!m_ViewReleased)
        m_ViewReleased = d.Services.Views().RegisterViewReleased([this](ViewId view) { ReleaseView(view); });
    auto &slot = m_Histories.GetOrInsert(d.View.id);
    if (!slot || slot->Fields[0].GetResolution() != resolution || slot->Fields[0].GetLodCount() != count)
    {
        slot = std::make_unique<History>();
        const std::string prefix = "Ocean.Shadows.View" + std::to_string(d.View.id);
        for (uint32 i = 0; i < 2; ++i)
            if (!slot->Fields[i].Initialize(m_Device, resolution, count, TextureFormat::R16G16_FLOAT, kFieldBaseScale,
                                            (prefix + (i ? ".B" : ".A")).c_str()))
            {
                slot.reset();
                return false;
            }
    }
    auto &h = *slot;
    if (h.Declared.IsFrame(frame))
        return true;
    const float elapsed = params.Time - h.Time;
    float sunChange = 0;
    for (uint32 i = 0; i < 3; ++i)
        sunChange += std::abs(h.Sun[i] - params.SunDirection[i]);
    const bool history =
        h.Valid && elapsed >= 0 && elapsed < 1.0f && sunChange < 0.02f && h.Declared.PrecedesFrame(frame);
    const uint32 write = h.Index ^ 1u;
    const Mathematics::Vector3Int viewSector = Engine::Renderer::CameraRenderOriginSector(*camera);
    const OceanAnchor viewAnchor{viewSector.x, viewSector.z};
    const OceanSnapEye eye = OceanEyeInAnchor(*camera, viewAnchor);
    h.Fields[write].SnapToCamera(eye);
    const auto upload = d.Frame.AllocUpload<ShadowParamsGPU>();
    if (!upload.Valid())
        return false;
    ShadowParamsGPU u{};
    u.Current = h.Fields[write].GetLayout();
    u.Previous = h.Fields[h.Index].LayoutInAnchor(viewAnchor);
    u.Simulation[0] = params.SeaLevel;
    u.Simulation[1] =
        history ? std::pow(std::clamp(m_Settings.TemporalWeight, 0.0f, 0.9999f),
                           std::max(elapsed, 1.0f / 120.0f) * std::max(m_Settings.SimulationFrequency, 1.0f))
                : 0.0f;
    u.Simulation[2] = std::max(m_Settings.JitterDiameter, 0.0f);
    u.Simulation[3] = std::max(m_Settings.HardJitterDiameter, 0.0f);
    u.Frame[0] = history ? 1.0f : 0.0f;
    u.Frame[1] = static_cast<float>(frame % 4096u);
    // The field's frame has X and Z of the view's sector and a world Y. The view matrix's third row is the forward.
    const Mathematics::Vector3 forward(camera->view[0][2], camera->view[1][2], camera->view[2][2]);
    const Mathematics::Vector3 eyeInField(eye.X, static_cast<float>(Engine::Renderer::CameraEye(*camera).Y), eye.Z);
    u.ViewDepth = Mathematics::Vector4(forward.x, forward.y, forward.z, -Mathematics::Vector3::Dot(forward, eyeInField));
    uint32 inputCount = 0;
    for (const auto &input : m_Inputs)
    {
        if (input.Family != OceanInputFamily::Shadow || inputCount == 64u)
            continue;
        auto &target = u.Inputs[inputCount++];
        const Mathematics::Vector3 center =
            OceanPointInAnchor(Mathematics::Vector3(input.CenterX, 0.0f, input.CenterZ), anchor, viewAnchor);
        target.Rect[0] = center.x;
        target.Rect[1] = center.z;
        target.Rect[2] = input.ExtentX;
        target.Rect[3] = input.ExtentZ;
        target.Values[0] = input.Value[0];
        target.Values[1] = input.Value[1];
        target.Values[2] = input.Feather;
        target.Values[3] = static_cast<float>(input.Blend);
    }
    u.Frame[2] = static_cast<float>(inputCount);
    *upload.Ptr = u;
    const auto previous = h.Fields[h.Index].ImportRG(d.Frame), output = h.Fields[write].ImportRG(d.Frame);
    const auto pipe = m_Pipeline;
    const auto layout = m_Layout;
    const auto sampler = m_Sampler;
    const auto shadowSampler = resources->shadowSampler;
    d.Frame.AddPass(
        "OceanShadowAccumulate", PassPhase::kEarlySetup,
        [&](RenderGraph::RGPassBuilder &p) {
            p.Read(array, RenderGraph::RGTextureRead::SampledCompute);
            p.Read(previous, RenderGraph::RGTextureRead::SampledCompute);
            p.Write(output, RenderGraph::RGTextureWrite::Storage);
            if (data.Graph.IsValid())
                p.Read(data.Graph, RenderGraph::RGBufferRead::Uniform);
        },
        [pipe, layout, sampler, shadowSampler, previous, output, array, data, buffer = upload.Buffer,
         offset = upload.Offset, resolution, count](RenderGraph::RGContext &ctx) {
            auto *device = ctx.GetDevice();
            if (!device || !ctx.Cmd)
                return;
            const auto pso = device->GetOrCreateComputePipeline(pipe);
            if (!pso)
                return;
            DescriptorSetDesc desc{};
            desc.layout = layout;
            desc.transient = true;
            desc.debugName = "Ocean.Shadows.DS";
            const auto ds = device->CreateDescriptorSet(desc);
            device->UpdateBufferBinding(ds, 0, buffer, offset, sizeof(ShadowParamsGPU));
            device->UpdateCombinedImageSamplerBinding(ds, 1, ctx.GetTexture(previous), sampler);
            device->UpdateStorageImageBinding(ds, 2, ctx.GetTexture(output));
            device->UpdateBufferBinding(ds, 8, data.Buffer, data.Offset, data.Size);
            device->UpdateCombinedImageSamplerBinding(ds, 9, ctx.GetTexture(array), shadowSampler);
            ctx.Cmd->SetPipeline(pso);
            ctx.Cmd->BindDescriptorSet(0, ds, pso);
            ctx.Cmd->Dispatch((resolution + 7u) / 8u, (resolution + 7u) / 8u, count);
        });
    d.Frame.MarkOutput(output, RenderGraph::RGImageLayout::ShaderReadOnly);
    h.Index = write;
    h.Declared.Frame = frame;
    h.Time = params.Time;
    h.Valid = true;
    h.Sun = Mathematics::Vector3(params.SunDirection[0], params.SunDirection[1], params.SunDirection[2]);
    return true;
}
void OceanShadowSim::DeclareReaderSquares(Engine::Renderer::ShadowMapRenderFeature *shadows,
                                          std::span<const ViewDesc> views, float seaLevel, bool hasOcean)
{
    if (!shadows)
        return;
    m_ReaderSquares.clear();
    if (hasOcean && m_Settings.Enabled)
    {
        // The field runs for each view of a pipeline that holds the ocean, after the cull of the frame. A view that
        // does not run it gets a square that costs casters and loses no read.
        const float halfExtent = FieldReadHalfExtent(m_Settings);
        for (const ViewDesc &view : views)
        {
            if (view.DrawsWorld())
                m_ReaderSquares.push_back({view.id, halfExtent, seaLevel});
        }
    }
    shadows->SetEyeReaderSquares(m_ReaderSquares);
}
void OceanShadowSim::ReleaseView(ViewId view)
{
    m_Histories.Erase(view);
}
bool OceanShadowSim::FillSampling(ViewId view, uint64 frame, OceanShadowSamplingGPU &out) const
{
    out = {};
    const auto *history = m_Histories.Find(view);
    if (!history || !*history || !(*history)->Declared.IsFrame(frame))
        return false;
    out.Layout = (*history)->Fields[(*history)->Index].GetLayout();
    out.Channels[0] = m_Settings.HardChannelScale;
    out.Channels[1] = m_Settings.SoftChannelScale;
    out.Channels[2] = 1.0f;
    return true;
}
TextureHandle OceanShadowSim::GetTexture(ViewId view) const
{
    const auto *history = m_Histories.Find(view);
    return history && *history ? (*history)->Fields[(*history)->Index].GetTexture()
                                       : TextureHandle{};
}
RenderGraph::RGTexture OceanShadowSim::ImportRG(RenderGraph::RGFrame &frame, ViewId view) const
{
    const auto *history = m_Histories.Find(view);
    return history && *history ? (*history)->Fields[(*history)->Index].ImportRG(frame)
                                       : RenderGraph::RGTexture{};
}
} // namespace GameEngine::Ocean
