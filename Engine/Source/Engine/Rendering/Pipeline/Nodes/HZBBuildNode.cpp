#include "Engine/Rendering/Pipeline/Nodes/HZBBuildNode.h"

#include "Engine/Rendering/Pipeline/Nodes/PipelineNodeUtils.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderServices.h"

#include "Assets/ShaderProgramAsset.h"
#include "Logger/Logger.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <string>
#include <string_view>

namespace GameEngine::Engine::Renderer { using namespace ::GameEngine::Rendering; }

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;

namespace
{
// Field order MUST match hzb_build.comp's PushConstants block.
struct HzbBuildPC
{
    uint32_t dstW;
    uint32_t dstH;
    uint32_t srcW;
    uint32_t srcH;
    uint32_t mode; // 0 = copy depth into mip 0, 1 = 2x2 MIN reduce, 2 = 2x2 MAX reduce
};

// Field order MUST match the PushConstants block shared by hzb_spd.comp and
// hzb_spd_finalize.comp.
struct HzbSpdPC
{
    uint32_t width;
    uint32_t height;
    uint32_t mipCount;
};

// hzb_spd.comp's workgroup tile (64x64 depth texels per workgroup).
constexpr uint32_t kSpdTileSize = 64u;
// The tile pass writes mips 1..6 (uMips[6]); the finalize pass addresses mips
// 1..12 (uMips[12], chain length <= 13).
constexpr uint32_t kSpdTileMipArrayCount = 6u;
constexpr uint32_t kSpdFinalizeMipArrayCount = 12u;
// The finalize pass keeps whole levels >= 7 in fixed-size LDS tiles: mip 7
// must fit 32x32, capping supported depth extents at 4223 per axis (which
// also caps the chain at 13 levels). Larger extents fall back to the chain.
constexpr uint32_t kSpdMaxMip7Extent = 32u;
// hzb_spd_finalize.comp's static shared-memory footprint: the 2-slot edge
// overlays (eCol/eRow: 2 x 2 x 1056 floats = 16896 B) + the tail tiles
// (32^2 + 16^2 floats = 5120 B). That exceeds Vulkan's 16 KiB guaranteed
// minimum for maxComputeSharedMemorySize, so the SPD path is gated on the
// reported device limit — an undersized (or unreporting) device falls back
// to the chain instead of failing finalize pipeline creation every frame,
// which would ship unrepaired fold edges (non-conservative: a too-near HZB
// texel can cull visible instances).
constexpr uint32_t kSpdFinalizeSharedMemoryBytes = 22016u;

// Kill-switch for the two-dispatch SPD build: default ON, GE_HZB_SPD=0
// restores the per-mip chain (A/B parity + escape hatch).
bool SpdEnabled()
{
    static const bool enabled = [] {
        const char* v = std::getenv("GE_HZB_SPD");
        return !(v && std::string_view(v) == "0");
    }();
    return enabled;
}

// floor(log2(max(w,h))) + 1 — the full mip chain for the exact depth extent
// (NOT next-pow2-down: keeping the true extent is what preserves culling
// strength, design §5-A5).
uint32_t MipChainLength(uint32_t w, uint32_t h)
{
    uint32_t levels = 1u;
    uint32_t s = std::max(w, h);
    while (s > 1u)
    {
        s >>= 1u;
        ++levels;
    }
    return levels;
}
// True when the culler reserved a phase-B slice for the view: the view culls
// against the occlusion pyramid.
bool ViewHasPhaseB(ViewDeclare& d)
{
    GPUCullingPipeline* cull = d.Services.GetGPUCullingPipeline();
    if (!cull)
        return false;
    for (const auto& r : cull->GetViewVisibilityRanges())
        if (r.viewId == d.View.id && r.cascadeIndex == kCullingCascadeIndexNone && r.slicePhase == 1u)
            return true;
    return false;
}
} // namespace

HZBBuildNode::~HZBBuildNode()
{
    if (m_Device && m_DepthSampler.IsValid())
        m_Device->DestroySampler(m_DepthSampler);
}

