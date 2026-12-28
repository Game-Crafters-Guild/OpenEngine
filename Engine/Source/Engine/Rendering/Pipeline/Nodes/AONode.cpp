#include "Engine/Rendering/Pipeline/Nodes/AONode.h"

#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/NamedPushConstantWriter.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <initializer_list>
#include <iterator>
#include <string>

#include <nlohmann/json.hpp>

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;

namespace
{
enum class Access
{
    Sampled,
    StorageRead,
    StorageWrite
};
struct Binding
{
    const char* Name;
    RenderGraph::RGTexture Texture;
    Access Usage;
    uint32_t Mip = ~0u;
};
// The temporal pass binds the most: current, raw sweep, guide, depth, history,
// history surface and the two outputs.
constexpr size_t kMaxBindings = 8;
struct PassBindings
{
    std::array<Binding, kMaxBindings> Items{};
    size_t Count = 0;
    PassBindings(std::initializer_list<Binding> bindings)
    {
        assert(bindings.size() <= Items.size());
        for (const auto& binding : bindings)
            Items.at(Count++) = binding;
    }
};
// GtaoQualitySettings::MaxDepthMip caps the half-res chain; mip 0 comes from GTAOPrepare.
constexpr const char* kDepthMipPassNames[] = {"GTAODepthMip1", "GTAODepthMip2", "GTAODepthMip3",
                                             "GTAODepthMip4"};
constexpr char kPoolPrefix[] = "Pipeline.GTAO.View";

constexpr bool PresetFitsPassTable(GtaoQuality quality)
{
    const GtaoQualitySettings settings = GetGtaoQualitySettings(quality);
    return settings.MaxDepthMip >= 1 &&
           settings.MaxDepthMip - 1 <= std::size(kDepthMipPassNames) &&
           settings.ResolutionDivisor >= 1 &&
           settings.ResolutionDivisor <= 4;
}

bool CameraContinuous(const CameraData& previous, const CameraData& current, float radius)
{
    // The exact move of the eye, rounded once. cameraPos steps by 0.5 m at an Earth radius.
    const Mathematics::Vector3 delta = current.Eye - previous.Eye;
    const float distanceSquared = delta.LengthSquared();
    const float maxTranslation = std::max(2.0f * radius, 1.0f);
    if (distanceSquared > maxTranslation * maxTranslation)
        return false;
    // Projection changes invalidate depth interpretation. Stored cameras are
    // unjittered, so the usual TAA sample sequence does not trigger this gate.
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            if (std::abs(previous.proj[column][row] - current.proj[column][row]) > 1e-5f)
                return false;
    float rotationTrace = 0.0f;
    for (int column = 0; column < 3; ++column)
        for (int row = 0; row < 3; ++row)
            rotationTrace += previous.view[column][row] * current.view[column][row];
    return (rotationTrace - 1.0f) * 0.5f > 0.9f;
}

// Resolves effective GTAO parameters for `viewId` in `worldId`, returning false when GTAO stays
// inactive (the player's limit is Off, device lacks float32-filterable, view is letterboxed, or
// effective intensity is at or below threshold). Shared by AONode::IsActiveForView and AONode::DeclareForView.
bool TryResolveEffectiveAOSettings(const Engine::Renderer::RenderServices& services,
                                   Rendering::ViewId viewId, uint64_t worldId,
                                   PostProcessSettings& outSettings)
{
    // Off holds also for the occlusion that a DDGI volume turns on with no authored effect.
    if (services.GetAmbientOcclusionLimit() == AmbientOcclusionLimit::Off)
        return false;
    if (const IDevice* device = services.GetDevice();
        device && !device->GetCapabilities().supportsFilterableFloat32)
        return false;
    if (services.Views().GetViewLetterbox(viewId).active)
        return false;

    PostProcessSettings settings = services.GetEffectivePostProcessSettings(viewId, worldId);
    const auto* ddgi = services.GetFeature<Engine::Renderer::DDGIProbeFeature>();
    const bool ddgiActive = ddgi && ddgi->GetActiveVolume().Enabled &&
                            ddgi->GetActiveVolume().WorldId == worldId;
    if (ddgiActive)
    {
        if (settings.AOAuthoredWeight > 0.0f)
        {
            constexpr PostProcessSettings kDefaultSettings{};
            const float authoredWeight = Math::Clamp01(settings.AOAuthoredWeight);
            const float unauthoredWeight = 1.0f - authoredWeight;
            const float authoredIntensity = std::max(0.0f, settings.AOIntensity);
            const float giIntensity = AONode::kGiDefaultAOIntensity * unauthoredWeight;
            const float totalIntensity = giIntensity + authoredIntensity;
            settings.AOIntensity = totalIntensity;
            if (totalIntensity > 0.0f)
            {
                // Weight radius and thickness by each side's intensity share so a local
                // disabled AO volume (authoredIntensity == 0) fades GI occlusion out at
                // contact scale instead of pulling radius/thickness toward 1.5 m / 1.0 m.
                const float authoredRadius = std::max(
                    0.0f, (settings.AORadius - kDefaultSettings.AORadius * unauthoredWeight) / authoredWeight);
                const float authoredThickness = std::max(
                    0.0f, (settings.AOThickness - kDefaultSettings.AOThickness * unauthoredWeight) / authoredWeight);
                const float authoredShapeShare = authoredIntensity / totalIntensity;
                settings.AORadius = AONode::kGiDefaultAORadius * (1.0f - authoredShapeShare) +
                                    authoredRadius * authoredShapeShare;
                settings.AOThickness = AONode::kGiDefaultAOThickness * (1.0f - authoredShapeShare) +
                                       authoredThickness * authoredShapeShare;
            }
        }
        else if (!settings.IsAOActive())
        {
            settings.AOIntensity = AONode::kGiDefaultAOIntensity;
            settings.AORadius = AONode::kGiDefaultAORadius;
            settings.AOThickness = AONode::kGiDefaultAOThickness;
        }
    }
    if (!settings.IsAOActive())
        return false;
    outSettings = settings;
    return true;
}
} // namespace

