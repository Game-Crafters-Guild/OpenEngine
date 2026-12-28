#include "Engine/Rendering/Pipeline/Nodes/AutoExposureNode.h"

#include "Engine/Rendering/Exposure.h"
#include "Engine/Rendering/ExposureReadbackFeature.h"
#include "Engine/Rendering/IncidentLightMeter.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/Pipeline/Nodes/DepthResolveNode.h"
#include "Engine/Rendering/Pipeline/Nodes/PipelineNodeUtils.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/ViewExposureCompensation.h"
#include "Engine/Rendering/Pipeline/ViewExposureHistory.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderServices.h"

#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/NamedPushConstantWriter.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace GameEngine::Engine::Renderer { using namespace ::GameEngine::Rendering; }

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;

namespace
{
constexpr uint32_t kBinCount = 256u;
// Two histograms, geometry then sky (far plane); layout owned by auto_exposure_histogram.comp.
constexpr uint32_t kHistogramCount = 2u;
constexpr uint32_t kHistogramBytes = kHistogramCount * kBinCount * sizeof(uint32_t); // 2048
// {float scale; uint valid; float preExposure, previousPreExposure} — layout owned by the CPU mirror.
constexpr uint32_t kExposureStateBytes = ExposureReadbackFeature::kStateBytes;
constexpr float kMaxAdaptDt = 0.1f;                                // clamp dt so a hitch can't snap exposure

constexpr const char* kExposurePublishName = Names::Res::ExposureHistory;

// The draws skipped so far: the device's lookups that found a pipeline still building, plus the colour
// serves that found no pipeline. A serve whose fallback variant then draws counts too: it only delays
// the trust, which kMaxShownSecondsWithoutHistory bounds. Both counts only grow.
uint64_t SkippedDrawCount(const IDevice& device, const PipelineVariantCache& variants)
{
    return device.GetBuildingPipelineLookupCount() + variants.GetUnservedColorServeCount();
}

// Writes the set-0 binding of each name in `names` to `outBindings`, once when the shader loads, because each pass
// writes every binding of its shader. False, with an error, when the shader at `path` does not declare a name.
bool ResolveSet0Bindings(const ShaderMeta& meta, const DescriptorSetLayoutDesc& layout, const char* path,
                         std::span<const std::string_view> names, std::span<uint32_t> outBindings)
{
    Detail::Set0Slots slots;
    Detail::ResolveSet0Slots(meta, layout, slots);
    for (size_t i = 0; i < names.size(); ++i)
    {
        const Detail::Set0Slot* slot = slots.Find(names[i]);
        if (!slot)
        {
            LOG_ERROR("AutoExposureNode: {} declares no set-0 binding '{}'; rebuild the shader package", path,
                      names[i]);
            return false;
        }
        outBindings[i] = slot->Binding;
    }
    return true;
}
}

bool AutoExposureNode::Initialize(std::string nodeId, std::string nodeJson, std::string* /*outError*/)
{
    m_Id = std::move(nodeId);
    try
    {
        auto j = nlohmann::json::parse(nodeJson);
        if (j.is_object() && j.contains("input") && j["input"].is_string())
            m_InputKey = j["input"].get<std::string>();
    }
    catch (const std::exception&)
    {
        // Keep defaults on malformed config.
    }
    return true;
}

void AutoExposureNode::Declare(RenderPipelineInstance& instance, const PipelineDeclareContext& ctx)
{
    // DeclareForView carries no dt, so latch it here (Declare runs once/frame before the view loop).
    m_DeltaTimeSeconds = ctx.DeltaTimeSeconds;
    if (auto* dev = instance.GetRenderServices().GetDevice())
    {
        LoadShaders(dev);
        // The texture service owns the sampler: the node never destroys it.
        if (!m_Sampler.IsValid())
            m_Sampler = instance.GetRenderServices().Textures().GetSampler(SamplerPreset::PointClamp);
        m_SkippedDrawsAtDeclare = SkippedDrawCount(*dev, instance.GetRenderServices().Materials().Variants());
    }
}