bool HZBBuildNode::Initialize(std::string nodeId, std::string nodeJson, std::string* /*outError*/)
{
    m_Id = std::move(nodeId);
    try
    {
        auto j = nlohmann::json::parse(nodeJson);
        if (j.is_object())
        {
            // "reduce": "nearest" builds the reflection traversal pyramid (MAX)
            // under its own defaults; the keys below still override them.
            if (j.contains("reduce") && j["reduce"].is_string() && j["reduce"].get<std::string>() == "nearest")
            {
                m_Nearest = true;
                m_OutputKey = Names::View::SSRHiZ;
                m_PoolPrefix = "Pipeline.SSRHiZ.View";
                m_PassStem = "SSRHiZ";
            }
            if (j.contains("input") && j["input"].is_string())
                m_InputKey = j["input"].get<std::string>();
            if (j.contains("output") && j["output"].is_string())
                m_OutputKey = j["output"].get<std::string>();
            if (j.contains("poolName") && j["poolName"].is_string())
                m_PoolPrefix = j["poolName"].get<std::string>();
        }
    }
    catch (const std::exception&)
    {
        // Keep defaults on malformed config.
    }
    return true;
}

void HZBBuildNode::Declare(RenderPipelineInstance& instance, const PipelineDeclareContext& /*ctx*/)
{
    if (auto* dev = instance.GetRenderServices().GetDevice())
        LoadShaders(dev);
}

void HZBBuildNode::DeclareForView(ViewDeclare& d)
{
    if (!m_PipelineId.IsValid())
        return;

    // Reservation guard: the pyramid is built (and published) only for a view
    // that consumes it. The occlusion pyramid needs a phase-B slice, i.e. an
    // HZB view (HzbCullingStrategy opted it in). Scene panes and the Game View
    // both opt in, so an editor frame routinely carries SEVERAL HZB views
    // through this one node object; probes, thumbnails and any view before its
    // strategy is set have no slicePhase==1 range. Mirrors the no-op paths in
    // OcclusionCullP2Node + ScheduleWorldOcclusionRecoverScatter. The
    // reflection traversal pyramid needs an active SSSR volume. A view that
    // needs neither pays zero cost with the node still enabled in the blueprint.
    if (m_Nearest ? !d.Services.GetEffectivePostProcessSettings(d.View.id, d.View.worldId).IsSSSRActive()
                  : !ViewHasPhaseB(d))
        return;

    // The source is View.DepthResolved (D32 at one sample, an R32F resolve under MSAA), or the
    // ViewDeclare's resolved depth when the key is unpublished. Both builds sample it: a depth
    // format has no storage usage.
    RenderGraph::RGTexture depth = d.ResolveTexture(m_InputKey);
    if (!depth.IsValid())
        depth = d.ViewDepthResolved;
    if (!depth.IsValid())
        return;

    const auto& dd = d.Frame.Graph().ResourceDesc(depth.Id);
    const uint32_t w = dd.Width;
    const uint32_t h = dd.Height;
    if (w == 0u || h == 0u)
        return;

    const uint32_t levels = MipChainLength(w, h);

    // POOL import (design's "hi-Z" persistence case): full mip chain at the
    // EXACT depth extent, R32F, storage read+write, named per view — which is
    // also what scopes its pool-owned mip views.
    const std::string poolName = m_PoolPrefix + std::to_string(static_cast<uint32_t>(d.View.id));
    Rendering::TextureDesc td{};
    td.width = w;
    td.height = h;
    td.depth = 1u;
    td.mipLevels = levels;
    td.arrayLayers = 1u;
    td.sampleCount = 1u;
    td.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource);
    td.debugName = poolName.c_str();
    const RenderGraph::RGTexture hzb = d.Frame.ImportPersistentTexture(poolName.c_str(), td);
    if (!hzb.IsValid())
        return;
    d.PublishTexture(m_OutputKey, hzb);

    // The phase-B cull is the only reader of the occlusion pyramid in the engine's pipelines.
    // Skip the build when phase B will not run for this view and pyramid.
    GPUCullingPipeline* cull = d.Services.GetGPUCullingPipeline();
    if (!m_Nearest && cull && !cull->WillRunOcclusionCullPass(d.Frame, d.View.id, hzb, levels))
        return;

    if (BuildsWithSpd(w, h))
        DeclareSpdBuild(d, depth, hzb, w, h, levels);
    else
        DeclareChainBuild(d, depth, hzb, w, h, levels, m_Nearest ? kReduceMax : kReduceMin);
}