bool AONode::Initialize(std::string nodeId, std::string nodeJson, std::string* outError)
{
    m_Id = std::move(nodeId);
    try
    {
        const auto j = nlohmann::json::parse(nodeJson);
        m_OutputKey = j.value("output", std::string(Names::View::GTAO));
        m_Temporal = j.value("temporal", true);
        if (!ParseGtaoQuality(j.value("quality", std::string("medium")), m_Quality))
        {
            if (outError)
                *outError = "GTAO quality must be low, medium, high or ultra";
            return false;
        }
    }
    catch (const std::exception& e)
    {
        if (outError)
            *outError = std::string("Invalid GTAO settings: ") + e.what();
        return false;
    }
    return true;
}

void AONode::Declare(RenderPipelineInstance& instance, const PipelineDeclareContext&)
{
    if (auto* dev = instance.GetRenderServices().GetDevice())
        LoadShaders(dev);
}

AONode::ViewState& AONode::ViewStateFor(uint32_t viewId)
{
    if (ViewState* existing = m_Views.Find(viewId))
        return *existing;
    ViewState& state = m_Views.GetOrInsert(viewId);
    const std::string base = kPoolPrefix + std::to_string(viewId);
    state.OutputPool = base;
    state.DepthMipsPool = base + ".DepthMips";
    state.HistoryPool = {base + ".History0", base + ".History1"};
    state.SurfacePool = {base + ".Surface0", base + ".Surface1"};
    return state;
}

bool AONode::IsActiveForView(const Engine::Renderer::RenderServices& services,
                             Rendering::ViewId viewId, uint64_t worldId)
{
    PostProcessSettings resolved{};
    return TryResolveEffectiveAOSettings(services, viewId, worldId, resolved);
}