void AutoExposureNode::DeclareForView(ViewDeclare& d)
{
    // The exposure-history buffer must always exist as a resolvable resource, even when
    // auto-exposure is off: the Tonemap node unconditionally declares it, and FullscreenShaderNode
    // SKIPS ITS ENTIRE STAGE if a declared buffer fails to resolve — so a missing buffer would drop
    // tonemapping on every scene. ResolveViewExposureHistory materializes the graph's resource, or
    // imports and publishes one for a graph that declares none.
    const PipelineBufferBindingRG resolved = ResolveViewExposureHistory(d);
    if (!resolved.IsValid())
        return;
    // Under-size guard: a blueprint that declares "ExposureHistory" smaller than the state struct
    // would silently truncate the adaptation state on write. The materializer sizes buffers from
    // the blueprint and cannot know a consumer's stride, so the consuming node is the practical
    // authority. Warn-once (persistent, so it cannot spam per frame).
    if (resolved.Size < kExposureStateBytes && !m_WarnedExposureHistoryUnderSize)
    {
        m_WarnedExposureHistoryUnderSize = true;
        Logger::Log::Warning(
            "AutoExposureNode '{}': resolved '{}' buffer is {} bytes but the exposure state "
            "needs {} — declared size is too small; adaptation state will be truncated",
            m_Id, kExposurePublishName, resolved.Size, kExposureStateBytes);
    }
    const RenderGraph::RGBuffer exposure = resolved.Graph;

    // The metering passes only run when auto-exposure is the active mode (and the shaders loaded).
    // When off, the published buffer is simply not updated and the tonemap ignores it
    // (useAutoExposure == 0).
    if (!m_HistogramPipelineId.IsValid() || !m_ResolvePipelineId.IsValid())
        return;
    const PostProcessSettings settings =
        d.Services.GetEffectivePostProcessSettings(d.View.id, d.View.worldId);
    if (!settings.IsAutoExposureActive())
        return;

    // The lights meter reads the light falling on the world, never the frame: no histogram pass.
    // Until the environment's first reading lands there is nothing to meter, so the resolve does not
    // run and the history holds (a fresh view falls back to its static exposure in the tonemap).
    const bool lightsMeter =
        settings.AutoExposureMeter == static_cast<int32>(Components::ExposureMeter::Lights);
    float lightsLogLuminance = 0.0f;
    if (lightsMeter)
    {
        const std::optional<IncidentLight> light = MeasureViewIncidentLight(d.Services, d.View);
        if (!light)
            return;
        lightsLogLuminance = Rendering::MeteredLogLuminance(IncidentLightEv100(*light));
    }

    // Per-view histogram (also persistent; zero-filled at the top of the histogram
    // pass each frame, so first-use garbage and pool-recycled contents never meter).
    // The resolve binds it under either meter; only the picture meter fills and reads it.
    Rendering::BufferDesc histDesc{};
    histDesc.size = kHistogramBytes;
    // TransferDst: zero-filled via FillBuffer at the top of the histogram pass.
    histDesc.usage = static_cast<uint32_t>(BufferUsage::Storage) |
                     static_cast<uint32_t>(BufferUsage::TransferDst);
    histDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    const std::string& histName = d.ViewName(m_HistogramPrefix);
    histDesc.debugName = histName.c_str();
    const RenderGraph::RGBuffer histogram = d.Frame.ImportPersistentBuffer(histName.c_str(), histDesc);
    if (!histogram.IsValid())
        return;

    if (!lightsMeter && !DeclareHistogramPass(d, histogram, exposure))
        return;

    const PipelineBufferBindingRG compensation = ResolveViewExposureCompensation(d);
    if (!compensation.IsValid())
        return;

    const float dt = m_DeltaTimeSeconds;
    const uint32_t exposureMeter = lightsMeter ? 1u : 0u;
    // A hidden view meters frames that the player does not see: the smoothing starts again at the
    // first trusted frame after them.
    const uint32_t viewKey = static_cast<uint32_t>(d.View.id);
    const bool shown = !d.View.worldHidden;
    if (!shown)
    {
        m_ViewsWithShownHistory.Erase(viewKey);
        m_ShownSecondsWithoutHistory.Erase(viewKey);
    }
    const uint64_t skippedDrawsAtDeclare = m_SkippedDrawsAtDeclare;
    const PipelineVariantCache* variants = &d.Services.Materials().Variants();

    // Pass 2: the metered average (picture: the histograms, geometry with the sky as a ceiling; lights:
    // the incident reading) -> adapted LINEAR exposure (single thread). Reads the histograms + previous
    // exposure, writes the new exposure.
    d.Frame.AddComputePass(
        d.PassName("AutoExposureResolve").c_str(), Rendering::PassPhase::kDefault,
        [&](RenderGraph::RGPassBuilder& p)
        {
            p.Read(histogram, RenderGraph::RGBufferRead::Storage);
            p.Read(exposure, RenderGraph::RGBufferRead::Storage);
            p.Write(exposure, RenderGraph::RGBufferWrite::Storage);
            p.Write(compensation.Graph, RenderGraph::RGBufferWrite::Storage);
        },
        [this, histogram, exposure, compensation, settings, dt, exposureMeter, lightsLogLuminance, viewKey, shown,
         skippedDrawsAtDeclare, variants](RenderGraph::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            auto* cl = ctx.Cmd;
            if (!dev || !cl)
                return;
            const auto histBuf = ctx.GetBuffer(histogram);
            const auto expBuf = ctx.GetBuffer(exposure);
            if (!histBuf.IsValid() || !expBuf.IsValid())
                return;

            // The device keeps the set while the buffers stay the same.
            const std::array<DescriptorWrite, 3> writes = {{
                {.Binding = m_ResolveBindings[0],
                 .Type = DescriptorType::StorageBuffer,
                 .Buffer = histBuf,
                 .Range = kHistogramBytes},
                {.Binding = m_ResolveBindings[1],
                 .Type = DescriptorType::StorageBuffer,
                 .Buffer = expBuf,
                 .Range = kExposureStateBytes},
                {.Binding = m_ResolveBindings[2],
                 .Type = DescriptorType::StorageBuffer,
                 .Buffer = compensation.Buffer,
                 .Offset = compensation.Offset,
                 .Range = compensation.Size},
            }};
            const DescriptorSetHandle ds =
                dev->GetOrCreateDescriptorSet(m_ResolveSet0Desc.layout, writes, m_ResolveSet0Desc.debugName);

            PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_ResolvePipelineId);
            if (!pipe.IsValid())
                return;
            cl->SetPipeline(pipe);
            // The passes that draw the metered frame record ahead of the resolve: a draw skipped since Declare
            // is a draw of this frame.
            const bool complete = SkippedDrawCount(*dev, *variants) == skippedDrawsAtDeclare;
            const uint32_t resetHistory = TakeHistoryReset(viewKey, shown, complete, dt) ? 1u : 0u;
            if (m_ResolveMeta && !m_ResolveMeta->PushConstants.empty())
            {
                NamedPushConstantWriter pcw(*m_ResolveMeta, m_ResolveMeta->PushConstants[0].Name);
                if (pcw.IsValid())
                {
                    const float clampedDt = dt < 0.0f ? 0.0f : (dt > kMaxAdaptDt ? kMaxAdaptDt : dt);
                    for (const auto& member : m_ResolveMeta->PushConstants[0].Block.Members)
                    {
                        if (member.Name == "deltaTime")
                            pcw.Add("deltaTime", clampedDt);
                        else if (member.Name == "resetHistory")
                            pcw.Add("resetHistory", resetHistory);
                        else if (member.Name == "exposureMeter")
                            pcw.Add("exposureMeter", exposureMeter);
                        else if (member.Name == "lightsLogLuminance")
                            pcw.Add("lightsLogLuminance", lightsLogLuminance);
                        else
                            (void)settings.TryWriteField(member.Name, pcw);
                    }
                    pcw.Flush(cl);
                }
            }
            cl->BindDescriptorSet(0, ds, pipe);
            cl->Dispatch(1, 1, 1);
        });

    // Opted-in views only (the editor Scene View's Fixed-EV handoff): copy the
    // adaptation state into the feature's readback ring so the CPU can observe
    // the metered exposure. Declared after the resolve so the copy reads THIS
    // frame's adapted value; the ring slot is host-visible and resolves on the
    // submission token (RGReadbackRing contract).
    if (auto* readback = d.Services.GetFeature<ExposureReadbackFeature>();
        readback && readback->IsReadbackEnabled(d.View.id))
    {
        if (const Rendering::BufferHandle slot =
                readback->AcquireSlotRG(d.Services.GetDevice(), d.Frame, d.View.id);
            slot.IsValid())
        {
            d.Frame.AddPass(
                d.PassName("AutoExposureReadback").c_str(), Rendering::PassPhase::kDefault,
                [&](RenderGraph::RGPassBuilder& p)
                {
                    p.Read(exposure, RenderGraph::RGBufferRead::CopySrc);
                    // CPU-consumed output — the ring slot is not a graph resource.
                    p.PreventCulling();
                },
                [exposure, slot](RenderGraph::RGContext& ctx)
                {
                    auto* cl = ctx.Cmd;
                    if (!cl)
                        return;
                    const auto src = ctx.GetBuffer(exposure);
                    if (src.IsValid())
                        cl->CopyBuffer(src, slot, kExposureStateBytes);
                });
        }
    }
}