void HZBBuildNode::RequestPipelinesAhead(const ViewPipelinesAhead& ahead)
{
    // The gates of DeclareForView, with the occlusion slice that the view reserves once unpaused. The
    // depth source has the view's render extent.
    IDevice* device = ahead.Services.GetDevice();
    if (!device)
        return;
    LoadShaders(device);
    if (!m_PipelineId.IsValid() || ahead.RenderWidth == 0u || ahead.RenderHeight == 0u)
        return;
    const bool consumed =
        m_Nearest ? ahead.Services.GetEffectivePostProcessSettings(ahead.View.id, ahead.View.worldId).IsSSSRActive()
                  : ahead.ReservesOcclusionSliceOnceUnpaused();
    if (!consumed)
        return;
    if (!BuildsWithSpd(ahead.RenderWidth, ahead.RenderHeight))
    {
        device->RequestComputePipeline(m_FromDepthPipelineId);
        device->RequestComputePipeline(m_PipelineId);
        return;
    }
    device->RequestComputePipeline(m_SpdPipelineId);
    device->RequestComputePipeline(m_SpdFinalizePipelineId);
}

bool HZBBuildNode::BuildsWithSpd(uint32_t w, uint32_t h) const
{
    // The chain builds the pyramid when SPD is killed, over-large or unloadable.
    const bool spdCapable = (w >> 7u) <= kSpdMaxMip7Extent && (h >> 7u) <= kSpdMaxMip7Extent;
    return SpdEnabled() && spdCapable && m_SpdPipelineId.IsValid() && m_SpdFinalizePipelineId.IsValid();
}

void HZBBuildNode::DeclareChainBuild(ViewDeclare& d, RenderGraph::RGTexture depth,
                                     RenderGraph::RGTexture hzb, uint32_t w, uint32_t h,
                                     uint32_t levels, uint32_t reduceMode)
{
    // Mip 0: copy the phase-A depth into the pyramid base (full res).
    d.Frame.AddComputePass(
        d.PassName((m_PassStem + ".Mip0").c_str()).c_str(), Rendering::PassPhase::kDefault,
        [&](RenderGraph::RGPassBuilder& p)
        {
            p.Read(depth, RenderGraph::RGTextureRead::Sampled);
            p.Write(hzb, RenderGraph::RGTextureWrite::Storage,
                    RenderGraph::RGRange{.BaseMip = 0u, .MipCount = 1u});
        },
        [this, depth, hzb, w, h](RenderGraph::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            auto* cl = ctx.Cmd;
            if (!dev || !cl)
                return;
            const TextureHandle depthTex = ctx.GetTexture(depth);
            if (!depthTex.IsValid())
                return;
            const TextureViewHandle dstView = ctx.GetOrCreatePooledMipView(hzb, 0u);
            if (!dstView.IsValid())
                return;

            const DescriptorWrite writes[] = {
                {.Binding = m_FromDepthBindings.Src,
                 .Type = DescriptorType::CombinedImageSampler,
                 .Texture = depthTex,
                 .Sampler = m_DepthSampler},
                {.Binding = m_FromDepthBindings.Dst, .Type = DescriptorType::StorageImage, .View = dstView}};
            const DescriptorSetHandle ds =
                dev->GetOrCreateDescriptorSet(m_FromDepthSet0Layout, writes, "HZBBuild.Mip0.Set0");
            if (!ds.IsValid())
                return;

            PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_FromDepthPipelineId);
            if (!pipe.IsValid())
                return;
            cl->SetPipeline(pipe);
            cl->BindDescriptorSet(0, ds, pipe);
            HzbBuildPC pc{w, h, w, h, 0u};
            cl->SetPushConstants(pc);
            cl->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
        });

    // Mip m (>=1): conservative 2x2 reduce of mip m-1 under reduceMode (MIN =
    // farthest for occlusion, MAX = nearest for the SSR march). Per-mip
    // Read/Write subresource ranges give the render graph the RAW edge between
    // successive dispatches (RGTypes' Hi-Z case) without self-hazarding.
    for (uint32_t m = 1u; m < levels; ++m)
    {
        const uint32_t srcW = std::max(1u, w >> (m - 1u));
        const uint32_t srcH = std::max(1u, h >> (m - 1u));
        const uint32_t dstW = std::max(1u, w >> m);
        const uint32_t dstH = std::max(1u, h >> m);

        d.Frame.AddComputePass(
            d.PassName((m_PassStem + ".Mip" + std::to_string(m)).c_str()).c_str(),
            Rendering::PassPhase::kDefault,
            [&, m](RenderGraph::RGPassBuilder& p)
            {
                p.Read(hzb, RenderGraph::RGTextureRead::Storage,
                       RenderGraph::RGRange{.BaseMip = m - 1u, .MipCount = 1u});
                p.Write(hzb, RenderGraph::RGTextureWrite::Storage,
                        RenderGraph::RGRange{.BaseMip = m, .MipCount = 1u});
            },
            [this, hzb, srcW, srcH, dstW, dstH, m, reduceMode](RenderGraph::RGContext& ctx)
            {
                auto* dev = ctx.GetDevice();
                auto* cl = ctx.Cmd;
                if (!dev || !cl)
                    return;
                const TextureViewHandle srcView = ctx.GetOrCreatePooledMipView(hzb, m - 1u);
                const TextureViewHandle dstView = ctx.GetOrCreatePooledMipView(hzb, m);
                if (!srcView.IsValid() || !dstView.IsValid())
                    return;

                const DescriptorWrite writes[] = {
                    {.Binding = m_ReduceBindings.Src, .Type = DescriptorType::StorageImage, .View = srcView},
                    {.Binding = m_ReduceBindings.Dst, .Type = DescriptorType::StorageImage, .View = dstView}};
                const DescriptorSetHandle ds =
                    dev->GetOrCreateDescriptorSet(m_Set0Layout, writes, "HZBBuild.Reduce.Set0");
                if (!ds.IsValid())
                    return;

                PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_PipelineId);
                if (!pipe.IsValid())
                    return;
                cl->SetPipeline(pipe);
                cl->BindDescriptorSet(0, ds, pipe);
                HzbBuildPC pc{dstW, dstH, srcW, srcH, reduceMode};
                cl->SetPushConstants(pc);
                cl->Dispatch((dstW + 7u) / 8u, (dstH + 7u) / 8u, 1u);
            });
    }
}