void AONode::DeclareForView(ViewDeclare& d)
{
    const GtaoQuality limitedQuality = LimitGtaoQuality(m_Quality, d.Services.GetAmbientOcclusionLimit());
    const auto quality = GetGtaoQualitySettings(limitedQuality);
    if (!m_Sampler.IsValid())
        return;
    for (size_t i = 0; i < StageCount; ++i)
        if (DispatchesStage(i, quality) && !m_Shaders[i].Pipeline.IsValid())
            return;
    const uint32_t viewId = static_cast<uint32_t>(d.View.id);
    ViewState& view = ViewStateFor(viewId);
    PostProcessSettings settings{};
    if (!TryResolveEffectiveAOSettings(d.Services, d.View.id, d.View.worldId, settings))
    {
        view.Committed = {};
        return;
    }
    // The occluders' depth: grass heads neither occlude GTAO nor receive it (DepthResolveNode).
    const auto depth = d.ViewOccluderDepthResolved.IsValid() ? d.ViewOccluderDepthResolved
                                                             : d.ResolveTexture(Names::View::DepthResolved);
    if (!depth.IsValid())
        return;
    const auto& dd = d.Frame.Graph().ResourceDesc(depth.Id);
    const uint32_t w = dd.Width;
    const uint32_t h = dd.Height;
    if (w == 0 || h == 0)
        return;
    const auto viewParams = d.ResolveBuffer(Names::Res::ViewParams);
    if (!viewParams.IsValid())
        return;

    const uint32_t aoW = (w + quality.ResolutionDivisor - 1) / quality.ResolutionDivisor;
    const uint32_t aoH = (h + quality.ResolutionDivisor - 1) / quality.ResolutionDivisor;
    const uint32_t mipW = std::max(1u, w >> 1);
    const uint32_t mipH = std::max(1u, h >> 1);
    uint32_t levels = 1;
    for (uint32_t extent = std::max(mipW, mipH); extent > 1 && levels < quality.MaxDepthMip; extent >>= 1)
        ++levels;
    auto desc = [](uint32_t width, uint32_t height, TextureFormat format)
    {
        TextureDesc result{};
        result.width = width;
        result.height = height;
        result.depth = result.mipLevels = result.arrayLayers = result.sampleCount = 1;
        result.format = static_cast<uint32_t>(format);
        result.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource);
        return result;
    };
    auto mipDesc = desc(mipW, mipH, TextureFormat::R32_FLOAT);
    mipDesc.mipLevels = levels;
    // Pooled ownership also provides stable per-mip storage views.
    const auto depthMips = d.Frame.ImportPersistentTexture(view.DepthMipsPool.c_str(), mipDesc);
    const auto guide = d.Frame.CreateTexture("GTAO.Guide", desc(aoW, aoH, TextureFormat::R32G32_FLOAT));
    const auto aoDesc = desc(aoW, aoH, TextureFormat::RGBA8_UNORM);
    const auto fullDesc = desc(w, h, TextureFormat::RGBA8_UNORM);
    const auto rawAO = d.Frame.CreateTexture("GTAO.Raw", aoDesc);
    // Sub-resolution AO keeps its temporal history at sweep resolution; only the
    // final upsample allocates a full-res output. Full-res temporal publishes history.
    const bool needsSpatialOutput = quality.ResolutionDivisor > 1 || !m_Temporal;
    const auto spatial = needsSpatialOutput ? d.Frame.ImportPersistentTexture(view.OutputPool.c_str(), fullDesc)
                                            : RenderGraph::RGTexture{};
    const auto denoised =
        m_Temporal || quality.ResolutionDivisor > 1 ? d.Frame.CreateTexture("GTAO.Denoised", aoDesc) : spatial;
    if (!depthMips.IsValid() || !guide.IsValid() || !rawAO.IsValid() || !denoised.IsValid() ||
        (needsSpatialOutput && !spatial.IsValid()))
        return;

    const uint64_t frame = d.Frame.FrameIndex();
    RenderGraph::RGTexture historyRead{}, historyWrite{}, surfaceRead{}, surfaceWrite{};
    bool historyValid = false;
    if (m_Temporal)
    {
        const auto* currentCamera = d.Services.Views().FindCameraData(d.View.cameraId);
        if (!currentCamera)
            return;
        const GtaoHistoryKey historyKey{w, h, static_cast<uint32_t>(d.View.cameraId), limitedQuality,
                                        settings.AORadius, settings.AOThickness, settings.AOIntensity, d.View.worldId};
        const uint32_t parity = view.Committed.Parity ^ 1u;
        bool freshAO = false;
        bool freshSurface = false;
        historyWrite = d.Frame.ImportPersistentTexture(view.HistoryPool[parity].c_str(), aoDesc);
        historyRead = d.Frame.ImportPersistentTexture(view.HistoryPool[parity ^ 1u].c_str(), aoDesc, &freshAO);
        const auto surfaceDesc = desc(aoW, aoH, TextureFormat::R32G32_FLOAT);
        surfaceWrite = d.Frame.ImportPersistentTexture(view.SurfacePool[parity].c_str(), surfaceDesc);
        surfaceRead = d.Frame.ImportPersistentTexture(view.SurfacePool[parity ^ 1u].c_str(), surfaceDesc, &freshSurface);
        if (!historyRead.IsValid() || !historyWrite.IsValid() || !surfaceRead.IsValid() || !surfaceWrite.IsValid())
            return;
        historyValid = CanReuseGtaoHistory(view.Committed.WrittenFrame, frame, view.Committed.Key, historyKey,
                                           freshAO || freshSurface,
                                           CameraContinuous(view.Committed.Camera, *currentCamera, settings.AORadius));
        view.Pending = {frame, parity, historyKey, *currentCamera};
    }
    else
        view.Committed = {};

    view.ChainValid = true;
    auto addPass = [&](Stage stage, const char* name, PassBindings bindings, uint32_t width, uint32_t height,
                       bool commitsHistory = false)
    {
        d.Frame.AddComputePass(d.PassName(name).c_str(), PassPhase::kDefault, [&](RenderGraph::RGPassBuilder& p)
                               {
                p.RequestAsyncCompute();
                for (size_t i = 0; i < bindings.Count; ++i)
                {
                    const auto& b = bindings.Items[i];
                    RenderGraph::RGRange range{};
                    if (b.Mip != ~0u) { range.BaseMip = b.Mip; range.MipCount = 1; }
                    if (b.Usage == Access::StorageWrite) p.Write(b.Texture, RenderGraph::RGTextureWrite::Storage, range);
                    else p.Read(b.Texture, b.Usage == Access::Sampled ? RenderGraph::RGTextureRead::Sampled : RenderGraph::RGTextureRead::Storage, range);
                } }, [this, stage, bindings, viewParams, width, height, quality, settings, frame, historyValid, commitsHistory, viewId](RenderGraph::RGContext& ctx)
                               {
                ViewState& view = ViewStateFor(viewId);
                if (!view.ChainValid) return;
                // Set true again only after a complete dispatch was submitted.
                view.ChainValid = false;
                auto* dev = ctx.GetDevice();
                auto* cl = ctx.Cmd;
                if (!dev || !cl) return;
                const auto& shader = m_Shaders[stage];
                auto pipe = ctx.GetOrCreatePipelineVariant(shader.Pipeline);
                if (!pipe.IsValid() || !shader.Meta) return;
                auto ds = dev->CreateDescriptorSet(shader.Set0);
                if (!ds.IsValid()) return;
                NamedDescriptorWriter wd(dev, ds, *shader.Meta, 0);
                if (wd.Has("ViewParams")) wd.AddUniformBuffer("ViewParams", viewParams.Buffer, viewParams.Offset, viewParams.Size);
                for (size_t i = 0; i < bindings.Count; ++i)
                {
                    const auto& b = bindings.Items[i];
                    if (b.Usage == Access::Sampled)
                    {
                        const auto texture = ctx.GetTexture(b.Texture);
                        if (!texture.IsValid()) return;
                        wd.AddCombinedImageSampler(b.Name, texture, m_Sampler);
                    }
                    else if (b.Mip != ~0u)
                    {
                        const auto mipView = ctx.GetOrCreatePooledMipView(b.Texture, b.Mip);
                        if (!mipView.IsValid() || !wd.TryAddStorageImage(b.Name, mipView)) return;
                    }
                    else
                    {
                        const auto texture = ctx.GetTexture(b.Texture);
                        if (!texture.IsValid() || !wd.TryAddStorageImage(b.Name, texture)) return;
                    }
                }
                wd.Flush();
                cl->SetPipeline(pipe);
                if (!shader.Meta->PushConstants.empty())
                {
                    NamedPushConstantWriter pcw(*shader.Meta, shader.Meta->PushConstants[0].Name);
                    if (!pcw.IsValid()) return;
                    for (const auto& member : shader.Meta->PushConstants[0].Block.Members)
                    {
                        if (member.Name == "directions") pcw.Add(member.Name, quality.Directions);
                        else if (member.Name == "steps") pcw.Add(member.Name, kGtaoSweepSteps);
                        else if (member.Name == "noiseFrame") pcw.Add(member.Name, m_Temporal ? static_cast<uint32_t>(frame & 7u) : 0u);
                        else if (member.Name == "historyValid") pcw.Add(member.Name, historyValid ? 1u : 0u);
                        else if (member.Name == "frameIndex") pcw.Add(member.Name, static_cast<uint32_t>(frame));
                        else if (member.Name == "resolutionDivisor") pcw.Add(member.Name, quality.ResolutionDivisor);
                        else if (!settings.TryWriteField(member.Name, pcw)) return;
                    }
                    pcw.Flush(cl);
                }
                cl->BindDescriptorSet(0, ds, pipe);
                cl->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
                view.ChainValid = true;
                if (commitsHistory) view.Committed = view.Pending; });
    };
    const uint32_t prepareW = quality.ResolutionDivisor == 1 ? mipW : std::max(aoW, mipW);
    const uint32_t prepareH = quality.ResolutionDivisor == 1 ? mipH : std::max(aoH, mipH);
    addPass(Prepare, "GTAOPrepare",
            {{"uDepth", depth, Access::Sampled},
             {"uGuide", guide, Access::StorageWrite},
             {"uDepthOut", depthMips, Access::StorageWrite, 0}},
            prepareW, prepareH);
    static_assert(PresetFitsPassTable(GtaoQuality::Low) &&
                      PresetFitsPassTable(GtaoQuality::Medium) &&
                      PresetFitsPassTable(GtaoQuality::High) &&
                      PresetFitsPassTable(GtaoQuality::Ultra),
                  "each preset fits the depth mip pass table and 4-bit guide offset packing");
    for (uint32_t mip = 1; mip < levels; ++mip)
        addPass(DepthMip, kDepthMipPassNames[mip - 1],
                {{"uDepthIn", depthMips, Access::StorageRead, mip - 1},
                 {"uDepthOut", depthMips, Access::StorageWrite, mip}},
                std::max(1u, mipW >> mip), std::max(1u, mipH >> mip));
    addPass(Sweep, "GTAO", {{"uDepth", depth, Access::Sampled}, {"uGuide", guide, Access::Sampled}, {"uDepthMips", depthMips, Access::Sampled}, {"uAO", rawAO, Access::StorageWrite}}, aoW, aoH);
    addPass(Blur, "GTAOBlur", {{"uAOIn", rawAO, Access::Sampled}, {"uDepth", depth, Access::Sampled}, {"uGuide", guide, Access::Sampled}, {"uAOOut", denoised, Access::StorageWrite}}, aoW, aoH);
    if (m_Temporal)
    {
        addPass(Temporal, "GTAOTemporal", {{"uCurrent", denoised, Access::Sampled}, {"uSweep", rawAO, Access::Sampled}, {"uGuide", guide, Access::Sampled}, {"uDepth", depth, Access::Sampled}, {"uHistory", historyRead, Access::Sampled}, {"uHistorySurface", surfaceRead, Access::Sampled}, {"uAOOut", historyWrite, Access::StorageWrite}, {"uSurfaceOut", surfaceWrite, Access::StorageWrite}}, aoW, aoH,
                /*commitsHistory=*/true);
        d.Frame.MarkPersistentTextureInitialized(historyWrite);
        d.Frame.MarkPersistentTextureInitialized(surfaceWrite);
    }
    const auto filtered = m_Temporal ? historyWrite : denoised;
    const bool upsample = DispatchesStage(Upsample, quality);
    if (upsample)
        addPass(Upsample, "GTAOUpsample", {{"uAOIn", filtered, Access::Sampled}, {"uDepth", depth, Access::Sampled}, {"uGuide", guide, Access::Sampled}, {"uAOOut", spatial, Access::StorageWrite}}, w, h);
    d.PublishTexture(m_OutputKey, upsample ? spatial : filtered);
}