void AutoExposureNode::RequestPipelinesAhead(const ViewPipelinesAhead& ahead)
{
    // The gates of DeclareForView: the loaded shaders and auto exposure active. The lights meter
    // declares no histogram pass.
    IDevice* device = ahead.Services.GetDevice();
    if (!device)
        return;
    LoadShaders(device);
    if (!m_HistogramPipelineId.IsValid() || !m_ResolvePipelineId.IsValid())
        return;
    const PostProcessSettings settings =
        ahead.Services.GetEffectivePostProcessSettings(ahead.View.id, ahead.View.worldId);
    if (!settings.IsAutoExposureActive())
        return;
    device->RequestComputePipeline(m_ResolvePipelineId);
    if (settings.AutoExposureMeter != static_cast<int32>(Components::ExposureMeter::Lights))
        device->RequestComputePipeline(m_HistogramPipelineId);
}

bool AutoExposureNode::DeclareHistogramPass(ViewDeclare& d, RenderGraph::RGBuffer histogram,
                                            RenderGraph::RGBuffer exposure)
{
    // Meter the configured input (pre-exposure, so the histogram sees un-exposed scene luminance —
    // no exposure feedback loop). Shipped graphs point this at the last pre-bloom chain value so
    // bloom energy and HDR grading don't bias adaptation.
    const RenderGraph::RGTexture hdr = d.ResolveTexture(m_InputKey);
    if (!hdr.IsValid())
    {
        // Loud once: a typo'd/missing input silently freezing eye adaptation
        // is otherwise undiagnosable from the outside.
        if (!m_WarnedUnresolvedInput)
        {
            m_WarnedUnresolvedInput = true;
            Logger::Log::Warning(
                "AutoExposureNode '{}': metering input '{}' does not resolve in this rendergraph; "
                "auto-exposure will not update",
                m_Id, m_InputKey);
        }
        return false;
    }
    // The view's resolved depth splits the frame into geometry and sky (the far plane). The depth
    // after the world and the water when the ocean surface step or the fog resolved it this frame
    // (the sea is scene, not sky), else the view's resolved depth, which every shipped rendergraph
    // publishes.
    const RenderGraph::RGTexture depth = ResolveSceneDepth(d);
    if (!depth.IsValid())
    {
        if (!m_WarnedUnresolvedDepth)
        {
            m_WarnedUnresolvedDepth = true;
            Logger::Log::Warning(
                "AutoExposureNode '{}': '{}' does not resolve in this rendergraph; auto-exposure "
                "needs the view depth to tell the sky from the scene and will not update",
                m_Id, Names::View::DepthResolved);
        }
        return false;
    }
    const auto& hd = d.Frame.Graph().ResourceDesc(hdr.Id);
    const uint32_t w = hd.Width;
    const uint32_t h = hd.Height;
    if (w == 0 || h == 0)
        return false;

    // Pass 1: HDR colour + depth -> geometry and sky log-luminance histograms (atomicAdd into the
    // persistent buffer). The exposure state supplies the pre-exposure the colour is stored at.
    d.Frame.AddComputePass(
        d.PassName("AutoExposureHistogram").c_str(), Rendering::PassPhase::kDefault,
        [&](RenderGraph::RGPassBuilder& p)
        {
            p.RequestAsyncCompute();
            p.Read(hdr, RenderGraph::RGTextureRead::Sampled);
            p.Read(depth, RenderGraph::RGTextureRead::Sampled);
            p.Read(exposure, RenderGraph::RGBufferRead::Storage);
            p.Write(histogram, RenderGraph::RGBufferWrite::Storage);
        },
        [this, hdr, depth, histogram, exposure, w, h](RenderGraph::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            auto* cl = ctx.Cmd;
            if (!dev || !cl)
                return;
            const auto hdrTex = ctx.GetTexture(hdr);
            const auto depthTex = ctx.GetTexture(depth);
            const auto histBuf = ctx.GetBuffer(histogram);
            const auto expBuf = ctx.GetBuffer(exposure);
            if (!hdrTex.IsValid() || !depthTex.IsValid() || !histBuf.IsValid() || !expBuf.IsValid() ||
                !m_Sampler.IsValid())
                return; // skip rather than dispatch with an unwritten binding

            // Zero the histogram before accumulating: the persistent pool buffer is
            // never zero-initialized on creation and can be recycled from an evicted
            // view with stale counts — an end-of-frame clear cannot cover either.
            cl->Barrier(Rendering::ResourceBarrier::CreateBufferBarrier(
                histBuf, Rendering::ResourceState::UnorderedAccess,
                Rendering::ResourceState::CopyDest));
            cl->FillBuffer(histBuf, 0, kHistogramBytes, 0u);
            cl->Barrier(Rendering::ResourceBarrier::CreateBufferBarrier(
                histBuf, Rendering::ResourceState::CopyDest,
                Rendering::ResourceState::UnorderedAccess));

            // The device keeps the set while the inputs stay the same.
            const std::array<DescriptorWrite, 4> writes = {{
                {.Binding = m_HistogramBindings[0],
                 .Type = DescriptorType::CombinedImageSampler,
                 .Texture = hdrTex,
                 .Sampler = m_Sampler},
                {.Binding = m_HistogramBindings[1],
                 .Type = DescriptorType::CombinedImageSampler,
                 .Texture = depthTex,
                 .Sampler = m_Sampler},
                {.Binding = m_HistogramBindings[2],
                 .Type = DescriptorType::StorageBuffer,
                 .Buffer = histBuf,
                 .Range = kHistogramBytes},
                {.Binding = m_HistogramBindings[3],
                 .Type = DescriptorType::StorageBuffer,
                 .Buffer = expBuf,
                 .Range = kExposureStateBytes},
            }};
            const DescriptorSetHandle ds =
                dev->GetOrCreateDescriptorSet(m_HistogramSet0Desc.layout, writes, m_HistogramSet0Desc.debugName);

            PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_HistogramPipelineId);
            if (!pipe.IsValid())
                return;
            cl->SetPipeline(pipe);
            if (m_HistogramMeta && !m_HistogramMeta->PushConstants.empty())
            {
                NamedPushConstantWriter pcw(*m_HistogramMeta, m_HistogramMeta->PushConstants[0].Name);
                if (pcw.IsValid())
                {
                    pcw.Add("pixelCountX", w);
                    pcw.Add("pixelCountY", h);
                    pcw.Flush(cl);
                }
            }
            cl->BindDescriptorSet(0, ds, pipe);
            cl->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        });
    return true;
}