void HZBBuildNode::DeclareSpdBuild(ViewDeclare& d, RenderGraph::RGTexture depth,
                                   RenderGraph::RGTexture hzb, uint32_t w, uint32_t h,
                                   uint32_t levels)
{
    const uint32_t wgX = (w + kSpdTileSize - 1u) / kSpdTileSize;
    const uint32_t wgY = (h + kSpdTileSize - 1u) / kSpdTileSize;
    const uint32_t tileMips = std::min(levels, 7u);

    // Tile pass: mips 0..6 per 64x64 tile (LDS-internal, no image re-reads).
    d.Frame.AddComputePass(
        d.PassName((m_PassStem + ".SPD").c_str()).c_str(), Rendering::PassPhase::kDefault,
        [&](RenderGraph::RGPassBuilder& p)
        {
            p.Read(depth, RenderGraph::RGTextureRead::Sampled);
            p.Write(hzb, RenderGraph::RGTextureWrite::Storage,
                    RenderGraph::RGRange{.BaseMip = 0u, .MipCount = tileMips});
        },
        [this, depth, hzb, w, h, levels, wgX, wgY](RenderGraph::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            auto* cl = ctx.Cmd;
            if (!dev || !cl)
                return;
            const TextureHandle depthTex = ctx.GetTexture(depth);
            const TextureViewHandle mip0View = ctx.GetOrCreatePooledMipView(hzb, 0u);
            if (!depthTex.IsValid() || !mip0View.IsValid())
                return;

            DescriptorWrite writes[2u + kSpdTileMipArrayCount] = {
                {.Binding = m_SpdDepthBinding,
                 .Type = DescriptorType::CombinedImageSampler,
                 .Texture = depthTex,
                 .Sampler = m_DepthSampler},
                {.Binding = m_SpdMip0Binding, .Type = DescriptorType::StorageImage, .View = mip0View}};
            for (uint32_t i = 0; i < kSpdTileMipArrayCount; ++i)
            {
                // Slots past the real chain re-bind the deepest mip: a valid
                // descriptor the shader never addresses (mipCount clamps).
                const uint32_t mip = std::min(i + 1u, levels - 1u);
                writes[2u + i] = {.Binding = m_SpdMipsBinding,
                                  .ArrayElement = i,
                                  .Type = DescriptorType::StorageImage,
                                  .View = ctx.GetOrCreatePooledMipView(hzb, mip)};
            }
            const DescriptorSetHandle ds = dev->GetOrCreateDescriptorSet(m_SpdSet0Layout, writes, "HZBBuild.SPD.Set0");
            if (!ds.IsValid())
                return;

            PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_SpdPipelineId);
            if (!pipe.IsValid())
            {
                // Fail visible: a dead tile pipeline leaves the whole pyramid
                // stale; under camera motion a stale occlusion pyramid can cull
                // instances the fresh depth would have kept, and a stale
                // reflection pyramid steps rays over surfaces.
                if (!m_WarnedSpdTilePipeline)
                {
                    m_WarnedSpdTilePipeline = true;
                    LOG_WARNING("HZBBuildNode: {} SPD tile pipeline creation failed — the pyramid "
                                "is not being rebuilt (stale source)",
                                m_PassStem);
                }
                return;
            }
            cl->SetPipeline(pipe);
            cl->BindDescriptorSet(0, ds, pipe);
            HzbSpdPC pc{w, h, levels};
            cl->SetPushConstants(pc);
            cl->Dispatch(wgX, wgY, 1u);
        });

    // Finalize pass: one workgroup repairs the deferred odd-extent folds and
    // builds mips 7+. Chains of 1-2 levels have nothing to repair (mip 1 is
    // exact from the tile pass).
    if (levels < 3u)
        return;

    d.Frame.AddComputePass(
        d.PassName((m_PassStem + ".SPDFinalize").c_str()).c_str(), Rendering::PassPhase::kDefault,
        [&](RenderGraph::RGPassBuilder& p)
        {
            // Reads mips 1..6 interior (tile-pass output), writes mips 2..
            // edges + mips 7.. whole. Declared as one identical-range
            // Read+Write pair so the graph merges them into a single storage
            // access (General, ShaderRead|ShaderWrite) — overlapping but
            // DIFFERENT ranges with a write would self-hazard.
            const RenderGraph::RGRange range{.BaseMip = 1u, .MipCount = levels - 1u};
            p.Read(hzb, RenderGraph::RGTextureRead::Storage, range);
            p.Write(hzb, RenderGraph::RGTextureWrite::Storage, range);
        },
        [this, hzb, w, h, levels](RenderGraph::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            auto* cl = ctx.Cmd;
            if (!dev || !cl)
                return;
            // Mip 1 is the shallowest level this pass addresses (levels >= 3
            // here), so an invalid view for it means the pyramid is gone.
            if (!ctx.GetOrCreatePooledMipView(hzb, 1u).IsValid())
                return;

            DescriptorWrite writes[kSpdFinalizeMipArrayCount];
            for (uint32_t i = 0; i < kSpdFinalizeMipArrayCount; ++i)
            {
                const uint32_t mip = std::min(i + 1u, levels - 1u);
                writes[i] = {.Binding = m_SpdFinalizeMipsBinding,
                             .ArrayElement = i,
                             .Type = DescriptorType::StorageImage,
                             .View = ctx.GetOrCreatePooledMipView(hzb, mip)};
            }
            const DescriptorSetHandle ds =
                dev->GetOrCreateDescriptorSet(m_SpdFinalizeSet0Layout, writes, "HZBBuild.SPDFinalize.Set0");
            if (!ds.IsValid())
                return;

            PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_SpdFinalizePipelineId);
            if (!pipe.IsValid())
            {
                // Fail visible: skipping the finalize ships unrepaired fold
                // edges and stale mips 7+ — NON-conservative (a too-near
                // occlusion texel culls visible instances, a too-far reflection
                // texel steps a ray over a hit), unlike the benign-stale chain
                // fallback.
                if (!m_WarnedSpdFinalizePipeline)
                {
                    m_WarnedSpdFinalizePipeline = true;
                    LOG_WARNING("HZBBuildNode: {} SPD finalize pipeline creation failed — pyramid "
                                "fold edges are unrepaired; set GE_HZB_SPD=0 to restore the "
                                "per-mip chain",
                                m_PassStem);
                }
                return;
            }
            cl->SetPipeline(pipe);
            cl->BindDescriptorSet(0, ds, pipe);
            HzbSpdPC pc{w, h, levels};
            cl->SetPushConstants(pc);
            cl->Dispatch(1u, 1u, 1u);
        });
}