bool AONode::DispatchesStage(size_t stage, const GtaoQualitySettings& quality) const
{
    return (stage != Temporal || m_Temporal) && (stage != Upsample || quality.ResolutionDivisor > 1);
}

void AONode::RequestPipelinesAhead(const ViewPipelinesAhead& ahead)
{
    // The gates of DeclareForView: a loaded shader for each stage it dispatches and IsActiveForView.
    IDevice* device = ahead.Services.GetDevice();
    if (!device)
        return;
    LoadShaders(device);
    if (!m_Sampler.IsValid() || !IsActiveForView(ahead.Services, ahead.View.id, ahead.View.worldId))
        return;
    const auto quality =
        GetGtaoQualitySettings(LimitGtaoQuality(m_Quality, ahead.Services.GetAmbientOcclusionLimit()));
    for (size_t i = 0; i < StageCount; ++i)
        if (DispatchesStage(i, quality) && !m_Shaders[i].Pipeline.IsValid())
            return;
    for (size_t i = 0; i < StageCount; ++i)
        if (DispatchesStage(i, quality))
            device->RequestComputePipeline(m_Shaders[i].Pipeline);
}

void AONode::LoadShaders(IDevice* device)
{
    if (m_LoadAttempted)
        return;
    m_LoadAttempted = true;
    if (!device->GetCapabilities().supportsFilterableFloat32)
    {
        // Reflected float depth samplers require float32-filterable on WebGPU.
        // Keep the effect inactive instead of invalidating the shared encoder.
        // Pipeline::UndrawnEffects says so when a scene has it on.
        return;
    }
    static constexpr const char* paths[StageCount] = {
        "Shaders/gtao_prepare.shaderpkg", "Shaders/gtao_depth_mip.shaderpkg", "Shaders/gtao.shaderpkg",
        "Shaders/gtao_blur.shaderpkg", "Shaders/gtao_upsample.shaderpkg", "Shaders/gtao_temporal.shaderpkg"};
    for (size_t i = 0; i < StageCount; ++i)
    {
        auto& shader = m_Shaders[i];
        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg(paths[i], device->PreferredShaderSource(), pkg, &err))
        {
            LOG_WARNING("AONode: failed to load {}: {}", paths[i], err);
            continue;
        }
        const auto it = pkg.stageBytes.find("cs");
        if (it == pkg.stageBytes.end() || it->second.empty())
        {
            LOG_WARNING("AONode: {} missing cs stage", paths[i]);
            continue;
        }
        shader.Meta = std::make_unique<ShaderMeta>(std::move(pkg.meta));
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(it->second));
        cd.DebugName = paths[i];
        auto patchLayout = [&](uint32_t set, DescriptorSetLayoutDesc& layout)
        { if (set == 0) shader.Set0.layout = layout; };
        if (!MaterialHelper::ApplyShaderMetaToComputeDesc(*device, *shader.Meta, cd, MaterialBuilder::MergeMode::Auto,
                                                          {true, 128}, patchLayout, &err))
        {
            LOG_WARNING("AONode: failed to reflect {}: {}", paths[i], err);
            continue;
        }
        shader.Pipeline = device->InternComputePipeline(std::move(cd));
    }
    if (!m_Sampler.IsValid())
        m_Sampler = device->CreateSampler(SamplerDesc::PointClamp("GTAO.Sampler"));
}
} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