bool AutoExposureNode::TakeHistoryReset(uint32_t viewKey, bool shown, bool complete, float deltaSeconds)
{
    if (m_ViewsWithShownHistory.Contains(viewKey))
        return false;
    if (!shown)
        return true;
    float& shownSeconds = m_ShownSecondsWithoutHistory.GetOrInsert(viewKey);
    shownSeconds += deltaSeconds > 0.0f ? deltaSeconds : 0.0f;
    if (complete || shownSeconds >= kMaxShownSecondsWithoutHistory)
    {
        m_ShownSecondsWithoutHistory.Erase(viewKey);
        m_ViewsWithShownHistory.Insert(viewKey);
    }
    return true;
}

void AutoExposureNode::LoadShaders(IDevice* device)
{
    if (m_ShadersLoaded)
        return;

    auto loadCompute = [&](const char* path,
                           ComputePipelineId& outPipeline,
                           std::unique_ptr<ShaderMeta>& outMeta,
                           DescriptorSetDesc& outSet0Desc,
                           const char* debugName,
                           const char* set0DebugName,
                           std::span<const std::string_view> bindingNames,
                           std::span<uint32_t> outBindings) -> bool
    {
        ShaderPackage pkg{};
        std::string loadErr;
        if (!LoadShaderPkg(path, device->PreferredShaderSource(), pkg, &loadErr))
        {
            LOG_WARNING("AutoExposureNode: failed to load {}: {}", path, loadErr);
            return false;
        }
        auto itCs = pkg.stageBytes.find("cs");
        if (itCs == pkg.stageBytes.end() || itCs->second.empty())
        {
            LOG_WARNING("AutoExposureNode: {} missing cs stage", path);
            return false;
        }

        outMeta = std::make_unique<ShaderMeta>(std::move(pkg.meta));

        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(itCs->second));
        cd.DebugName = debugName;

        outSet0Desc = DescriptorSetDesc{};
        outSet0Desc.transient = true;
        outSet0Desc.debugName = set0DebugName;
        auto patchLayout = [&](uint32_t setIndex, DescriptorSetLayoutDesc& dsl) {
            if (setIndex == 0)
                outSet0Desc.layout = dsl;
        };
        std::string err;
        MaterialHelper::ApplyShaderMetaToComputeDesc(
            *device, *outMeta, cd, MaterialBuilder::MergeMode::Auto,
            {true, 128}, patchLayout, &err);

        if (!ResolveSet0Bindings(*outMeta, outSet0Desc.layout, path, bindingNames, outBindings))
            return false;

        outPipeline = device->InternComputePipeline(std::move(cd));
        return true;
    };

    static constexpr std::array<std::string_view, 4> kHistogramBindingNames = {"uHDRColor", "uSceneDepth",
                                                                                "HistogramBuffer", "uExposure"};
    static constexpr std::array<std::string_view, 3> kResolveBindingNames = {"HistogramBuffer", "state",
                                                                              "uCompensation"};
    loadCompute("Shaders/auto_exposure_histogram.shaderpkg", m_HistogramPipelineId, m_HistogramMeta,
                m_HistogramSet0Desc, "AutoExposureHistogram", "AutoExposureHistogram.Set0", kHistogramBindingNames,
                m_HistogramBindings);
    loadCompute("Shaders/auto_exposure_resolve.shaderpkg", m_ResolvePipelineId, m_ResolveMeta,
                m_ResolveSet0Desc, "AutoExposureResolve", "AutoExposureResolve.Set0", kResolveBindingNames,
                m_ResolveBindings);

    // Latch only on success: a shaderpkg that isn't staged yet on the first
    // frame (startup race) must retry next frame, not silently disable
    // auto-exposure until restart.
    m_ShadersLoaded = m_HistogramPipelineId.IsValid() && m_ResolvePipelineId.IsValid();
}

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