bool HZBBuildNode::TryCompileSlangChainShader(ShaderSourceKind kind, bool fromDepth, ShaderPackage& outPkg)
{
    std::string src;
    try
    {
        src = Rendering::Utils::ResolveShaderPath("Shaders/Slang/hzb_build.slang");
    }
    catch (const std::exception&)
    {
        // No resolver configured (headless tests) — nothing staged to compile.
    }
    if (src.empty())
    {
        LOG_WARNING("HZBBuildNode: Slang lane is on but Shaders/Slang/hzb_build.slang did not "
                    "resolve; falling back to the prebuilt GLSL package");
        return false;
    }
    const ShaderCacheRoots& cacheRoots = ShaderProgramAsset::GetShaderCacheRoots();
    const std::filesystem::path& cacheRoot = cacheRoots.Writable;
    if (cacheRoot.empty())
    {
        LOG_WARNING("HZBBuildNode: Slang lane is on but the shader cache root is unset; "
                    "falling back to the prebuilt GLSL package");
        return false;
    }

    ShaderProgramCompileRequest req{};
    req.debugName = fromDepth ? "hzb_build.slang(from depth)" : "hzb_build.slang";
    const std::filesystem::path srcPath(src);
    req.baseDirectory = srcPath.parent_path();
    req.readOnlyCacheRoots = cacheRoots.ReadOnly;
    req.cacheRoot = cacheRoot;
    ShaderStageCompileSpec spec{};
    spec.stage = "cs";
    spec.sourcePath = srcPath;
    if (fromDepth)
        spec.defines.push_back("HZB_BUILD_FROM_DEPTH");
    req.stages.push_back(std::move(spec));

    ShaderProgramCompileResult res{};
    std::string err;
    if (!ShaderCompileService::CompileProgramToCache(req, kind, res, &err))
    {
        LOG_WARNING("HZBBuildNode: Slang-lane compile of {} failed; falling back to the "
                    "prebuilt GLSL package:\n{}", src, err);
        return false;
    }
    outPkg.meta = std::move(res.meta);
    outPkg.stageBytes = std::move(res.stageBytes);
    Logger::Log::Info("HZBBuildNode: chain shader compiled via the Slang lane ({})", src);
    return true;
}

void HZBBuildNode::LoadShaders(IDevice* device)
{
    if (m_LoadAttempted)
        return;
    m_LoadAttempted = true;

    // The chain runs only with both builds: without its mip-0 build it reduces an unwritten mip 0.
    const ComputePipelineId fromDepthId = LoadChainShader(device, true, m_FromDepthSet0Layout, m_FromDepthBindings);
    if (!fromDepthId.IsValid())
        return;
    const ComputePipelineId reduceId = LoadChainShader(device, false, m_Set0Layout, m_ReduceBindings);
    if (!reduceId.IsValid())
        return;
    m_Device = device;
    m_DepthSampler = device->CreateSampler(SamplerDesc::PointClamp("HZBBuild.DepthSampler"));
    if (!m_DepthSampler.IsValid())
    {
        LOG_WARNING("HZBBuildNode: failed to create the depth sampler; the pyramid is not built");
        return;
    }
    m_FromDepthPipelineId = fromDepthId;
    m_PipelineId = reduceId;

    LoadSpdShader(device);
}

ComputePipelineId HZBBuildNode::LoadChainShader(IDevice* device, bool fromDepth, DescriptorSetLayoutDesc& outLayout,
                                                ChainBindings& outBindings)
{
    const char* pkgPath = fromDepth ? "Shaders/hzb_build_from_depth.shaderpkg" : "Shaders/hzb_build.shaderpkg";
    ShaderPackage pkg{};
    bool haveSlangPkg = false;
    if (ShaderCompileService::IsSlangLaneEnabled())
        haveSlangPkg = TryCompileSlangChainShader(device->PreferredShaderSource(), fromDepth, pkg);

    std::string loadErr;
    if (!haveSlangPkg && !LoadShaderPkg(pkgPath, device->PreferredShaderSource(), pkg, &loadErr))
    {
        LOG_WARNING("HZBBuildNode: failed to load {}: {}; no HZB pyramid is built, by the SPD path either",
                    pkgPath, loadErr);
        return {};
    }
    auto itCs = pkg.stageBytes.find("cs");
    if (itCs == pkg.stageBytes.end() || itCs->second.empty())
    {
        LOG_WARNING("HZBBuildNode: {} missing cs stage; no HZB pyramid is built, by the SPD path either", pkgPath);
        return {};
    }

    // The indices come from this build's reflected meta by name; a miss falls back to the GLSL literal.
    // The descriptor types are written here: the reflected type codes do not match DescriptorType.
    auto resolveBinding = [&](const char* name, uint32_t fallback) -> uint32_t {
        uint32_t binding = fallback;
        DescriptorType reflectedType{};
        if (!Rendering::TryGetSet0BindingByName(pkg.meta, name, binding, reflectedType))
        {
            LOG_WARNING("HZBBuildNode: failed to resolve set0 binding '{}' from reflection; "
                        "falling back to literal {}",
                        name, fallback);
            return fallback;
        }
        return binding;
    };
    outBindings.Src = resolveBinding("uSrc", 0u);
    outBindings.Dst = resolveBinding("uDst", 1u);

    // Explicit set-0 layout at the reflected binding indices, as hzb_build.comp declares it: the
    // source is the sampled depth (fromDepth) or a readonly r32f storage mip; the dest is a
    // writeonly r32f storage mip.
    outLayout = DescriptorSetLayoutDesc{};
    outLayout.debugName = fromDepth ? "HZBBuildFromDepth_SetLayout" : "HZBBuild_SetLayout";
    for (uint32_t binding : {outBindings.Src, outBindings.Dst})
    {
        DescriptorBinding b{};
        b.binding = binding;
        b.count = 1u;
        b.shaderStages = kShaderStageCompute;
        if (fromDepth && binding == outBindings.Src)
        {
            b.type = DescriptorType::CombinedImageSampler;
        }
        else
        {
            // WebGPU bakes storage format and access into the layout and rejects a mismatch outright.
            b.type = DescriptorType::StorageImage;
            b.storageTexelFormat = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
            b.storageReadOnly = (binding == outBindings.Src);
        }
        outLayout.bindings.push_back(b);
    }

    ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(itCs->second));
    cd.DescriptorSetLayouts.push_back(device->InternDescriptorSetLayout(outLayout));
    cd.PushConstants.Size = sizeof(HzbBuildPC);
    cd.PushConstants.StageMask = kShaderStageCompute;
    cd.DebugName = fromDepth ? "HZBBuildFromDepth" : "HZBBuild";
    return device->InternComputePipeline(std::move(cd));
}

void HZBBuildNode::LoadSpdShader(IDevice* device)
{
    // Two-dispatch variant; a load failure leaves the pipeline ids invalid and
    // the node on the per-mip chain. Only binding INDICES are trusted from
    // reflection (see LoadChainShader); types and array counts are authored here
    // to match the shaders.

    // Device gate: the finalize shader's static LDS exceeds Vulkan's
    // guaranteed minimum — verify the reported limit up front so pipeline
    // creation can't fail per-frame (see kSpdFinalizeSharedMemoryBytes).
    const uint32_t sharedLimit = device->GetCapabilities().maxComputeSharedMemorySize;
    if (sharedLimit < kSpdFinalizeSharedMemoryBytes)
    {
        LOG_WARNING("HZBBuildNode: device maxComputeSharedMemorySize {} B < {} B required by "
                    "hzb_spd_finalize; using the per-mip chain",
                    sharedLimit, kSpdFinalizeSharedMemoryBytes);
        return;
    }

    const auto loadCs = [&](const char* path, ShaderPackage& pkg) -> bool {
        std::string loadErr;
        if (!LoadShaderPkg(path, device->PreferredShaderSource(), pkg, &loadErr))
        {
            LOG_WARNING("HZBBuildNode: failed to load {} ({}); using the per-mip chain", path,
                        loadErr);
            return false;
        }
        auto it = pkg.stageBytes.find("cs");
        if (it == pkg.stageBytes.end() || it->second.empty())
        {
            LOG_WARNING("HZBBuildNode: {} missing cs stage; using the per-mip chain", path);
            return false;
        }
        return true;
    };
    const auto resolveBinding = [](const ShaderPackage& pkg, const char* name,
                                   uint32_t fallback) -> uint32_t {
        uint32_t binding = fallback;
        DescriptorType reflectedType{};
        if (!Rendering::TryGetSet0BindingByName(pkg.meta, name, binding, reflectedType))
        {
            LOG_WARNING("HZBBuildNode: failed to resolve set0 binding '{}' from SPD "
                        "reflection; falling back to literal {}",
                        name, fallback);
            return fallback;
        }
        return binding;
    };
    const auto addBinding = [](DescriptorSetLayoutDesc& layout, uint32_t binding, DescriptorType type,
                               uint32_t count) {
        DescriptorBinding b{};
        b.binding = binding;
        b.type = type;
        b.count = count;
        b.shaderStages = kShaderStageCompute;
        layout.bindings.push_back(b);
    };

    ShaderPackage tilePkg{};
    ShaderPackage finalizePkg{};
    if (!loadCs(m_Nearest ? "Shaders/hzb_spd_nearest.shaderpkg" : "Shaders/hzb_spd.shaderpkg", tilePkg) ||
        !loadCs(m_Nearest ? "Shaders/hzb_spd_nearest_finalize.shaderpkg" : "Shaders/hzb_spd_finalize.shaderpkg",
                finalizePkg))
        return;

    m_SpdDepthBinding = resolveBinding(tilePkg, "uDepth", 0u);
    m_SpdMip0Binding = resolveBinding(tilePkg, "uMip0", 1u);
    m_SpdMipsBinding = resolveBinding(tilePkg, "uMips", 2u);
    m_SpdSet0Layout = DescriptorSetLayoutDesc{};
    m_SpdSet0Layout.debugName = "HZBBuildSPD_SetLayout";
    addBinding(m_SpdSet0Layout, m_SpdDepthBinding, DescriptorType::CombinedImageSampler, 1u);
    addBinding(m_SpdSet0Layout, m_SpdMip0Binding, DescriptorType::StorageImage, 1u);
    addBinding(m_SpdSet0Layout, m_SpdMipsBinding, DescriptorType::StorageImage, kSpdTileMipArrayCount);

    m_SpdFinalizeMipsBinding = resolveBinding(finalizePkg, "uMips", 0u);
    m_SpdFinalizeSet0Layout = DescriptorSetLayoutDesc{};
    m_SpdFinalizeSet0Layout.debugName = "HZBBuildSPDFinalize_SetLayout";
    addBinding(m_SpdFinalizeSet0Layout, m_SpdFinalizeMipsBinding, DescriptorType::StorageImage,
               kSpdFinalizeMipArrayCount);

    auto tileCs = tilePkg.stageBytes.find("cs");
    ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(tileCs->second));
    cd.DescriptorSetLayouts.push_back(device->InternDescriptorSetLayout(m_SpdSet0Layout));
    cd.PushConstants.Size = sizeof(HzbSpdPC);
    cd.PushConstants.StageMask = kShaderStageCompute;
    cd.DebugName = "HZBBuildSPD";
    m_SpdPipelineId = device->InternComputePipeline(std::move(cd));

    auto finCs = finalizePkg.stageBytes.find("cs");
    ComputePipelineDesc fd{};
    fd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(finCs->second));
    fd.DescriptorSetLayouts.push_back(device->InternDescriptorSetLayout(m_SpdFinalizeSet0Layout));
    fd.PushConstants.Size = sizeof(HzbSpdPC);
    fd.PushConstants.StageMask = kShaderStageCompute;
    fd.DebugName = "HZBBuildSPDFinalize";
    m_SpdFinalizePipelineId = device->InternComputePipeline(std::move(fd));

}

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
